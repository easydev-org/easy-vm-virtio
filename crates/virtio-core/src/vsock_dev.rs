//! virtio-vsock device driver with a C ABI for shims.
//!
//! Brings up a virtio-vsock device (PCI modern or MMIO): rxq (0) posted with buffers, txq (1),
//! eventq (2). Exposes a small synchronous socket API for one stream endpoint:
//! `virtio_vsock_connect(port)` sends a STREAM REQUEST to the host (CID 2), `virtio_vsock_poll()`
//! drains incoming packets, `virtio_vsock_send()` / `virtio_vsock_recv()` move payload bytes, and
//! `virtio_vsock_state()` reports the connection state. Credit accounting uses the fixed buffer
//! size of the rx pool.

use crate::features::*;
use crate::hal::{DmaBuf, Hal};
use crate::pci::{BarMap, VirtioPci};
use crate::queue::{SplitQueue, DESC_F_NEXT, DESC_F_WRITE};
use crate::serial_dev::HalPtr;
use crate::transport::DevTransport;
use crate::vsock::{self, op, pkt_type, Header, HDR_LEN, HOST_CID};
use core::sync::atomic::{AtomicBool, Ordering};

/// Where the virtio-vsock device lives.
#[derive(Clone, Copy)]
pub enum VsockTransportCfg {
    Mmio { base: usize },
    Pci { bars: BarMap },
}

const Q_SIZE: u16 = 16;
const RX_SLOTS: usize = 8;
const RX_BUF_LEN: usize = 2048;
const TX_BUF_LEN: usize = 2048;
const EV_SLOTS: usize = 4;

/// Stream states returned by `virtio_vsock_state`.
pub mod state {
    pub const CLOSED: i32 = 0;
    pub const CONNECTING: i32 = 1;
    pub const CONNECTED: i32 = 2;
    pub const SHUTDOWN: i32 = 3;
    pub const RESET: i32 = 4;
}

struct VsockState {
    hal: HalPtr,
    cfg: VsockTransportCfg,
    rxq: Option<SplitQueue>,
    txq: Option<SplitQueue>,
    evq: Option<SplitQueue>,
    negotiated: u64,
    guest_cid: u64,
    rx_bufs: [Option<DmaBuf>; RX_SLOTS],
    rx_posted: [bool; RX_SLOTS],
    rx_desc: [u16; RX_SLOTS],
    tx_buf: Option<DmaBuf>,
    ev_buf: Option<DmaBuf>,
    // endpoint state
    local_port: u32,
    peer_port: u32,
    state: i32,
    // last received RW payload
    rx_data: [u8; RX_BUF_LEN],
    rx_data_len: usize,
    rx_data_off: usize,
    last_op: u16,
    last_type: u16,
    last_src_cid: u64,
    last_src_port: u32,
    last_len: u32,
    buf_alloc: u32,
    fwd_cnt: u32,
}

static mut VSOCK: Option<VsockState> = None;
static IN_USE: AtomicBool = AtomicBool::new(false);

fn transport<'a>(hal: &'a HalPtr, cfg: &VsockTransportCfg) -> Option<DevTransport<'a>> {
    match *cfg {
        VsockTransportCfg::Mmio { base } => {
            Some(DevTransport::Mmio(unsafe { crate::mmio::Mmio::probe(hal, base) }?))
        }
        VsockTransportCfg::Pci { bars } => {
            Some(DevTransport::Pci(unsafe { VirtioPci::probe(hal, bars) }?))
        }
    }
}

