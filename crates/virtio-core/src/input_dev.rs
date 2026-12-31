//! virtio-input device driver with a C ABI for shims.
//!
//! Brings up a virtio-input device (PCI modern or MMIO), posts the eventq (queue 0) with a small
//! pool of DMA buffers, and exposes the device identity (name / ids / event bitmaps) and received
//! input events through synchronous polled functions. All state lives in a static.

use crate::features::*;
use crate::hal::{DmaBuf, Hal};
use crate::input::{cfg, select, DevIds, Event, EVENT_LEN};
use crate::pci::{BarMap, VirtioPci};
use crate::queue::{SplitQueue, DESC_F_WRITE};
use crate::serial_dev::HalPtr;
use crate::transport::DevTransport;
use core::sync::atomic::{AtomicBool, AtomicU32, Ordering};

/// Where the virtio-input device lives.
#[derive(Clone, Copy)]
pub enum InputTransportCfg {
    Mmio { base: usize },
    Pci { bars: BarMap },
}

const EVQ_SIZE: u16 = 64;
const EV_POOL: usize = 32;
const EV_BUF_LEN: usize = 64; // up to 8 events per buffer

struct InputState {
    hal: HalPtr,
    cfg: InputTransportCfg,
    queue: Option<SplitQueue>,
    negotiated: u64,
    bufs: [Option<DmaBuf>; EV_POOL],
    posted: [bool; EV_POOL],
    descs: [u16; EV_POOL],
    /// Events decoded from a completed buffer that did not fit the caller's single-event out
    /// slot. `pop_event` returns them one per call before reaping the next buffer.
    spool: [Option<Event>; EV_BUF_LEN / EVENT_LEN],
    spool_head: u8,
    spool_len: u8,
}

/// Maximum number of simultaneously initialised virtio-input instances.
pub const MAX_INPUT_INSTANCES: usize = 4;

static mut INPUTS: [Option<InputState>; MAX_INPUT_INSTANCES] = [None, None, None, None];
static INPUT_USED: AtomicU32 = AtomicU32::new(0);
/// The instance the legacy single-instance C ABI (virtio_input_init_pci/read/wait/...) uses.
static mut DEFAULT_INST: i32 = -1;

fn transport<'a>(hal: &'a HalPtr, cfg: &InputTransportCfg) -> Option<DevTransport<'a>> {
    match *cfg {
        InputTransportCfg::Mmio { base } => {
            Some(DevTransport::Mmio(unsafe { crate::mmio::Mmio::probe(hal, base) }?))
        }
        InputTransportCfg::Pci { bars } => {
            Some(DevTransport::Pci(unsafe { VirtioPci::probe(hal, bars) }?))
        }
    }
}

impl InputState {
    fn init(&mut self) -> bool {
        let wanted = VERSION_1 | RING_INDIRECT_DESC | RING_EVENT_IDX | EVIO_ALL;
        let negotiated = {
            let t = match transport(&self.hal, &self.cfg) {
                Some(t) => t,
                None => return false,
            };
            if t.device_id() != crate::device_id::INPUT {
                return false;
            }
            match t.init(wanted) {
                Some(f) => f,
                None => return false,
            }
        };
        self.negotiated = negotiated;
        let event_idx = negotiated & RING_EVENT_IDX != 0;
        let (q, _) = {
            let t = match transport(&self.hal, &self.cfg) {
                Some(t) => t,
                None => return false,
            };
            match t.setup_queue(0, EVQ_SIZE, event_idx, &self.hal) {
                Some(v) => v,
                None => return false,
            }
        };
        self.queue = Some(q);
        for i in 0..EV_POOL {
            match unsafe { self.hal.dma_alloc(EV_BUF_LEN, 64) } {
                Some(b) => self.bufs[i] = Some(b),
                None => return false,
            }
        }
        if let Some(t) = transport(&self.hal, &self.cfg) {
            t.driver_ok();
        }
        self.post_all();
        true
    }

    fn post_all(&mut self) {
        for i in 0..EV_POOL {
            if self.posted[i] {
                continue;
            }
            let Some(b) = self.bufs[i] else { continue };
            let Some(q) = self.queue.as_mut() else { break };
            let Some(head) = q.alloc_desc() else { break };
            q.set_desc(head, b.dma, EV_BUF_LEN as u32, DESC_F_WRITE, u16::MAX);
            unsafe { q.publish(&self.hal, head) };
            self.descs[i] = head;
            self.posted[i] = true;
        }
        if let Some(t) = transport(&self.hal, &self.cfg) {
            t.notify(0);
        }
    }

