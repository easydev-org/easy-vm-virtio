//! evio-channel device driver (device type 42, PCI `1af4:106a` or MMIO) with a C ABI.
//!
//! Brings up the private easy-virtio channel device: rxq (0, host->guest) and txq (1,
//! guest->host). Each descriptor chain is one evio frame (32-byte header + payload). The C ABI
//! exposes a small single-channel stream API for evcore/EVRP:
//! `evio_channel_connect`, `evio_channel_poll`, `evio_channel_send`, `evio_channel_recv`,
//! `evio_channel_state`, `evio_channel_shutdown_stream`.

use crate::evio_channel::{self, Header, DEVICE_TYPE, HDR_LEN, MAX_FRAME, OP_CONNECT, OP_CONNECT_ACK, OP_CREDIT_UPDATE, OP_DATA, OP_PING, OP_PONG, OP_RESET, OP_SHUTDOWN};
use crate::evio_ctrl::{self, CtrlState, GetDisplayFn, PortFn, SetDisplayFn, VolumeFn, CH_CTRL};
use crate::features::*;
use crate::hal::{DmaBuf, Hal};
use crate::pci::{BarMap, VirtioPci};
use crate::queue::{SplitQueue, DESC_F_WRITE};
use crate::serial_dev::HalPtr;
use crate::transport::DevTransport;
use core::sync::atomic::{AtomicBool, Ordering};

/// Where the evio-channel device lives.
#[derive(Clone, Copy)]
pub enum EvioTransportCfg {
    Mmio { base: usize },
    Pci { bars: BarMap },
}

const Q_SIZE: u16 = 16;
const RX_SLOTS: usize = 8;
const RX_BUF_LEN: usize = 4096;
const TX_BUF_LEN: usize = 4096;

pub mod state {
    pub const CLOSED: i32 = 0;
    pub const CONNECTING: i32 = 1;
    pub const CONNECTED: i32 = 2;
    pub const SHUTDOWN: i32 = 3;
    pub const RESET: i32 = 4;
}

struct EvioState {
    hal: HalPtr,
    cfg: EvioTransportCfg,
    rxq: Option<SplitQueue>,
    txq: Option<SplitQueue>,
    negotiated: u64,
    rx_bufs: [Option<DmaBuf>; RX_SLOTS],
    rx_posted: [bool; RX_SLOTS],
    rx_desc: [u16; RX_SLOTS],
    tx_buf: Option<DmaBuf>,
    channel: u32,
    state: i32,
    rx_data: [u8; RX_BUF_LEN],
    rx_data_len: usize,
    rx_data_off: usize,
    last_op: u16,
    last_channel: u32,
    last_len: u32,
    credit: u32,
    seq: u32,
    /// Channel-0 evio control plane state (HELLO/CAPS, DISPLAY_SET, ...).
    ctrl: CtrlState,
    ctrl_connected: bool,
    ctrl_seq: u32,
    set_display: Option<SetDisplayFn>,
    get_display: Option<GetDisplayFn>,
    volume_fn: Option<VolumeFn>,
    port_fn: Option<PortFn>,
}

static mut EVIO: Option<EvioState> = None;
static IN_USE: AtomicBool = AtomicBool::new(false);

fn transport<'a>(hal: &'a HalPtr, cfg: &EvioTransportCfg) -> Option<DevTransport<'a>> {
    match *cfg {
        EvioTransportCfg::Mmio { base } => {
            Some(DevTransport::Mmio(unsafe { crate::mmio::Mmio::probe(hal, base) }?))
        }
        EvioTransportCfg::Pci { bars } => {
            Some(DevTransport::Pci(unsafe { VirtioPci::probe(hal, bars) }?))
        }
    }
}