impl VsockState {
    fn init(&mut self) -> bool {
        let wanted = VERSION_1 | RING_INDIRECT_DESC | RING_EVENT_IDX;
        let negotiated = {
            let t = match transport(&self.hal, &self.cfg) {
                Some(t) => t,
                None => return false,
            };
            if t.device_id() != crate::device_id::SOCKET {
                return false;
            }
            match t.init(wanted) {
                Some(f) => f,
                None => return false,
            }
        };
        self.negotiated = negotiated;
        // guest_cid at config offset 0 (u64 LE)
        if let Some(t) = transport(&self.hal, &self.cfg) {
            let mut b = [0u8; 8];
            for (i, s) in b.iter_mut().enumerate() {
                *s = t.config_read8(i).unwrap_or(0);
            }
            self.guest_cid = u64::from_le_bytes(b);
            {
                let mut msg = [0u8; 64];
                let hex = b"0123456789abcdef";
                let mut o = 0usize;
                for &c in b"vsock-init cid=" { msg[o] = c; o += 1; }
                for i in 0..8 {
                    let byte = b[i];
                    msg[o] = hex[(byte >> 4) as usize]; o += 1;
                    msg[o] = hex[(byte & 0xf) as usize]; o += 1;
                }
                self.hal.log(3, core::str::from_utf8(&msg[..o]).unwrap_or("?"));
            }
        }
        let event_idx = negotiated & RING_EVENT_IDX != 0;
        let (rxq, txq, evq) = {
            let t = match transport(&self.hal, &self.cfg) {
                Some(t) => t,
                None => return false,
            };
            let (r, _) = match t.setup_queue(vsock::RXQ, Q_SIZE, event_idx, &self.hal) {
                Some(v) => v,
                None => return false,
            };
            let (x, _) = match t.setup_queue(vsock::TXQ, Q_SIZE, event_idx, &self.hal) {
                Some(v) => v,
                None => return false,
            };
            let (e, _) = match t.setup_queue(vsock::EVENTQ, Q_SIZE, event_idx, &self.hal) {
                Some(v) => v,
                None => return false,
            };
            t.driver_ok();
            (r, x, e)
        };
        self.rxq = Some(rxq);
        self.txq = Some(txq);
        self.evq = Some(evq);
        for i in 0..RX_SLOTS {
            match unsafe { self.hal.dma_alloc(RX_BUF_LEN, 64) } {
                Some(b) => self.rx_bufs[i] = Some(b),
                None => return false,
            }
        }
        let (Some(tb), Some(eb)) = (
            unsafe { self.hal.dma_alloc(TX_BUF_LEN, 64) },
            unsafe { self.hal.dma_alloc(64, 64) },
        ) else {
            return false;
        };
        self.tx_buf = Some(tb);
        self.ev_buf = Some(eb);
        self.buf_alloc = (RX_SLOTS * RX_BUF_LEN) as u32;
        self.state = state::CLOSED;
        self.post_rx();
        // Post eventq buffer.
        if let Some(q) = self.evq.as_mut() {
            if let Some(h) = q.alloc_desc() {
                q.set_desc(h, eb.dma, 64, DESC_F_WRITE, u16::MAX);
                unsafe { q.publish(&self.hal, h) };
                if let Some(t) = transport(&self.hal, &self.cfg) {
                    t.notify(vsock::EVENTQ);
                }
            }
        }
        true
    }

    fn post_rx(&mut self) {
        for i in 0..RX_SLOTS {
            if self.rx_posted[i] {
                continue;
            }
            let Some(b) = self.rx_bufs[i] else { continue };
            let Some(q) = self.rxq.as_mut() else { break };
            let Some(head) = q.alloc_desc() else { break };
            q.set_desc(head, b.dma, RX_BUF_LEN as u32, DESC_F_WRITE, u16::MAX);
            unsafe { q.publish(&self.hal, head) };
            self.rx_desc[i] = head;
            self.rx_posted[i] = true;
        }
        if let Some(t) = transport(&self.hal, &self.cfg) {
            t.notify(vsock::RXQ);
        }
    }