    fn read_config(&self, sel: u8, subsel: u8) -> Option<[u8; cfg::DATA_LEN]> {
        let t = transport(&self.hal, &self.cfg)?;
        t.config_write8(cfg::SELECT, sel);
        t.config_write8(cfg::SUBSEL, subsel);
        let size = t.config_read8(cfg::SIZE).unwrap_or(0) as usize;
        let n = size.min(cfg::DATA_LEN);
        let mut out = [0u8; cfg::DATA_LEN];
        for i in 0..n {
            out[i] = t.config_read8(cfg::DATA + i).unwrap_or(0);
        }
        Some(out)
    }

    /// Pop one event from a completed buffer. Returns 1 if an event was written, 0 if none.
    fn pop_event(&mut self, out: &mut Event) -> i32 {
        // Drain events already decoded from a previous buffer first.
        if self.spool_len > 0 {
            if let Some(ev) = self.spool[self.spool_head as usize].take() {
                *out = ev;
                self.spool_head = (self.spool_head + 1) % (EV_BUF_LEN / EVENT_LEN) as u8;
                self.spool_len -= 1;
                return 1;
            }
            self.spool_len = 0;
        }
        // Poll the used ring ONCE per pop_event call: a buffer may carry several events, and the
        // spool returns them one per call WITHOUT re-polling (polling again before the spool is
        // drained returned 0 and made the shim's drain loop stop early, losing the rest of the
        // buffer — measured 180/200 keys).
        let got = self.queue.as_mut().and_then(|q| q.pop_used(&self.hal));
        let Some((id, len)) = got else {
            self.post_all();
            return 0;
        };
        let head = id as u16;
        let mut idx = None;
        for i in 0..EV_POOL {
            if self.posted[i] && self.descs[i] == head {
                idx = Some(i);
                break;
            }
        }
        let mut n_events = 0usize;
        let mut first = None;
        if let Some(i) = idx {
            if let Some(b) = self.bufs[i] {
                unsafe { self.hal.dma_sync_for_cpu(&b) };
                let flen = (len as usize).min(EV_BUF_LEN);
                let data = unsafe { core::slice::from_raw_parts(b.virt, flen) };
                // Spool every event in the buffer (a 64-byte buffer can hold up to 8
                // events). Previously only the first was returned and the rest dropped.
                let cap = (EV_BUF_LEN / EVENT_LEN) as u8;
                for chunk in data.chunks_exact(EVENT_LEN) {
                    if let Some(ev) = Event::decode(chunk) {
                        if first.is_none() {
                            first = Some(ev);
                        } else if self.spool_len < cap {
                            let tail = (self.spool_head as usize + self.spool_len as usize) % cap as usize;
                            self.spool[tail] = Some(ev);
                            self.spool_len += 1;
                        }
                        n_events += 1;
                    }
                }
            }
        }
        if let Some(q) = self.queue.as_mut() {
            q.free_chain(head);
        }
        if let Some(i) = idx {
            // Repost this buffer.
            if let Some(b) = self.bufs[i] {
                if let Some(q) = self.queue.as_mut() {
                    if let Some(h) = q.alloc_desc() {
                        q.set_desc(h, b.dma, EV_BUF_LEN as u32, DESC_F_WRITE, u16::MAX);
                        unsafe { q.publish(&self.hal, h) };
                        self.descs[i] = h;
                        self.posted[i] = true;
                    } else {
                        self.posted[i] = false;
                    }
                }
            }
        }
        if let Some(t) = transport(&self.hal, &self.cfg) {
            t.notify(0);
        }
        if let Some(ev) = first {
            *out = ev;
            let _ = n_events;
            1
        } else {
            0
        }
    }
}

/// C ABI: acknowledge the device interrupt (read ISR status) for the default instance.
/// Shims call this from their threaded IRQ handler after `virtio_input_read` has drained
/// the used ring, so the level interrupt is deasserted before returning.
#[no_mangle]
pub unsafe extern "C" fn virtio_input_ack_irq_inst(inst: i32) -> u8 {
    with_inst(inst, |d| {
        if let Some(t) = transport(&d.hal, &d.cfg) {
            t.ack_interrupt() as u8
        } else {
            0
        }
    })
    .unwrap_or(0)
}

/// C ABI: acknowledge the device interrupt for the default (legacy) instance.
#[no_mangle]
pub unsafe extern "C" fn virtio_input_ack_irq() -> u8 {
    let inst = DEFAULT_INST;
    virtio_input_ack_irq_inst(inst)
}