impl EvioState {
    fn init(&mut self) -> bool {
        let wanted = VERSION_1 | RING_INDIRECT_DESC | RING_EVENT_IDX | EVIO_ALL;
        let negotiated = {
            let t = match transport(&self.hal, &self.cfg) {
                Some(t) => t,
                None => return false,
            };
            if t.device_id() != DEVICE_TYPE {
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
            let (r, _) = match t.setup_queue(0, Q_SIZE, event_idx, &self.hal) {
                Some(v) => v,
                None => return false,
            };
            let (x, _) = match t.setup_queue(1, Q_SIZE, event_idx, &self.hal) {
                Some(v) => v,
                None => return false,
            };
            t.driver_ok();
            (r, x)
        };
        self.rxq = Some(rxq);
        self.txq = Some(txq);
        for i in 0..RX_SLOTS {
            match unsafe { self.hal.dma_alloc(RX_BUF_LEN, 64) } {
                Some(b) => self.rx_bufs[i] = Some(b),
                None => return false,
            }
        }
        let Some(tb) = (unsafe { self.hal.dma_alloc(TX_BUF_LEN, 64) }) else {
            return false;
        };
        self.tx_buf = Some(tb);
        self.credit = evio_channel::DEFAULT_CREDIT;
        self.state = state::CLOSED;
        self.post_rx();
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
            t.notify(0);
        }
    }

    fn send_frame(&mut self, hdr: &Header, payload: &[u8]) -> i32 {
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
            t.notify(1);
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

    /// Send an evio control-plane frame (ECP1 payload) as a DATA frame on channel 0.
    fn send_ctrl_frame(&mut self, payload: &[u8]) -> i32 {
        let hdr = Header::new(OP_DATA, CH_CTRL, payload.len() as u32, self.ctrl_seq, self.credit);
        self.ctrl_seq = self.ctrl_seq.wrapping_add(1);
        self.send_frame(&hdr, payload)
    }

    /// Open the control channel (CONNECT on channel 0).
    fn connect_ctrl(&mut self) -> i32 {
        self.ctrl_connected = false;
        let hdr = Header::new(OP_CONNECT, CH_CTRL, 0, self.ctrl_seq, self.credit);
        self.ctrl_seq = self.ctrl_seq.wrapping_add(1);
        let rc = self.send_frame(&hdr, &[]);
        if rc < 0 { rc } else { 0 }
    }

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
                        self.rx_data[..payload_len]
                            .copy_from_slice(&data[HDR_LEN..HDR_LEN + payload_len]);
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
        self.last_channel = h.channel;
        self.last_len = h.len;
        match h.op {
            OP_CONNECT_ACK => {
                // First 4 payload bytes are the status (0 = ok).
                let status = if payload_len >= 4 {
                    u32::from_le_bytes([self.rx_data[0], self.rx_data[1], self.rx_data[2], self.rx_data[3]])
                } else {
                    0
                };
                if h.channel == CH_CTRL {
                    self.ctrl_connected = status == 0;
                } else {
                    self.state = if status == 0 { state::CONNECTED } else { state::RESET };
                }
            }
            OP_DATA => {
                if h.channel == CH_CTRL {
                    // Control-plane frame (ECP1). Handle it internally and send any reply on
                    // channel 0; it must not appear in the EVRP byte stream.
                    let mut frame = [0u8; 64];
                    let n = payload_len.min(frame.len());
                    frame[..n].copy_from_slice(&self.rx_data[..n]);
                    let mut out = [0u8; evio_ctrl::CTRL_MAX_FRAME];
                    let rn = evio_ctrl::handle_host_ctrl_ext(
                        &frame[..n],
                        &mut self.ctrl,
                        self.set_display,
                        self.get_display,
                        self.volume_fn,
                        self.port_fn,
                        &mut out,
                    );
                    if rn > 0 {
                        self.send_ctrl_frame(&out[..rn]);
                    }
                } else if h.channel == self.channel {
                    self.rx_data_len = payload_len;
                    self.rx_data_off = 0;
                }
            }
            OP_CREDIT_UPDATE => {
                self.credit = h.credit;
            }
            OP_SHUTDOWN => self.state = state::SHUTDOWN,
            OP_RESET => self.state = state::RESET,
            OP_PING => {
                let ch = h.channel;
                let seq = self.seq;
                let hdr = Header::new(OP_PONG, ch, 0, seq, self.credit);
                self.send_frame(&hdr, &[]);
            }
            _ => {}
        }
        1
    }
}

fn with_dev<R>(f: impl FnOnce(&mut EvioState) -> R) -> Option<R> {
    unsafe {
        let ptr = core::ptr::addr_of_mut!(EVIO);
        (*ptr).as_mut().map(f)
    }
}

