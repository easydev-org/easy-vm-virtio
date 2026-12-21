//! virtio-net device driver with a C ABI for shims.
//!
//! Brings up a virtio-net device (PCI modern or MMIO) with the 12-byte modern header, sets up
//! receiveq1 (0) and transmitq1 (1), reads the MAC address and (if offered) link status from the
//! device configuration space, and exposes a synchronous polled TX/RX API:
//!   - `virtio_net_tx(frame, len)`: prepends the 12-byte header, posts a device-readable buffer
//!     on transmitq1 and waits for the device to consume it.
//!   - `virtio_net_rx(buf, len)`: returns one received Ethernet frame (header stripped) from
//!     receiveq1, or 0 when none is pending (non-blocking). A small pool of RX buffers is
//!     re-posted to the device after each poll.
//!
//! All state lives in a static; polled only (no interrupts).

use crate::features::*;
use crate::hal::{DmaBuf, Hal};
use crate::net::{self, cfg, feat, HDR_LEN};
use crate::pci::{BarMap, VirtioPci};
use crate::queue::{SplitQueue, DESC_F_WRITE};
use crate::serial_dev::HalPtr;
use crate::transport::DevTransport;
use core::sync::atomic::{AtomicBool, Ordering};

/// Maximum Ethernet frame accepted for TX (without the virtio-net header).
pub const MAX_FRAME: usize = 1522;
/// Largest RX buffer posted to the device (header + frame + slack).
pub const RX_BUF: usize = 2048;
/// Number of receive buffers kept posted on receiveq1.
pub const RX_POOL: usize = 8;

/// Where the virtio-net device lives.
#[derive(Clone, Copy)]
pub enum NetTransportCfg {
    Mmio { base: usize },
    Pci { bars: BarMap },
}

struct NetState {
    hal: HalPtr,
    cfg: NetTransportCfg,
    rxq: Option<SplitQueue>,
    txq: Option<SplitQueue>,
    negotiated: u64,
    mac: [u8; 6],
    link_up: bool,
    /// RX buffers: index i is free iff `rx_desc[i] == u16::MAX` (or not yet posted).
    rx_bufs: [Option<DmaBuf>; RX_POOL],
    rx_desc: [u16; RX_POOL],
    rx_posted: [bool; RX_POOL],
    tx_buf: Option<DmaBuf>,
    in_use: bool,
}

static mut NET: Option<NetState> = None;
static LOCK: AtomicBool = AtomicBool::new(false);

fn transport<'a>(hal: &'a HalPtr, cfg: &NetTransportCfg) -> Option<DevTransport<'a>> {
    match *cfg {
        NetTransportCfg::Mmio { base } => {
            Some(DevTransport::Mmio(unsafe { crate::mmio::Mmio::probe(hal, base) }?))
        }
        NetTransportCfg::Pci { bars } => {
            Some(DevTransport::Pci(unsafe { VirtioPci::probe(hal, bars) }?))
        }
    }
}

impl NetState {
    fn init(&mut self) -> bool {
        let wanted = VERSION_1 | RING_INDIRECT_DESC | RING_EVENT_IDX | feat::MAC | feat::STATUS | feat::MTU;
        let negotiated = {
            let t = match transport(&self.hal, &self.cfg) {
                Some(t) => t,
                None => return false,
            };
            if t.device_id() != crate::device_id::NET {
                return false;
            }
            match t.init(wanted) {
                Some(f) => f,
                None => return false,
            }
        };
        self.negotiated = negotiated;
        let event_idx = negotiated & RING_EVENT_IDX != 0;
        let (rxq, txq) = {
            let t = match transport(&self.hal, &self.cfg) {
                Some(t) => t,
                None => return false,
            };
            let rxq = match t.setup_queue(0, RX_POOL as u16, event_idx, &self.hal) {
                Some((q, _)) => q,
                None => return false,
            };
            let txq = match t.setup_queue(1, 8, event_idx, &self.hal) {
                Some((q, _)) => q,
                None => return false,
            };
            (rxq, txq)
        };
        self.rxq = Some(rxq);
        self.txq = Some(txq);
        for i in 0..RX_POOL {
            self.rx_desc[i] = u16::MAX;
            self.rx_posted[i] = false;
            match unsafe { self.hal.dma_alloc(RX_BUF, 16) } {
                Some(b) => self.rx_bufs[i] = Some(b),
                None => return false,
            }
        }
        match unsafe { self.hal.dma_alloc(HDR_LEN + MAX_FRAME + 2, 16) } {
            Some(b) => self.tx_buf = Some(b),
            None => return false,
        }

        // Read device configuration before DRIVER_OK.
        if let Some(t) = transport(&self.hal, &self.cfg) {
            if negotiated & feat::MAC != 0 {
                let mut raw = [0u8; 6];
                for i in 0..6 {
                    raw[i] = t.config_read8(cfg::MAC + i).unwrap_or(0);
                }
                self.mac = net::decode_mac(&raw);
            }
            if negotiated & feat::STATUS != 0 {
                let st = t.config_read16(cfg::STATUS).unwrap_or(0);
                self.link_up = st & feat::STATUS_LINK_UP != 0;
            }
            t.driver_ok();
        }
        self.post_rx();
        true
    }