    fn send_packet(&mut self, hdr: &Header, payload: &[u8]) -> i32 {
        let Some(tb) = self.tx_buf else { return -19 };
        let Some(q) = self.txq.as_mut() else { return -19 };
        let total = HDR_LEN + payload.len();
        if total > TX_BUF_LEN {
            return -22;
        }
        let dst = unsafe { core::slice::from_raw_parts_mut(tb.virt, TX_BUF_LEN) };
        dst[..HDR_LEN].copy_from_slice(&hdr.encode());
        dst[HDR_LEN..HDR_LEN + payload.len()].copy_from_slice(payload);
        unsafe { self.hal.dma_sync_for_device(&tb) };
        let Some(head) = q.alloc_desc() else { return -16 };
        q.set_desc(head, tb.dma, total as u32, 0, u16::MAX);
        unsafe { q.publish(&self.hal, head) };
        if let Some(t) = transport(&self.hal, &self.cfg) {
            t.notify(vsock::TXQ);
        }
        let mut spins = 0u32;
        loop {
            if let Some((id, _)) = self.txq.as_mut().and_then(|q| q.pop_used(&self.hal)) {
                if let Some(q) = self.txq.as_mut() {
                    q.free_chain(id as u16);
                }
                return payload.len() as i32;
            }
            spins += 1;
            if spins > 5_000_000 {
                return -5;
            }
            self.hal.delay_us(50);
        }
    }

    fn make_header(&self, pkt_type: u16, op: u16, len: u32) -> Header {
        Header {
            src_cid: self.guest_cid,
            dst_cid: HOST_CID,
            src_port: self.local_port,
            dst_port: self.peer_port,
            len,
            pkt_type,
            op,
            flags: 0,
            buf_alloc: self.buf_alloc,
            fwd_cnt: self.fwd_cnt,
        }
    }

    /// Drain the rxq once. Returns 1 if a packet was processed.
    fn poll_once(&mut self) -> i32 {
        let got = self.rxq.as_mut().and_then(|q| q.pop_used(&self.hal));
        let Some((id, len)) = got else {
            self.post_rx();
            return 0;
        };
        let head = id as u16;
        let mut idx = None;
        for i in 0..RX_SLOTS {
            if self.rx_posted[i] && self.rx_desc[i] == head {
                idx = Some(i);
                break;
            }
        }
        let mut hdr_opt = None;
        let mut payload_len = 0usize;
        if let Some(i) = idx {
            if let Some(b) = self.rx_bufs[i] {
                unsafe { self.hal.dma_sync_for_cpu(&b) };
                let n = (len as usize).min(RX_BUF_LEN);
                let data = unsafe { core::slice::from_raw_parts(b.virt, n) };
                if let Some(h) = Header::decode(data) {
                    payload_len = (h.len as usize).min(n.saturating_sub(HDR_LEN));
                    if payload_len <= self.rx_data.len() {
                        self.rx_data[..payload_len].copy_from_slice(&data[HDR_LEN..HDR_LEN + payload_len]);
                    }
                    hdr_opt = Some(h);
                }
            }
        }
        if let Some(q) = self.rxq.as_mut() {
            q.free_chain(head);
        }
        if let Some(i) = idx {
            self.rx_posted[i] = false;
        }
        self.post_rx();
        let Some(h) = hdr_opt else { return 0 };
        self.last_op = h.op;
        self.last_type = h.pkt_type;
        self.last_src_cid = h.src_cid;
        self.last_src_port = h.src_port;
        self.last_len = h.len;
        match (h.pkt_type, h.op) {
            (pkt_type::STREAM, op::RESPONSE) => {
                self.state = state::CONNECTED;
                self.peer_port = h.src_port;
            }
            (pkt_type::STREAM, op::REQUEST) => {
                // Host-initiated connection to our listening port.
                self.state = state::CONNECTED;
                self.peer_port = h.src_port;
            }
            (pkt_type::STREAM, op::RW) => {
                self.rx_data_len = payload_len;
                self.rx_data_off = 0;
                self.fwd_cnt = self.fwd_cnt.wrapping_add(payload_len as u32);
            }
            (pkt_type::STREAM, op::RST) => self.state = state::RESET,
            (pkt_type::STREAM, op::SHUTDOWN) => self.state = state::SHUTDOWN,
            (pkt_type::STREAM, op::CREDIT_UPDATE) | (pkt_type::STREAM_CREDIT_UPDATE, _) => {}
            _ => {}
        }
        1
    }
}