unsafe fn init_with(hal: *const crate::hal::HalTable, cfg: EvioTransportCfg) -> i32 {
    if hal.is_null() || IN_USE.swap(true, Ordering::SeqCst) {
        return -1;
    }
    let mut st = EvioState {
        hal: HalPtr(hal),
        cfg,
        rxq: None,
        txq: None,
        negotiated: 0,
        rx_bufs: [None; RX_SLOTS],
        rx_posted: [false; RX_SLOTS],
        rx_desc: [u16::MAX; RX_SLOTS],
        tx_buf: None,
        channel: 0,
        state: state::CLOSED,
        rx_data: [0; RX_BUF_LEN],
        rx_data_len: 0,
        rx_data_off: 0,
        last_op: 0,
        last_channel: 0,
        last_len: 0,
        credit: 0,
        seq: 0,
        ctrl: CtrlState::new(),
        ctrl_connected: false,
        ctrl_seq: 0,
        set_display: None,
        get_display: None,
        volume_fn: None,
        port_fn: None,
    };
    if !st.init() {
        IN_USE.store(false, Ordering::SeqCst);
        return -2;
    }
    EVIO = Some(st);
    0
}

/// C ABI: initialise an evio-channel PCI modern device. Returns 0 on success.
#[no_mangle]
pub unsafe extern "C" fn evio_channel_init_pci(
    hal: *const crate::hal::HalTable,
    bars: *const BarMap,
) -> i32 {
    if bars.is_null() {
        return -1;
    }
    init_with(hal, EvioTransportCfg::Pci { bars: *bars })
}

/// C ABI: initialise an evio-channel MMIO device at `base`.
#[no_mangle]
pub unsafe extern "C" fn evio_channel_init(hal: *const crate::hal::HalTable, base: usize) -> i32 {
    init_with(hal, EvioTransportCfg::Mmio { base })
}

#[no_mangle]
pub unsafe extern "C" fn evio_channel_features() -> u64 {
    with_dev(|d| d.negotiated).unwrap_or(0)
}

#[no_mangle]
pub unsafe extern "C" fn evio_channel_state() -> i32 {
    with_dev(|d| d.state).unwrap_or(-1)
}

/// C ABI: open channel `channel` (sends CONNECT). Returns 0 on success.
#[no_mangle]
pub unsafe extern "C" fn evio_channel_connect(channel: u32) -> i32 {
    with_dev(|d| {
        d.channel = channel;
        d.state = state::CONNECTING;
        d.seq = d.seq.wrapping_add(1);
        let hdr = Header::new(OP_CONNECT, channel, 0, d.seq, d.credit);
        let rc = d.send_frame(&hdr, &[]);
        if rc < 0 { rc } else { 0 }
    })
    .unwrap_or(-1)
}

/// C ABI: process pending rx frames. Returns the number of frames handled.
#[no_mangle]
pub unsafe extern "C" fn evio_channel_poll() -> i32 {
    with_dev(|d| {
        let mut n = 0;
        // The RX data area is a single buffer (rx_data). A burst of queued DATA frames
        // would otherwise overwrite the previous one before the caller has drained it
        // with evio_channel_recv(); an EVRP request larger than one 4064-byte frame
        // spans several frames and must be read one at a time.
        while d.rx_data_len <= d.rx_data_off && d.poll_once() > 0 {
            n += 1;
        }
        n
    })
    .unwrap_or(0)
}

/// C ABI: send `data[..len]` on the current channel. Returns bytes sent or <0.
#[no_mangle]
pub unsafe extern "C" fn evio_channel_send(data: *const u8, len: usize) -> i32 {
    if data.is_null() || len == 0 || len > TX_BUF_LEN - HDR_LEN {
        return -22;
    }
    let slice = core::slice::from_raw_parts(data, len);
    with_dev(|d| {
        d.seq = d.seq.wrapping_add(1);
        let hdr = Header::new(OP_DATA, d.channel, len as u32, d.seq, d.credit);
        d.send_frame(&hdr, slice)
    })
    .unwrap_or(-1)
}

