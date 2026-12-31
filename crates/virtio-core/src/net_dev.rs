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
use core::sync::atomic::{AtomicBool, AtomicU32, Ordering};

/// Maximum Ethernet frame accepted for TX (without the virtio-net header).
pub const MAX_FRAME: usize = 1522;
/// Largest RX buffer posted to the device (header + frame + slack).
pub const RX_BUF: usize = 2048;
/// Number of receive buffers kept posted on receiveq1 (Linux virtio-net posts up to
/// 256 small buffers / 64 mergeable ones; 64 keeps the RX ring deep enough to absorb
/// bursts without dropping frames).
pub const RX_POOL: usize = 64;
/// Number of TX buffer slots (virtio-net txq depth, Linux uses 256).
pub const TX_POOL: usize = 64;
/// Requested queue size for RX/TX (device clamps to QueueNumMax).
pub const NET_QUEUE_SIZE: u16 = 256;

/// Where the virtio-net device lives.
#[derive(Clone, Copy)]
pub enum NetTransportCfg {
    Mmio { base: usize },
    Pci { bars: BarMap },
}

struct NetState {
    hal: HalPtr,
    cfg: NetTransportCfg,
    notify_addr: [usize; 4],
    use_cached_notify: bool,
    rxq: Option<SplitQueue>,
    txq: Option<SplitQueue>,
    negotiated: u64,
    mac: [u8; 6],
    link_up: bool,
    /// RX buffers: index i is free iff `rx_desc[i] == u16::MAX` (or not yet posted).
    rx_bufs: [Option<DmaBuf>; RX_POOL],
    rx_desc: [u16; RX_POOL],
    rx_posted: [bool; RX_POOL],
    /// TX slots (deep queue): index i owns a `HDR_LEN + MAX_FRAME + 2` DMA buffer,
    /// is in flight iff `tx_desc[i] != u16::MAX`, and `tx_next` is the next ring slot.
    tx_bufs: [Option<DmaBuf>; TX_POOL],
    tx_desc: [u16; TX_POOL],
    tx_flen: [usize; TX_POOL],
    tx_next: usize,
    in_use: bool,
}

/// Maximum number of simultaneously initialised virtio-net instances.
pub const MAX_NET_INSTANCES: usize = 4;

