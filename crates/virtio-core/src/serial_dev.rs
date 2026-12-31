//! virtio-serial device driver (MMIO transport) with a C ABI for shims.
//!
//! Phase 1 end-to-end implementation: brings up a virtio-serial device over virtio-mmio, handles
//! the multiport control protocol (DEVICE_READY / DEVICE_ADD / PORT_READY / PORT_OPEN / PORT_NAME),
//! and exposes the named port as a byte stream through `virtio_serial_read` /
//! `virtio_serial_write`.
//!
//! Design notes:
//! - The receive queues are posted with a small pool of DMA buffers (several descriptors) so a
//!   control response emitted synchronously by the device while we notify a queue is not dropped.
//! - All descriptor chains are single-descriptor; the device (QEMU) accepts that for both control
//!   and port queues.
//! - Polling only (no interrupts) in Phase 1; shims call `virtio_serial_poll` from their event
//!   loop.

use crate::features::*;
use crate::hal::{DmaBuf, Hal, HalTable};
use crate::mmio::Mmio;
use crate::pci::{BarMap, VirtioPci};
use crate::transport::DevTransport;
use crate::queue::{SplitQueue, DESC_F_WRITE};
use crate::serial::{self, CtrlMsg, event};
use core::sync::atomic::{AtomicBool, Ordering};

/// Wrapper around a C `HalTable` that implements [`Hal`] without lifetimes.
#[derive(Clone, Copy)]
pub struct HalPtr(pub *const HalTable);

impl HalPtr {
    #[inline]
    fn t(&self) -> &HalTable {
        unsafe { &*self.0 }
    }

    /// Write a 16-bit value to MMIO address `a` through the HAL (used for cached doorbell
    /// addresses that bypass the full transport re-probe on every notify).
    #[inline]
    pub unsafe fn raw(&self, a: usize, v: u16) {
        let h = self.t();
        (h.mmio_write16)(h.ctx, a, v)
    }
}

impl Hal for HalPtr {
    unsafe fn mmio_read8(&self, a: usize) -> u8 { (self.t().mmio_read8)(self.t().ctx, a) }
    unsafe fn mmio_write8(&self, a: usize, v: u8) { (self.t().mmio_write8)(self.t().ctx, a, v) }
    unsafe fn mmio_read16(&self, a: usize) -> u16 { (self.t().mmio_read16)(self.t().ctx, a) }
    unsafe fn mmio_write16(&self, a: usize, v: u16) { (self.t().mmio_write16)(self.t().ctx, a, v) }
    unsafe fn mmio_read32(&self, a: usize) -> u32 { (self.t().mmio_read32)(self.t().ctx, a) }
    unsafe fn mmio_write32(&self, a: usize, v: u32) { (self.t().mmio_write32)(self.t().ctx, a, v) }
    unsafe fn pci_read_config(&self, o: u16, l: u8) -> u32 { (self.t().pci_read_config)(self.t().ctx, o, l) }
    unsafe fn pci_write_config(&self, o: u16, l: u8, v: u32) { (self.t().pci_write_config)(self.t().ctx, o, l, v) }
    unsafe fn dma_alloc(&self, len: usize, align: usize) -> Option<DmaBuf> {
        crate::dma_pool::alloc(self.t(), len, align)
    }
    unsafe fn dma_free(&self, b: DmaBuf) { crate::dma_pool::free(self.t(), b) }
    unsafe fn dma_sync_for_device(&self, b: &DmaBuf) { (self.t().dma_sync_for_device)(self.t().ctx, b) }
    unsafe fn dma_sync_for_cpu(&self, b: &DmaBuf) { (self.t().dma_sync_for_cpu)(self.t().ctx, b) }
    fn now_us(&self) -> u64 { (self.t().now_us)(self.t().ctx) }
    fn delay_us(&self, us: u32) { (self.t().delay_us)(self.t().ctx, us) }
    fn page_size(&self) -> usize { (self.t().page_size)(self.t().ctx) }
    fn log(&self, level: u8, msg: &str) { (self.t().log)(self.t().ctx, level, msg.as_ptr(), msg.len()) }
}