    /// Post free RX buffers to receiveq1.
    fn post_rx(&mut self) {
        let Some(q) = self.rxq.as_mut() else { return };
        for i in 0..RX_POOL {
            if self.rx_posted[i] {
                continue;
            }
            let Some(b) = self.rx_bufs[i] else { continue };
            let Some(head) = q.alloc_desc() else { break };
            q.set_desc(head, b.dma, RX_BUF as u32, DESC_F_WRITE, u16::MAX);
            unsafe { q.publish(&self.hal, head) };
            self.rx_desc[i] = head;
            self.rx_posted[i] = true;
        }
        if let Some(t) = transport(&self.hal, &self.cfg) {
            t.notify(0);
        }
    }

    fn tx(&mut self, frame: &[u8]) -> i32 {
        if self.in_use {
            return -16;
        }
        if frame.is_empty() || frame.len() > MAX_FRAME {
            return -22;
        }
        let Some(b) = self.tx_buf else { return -19 };
        let cap = HDR_LEN + MAX_FRAME + 2;
        let len = {
            let slice = unsafe { core::slice::from_raw_parts_mut(b.virt, cap) };
            net::encode_frame(frame, slice)
        };
        if len == 0 {
            return -22;
        }
        let Some(q) = self.txq.as_mut() else { return -19 };
        let Some(head) = q.alloc_desc() else { return -16 };
        unsafe { self.hal.dma_sync_for_device(&b) };
        q.set_desc(head, b.dma, len as u32, 0, u16::MAX);
        unsafe { q.publish(&self.hal, head) };
        if let Some(t) = transport(&self.hal, &self.cfg) {
            t.notify(1);
        }
        self.in_use = true;

        let mut spins = 0u32;
        loop {
            let got = self.txq.as_mut().and_then(|q| q.pop_used(&self.hal));
            if let Some((id, _)) = got {
                if let Some(q) = self.txq.as_mut() {
                    q.free_chain(id as u16);
                }
                self.in_use = false;
                return frame.len() as i32;
            }
            spins += 1;
            if spins > 2_000_000 {
                self.in_use = false;
                return -5;
            }
            self.hal.delay_us(50);
        }
    }

    fn rx(&mut self, out: &mut [u8]) -> i32 {
        let mut got: Option<(u32, u32)> = None;
        if let Some(q) = self.rxq.as_mut() {
            got = q.pop_used(&self.hal);
        }
        if let Some((id, len)) = got {
            // Find which posted buffer owns descriptor `id`.
            let mut idx = None;
            for i in 0..RX_POOL {
                if self.rx_posted[i] && self.rx_desc[i] == id as u16 {
                    idx = Some(i);
                    break;
                }
            }
            let mut n = 0usize;
            if let Some(i) = idx {
                if let Some(b) = self.rx_bufs[i] {
                    unsafe { self.hal.dma_sync_for_cpu(&b) };
                    let flen = (len as usize).min(RX_BUF);
                    let frame = unsafe { core::slice::from_raw_parts(b.virt, flen) };
                    let payload = net::decode_frame(frame);
                    n = payload.len().min(out.len());
                    out[..n].copy_from_slice(&payload[..n]);
                }
                // Return the descriptor to the queue free list and repost the buffer.
                if let Some(q) = self.rxq.as_mut() {
                    q.free_chain(id as u16);
                    if let Some(b) = self.rx_bufs[i] {
                        if let Some(head) = q.alloc_desc() {
                            q.set_desc(head, b.dma, RX_BUF as u32, DESC_F_WRITE, u16::MAX);
                            unsafe { q.publish(&self.hal, head) };
                            self.rx_desc[i] = head;
                            self.rx_posted[i] = true;
                        } else {
                            self.rx_posted[i] = false;
                        }
                    }
                }
                if let Some(t) = transport(&self.hal, &self.cfg) {
                    t.notify(0);
                }
            }
            return n as i32;
        }
        self.post_rx();
        0
    }
}