fn with_inst<R>(inst: i32, f: impl FnOnce(&mut InputState) -> R) -> Option<R> {
    if inst < 0 || inst as usize >= MAX_INPUT_INSTANCES {
        return None;
    }
    unsafe {
        let arr = &mut *core::ptr::addr_of_mut!(INPUTS);
        arr[inst as usize].as_mut().map(f)
    }
}

fn with_dev<R>(f: impl FnOnce(&mut InputState) -> R) -> Option<R> {
    let inst = unsafe { DEFAULT_INST };
    with_inst(inst, f)
}

fn alloc_inst() -> i32 {
    for i in 0..MAX_INPUT_INSTANCES {
        let bit = 1u32 << i;
        if INPUT_USED.fetch_or(bit, Ordering::SeqCst) & bit == 0 {
            return i as i32;
        }
    }
    -1
}

fn free_inst(inst: i32) {
    if inst >= 0 && (inst as usize) < MAX_INPUT_INSTANCES {
        INPUT_USED.fetch_and(!(1u32 << (inst as usize)), Ordering::SeqCst);
    }
}

unsafe fn init_inst_with(inst: i32, hal: *const crate::hal::HalTable, cfg: InputTransportCfg) -> i32 {
    if hal.is_null() || inst < 0 || inst as usize >= MAX_INPUT_INSTANCES {
        return -1;
    }
    let mut st = InputState {
        hal: HalPtr(hal),
        cfg,
        queue: None,
        spool: [None; EV_BUF_LEN / EVENT_LEN],
        spool_head: 0,
        spool_len: 0,
        negotiated: 0,
        bufs: [None; EV_POOL],
        posted: [false; EV_POOL],
        descs: [u16::MAX; EV_POOL],
    };
    if !st.init() {
        return -2;
    }
    let arr = &mut *core::ptr::addr_of_mut!(INPUTS);
    arr[inst as usize] = Some(st);
    0
}

unsafe fn init_with(hal: *const crate::hal::HalTable, cfg: InputTransportCfg) -> i32 {
    let inst = alloc_inst();
    if inst < 0 {
        return -1;
    }
    let rc = init_inst_with(inst, hal, cfg);
    if rc != 0 {
        free_inst(inst);
        return rc;
    }
    DEFAULT_INST = inst;
    0
}

/// C ABI: allocate a virtio-input instance handle (0..MAX_INPUT_INSTANCES-1) or negative.
#[no_mangle]
pub unsafe extern "C" fn virtio_input_alloc_inst() -> i32 {
    alloc_inst()
}

/// C ABI: release an instance handle without touching the device.
#[no_mangle]
pub unsafe extern "C" fn virtio_input_free_inst(inst: i32) {
    let arr = &mut *core::ptr::addr_of_mut!(INPUTS);
    if inst >= 0 && (inst as usize) < MAX_INPUT_INSTANCES {
        arr[inst as usize] = None;
    }
    free_inst(inst);
}

/// C ABI: initialise a virtio-input PCI modern device on instance `inst`.
#[no_mangle]
pub unsafe extern "C" fn virtio_input_init_pci_inst(
    inst: i32,
    hal: *const crate::hal::HalTable,
    bars: *const BarMap,
) -> i32 {
    if bars.is_null() {
        return -1;
    }
    init_inst_with(inst, hal, InputTransportCfg::Pci { bars: *bars })
}

/// C ABI: initialise a virtio-input MMIO device on instance `inst`.
#[no_mangle]
pub unsafe extern "C" fn virtio_input_init_mmio_inst(
    inst: i32,
    hal: *const crate::hal::HalTable,
    base: usize,
) -> i32 {
    init_inst_with(inst, hal, InputTransportCfg::Mmio { base })
}

#[no_mangle]
pub unsafe extern "C" fn virtio_input_features_inst(inst: i32) -> u64 {
    with_inst(inst, |d| d.negotiated).unwrap_or(0)
}

#[no_mangle]
pub unsafe extern "C" fn virtio_input_name_inst(inst: i32, out: *mut u8, cap: usize) -> i32 {
    if out.is_null() || cap == 0 {
        return -1;
    }
    let Some(cfg_data) = with_inst(inst, |d| d.read_config(select::ID_NAME, 0)) else {
        return -1;
    };
    let Some(cfg_data) = cfg_data else { return -2 };
    let mut n = 0usize;
    while n < cfg::DATA_LEN && cfg_data[n] != 0 && n + 1 < cap {
        *out.add(n) = cfg_data[n];
        n += 1;
    }
    *out.add(n) = 0;
    n as i32
}