static mut NETS: [Option<NetState>; MAX_NET_INSTANCES] = [None, None, None, None];
static NET_USED: AtomicU32 = AtomicU32::new(0);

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
    /// Ring the doorbell for queue `qidx` using a cached MMIO address resolved at init
    /// (avoids re-probing the PCI capability list on every I/O).
    fn ring(&self, qidx: u16) {
        let a = self.notify_addr[qidx as usize];
        if self.use_cached_notify && a != 0 {
            unsafe { self.hal.raw(a, qidx) };
        } else if let Some(t) = transport(&self.hal, &self.cfg) {
            t.notify(qidx);
        }
    }


    fn init(&mut self) -> bool {
        let wanted = VERSION_1 | RING_INDIRECT_DESC | RING_EVENT_IDX | feat::MAC | feat::STATUS | feat::MTU | EVIO_ALL;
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
            // RX queue depth = RX_POOL (clamped to QueueNumMax; at least one buffer);
            // TX queue depth = 256 (device clamps) so bursts of frames can be queued.
            let rxq = match t.setup_queue(0, (RX_POOL as u16).max(1), event_idx, &self.hal) {
                Some((q, _)) => q,
                None => return false,
            };
            let txq = match t.setup_queue(1, NET_QUEUE_SIZE, event_idx, &self.hal) {
                Some((q, _)) => q,
                None => return false,
            };
            (rxq, txq)
        };
        self.rxq = Some(rxq);
        self.txq = Some(txq);
        if let Some(t) = transport(&self.hal, &self.cfg) {
            let mut any = false;
            for q in 0..4usize {
                if let Some(a) = t.notify_addr(q as u16) {
                    self.notify_addr[q] = a;
                    any = true;
                }
            }
            self.use_cached_notify = any;
        }
        for i in 0..RX_POOL {
            self.rx_desc[i] = u16::MAX;
            self.rx_posted[i] = false;
            match unsafe { self.hal.dma_alloc(RX_BUF, 16) } {
                Some(b) => self.rx_bufs[i] = Some(b),
                None => return false,
            }
        }
        for i in 0..TX_POOL {
            self.tx_desc[i] = u16::MAX;
            self.tx_flen[i] = 0;
            match unsafe { self.hal.dma_alloc(HDR_LEN + MAX_FRAME + 2, 16) } {
                Some(b) => self.tx_bufs[i] = Some(b),
                None => return false,
            }
        }
        self.tx_next = 0;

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
        self.ring(0);
    }

    fn tx(&mut self, frame: &[u8]) -> i32 {
        if frame.is_empty() || frame.len() > MAX_FRAME {
            return -22;
        }
        // Pick a free TX slot (not in flight) starting from tx_next.
        let mut slot = None;
        for k in 0..TX_POOL {
            let i = (self.tx_next + k) % TX_POOL;
            if self.tx_desc[i] == u16::MAX { slot = Some(i); break; }
        }
        let Some(i) = slot else { return -16; };
        let Some(b) = self.tx_bufs[i] else { return -19 };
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
        self.ring(1);
        self.tx_desc[i] = head;
        self.tx_flen[i] = frame.len();
        self.tx_next = (i + 1) % TX_POOL;
        self.in_use = true;

        // Reap completions (may also complete earlier queued frames); wait until
        // this frame's descriptor is reaped so the ABI stays synchronous.
        let mut spins = 0u32;
        loop {
            self.tx_reap();
            if self.tx_desc[i] == u16::MAX { return frame.len() as i32; }
            spins += 1;
            if spins > 2_000_000 {
                return -5;
            }
            self.hal.delay_us(50);
        }
    }

    /// Reap all completed TX descriptors and return their slots to the pool.
    fn tx_reap(&mut self) {
        loop {
            let got = self.txq.as_mut().and_then(|q| q.pop_used(&self.hal));
            let Some((id, _)) = got else { break };
            let head = id as u16;
            if let Some(q) = self.txq.as_mut() {
                q.free_chain(head);
            }
            for i in 0..TX_POOL {
                if self.tx_desc[i] == head {
                    self.tx_desc[i] = u16::MAX;
                    break;
                }
            }
        }
        if !self.tx_desc.iter().any(|d| *d != u16::MAX) {
            self.in_use = false;
        }
    }

    /// Non-blocking TX: queue one frame and return 0 immediately (reaps completed
    /// descriptors first). The synchronous `tx()` stays for old callers.
    fn tx_post_ext(&mut self, frame: &[u8], notify: bool) -> i32 {
        if frame.is_empty() || frame.len() > MAX_FRAME {
            return -22;
        }
        self.tx_reap();
        let mut slot = None;
        for k in 0..TX_POOL {
            let i = (self.tx_next + k) % TX_POOL;
            if self.tx_desc[i] == u16::MAX { slot = Some(i); break; }
        }
        let Some(i) = slot else { return -16; };
        let Some(b) = self.tx_bufs[i] else { return -19 };
        let cap = HDR_LEN + MAX_FRAME + 2;
        let len = {
            let slice = unsafe { core::slice::from_raw_parts_mut(b.virt, cap) };
            net::encode_frame(frame, slice)
        };
        if len == 0 { return -22; }
        let Some(q) = self.txq.as_mut() else { return -19 };
        let Some(head) = q.alloc_desc() else { return -16 };
        unsafe { self.hal.dma_sync_for_device(&b) };
        q.set_desc(head, b.dma, len as u32, 0, u16::MAX);
        unsafe { q.publish(&self.hal, head) };
        if notify {
            self.tx_kick();
        }
        self.tx_desc[i] = head;
        self.tx_flen[i] = frame.len();
        self.tx_next = (i + 1) % TX_POOL;
        self.in_use = true;
        0
    }

    fn tx_post(&mut self, frame: &[u8]) -> i32 {
        self.tx_post_ext(frame, true)
    }

    fn tx_kick(&mut self) {
        self.ring(1);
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
                self.ring(0);
            }
            return n as i32;
        }
        self.post_rx();
        0
    }

    fn shutdown(self) {
        unsafe {
        if let Some(t) = transport(&self.hal, &self.cfg) {
            t.reset();
        }
        for q in [self.rxq, self.txq].into_iter().flatten() {
            self.hal.dma_free(*q.buffer());
        }
        for b in self.rx_bufs.into_iter().flatten() {
            self.hal.dma_free(b);
        }
        for i in 0..TX_POOL {
            if let Some(b) = self.tx_bufs[i] {
                self.hal.dma_free(b);
            }
        }
        }
    }
}