fn with_dev<R>(f: impl FnOnce(&mut NetState) -> R) -> Option<R> {
    unsafe {
        let ptr = core::ptr::addr_of_mut!(NET);
        (*ptr).as_mut().map(f)
    }
}

unsafe fn init_with(cfg: NetTransportCfg, hal: *const crate::hal::HalTable) -> i32 {
    if hal.is_null() || LOCK.swap(true, Ordering::SeqCst) {
        return -1;
    }
    let mut st = NetState {
        hal: HalPtr(hal),
        cfg,
        rxq: None,
        txq: None,
        negotiated: 0,
        mac: [0; 6],
        link_up: false,
        rx_bufs: [None; RX_POOL],
        rx_desc: [u16::MAX; RX_POOL],
        rx_posted: [false; RX_POOL],
        tx_buf: None,
        in_use: false,
    };
    if !st.init() {
        LOCK.store(false, Ordering::SeqCst);
        return -2;
    }
    NET = Some(st);
    0
}

/// C ABI: initialise a virtio-net PCI modern device. Returns 0 on success, negative on error.
#[no_mangle]
pub unsafe extern "C" fn virtio_net_init_pci(
    hal: *const crate::hal::HalTable,
    bars: *const BarMap,
) -> i32 {
    if bars.is_null() {
        return -1;
    }
    init_with(NetTransportCfg::Pci { bars: *bars }, hal)
}

/// C ABI: initialise a virtio-net MMIO device at `base`.
#[no_mangle]
pub unsafe extern "C" fn virtio_net_init(hal: *const crate::hal::HalTable, base: usize) -> i32 {
    init_with(NetTransportCfg::Mmio { base }, hal)
}

/// C ABI: negotiated feature bits (low 64).
#[no_mangle]
pub unsafe extern "C" fn virtio_net_features() -> u64 {
    with_dev(|d| d.negotiated).unwrap_or(0)
}

/// C ABI: copy the 6-byte MAC address into `out`. Returns 0 on success.
#[no_mangle]
pub unsafe extern "C" fn virtio_net_mac(out: *mut u8) -> i32 {
    if out.is_null() {
        return -1;
    }
    let Some(mac) = with_dev(|d| d.mac) else { return -1 };
    for i in 0..6 {
        *out.add(i) = mac[i];
    }
    0
}

/// C ABI: 1 when the device reports link up (or STATUS was not offered), 0 otherwise.
#[no_mangle]
pub unsafe extern "C" fn virtio_net_link_up() -> i32 {
    with_dev(|d| {
        if d.negotiated & feat::STATUS == 0 || d.link_up {
            1
        } else {
            0
        }
    })
    .unwrap_or(0)
}

/// C ABI: transmit one Ethernet frame. Returns the frame length or a negative errno.
#[no_mangle]
pub unsafe extern "C" fn virtio_net_tx(frame: *const u8, len: usize) -> i32 {
    if frame.is_null() || len == 0 {
        return -1;
    }
    let slice = core::slice::from_raw_parts(frame, len);
    with_dev(|d| d.tx(slice)).unwrap_or(-1)
}

/// C ABI: receive one Ethernet frame if available. Returns the frame length, 0 when no frame
/// is pending, or a negative errno.
#[no_mangle]
pub unsafe extern "C" fn virtio_net_rx(buf: *mut u8, len: usize) -> i32 {
    if buf.is_null() || len == 0 {
        return -1;
    }
    let out = core::slice::from_raw_parts_mut(buf, len);
    with_dev(|d| d.rx(out)).unwrap_or(-1)
}

/// C ABI: tear down the device.
#[no_mangle]
pub unsafe extern "C" fn virtio_net_shutdown() {
    if let Some(d) = NET.take() {
        if let Some(t) = transport(&d.hal, &d.cfg) {
            t.reset();
        }
        for q in [d.rxq, d.txq].into_iter().flatten() {
            d.hal.dma_free(*q.buffer());
        }
        for b in d.rx_bufs.into_iter().flatten() {
            d.hal.dma_free(b);
        }
        if let Some(b) = d.tx_buf {
            d.hal.dma_free(b);
        }
    }
    LOCK.store(false, Ordering::SeqCst);
}

#[cfg(test)]
mod tests {
    #[test]
    fn pool_sizes() {
        assert!(super::RX_POOL as u16 >= 2);
        assert_eq!(super::HDR_LEN, 12);
    }
}