#[no_mangle]
pub unsafe extern "C" fn virtio_input_devids_inst(inst: i32, out: *mut DevIds) -> i32 {
    if out.is_null() {
        return -1;
    }
    let Some(cfg_data) = with_inst(inst, |d| d.read_config(select::ID_DEVIDS, 0)) else {
        return -1;
    };
    let Some(cfg_data) = cfg_data else { return -2 };
    match DevIds::decode(&cfg_data) {
        Some(ids) => {
            *out = ids;
            0
        }
        None => -2,
    }
}

#[no_mangle]
pub unsafe extern "C" fn virtio_input_evbits_inst(inst: i32, ty: u8, out: *mut u8) -> i32 {
    if out.is_null() {
        return -1;
    }
    let Some(cfg_data) = with_inst(inst, |d| d.read_config(select::EV_BITS, ty)) else {
        return -1;
    };
    let Some(cfg_data) = cfg_data else { return -2 };
    core::ptr::copy_nonoverlapping(cfg_data.as_ptr(), out, cfg::DATA_LEN);
    0
}

#[no_mangle]
pub unsafe extern "C" fn virtio_input_absinfo_inst(inst: i32, axis: u8, out: *mut u32) -> i32 {
    if out.is_null() {
        return -1;
    }
    let Some(cfg_data) = with_inst(inst, |d| d.read_config(select::ABS_INFO, axis)) else {
        return -1;
    };
    let Some(cfg_data) = cfg_data else { return -2 };
    for i in 0..5 {
        let o = i * 4;
        let v = u32::from_le_bytes([cfg_data[o], cfg_data[o + 1], cfg_data[o + 2], cfg_data[o + 3]]);
        *out.add(i) = v;
    }
    0
}

#[no_mangle]
pub unsafe extern "C" fn virtio_input_read_inst(inst: i32, out: *mut u8) -> i32 {
    if out.is_null() {
        return -1;
    }
    let mut ev = Event::default();
    let rc = with_inst(inst, |d| d.pop_event(&mut ev)).unwrap_or(-1);
    if rc == 1 {
        let b = ev.encode();
        core::ptr::copy_nonoverlapping(b.as_ptr(), out, EVENT_LEN);
    }
    rc
}

#[no_mangle]
pub unsafe extern "C" fn virtio_input_wait_inst(inst: i32, out: *mut u8, timeout_us: u32) -> i32 {
    if out.is_null() {
        return -1;
    }
    let start = with_inst(inst, |d| d.hal.now_us()).unwrap_or(0);
    loop {
        let rc = virtio_input_read_inst(inst, out);
        if rc != 0 {
            return rc;
        }
        let now = with_inst(inst, |d| d.hal.now_us()).unwrap_or(0);
        if now.saturating_sub(start) >= timeout_us as u64 {
            return 0;
        }
        with_inst(inst, |d| d.hal.delay_us(200));
    }
}

#[no_mangle]
pub unsafe extern "C" fn virtio_input_shutdown_inst(inst: i32) {
    if inst < 0 || inst as usize >= MAX_INPUT_INSTANCES {
        return;
    }
    let arr = &mut *core::ptr::addr_of_mut!(INPUTS);
    if let Some(d) = arr[inst as usize].take() {
        if let Some(t) = transport(&d.hal, &d.cfg) {
            t.reset();
        }
        if let Some(q) = d.queue {
            d.hal.dma_free(*q.buffer());
        }
        for b in d.bufs.into_iter().flatten() {
            d.hal.dma_free(b);
        }
    }
    if DEFAULT_INST == inst {
        DEFAULT_INST = -1;
    }
    free_inst(inst);
}

/// C ABI: initialise a virtio-input PCI modern device. Returns 0 on success.
#[no_mangle]
pub unsafe extern "C" fn virtio_input_init_pci(
    hal: *const crate::hal::HalTable,
    bars: *const BarMap,
) -> i32 {
    if bars.is_null() {
        return -1;
    }
    init_with(hal, InputTransportCfg::Pci { bars: *bars })
}

/// C ABI: initialise a virtio-input MMIO device at `base`.
#[no_mangle]
pub unsafe extern "C" fn virtio_input_init(hal: *const crate::hal::HalTable, base: usize) -> i32 {
    init_with(hal, InputTransportCfg::Mmio { base })
}

#[no_mangle]
pub unsafe extern "C" fn virtio_input_features() -> u64 {
    with_dev(|d| d.negotiated).unwrap_or(0)
}