const MAX_PORTS: usize = 4;
const RX_BUF_LEN: usize = 4096;
const TX_BUF_LEN: usize = 4096;
/// Concurrent TX frames per port (batch doorbell).
const TX_SLOTS: usize = 8;
/// Descriptor pool slots (must be <= the queue size, which is 16).
const RXQ_SLOTS: usize = 8;
const CTRL_RX_SLOTS: usize = 8;
/// Number of receive buffers posted ahead of time per port.
const PORT_RX_POSTS: usize = 4;

struct PortState {
    id: u32,
    open: bool,
    /// Receive buffers indexed by the descriptor index that carries them.
    rx_bufs: [Option<DmaBuf>; RXQ_SLOTS],
    rx_pending: bool,
    /// Completed received chunks: (buffer, descriptor head, valid length).
    rx_avail: [Option<(DmaBuf, u16, u32)>; RXQ_SLOTS],
    rx_avail_head: usize,
    rx_avail_len: usize,
    tx_buf: Option<DmaBuf>,
    tx_inflight: bool,
    /// Ring of TX buffers for batching (port write path): up to TX_SLOTS frames in flight.
    tx_slots: [Option<DmaBuf>; TX_SLOTS],
    tx_slot_busy: [bool; TX_SLOTS],
    tx_slot_head: [u16; TX_SLOTS],
    tx_next: usize,
}

impl PortState {
    fn new() -> Self {
        Self {
            id: 0,
            open: false,
            rx_bufs: [None; RXQ_SLOTS],
            rx_pending: false,
            rx_avail: [None; RXQ_SLOTS],
            rx_avail_head: 0,
            rx_avail_len: 0,
            tx_buf: None,
            tx_inflight: false,
            tx_slots: [None; TX_SLOTS],
            tx_slot_busy: [false; TX_SLOTS],
            tx_slot_head: [u16::MAX; TX_SLOTS],
            tx_next: 0,
        }
    }
}

/// Where the virtio-serial device lives.
#[derive(Clone, Copy)]
enum TransportCfg {
    Mmio { base: usize },
    Pci { bars: BarMap },
}

/// A virtio-serial device instance.
pub struct SerialDevice {
    hal: HalPtr,
    cfg: TransportCfg,
    event_idx: bool,
    ctrl_rx: Option<SplitQueue>,
    ctrl_tx: Option<SplitQueue>,
    port_rx: [Option<SplitQueue>; MAX_PORTS],
    port_tx: [Option<SplitQueue>; MAX_PORTS],
    ctrl_rx_bufs: [Option<DmaBuf>; CTRL_RX_SLOTS],
    ctrl_rx_pending: bool,
    ctrl_tx_buf: Option<DmaBuf>,
    ctrl_tx_inflight: bool,
    ports: [PortState; MAX_PORTS],
    active_port: u32,
    active_ready: bool,
    /// Cached notify MMIO addresses per queue (avoids re-probing the PCI capability list on
    /// every write/notify — a per-I/O VM-exit storm).
    notify_addr: [usize; 8],
    use_cached_notify: bool,
}

static IN_USE: AtomicBool = AtomicBool::new(false);
static mut DEV: Option<SerialDevice> = None;

impl SerialDevice {
    fn new(hal: HalPtr, cfg: TransportCfg) -> Self {
        Self {
            hal,
            cfg,
            event_idx: false,
            ctrl_rx: None,
            ctrl_tx: None,
            port_rx: [None, None, None, None],
            port_tx: [None, None, None, None],
            ctrl_rx_bufs: [None; CTRL_RX_SLOTS],
            ctrl_rx_pending: false,
            ctrl_tx_buf: None,
            ctrl_tx_inflight: false,
            ports: [PortState::new(), PortState::new(), PortState::new(), PortState::new()],
            active_port: 0,
            active_ready: false,
            notify_addr: [0; 8],
            use_cached_notify: false,
        }
    }