/// C ABI: read up to `cap` bytes of received DATA payload into `out`. Returns bytes copied
/// (0 when no data is pending).
#[no_mangle]
pub unsafe extern "C" fn evio_channel_recv(out: *mut u8, cap: usize) -> i32 {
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

/// C ABI: details of the last received frame.
#[no_mangle]
pub unsafe extern "C" fn evio_channel_last_frame(
    channel: *mut u32,
    op_out: *mut u16,
    len_out: *mut u32,
) -> i32 {
    with_dev(|d| {
        if !channel.is_null() {
            *channel = d.last_channel;
        }
        if !op_out.is_null() {
            *op_out = d.last_op;
        }
        if !len_out.is_null() {
            *len_out = d.last_len;
        }
        0
    })
    .unwrap_or(-1)
}

/// C ABI: send SHUTDOWN for the current channel. Returns 0 on success.
#[no_mangle]
pub unsafe extern "C" fn evio_channel_shutdown_stream() -> i32 {
    with_dev(|d| {
        d.state = state::SHUTDOWN;
        d.seq = d.seq.wrapping_add(1);
        let hdr = Header::new(OP_SHUTDOWN, d.channel, 0, d.seq, d.credit);
        let rc = d.send_frame(&hdr, &[]);
        if rc < 0 { rc } else { 0 }
    })
    .unwrap_or(-1)
}

/// C ABI: start the evio control plane on channel 0: CONNECT, send HELLO with our capability
/// bits, wait for the host's CAPS. `set_display`/`get_display` are optional shim callbacks used
/// to service host DISPLAY_SET requests (NULL -> DISPLAY_ACK(-38)). Returns 0 on success.
#[no_mangle]
pub unsafe extern "C" fn evio_ctrl_init(
    set_display: Option<SetDisplayFn>,
    get_display: Option<GetDisplayFn>,
) -> i32 {
    with_dev(|d| {
        d.set_display = set_display;
        d.get_display = get_display;
        d.ctrl = CtrlState::new();
    });
    let rc = with_dev(|d| d.connect_ctrl()).unwrap_or(-1);
    if rc < 0 {
        return rc;
    }
    let mut connected = false;
    for _ in 0..2000 {
        evio_channel_poll();
        connected = with_dev(|d| d.ctrl_connected).unwrap_or(false);
        if connected {
            break;
        }
        with_dev(|d| d.hal.delay_us(1000));
    }
    if !connected {
        return -5;
    }
    let mut frame = [0u8; evio_ctrl::CTRL_MAX_FRAME];
    let n = evio_ctrl::hello_frame(evio_ctrl::cap::ALL, &mut frame);
    let src = with_dev(|d| d.send_ctrl_frame(&frame[..n])).unwrap_or(-1);
    if src < 0 {
        return src;
    }
    let mut negotiated = false;
    for _ in 0..2000 {
        evio_channel_poll();
        negotiated = with_dev(|d| d.ctrl.negotiated).unwrap_or(false);
        if negotiated {
            break;
        }
        with_dev(|d| d.hal.delay_us(1000));
    }
    if negotiated { 0 } else { -5 }
}

/// C ABI: register hotplug callbacks for VOLUME_ADD/REMOVE and PORT_ADD/REMOVE control frames.
#[no_mangle]
pub unsafe extern "C" fn evio_ctrl_set_hotplug(volume: Option<VolumeFn>, port: Option<PortFn>) {
    with_dev(|d| {
        d.volume_fn = volume;
        d.port_fn = port;
    });
}

/// C ABI: 1 once the host replied CAPS to our HELLO, else 0.
#[no_mangle]
pub unsafe extern "C" fn evio_ctrl_negotiated() -> i32 {
    with_dev(|d| if d.ctrl.negotiated { 1 } else { 0 }).unwrap_or(0)
}

/// C ABI: agreed capability bits (0 until negotiated).
#[no_mangle]
pub unsafe extern "C" fn evio_ctrl_caps() -> u32 {
    with_dev(|d| d.ctrl.caps).unwrap_or(0)
}

/// C ABI: opcode of the last control frame received from the host (0 = none).
#[no_mangle]
pub unsafe extern "C" fn evio_ctrl_last_op() -> u32 {
    with_dev(|d| d.ctrl.last_op as u32).unwrap_or(0)
}

/// C ABI: tear down the device.
#[no_mangle]
pub unsafe extern "C" fn evio_channel_shutdown() {
    if let Some(d) = EVIO.take() {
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
    IN_USE.store(false, Ordering::SeqCst);
}