fn with_dev<R>(f: impl FnOnce(&mut VsockState) -> R) -> Option<R> {
    unsafe {
        let ptr = core::ptr::addr_of_mut!(VSOCK);
        (*ptr).as_mut().map(f)
    }
}

unsafe fn init_with(hal: *const crate::hal::HalTable, cfg: VsockTransportCfg) -> i32 {
    if hal.is_null() || IN_USE.swap(true, Ordering::SeqCst) {
        return -1;
    }
    let mut st = VsockState {
        hal: HalPtr(hal),
        cfg,
        rxq: None,
        txq: None,
        evq: None,
        negotiated: 0,
        guest_cid: 0,
        rx_bufs: [None; RX_SLOTS],
        rx_posted: [false; RX_SLOTS],
        rx_desc: [u16::MAX; RX_SLOTS],
        tx_buf: None,
        ev_buf: None,
        local_port: 0,
        peer_port: 0,
        state: state::CLOSED,
        rx_data: [0; RX_BUF_LEN],
        rx_data_len: 0,
        rx_data_off: 0,
        last_op: 0,
        last_type: 0,
        last_src_cid: 0,
        last_src_port: 0,
        last_len: 0,
        buf_alloc: 0,
        fwd_cnt: 0,
    };
    if !st.init() {
        IN_USE.store(false, Ordering::SeqCst);
        return -2;
    }
    VSOCK = Some(st);
    0
}

/// C ABI: initialise a virtio-vsock PCI modern device. Returns 0 on success.
#[no_mangle]
pub unsafe extern "C" fn virtio_vsock_init_pci(
    hal: *const crate::hal::HalTable,
    bars: *const BarMap,
) -> i32 {
    if bars.is_null() {
        return -1;
    }
    init_with(hal, VsockTransportCfg::Pci { bars: *bars })
}

/// C ABI: initialise a virtio-vsock MMIO device at `base`.
#[no_mangle]
pub unsafe extern "C" fn virtio_vsock_init(hal: *const crate::hal::HalTable, base: usize) -> i32 {
    init_with(hal, VsockTransportCfg::Mmio { base })
}

#[no_mangle]
pub unsafe extern "C" fn virtio_vsock_features() -> u64 {
    with_dev(|d| d.negotiated).unwrap_or(0)
}

#[no_mangle]
pub unsafe extern "C" fn virtio_vsock_guest_cid() -> u64 {
    with_dev(|d| d.guest_cid).unwrap_or(0)
}

/// C ABI: current stream state (see [`state`]).
#[no_mangle]
pub unsafe extern "C" fn virtio_vsock_state() -> i32 {
    with_dev(|d| d.state).unwrap_or(-1)
}

/// C ABI: connect to host `port` from `local_port` (0 = auto-assign). Sends a STREAM REQUEST.
/// Returns 0 on success.
#[no_mangle]
pub unsafe extern "C" fn virtio_vsock_connect(port: u32, local_port: u32) -> i32 {
    with_dev(|d| {
        d.local_port = if local_port == 0 { 1024 + port } else { local_port };
        d.peer_port = port;
        d.state = state::CONNECTING;
        let h = d.make_header(pkt_type::STREAM, op::REQUEST, 0);
        let rc = d.send_packet(&h, &[]);
        if rc < 0 { rc } else { 0 }
    })
    .unwrap_or(-1)
}

/// C ABI: accept a host-initiated connection on `port` (for listening services): registers the
/// local port and waits for an incoming STREAM REQUEST. Returns 0 on success.
#[no_mangle]
pub unsafe extern "C" fn virtio_vsock_listen(port: u32) -> i32 {
    with_dev(|d| {
        d.local_port = port;
        d.peer_port = 0;
        d.state = state::CLOSED;
        0
    })
    .unwrap_or(-1)
}

/// C ABI: process pending rx packets. Returns the number of packets handled.
#[no_mangle]
pub unsafe extern "C" fn virtio_vsock_poll() -> i32 {
    with_dev(|d| {
        let mut n = 0;
        while d.poll_once() > 0 {
            n += 1;
        }
        n
    })
    .unwrap_or(0)
}