    fn transport(&self) -> DevTransport<'_> {
        match self.cfg {
            TransportCfg::Mmio { base } => {
                DevTransport::Mmio(unsafe { Mmio::probe(&self.hal, base).unwrap() })
            }
            TransportCfg::Pci { bars } => {
                DevTransport::Pci(unsafe { VirtioPci::probe(&self.hal, bars).unwrap() })
            }
        }
    }

    /// Ring the doorbell for queue `q` via the cached MMIO address when available.
    fn ring(&self, q: u16) {
        let a = self.notify_addr[q as usize % 8];
        if self.use_cached_notify && a != 0 {
            unsafe { self.hal.raw(a, q) };
        } else {
            self.transport().notify(q);
        }
    }

    fn driver_ok(&self) -> bool {
        self.transport().status() & crate::status::DRIVER_OK != 0
    }

    fn init(&mut self) -> bool {
        let wanted = VERSION_1 | RING_INDIRECT_DESC | RING_EVENT_IDX
            | serial::console_features::MULTIPORT | EVIO_ALL;
        let negotiated = {
            let t = self.transport();
            if t.device_id() != crate::device_id::CONSOLE {
                return false;
            }
            match t.init(wanted) {
                Some(f) => f,
                None => return false,
            }
        };
        self.event_idx = negotiated & RING_EVENT_IDX != 0;
        let event_idx = self.event_idx;
        let (q0, q1, q2, q3) = {
            let t = self.transport();
            let (q0, _) = match t.setup_queue(serial::CONTROL_RXQ, 64, event_idx, &self.hal) {
                Some(v) => v,
                None => return false,
            };
            let (q1, _) = match t.setup_queue(serial::CONTROL_TXQ, 64, event_idx, &self.hal) {
                Some(v) => v,
                None => return false,
            };
            // Port 0 (console) queues always exist.
            let (q2, _) = match t.setup_queue(serial::port_rxq(0), 64, event_idx, &self.hal) {
                Some(v) => v,
                None => return false,
            };
            let (q3, _) = match t.setup_queue(serial::port_txq(0), 64, event_idx, &self.hal) {
                Some(v) => v,
                None => return false,
            };
            t.driver_ok();
            (q0, q1, q2, q3)
        };
        {
            let mut addrs = [0usize; 8];
            let mut any = false;
            {
                let t = self.transport();
                for q in 0..8usize {
                    if let Some(a) = t.notify_addr(q as u16) {
                        addrs[q] = a;
                        any = true;
                    }
                }
            }
            self.notify_addr = addrs;
            self.use_cached_notify = any;
        }
        self.ctrl_rx = Some(q0);
        self.ctrl_tx = Some(q1);
        self.port_rx[0] = Some(q2);
        self.port_tx[0] = Some(q3);
        self.ports[0].id = 0;
        // Notify again now that DRIVER_OK is set, then post receive buffers and announce
        // DEVICE_READY.
        self.ring(serial::CONTROL_RXQ);
        self.ring(serial::port_rxq(0));
        for _ in 0..CTRL_RX_SLOTS {
            self.post_ctrl_rx();
        }
        for _ in 0..PORT_RX_POSTS {
            self.post_port_rx(0);
        }
        let ready = CtrlMsg { id: 0, event: event::DEVICE_READY, value: 1 };
        self.send_ctrl(&ready);
        true
    }

    fn post_ctrl_rx(&mut self) {
        let Some(buf) = (unsafe { self.hal.dma_alloc(64, 4096) }) else { return };
        let Some(q) = self.ctrl_rx.as_mut() else { return };
        let Some(head) = q.alloc_desc() else { return };
        q.set_desc(head, buf.dma, buf.len as u32, DESC_F_WRITE, u16::MAX);
        self.ctrl_rx_bufs[(head as usize) % CTRL_RX_SLOTS] = Some(buf);
        unsafe { q.publish(&self.hal, head) };
        self.ctrl_rx_pending = true;
        if self.driver_ok() {
            self.ring(serial::CONTROL_RXQ);
        }
    }

    fn post_port_rx(&mut self, port: u32) {
        let idx = port as usize;
        if idx >= MAX_PORTS { return; }
        let Some(buf) = (unsafe { self.hal.dma_alloc(RX_BUF_LEN, 4096) }) else { return };
        let Some(q) = self.port_rx[idx].as_mut() else { return };
        let Some(head) = q.alloc_desc() else { return };
        q.set_desc(head, buf.dma, buf.len as u32, DESC_F_WRITE, u16::MAX);
        self.ports[idx].rx_bufs[(head as usize) % RXQ_SLOTS] = Some(buf);
        unsafe { q.publish(&self.hal, head) };
        self.ports[idx].rx_pending = true;
        if self.driver_ok() {
            self.ring(serial::port_rxq(port));
        }
    }

    fn send_ctrl(&mut self, msg: &CtrlMsg) {
        if self.ctrl_tx_inflight {
            return;
        }
        let buf = match self.ctrl_tx_buf {
            Some(b) => b,
            None => match unsafe { self.hal.dma_alloc(64, 4096) } {
                Some(b) => { self.ctrl_tx_buf = Some(b); b }
                None => return,
            },
        };
        let enc = msg.encode();
        unsafe {
            core::ptr::copy_nonoverlapping(enc.as_ptr(), buf.virt, enc.len());
            self.hal.dma_sync_for_device(&buf);
        }
        let Some(q) = self.ctrl_tx.as_mut() else { return };
        let Some(head) = q.alloc_desc() else { return };
        q.set_desc(head, buf.dma, enc.len() as u32, 0, u16::MAX);
        unsafe { q.publish(&self.hal, head) };
        self.ctrl_tx_inflight = true;
        self.ring(serial::CONTROL_TXQ);
    }

    fn setup_port(&mut self, pid: u32) -> bool {
        let idx = pid as usize;
        if idx >= MAX_PORTS {
            return false;
        }
        if self.port_rx[idx].is_none() {
            let event_idx = self.event_idx;
            let (rx, _) = match self.transport().setup_queue(serial::port_rxq(pid), 64, event_idx, &self.hal) {
                Some(v) => v,
                None => return false,
            };
            let (tx, _) = match self.transport().setup_queue(serial::port_txq(pid), 64, event_idx, &self.hal) {
                Some(v) => v,
                None => return false,
            };
            self.port_rx[idx] = Some(rx);
            self.port_tx[idx] = Some(tx);
            if let Some(b) = unsafe { self.hal.dma_alloc(TX_BUF_LEN, 4096) } {
                self.ports[idx].tx_buf = Some(b);
            }
            for sl in 0..TX_SLOTS {
                if let Some(b) = unsafe { self.hal.dma_alloc(TX_BUF_LEN, 4096) } {
                    self.ports[idx].tx_slots[sl] = Some(b);
                }
            }
        }
        self.ports[idx].id = pid;
        for _ in 0..PORT_RX_POSTS {
            self.post_port_rx(pid);
        }
        true
    }

    /// Process control-queue events. Returns true once a named port is open.
    fn poll_control(&mut self) -> bool {
        if let Some(q) = self.ctrl_tx.as_mut() {
            if let Some((id, _len)) = q.pop_used(&self.hal) {
                q.free_chain(id as u16);
                if let Some(buf) = self.ctrl_tx_buf {
                    unsafe { self.hal.dma_sync_for_cpu(&buf) };
                }
                self.ctrl_tx_inflight = false;
            }
        }
        let mut got = None;
        let mut freed_head = None;
        if let Some(q) = self.ctrl_rx.as_mut() {
            if let Some((id, len)) = q.pop_used(&self.hal) {
                let slot = (id as usize) % CTRL_RX_SLOTS;
                if let Some(buf) = self.ctrl_rx_bufs[slot].take() {
                    unsafe { self.hal.dma_sync_for_cpu(&buf) };
                    let slice = buf.as_slice();
                    let end = (len as usize).min(slice.len());
                    got = CtrlMsg::decode(&slice[..end]);
                    unsafe { self.hal.dma_free(buf) };
                }
                freed_head = Some(id as u16);
                self.ctrl_rx_pending = false;
            }
        }
        if let Some(head) = freed_head {
            if let Some(q) = self.ctrl_rx.as_mut() {
                q.free_chain(head);
            }
            // Replenish the control receive pool BEFORE processing the message: the device may
            // synchronously emit the next control message (e.g. PORT_NAME / PORT_OPEN in response
            // to our PORT_READY) inside the notify MMIO write, and would drop it if no buffer is
            // posted.
            self.post_ctrl_rx();
        }
        if let Some(msg) = got {
            match msg.event {
                event::DEVICE_ADD => {
                    // The device announces a port; the driver must set up its queues and reply
                    // with PORT_READY (value 1).
                    let pid = msg.id;
                    if self.setup_port(pid) {
                        let ready = CtrlMsg { id: pid, event: event::PORT_READY, value: 1 };
                        self.send_ctrl(&ready);
                    }
                }
                event::PORT_NAME => {}
                event::PORT_OPEN => {
                    let pid = msg.id;
                    // Tell the device the guest side is connected; QEMU only forwards host data
                    // to the port after the guest sends PORT_OPEN(value=1).
                    let open = CtrlMsg { id: pid, event: event::PORT_OPEN, value: msg.value };
                    self.send_ctrl(&open);
                    if (pid as usize) < MAX_PORTS {
                        self.ports[pid as usize].open = true;
                        if pid != 0 && !self.active_ready {
                            self.active_port = pid;
                            self.active_ready = true;
                        }
                    }
                }
                event::CONSOLE_PORT => {
                    let pid = msg.id;
                    let open = CtrlMsg { id: pid, event: event::PORT_OPEN, value: 1 };
                    self.send_ctrl(&open);
                    if (pid as usize) < MAX_PORTS {
                        self.ports[pid as usize].open = true;
                    }
                }
                event::PORT_READY => {
                    let pid = msg.id;
                    if (pid as usize) < MAX_PORTS {
                        self.ports[pid as usize].open = true;
                        if pid != 0 && !self.active_ready {
                            self.active_port = pid;
                            self.active_ready = true;
                        }
                    }
                }
                _ => {}
            }
        }
        self.active_ready
    }

    fn poll_port(&mut self, port: u32) {
        let idx = port as usize;
        if idx >= MAX_PORTS {
            return;
        }
        let mut completed = None;
        if let Some(q) = self.port_rx[idx].as_mut() {
            if let Some((id, len)) = q.pop_used(&self.hal) {
                let slot = (id as usize) % RXQ_SLOTS;
                if let Some(buf) = self.ports[idx].rx_bufs[slot].take() {
                    unsafe { self.hal.dma_sync_for_cpu(&buf) };
                    completed = Some((buf, id as u16, len));
                }
                self.ports[idx].rx_pending = false;
            }
        }
        if let Some((buf, head, len)) = completed {
            let p = &mut self.ports[idx];
            let slot = (p.rx_avail_head + p.rx_avail_len) % RXQ_SLOTS;
            if p.rx_avail_len < RXQ_SLOTS {
                p.rx_avail[slot] = Some((buf, head, len));
                p.rx_avail_len += 1;
            } else {
                // Consumer is not keeping up: drop and free the descriptor and buffer.
                if let Some(q) = self.port_rx[idx].as_mut() {
                    q.free_chain(head);
                }
                unsafe { self.hal.dma_free(buf) };
            }
        }
        loop {
            let got = self.port_tx[idx].as_mut().and_then(|q| q.pop_used(&self.hal));
            let Some((id, _len)) = got else { break };
            let head = id as u16;
            if let Some(q) = self.port_tx[idx].as_mut() {
                q.free_chain(head);
            }
            for sl in 0..TX_SLOTS {
                if self.ports[idx].tx_slot_busy[sl] && self.ports[idx].tx_slot_head[sl] == head {
                    self.ports[idx].tx_slot_busy[sl] = false;
                    self.ports[idx].tx_slot_head[sl] = u16::MAX;
                }
            }
            if !self.ports[idx].tx_slot_busy.iter().any(|b| *b) {
                self.ports[idx].tx_inflight = false;
            }
        }
        if !self.ports[idx].rx_pending {
            self.post_port_rx(port);
        }
    }

    /// Write into a free TX slot WITHOUT ringing the queue notify (batch doorbell). The caller
    /// must call `ring_port_tx(port)` once after posting a batch (or each write for a single
    /// packet). Returns bytes written, -4 when all TX slots are busy.
    fn write_nokick(&mut self, port: u32, data: &[u8]) -> i32 {
        let idx = port as usize;
        if idx >= MAX_PORTS || !self.ports[idx].open {
            return -1;
        }
        if data.len() > TX_BUF_LEN {
            return -2;
        }
        let mut slot = None;
        for k in 0..TX_SLOTS {
            let i = (self.ports[idx].tx_next + k) % TX_SLOTS;
            if !self.ports[idx].tx_slot_busy[i] {
                slot = Some(i);
                break;
            }
        }
        let Some(sl) = slot else { return -4; };
        let Some(buf) = self.ports[idx].tx_slots[sl] else { return -5 };
        unsafe {
            core::ptr::copy_nonoverlapping(data.as_ptr(), buf.virt, data.len());
            self.hal.dma_sync_for_device(&buf);
        }
        let Some(q) = self.port_tx[idx].as_mut() else { return -3 };
        let Some(head) = q.alloc_desc() else { return -6 };
        q.set_desc(head, buf.dma, data.len() as u32, 0, u16::MAX);
        unsafe { q.publish(&self.hal, head) };
        self.ports[idx].tx_slot_busy[sl] = true;
        self.ports[idx].tx_slot_head[sl] = head;
        self.ports[idx].tx_next = (sl + 1) % TX_SLOTS;
        self.ports[idx].tx_inflight = true;
        data.len() as i32
    }

    fn ring_port_tx(&self, port: u32) {
        self.ring(serial::port_txq(port));
    }

    fn write(&mut self, port: u32, data: &[u8]) -> i32 {
        let idx = port as usize;
        if idx >= MAX_PORTS || !self.ports[idx].open {
            return -1;
        }
        if data.len() > TX_BUF_LEN {
            return -2;
        }
        // Pick a free TX slot (ring of TX_SLOTS buffers) so a burst of writes can queue
        // several frames before the host drains them (batch doorbell: the caller notifies
        // once via virtio_serial_write_kick or on each write when no batching).
        let mut slot = None;
        for k in 0..TX_SLOTS {
            let i = (self.ports[idx].tx_next + k) % TX_SLOTS;
            if !self.ports[idx].tx_slot_busy[i] {
                slot = Some(i);
                break;
            }
        }
        let Some(sl) = slot else { return -4; };
        let Some(buf) = self.ports[idx].tx_slots[sl] else { return -5 };
        unsafe {
            core::ptr::copy_nonoverlapping(data.as_ptr(), buf.virt, data.len());
            self.hal.dma_sync_for_device(&buf);
        }
        let Some(q) = self.port_tx[idx].as_mut() else { return -3 };
        let Some(head) = q.alloc_desc() else { return -6 };
        q.set_desc(head, buf.dma, data.len() as u32, 0, u16::MAX);
        unsafe { q.publish(&self.hal, head) };
        self.ports[idx].tx_slot_busy[sl] = true;
        self.ports[idx].tx_slot_head[sl] = head;
        self.ports[idx].tx_next = (sl + 1) % TX_SLOTS;
        self.ports[idx].tx_inflight = true;
        self.ring(serial::port_txq(port));
        data.len() as i32
    }

    fn read(&mut self, port: u32, out: &mut [u8]) -> i32 {
        let idx = port as usize;
        if idx >= MAX_PORTS {
            return -1;
        }
        let p = &mut self.ports[idx];
        if p.rx_avail_len == 0 {
            return 0;
        }
        let slot = p.rx_avail_head;
        if let Some((buf, head, len)) = p.rx_avail[slot].take() {
            let n = core::cmp::min(out.len(), len as usize);
            unsafe { core::ptr::copy_nonoverlapping(buf.virt, out.as_mut_ptr(), n) };
            p.rx_avail_head = (slot + 1) % RXQ_SLOTS;
            p.rx_avail_len -= 1;
            if let Some(q) = self.port_rx[idx].as_mut() {
                q.free_chain(head);
            }
            unsafe { self.hal.dma_free(buf) };
            return n as i32;
        }
        0
    }

    fn ack(&mut self) {
        let _ = self.transport().ack_interrupt();
    }
}