fn with_inst<R>(inst: i32, f: impl FnOnce(&mut NetState) -> R) -> Option<R> {
    if inst < 0 || inst as usize >= MAX_NET_INSTANCES {
        return None;
    }
    unsafe {
        let arr = &mut *core::ptr::addr_of_mut!(NETS);
        arr[inst as usize].as_mut().map(f)
    }
}

fn alloc_inst() -> i32 {
    for i in 0..MAX_NET_INSTANCES {
        let bit = 1u32 << i;
        if NET_USED.fetch_or(bit, Ordering::SeqCst) & bit == 0 {
            return i as i32;
        }
    }
    -1
}

fn free_inst(inst: i32) {
    if inst >= 0 && (inst as usize) < MAX_NET_INSTANCES {
        NET_USED.fetch_and(!(1u32 << (inst as usize)), Ordering::SeqCst);
    }
}

/// C ABI: allocate a virtio-net instance handle (0..MAX_NET_INSTANCES-1) or a negative error.
#[no_mangle]
pub unsafe extern "C" fn virtio_net_alloc_inst() -> i32 {
    alloc_inst()
}

/// C ABI: release an instance handle without touching the device.
#[no_mangle]
pub unsafe extern "C" fn virtio_net_free_inst(inst: i32) {
    let arr = &mut *core::ptr::addr_of_mut!(NETS);
    if inst >= 0 && (inst as usize) < MAX_NET_INSTANCES {
        arr[inst as usize] = None;
    }
    free_inst(inst);
}

unsafe fn init_with(cfg: NetTransportCfg, hal: *const crate::hal::HalTable, inst: i32) -> i32 {
    if hal.is_null() || inst < 0 || (inst as usize) >= MAX_NET_INSTANCES {
        return -1;
    }
    // Construct NetState in place in the static slot: it is ~7 KiB (64 RX + 64 TX slots) and
    // would overflow a small kernel thread stack if built as a local first.
    let arr = &mut *core::ptr::addr_of_mut!(NETS);
    arr[inst as usize] = Some(NetState {
        hal: HalPtr(hal),
        cfg,
        notify_addr: [0; 4],
        use_cached_notify: false,
        rxq: None,
        txq: None,
        negotiated: 0,
        mac: [0; 6],
        link_up: false,
        rx_bufs: [None; RX_POOL],
        rx_desc: [u16::MAX; RX_POOL],
        rx_posted: [false; RX_POOL],
        tx_bufs: [None; TX_POOL],
        tx_desc: [u16::MAX; TX_POOL],
        tx_flen: [0; TX_POOL],
        tx_next: 0,
        in_use: false,
    });
    {
        let st = arr[inst as usize].as_mut().unwrap();
        if !st.init() {
            if let Some(t) = transport(&st.hal, &st.cfg) {
                t.reset();
            }
            for q in [st.rxq.take(), st.txq.take()].into_iter().flatten() {
                st.hal.dma_free(*q.buffer());
            }
            for b in st.rx_bufs.iter_mut() {
                if let Some(b) = b.take() {
                    st.hal.dma_free(b);
                }
            }
            for b in st.tx_bufs.iter_mut() {
                if let Some(b) = b.take() {
                    st.hal.dma_free(b);
                }
            }
            arr[inst as usize] = None;
            return -2;
        }
    }
    0
}

/// C ABI: initialise a virtio-net PCI modern device on instance `inst`. Returns 0 on success.
#[no_mangle]
pub unsafe extern "C" fn virtio_net_init_pci_inst(
    inst: i32,
    hal: *const crate::hal::HalTable,
    bars: *const BarMap,
) -> i32 {
    if bars.is_null() {
        return -1;
    }
    init_with(NetTransportCfg::Pci { bars: *bars }, hal, inst)
}

/// C ABI: initialise a virtio-net MMIO device at `base` on instance `inst`.
#[no_mangle]
pub unsafe extern "C" fn virtio_net_init_mmio_inst(
    inst: i32,
    hal: *const crate::hal::HalTable,
    base: usize,
) -> i32 {
    init_with(NetTransportCfg::Mmio { base }, hal, inst)
}

/// C ABI: negotiated feature bits for instance `inst`.
#[no_mangle]
pub unsafe extern "C" fn virtio_net_features_inst(inst: i32) -> u64 {
    with_inst(inst, |d| d.negotiated).unwrap_or(0)
}