/// C ABI: send `data[..len]` on the connected stream (RW packet). Returns bytes sent or <0.
#[no_mangle]
pub unsafe extern "C" fn virtio_vsock_send(data: *const u8, len: usize) -> i32 {
    if data.is_null() || len == 0 || len > TX_BUF_LEN - HDR_LEN {
        return -22;
    }
    let slice = core::slice::from_raw_parts(data, len);
    with_dev(|d| {
        let h = d.make_header(pkt_type::STREAM, op::RW, len as u32);
        d.send_packet(&h, slice)
    })
    .unwrap_or(-1)
}

/// C ABI: read up to `cap` bytes of received RW payload into `out`. Returns bytes copied
/// (0 when no data is pending).
#[no_mangle]
pub unsafe extern "C" fn virtio_vsock_recv(out: *mut u8, cap: usize) -> i32 {
    if out.is_null() || cap == 0 {
        return -1;
    }
    with_dev(|d| {
        let avail = d.rx_data_len.saturating_sub(d.rx_data_off);
        let n = avail.min(cap);
        if n > 0 {
            let src = &d.rx_data[d.rx_data_off..d.rx_data_off + n];
            core::ptr::copy_nonoverlapping(src.as_ptr(), out, n);
            d.rx_data_off += n;
            if d.rx_data_off >= d.rx_data_len {
                d.rx_data_len = 0;
                d.rx_data_off = 0;
            }
        }
        n as i32
    })
    .unwrap_or(-1)
}

/// C ABI: wait up to `timeout_us` for an rx packet; returns number of packets processed.
#[no_mangle]
pub unsafe extern "C" fn virtio_vsock_wait(timeout_us: u32) -> i32 {
    let start = with_dev(|d| d.hal.now_us()).unwrap_or(0);
    let mut total = 0;
    loop {
        let n = virtio_vsock_poll();
        total += n;
        if n > 0 {
            return total;
        }
        let now = with_dev(|d| d.hal.now_us()).unwrap_or(0);
        if now.saturating_sub(start) >= timeout_us as u64 {
            return total;
        }
        with_dev(|d| d.hal.delay_us(500));
    }
}

/// C ABI: details of the last received packet header.
#[no_mangle]
pub unsafe extern "C" fn virtio_vsock_last_pkt(src_cid: *mut u64, src_port: *mut u32, pkt_type_out: *mut u16, op_out: *mut u16) -> i32 {
    with_dev(|d| {
        if !src_cid.is_null() {
            *src_cid = d.last_src_cid;
        }
        if !src_port.is_null() {
            *src_port = d.last_src_port;
        }
        if !pkt_type_out.is_null() {
            *pkt_type_out = d.last_type;
        }
        if !op_out.is_null() {
            *op_out = d.last_op;
        }
        0
    })
    .unwrap_or(-1)
}

/// C ABI: send a STREAM SHUTDOWN for the current connection. Returns 0 on success.
#[no_mangle]
pub unsafe extern "C" fn virtio_vsock_shutdown_stream() -> i32 {
    with_dev(|d| {
        d.state = state::SHUTDOWN;
        let h = d.make_header(pkt_type::STREAM, op::SHUTDOWN, 0);
        let rc = d.send_packet(&h, &[]);
        if rc < 0 { rc } else { 0 }
    })
    .unwrap_or(-1)
}

/// C ABI: tear down the device.
#[no_mangle]
pub unsafe extern "C" fn virtio_vsock_shutdown() {
    if let Some(d) = VSOCK.take() {
        if let Some(t) = transport(&d.hal, &d.cfg) {
            t.reset();
        }
        for q in [d.rxq, d.txq, d.evq].into_iter().flatten() {
            d.hal.dma_free(*q.buffer());
        }
        for b in d.rx_bufs.into_iter().flatten() {
            d.hal.dma_free(b);
        }
        for b in [d.tx_buf, d.ev_buf].into_iter().flatten() {
            d.hal.dma_free(b);
        }
    }
    IN_USE.store(false, Ordering::SeqCst);
}