/// C ABI: create a virtio-serial device at MMIO `base` using `hal`.
///
/// Returns 0 on success, negative on failure.
#[no_mangle]
pub unsafe extern "C" fn virtio_serial_init(hal: *const HalTable, base: usize) -> i32 {
    if hal.is_null() || IN_USE.swap(true, Ordering::SeqCst) {
        return -1;
    }
    let mut dev = SerialDevice::new(HalPtr(hal), TransportCfg::Mmio { base });
    if !dev.init() {
        IN_USE.store(false, Ordering::SeqCst);
        return -2;
    }
    DEV = Some(dev);
    0
}

/// C ABI: poll the control queue; returns 1 once the named port is open, 0 otherwise.
#[no_mangle]
pub unsafe extern "C" fn virtio_serial_poll_control() -> i32 {
    match DEV.as_mut() {
        Some(d) => {
            let ready = d.poll_control();
            if ready { 1 } else { 0 }
        }
        None => -1,
    }
}

/// C ABI: poll the active port's queues and acknowledge the interrupt.
#[no_mangle]
pub unsafe extern "C" fn virtio_serial_poll() {
    if let Some(d) = DEV.as_mut() {
        d.ack();
        let port = d.active_port;
        d.poll_port(port);
        d.poll_control();
    }
}