/// C ABI: read the device name (select=ID_NAME, subsel=0) into `out` (NUL-terminated when it
/// fits). Returns the name length or a negative error.
#[no_mangle]
pub unsafe extern "C" fn virtio_input_name(out: *mut u8, cap: usize) -> i32 {
    if out.is_null() || cap == 0 {
        return -1;
    }
    let Some(cfg_data) = with_dev(|d| d.read_config(select::ID_NAME, 0)) else {
        return -1;
    };
    let Some(cfg_data) = cfg_data else { return -2 };
    let mut n = 0usize;
    while n < cfg::DATA_LEN && cfg_data[n] != 0 && n + 1 < cap {
        *out.add(n) = cfg_data[n];
        n += 1;
    }
    *out.add(n) = 0;
    n as i32
}

/// C ABI: read the device ids (select=ID_DEVIDS, subsel=0). Returns 0 on success.
#[no_mangle]
pub unsafe extern "C" fn virtio_input_devids(out: *mut DevIds) -> i32 {
    if out.is_null() {
        return -1;
    }
    let Some(cfg_data) = with_dev(|d| d.read_config(select::ID_DEVIDS, 0)) else {
        return -1;
    };
    let Some(cfg_data) = cfg_data else { return -2 };
    match DevIds::decode(&cfg_data) {
        Some(ids) => {
            *out = ids;
            0
        }
        None => -2,
    }
}

/// C ABI: read the EV_BITS bitmap for event type `ty` into `out` (128 bytes). Returns 0.
#[no_mangle]
pub unsafe extern "C" fn virtio_input_evbits(ty: u8, out: *mut u8) -> i32 {
    if out.is_null() {
        return -1;
    }
    let Some(cfg_data) = with_dev(|d| d.read_config(select::EV_BITS, ty)) else {
        return -1;
    };
    let Some(cfg_data) = cfg_data else { return -2 };
    core::ptr::copy_nonoverlapping(cfg_data.as_ptr(), out, cfg::DATA_LEN);
    0
}

/// C ABI: read the ABS_INFO for axis `axis` (select=ABS_INFO, subsel=axis) as 5 little-endian
/// u32 values (min,max,fuzz,flat,res) into `out`. Returns 0.
#[no_mangle]
pub unsafe extern "C" fn virtio_input_absinfo(axis: u8, out: *mut u32) -> i32 {
    if out.is_null() {
        return -1;
    }
    let Some(cfg_data) = with_dev(|d| d.read_config(select::ABS_INFO, axis)) else {
        return -1;
    };
    let Some(cfg_data) = cfg_data else { return -2 };
    for i in 0..5 {
        let o = i * 4;
        let v = u32::from_le_bytes([cfg_data[o], cfg_data[o + 1], cfg_data[o + 2], cfg_data[o + 3]]);
        *out.add(i) = v;
    }
    0
}

/// C ABI: non-blocking read of one input event into `out` (8 bytes: le16 type, le16 code, le32
/// value). Returns 1 when an event was read, 0 when none is pending, negative on error.
#[no_mangle]
pub unsafe extern "C" fn virtio_input_read(out: *mut u8) -> i32 {
    if out.is_null() {
        return -1;
    }
    let mut ev = Event::default();
    let rc = with_dev(|d| d.pop_event(&mut ev)).unwrap_or(-1);
    if rc == 1 {
        let b = ev.encode();
        core::ptr::copy_nonoverlapping(b.as_ptr(), out, EVENT_LEN);
    }
    rc
}

/// C ABI: wait up to `timeout_us` for an input event. Returns 1/0/negative like
/// `virtio_input_read`.
#[no_mangle]
pub unsafe extern "C" fn virtio_input_wait(out: *mut u8, timeout_us: u32) -> i32 {
    if out.is_null() {
        return -1;
    }
    let start = with_dev(|d| d.hal.now_us()).unwrap_or(0);
    loop {
        let rc = virtio_input_read(out);
        if rc != 0 {
            return rc;
        }
        let now = with_dev(|d| d.hal.now_us()).unwrap_or(0);
        if now.saturating_sub(start) >= timeout_us as u64 {
            return 0;
        }
        with_dev(|d| d.hal.delay_us(200));
    }
}

/// C ABI: tear down the default device.
#[no_mangle]
pub unsafe extern "C" fn virtio_input_shutdown() {
    let inst = DEFAULT_INST;
    if inst >= 0 {
        virtio_input_shutdown_inst(inst);
    }
}