/// C ABI: copy the 6-byte MAC address of instance `inst` into `out`. Returns 0 on success.
#[no_mangle]
pub unsafe extern "C" fn virtio_net_mac_inst(inst: i32, out: *mut u8) -> i32 {
    if out.is_null() {
        return -1;
    }
    let Some(mac) = with_inst(inst, |d| d.mac) else { return -1 };
    for i in 0..6 {
        *out.add(i) = mac[i];
    }
    0
}

/// C ABI: 1 when instance `inst` reports link up (or STATUS was not offered), 0 otherwise.
#[no_mangle]
pub unsafe extern "C" fn virtio_net_link_up_inst(inst: i32) -> i32 {
    with_inst(inst, |d| {
        if d.negotiated & feat::STATUS == 0 || d.link_up {
            1
        } else {
            0
        }
    })
    .unwrap_or(0)
}

/// C ABI: transmit one Ethernet frame on instance `inst`. Returns the frame length or negative.
#[no_mangle]
pub unsafe extern "C" fn virtio_net_tx_inst(inst: i32, frame: *const u8, len: usize) -> i32 {
    if frame.is_null() || len == 0 {
        return -1;
    }
    let slice = core::slice::from_raw_parts(frame, len);
    with_inst(inst, |d| d.tx(slice)).unwrap_or(-1)
}

/// C ABI: non-blocking TX: queue one Ethernet frame on `inst` (deep TX ring, up to
/// TX_POOL frames in flight) and return 0 immediately; call `virtio_net_tx_poll` or
/// the next `virtio_net_tx_post` to reap completed descriptors.
#[no_mangle]
pub unsafe extern "C" fn virtio_net_tx_post_inst(inst: i32, frame: *const u8, len: usize) -> i32 {
    if frame.is_null() || len == 0 { return -1; }
    let slice = core::slice::from_raw_parts(frame, len);
    with_inst(inst, |d| d.tx_post(slice)).unwrap_or(-1)
}

/// C ABI: reap completed TX descriptors on `inst`; returns the number still in flight.
#[no_mangle]
pub unsafe extern "C" fn virtio_net_tx_poll_inst(inst: i32) -> i32 {
    with_inst(inst, |d| { d.tx_reap(); d.tx_desc.iter().filter(|x| **x != u16::MAX).count() as i32 }).unwrap_or(-1)
}

/// C ABI: batch TX: queue a frame on `inst` WITHOUT ringing the doorbell; call
/// `virtio_net_tx_kick_inst` once after posting several frames to submit them with a single
/// notify (batch doorbell). Returns 0 or negative errno.
#[no_mangle]
pub unsafe extern "C" fn virtio_net_tx_post_batch_inst(inst: i32, frame: *const u8, len: usize) -> i32 {
    if frame.is_null() || len == 0 { return -1; }
    let slice = core::slice::from_raw_parts(frame, len);
    with_inst(inst, |d| d.tx_post_ext(slice, false)).unwrap_or(-1)
}

/// C ABI: ring the TX doorbell once for all frames posted via `virtio_net_tx_post_batch_inst`.
#[no_mangle]
pub unsafe extern "C" fn virtio_net_tx_kick_inst(inst: i32) -> i32 {
    with_inst(inst, |d| { d.tx_kick(); 0 }).unwrap_or(-1)
}

/// C ABI: default-instance (0) batch TX post / kick.
/// C ABI: default-instance (0) TX doorbell kick.
/// C ABI: non-blocking TX on the default instance 0.
/// C ABI: reap completed TX descriptors on the default instance 0; returns in-flight count.
/// C ABI: receive one Ethernet frame on instance `inst` if available.
#[no_mangle]
pub unsafe extern "C" fn virtio_net_rx_inst(inst: i32, buf: *mut u8, len: usize) -> i32 {
    if buf.is_null() || len == 0 {
        return -1;
    }
    let out = core::slice::from_raw_parts_mut(buf, len);
    with_inst(inst, |d| d.rx(out)).unwrap_or(-1)
}

/// C ABI: tear down and release instance `inst`.
#[no_mangle]
pub unsafe extern "C" fn virtio_net_shutdown_inst(inst: i32) {
    if inst < 0 || (inst as usize) >= MAX_NET_INSTANCES {
        return;
    }
    let arr = &mut *core::ptr::addr_of_mut!(NETS);
    if let Some(d) = arr[inst as usize].take() {
        d.shutdown();
    }
    free_inst(inst);
}