/// C ABI: number of bytes currently available on the active port.
#[no_mangle]
pub unsafe extern "C" fn virtio_serial_avail() -> i32 {
    match DEV.as_ref() {
        Some(d) => {
            let p = &d.ports[d.active_port as usize];
            let mut total = 0;
            for i in 0..p.rx_avail_len {
                let slot = (p.rx_avail_head + i) % RXQ_SLOTS;
                if let Some((_, _, len)) = p.rx_avail[slot] {
                    total += len;
                }
            }
            total as i32
        }
        None => -1,
    }
}

/// C ABI: read from the active port. Returns bytes read, 0 if none, negative on error.
#[no_mangle]
pub unsafe extern "C" fn virtio_serial_read(buf: *mut u8, len: usize) -> i32 {
    if buf.is_null() || len == 0 {
        return -1;
    }
    match DEV.as_mut() {
        Some(d) => {
            let port = d.active_port;
            let out = core::slice::from_raw_parts_mut(buf, len);
            d.read(port, out)
        }
        None => -1,
    }
}

/// C ABI: write to the active port. Returns bytes written, negative on error.
#[no_mangle]
pub unsafe extern "C" fn virtio_serial_write(buf: *const u8, len: usize) -> i32 {
    if buf.is_null() || len == 0 {
        return -1;
    }
    match DEV.as_mut() {
        Some(d) => {
            let port = d.active_port;
            let data = core::slice::from_raw_parts(buf, len);
            d.write(port, data)
        }
        None => -1,
    }
}

/// C ABI: read from a specific port (not the active EVRP port). Returns bytes read, 0 if
/// none, negative on error. Used by shims that expose extra virtio-serial ports as character
/// devices (e.g. /dev/vport0p0 or /dev/evio-serial).
#[no_mangle]
pub unsafe extern "C" fn virtio_serial_read_port(port: u32, buf: *mut u8, len: usize) -> i32 {
    if buf.is_null() || len == 0 {
        return -1;
    }
    match DEV.as_mut() {
        Some(d) => {
            if (port as usize) >= MAX_PORTS || !d.ports[port as usize].open {
                return -19;
            }
            let out = core::slice::from_raw_parts_mut(buf, len);
            d.read(port, out)
        }
        None => -1,
    }
}

/// C ABI: write to a specific port. Returns bytes written, negative on error.
#[no_mangle]
pub unsafe extern "C" fn virtio_serial_write_port(port: u32, buf: *const u8, len: usize) -> i32 {
    if buf.is_null() || len == 0 {
        return -1;
    }
    match DEV.as_mut() {
        Some(d) => {
            if (port as usize) >= MAX_PORTS || !d.ports[port as usize].open {
                return -19;
            }
            let data = core::slice::from_raw_parts(buf, len);
            d.write(port, data)
        }
        None => -1,
    }
}