/// C ABI: initialise a virtio-net PCI modern device on default instance 0.
/// C ABI: initialise a virtio-net MMIO device at `base` on default instance 0.
/// C ABI: negotiated feature bits (default instance 0).
/// C ABI: copy the 6-byte MAC address into `out` (default instance 0).
/// C ABI: 1 when link is up (default instance 0).
/// C ABI: transmit one Ethernet frame (default instance 0).
/// C ABI: receive one Ethernet frame (default instance 0).
/// C ABI: tear down the default instance 0.
/// C ABI: benchmark virtio-net TX: (a) per-frame `tx_post` (notify each frame), (b) batch TX
/// (`tx_post_batch` + one `tx_kick` per batch). Prints `EVBENCH net ...`.
#[no_mangle]
pub unsafe extern "C" fn virtio_net_bench(hal: *const crate::hal::HalTable, bars: *const crate::pci::BarMap) -> i32 {
    if hal.is_null() || bars.is_null() {
        return -1;
    }
    let h = &*hal;
    let inst = virtio_net_alloc_inst();
    if inst < 0 {
        return -1;
    }
    let rc = virtio_net_init_pci_inst(inst, hal, bars);
    if rc != 0 {
        let mut lb = crate::bench::LineBuf::new("net");
        lb.kv_i64("init", rc as i64);
        lb.kv_i64("pass", 0);
        lb.flush(h);
        virtio_net_free_inst(inst);
        return 0;
    }
    let mut frame = [0u8; 64];
    for (i, b) in frame.iter_mut().enumerate() {
        *b = (i as u8).wrapping_mul(37).wrapping_add(11);
    }
    frame[0] = 0xff; frame[1] = 0xff; frame[2] = 0xff; frame[3] = 0xff; frame[4] = 0xff; frame[5] = 0xff;

    // (a) per-frame post (notify per frame), bounded wait until drained
    let n1 = 16usize;
    let t0 = crate::bench::now_us(h);
    let mut sent1 = 0u64;
    let mut total_spins = 0u32;
    for _ in 0..n1 {
        if virtio_net_tx_post_inst(inst, frame.as_ptr(), 60) == 0 {
            sent1 += 1;
        }
        let mut spins = 0u32;
        while virtio_net_tx_poll_inst(inst) > 0 {
            spins += 1;
            if spins > 500 || total_spins > 2_000 {
                break;
            }
            (h.delay_us)(h.ctx, 50);
        }
        total_spins += spins;
    }
    let dt1 = crate::bench::now_us(h).saturating_sub(t0);

    // (b) batch TX: enqueue without notify, then one kick per batch of 8
    let n2 = 16usize;
    let batch = 8usize;
    let t1 = crate::bench::now_us(h);
    let mut sent2 = 0u64;
    let mut left = n2;
    while left > 0 {
        let b = batch.min(left);
        let mut queued = 0;
        for _ in 0..b {
            if virtio_net_tx_post_batch_inst(inst, frame.as_ptr(), 60) == 0 {
                queued += 1;
            }
        }
        if queued > 0 {
            virtio_net_tx_kick_inst(inst);
            sent2 += queued as u64;
        }
        left -= b;
        let mut spins = 0u32;
        while virtio_net_tx_poll_inst(inst) > 0 {
            spins += 1;
            if spins > 500 {
                break;
            }
            (h.delay_us)(h.ctx, 50);
        }
    }
    let dt2 = crate::bench::now_us(h).saturating_sub(t1);

    let mut lb = crate::bench::LineBuf::new("net");
    lb.kv_u64("tx_frames", sent1);
    lb.kv_u64("tx_us", dt1);
    lb.kv_u64("tx_pps", crate::bench::ops_per_s(sent1, dt1));
    lb.kv_u64("batch_frames", sent2);
    lb.kv_u64("batch_us", dt2);
    lb.kv_u64("batch_pps", crate::bench::ops_per_s(sent2, dt2));
    lb.kv_u64("batch_size", batch as u64);
    lb.kv_i64("pass", (sent1 == n1 as u64 && sent2 == n2 as u64) as i64);
    lb.flush(h);
    virtio_net_shutdown_inst(inst);
    0
}

#[cfg(test)]
mod tests {
    #[test]
    fn pool_sizes() {
        assert!(super::RX_POOL as u16 >= 2);
        assert!(super::TX_POOL >= 8);
        assert_eq!(super::HDR_LEN, 12);
    }
}