/// C ABI: write to a port WITHOUT notifying (batch doorbell; pair with virtio_serial_kick_port).
#[no_mangle]
pub unsafe extern "C" fn virtio_serial_write_port_nokick(port: u32, buf: *const u8, len: usize) -> i32 {
    if buf.is_null() || len == 0 {
        return -1;
    }
    match DEV.as_mut() {
        Some(d) => {
            if (port as usize) >= MAX_PORTS || !d.ports[port as usize].open {
                return -19;
            }
            let data = core::slice::from_raw_parts(buf, len);
            d.write_nokick(port, data)
        }
        None => -1,
    }
}

/// C ABI: ring the TX queue for a port (batch doorbell: one notify for N posted writes).
#[no_mangle]
pub unsafe extern "C" fn virtio_serial_kick_port(port: u32) {
    if let Some(d) = DEV.as_ref() {
        if (port as usize) < MAX_PORTS && d.ports[port as usize].open {
            d.ring_port_tx(port);
        }
    }
}

/// C ABI: poll a specific port (plus control), acknowledging interrupts. Used by the
/// per-port character device read/write paths.
#[no_mangle]
pub unsafe extern "C" fn virtio_serial_poll_port(port: u32) {
    if let Some(d) = DEV.as_mut() {
        d.ack();
        if (port as usize) < MAX_PORTS {
            d.poll_port(port);
        }
        d.poll_control();
    }
}

/// C ABI: true when the named port is open and ready for data.
#[no_mangle]
pub unsafe extern "C" fn virtio_serial_port_open(port: u32) -> i32 {
    match DEV.as_ref() {
        Some(d) if (port as usize) < MAX_PORTS && d.ports[port as usize].open => 1,
        _ => 0,
    }
}

/// C ABI: tear down the device.
#[no_mangle]
pub unsafe extern "C" fn virtio_serial_shutdown() {
    if let Some(d) = DEV.take() {
        d.transport().reset();
        drop(d);
    }
    IN_USE.store(false, Ordering::SeqCst);
    // Do not call dma_pool::reset(): on Darwin one kext hosts several devices (blk/net/evio),
    // each with its own HalTable ctx; a global reset would free their live DMA rings.
}

/// C ABI: create a virtio-serial device on a virtio-pci modern function using `hal` and the
/// mapped BAR bases in `bars`.
///
/// Returns 0 on success, negative on failure.
#[no_mangle]
pub unsafe extern "C" fn virtio_serial_init_pci(hal: *const HalTable, bars: *const BarMap) -> i32 {
    if hal.is_null() || bars.is_null() || IN_USE.swap(true, Ordering::SeqCst) {
        return -1;
    }
    let mut dev = SerialDevice::new(HalPtr(hal), TransportCfg::Pci { bars: *bars });
    if !dev.init() {
        IN_USE.store(false, Ordering::SeqCst);
        return -2;
    }
    DEV = Some(dev);
    0
}

/// C ABI: query the active port id (or -1 when not ready).
#[no_mangle]
pub unsafe extern "C" fn virtio_serial_port() -> i32 {
    match DEV.as_ref() {
        Some(d) if d.active_ready => d.active_port as i32,
        _ => -1,
    }
}
