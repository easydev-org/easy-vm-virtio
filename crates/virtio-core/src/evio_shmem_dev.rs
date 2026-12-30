//! evio-shmem device driver (device type 43, PCI `1af4:106b` or MMIO) with a C ABI.
//!
//! The device config space gives `base` (u64 guest-physical) and `size` (u64) of a shared window
//! that the host maps into guest memory. Queue 0 carries 24-byte `ShmemMsg` doorbell messages
//! (`NOTIFY`, `ACK`, `SYNC`). This driver exposes the window base/size and a `notify` helper.

use crate::evio_channel::{SHMEM_DEVICE_TYPE};
use crate::evio_shmem::{MSG_LEN, OP_NOTIFY, OP_SYNC, ShmemMsg};
use crate::features::*;
use crate::hal::{DmaBuf, Hal};
use crate::pci::{BarMap, VirtioPci};
use crate::queue::SplitQueue;
use crate::serial_dev::HalPtr;
use crate::transport::DevTransport;
use core::sync::atomic::{AtomicBool, AtomicUsize, Ordering};

/// Where the evio-shmem device lives.
#[derive(Clone, Copy)]
pub enum ShmemTransportCfg {
    Mmio { base: usize },
    Pci { bars: BarMap },
}

const Q_SIZE: u16 = 16;
/// Phase I: maximum doorbell messages coalesced into one queue notify round-trip.
pub const MAX_BATCH: usize = 8;

struct ShmemState {
    hal: HalPtr,
    cfg: ShmemTransportCfg,
    q: Option<SplitQueue>,
    negotiated: u64,
    base: u64,
    size: u64,
    msg_buf: Option<DmaBuf>,
    notify_count: u32,
}

static mut SHMEM: Option<ShmemState> = None;
static IN_USE: AtomicBool = AtomicBool::new(false);
/// Guest virtual address of the shared window, when the shim has mapped it and
/// asked the core to use the window as the preferred DMA region.
static DMA_VIRT: AtomicUsize = AtomicUsize::new(0);

fn transport<'a>(hal: &'a HalPtr, cfg: &ShmemTransportCfg) -> Option<DevTransport<'a>> {
    match *cfg {
        ShmemTransportCfg::Mmio { base } => {
            Some(DevTransport::Mmio(unsafe { crate::mmio::Mmio::probe(hal, base) }?))
        }
        ShmemTransportCfg::Pci { bars } => {
            Some(DevTransport::Pci(unsafe { VirtioPci::probe(hal, bars) }?))
        }
    }
}

impl ShmemState {
    fn init(&mut self) -> bool {
        let wanted = VERSION_1 | RING_INDIRECT_DESC | RING_EVENT_IDX | EVIO_ALL;
        let negotiated = {
            let t = match transport(&self.hal, &self.cfg) {
                Some(t) => t,
                None => return false,
            };
            if t.device_id() != SHMEM_DEVICE_TYPE {
                return false;
            }
            match t.init(wanted) {
                Some(f) => f,
                None => return false,
            }
        };
        self.negotiated = negotiated;
        if let Some(t) = transport(&self.hal, &self.cfg) {
            let mut b = [0u8; 16];
            for (i, s) in b.iter_mut().enumerate() {
                *s = t.config_read8(i).unwrap_or(0);
            }
            self.base = u64::from_le_bytes([b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]]);
            self.size = u64::from_le_bytes([b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]]);
        }
        let event_idx = negotiated & RING_EVENT_IDX != 0;
        let q = {
            let t = match transport(&self.hal, &self.cfg) {
                Some(t) => t,
                None => return false,
            };
            let (q, _) = match t.setup_queue(0, Q_SIZE, event_idx, &self.hal) {
                Some(v) => v,
                None => return false,
            };
            t.driver_ok();
            q
        };
        self.q = Some(q);
        let Some(mb) = (unsafe { self.hal.dma_alloc(MAX_BATCH * MSG_LEN, 64) }) else {
            return false;
        };
        self.msg_buf = Some(mb);
        // If the shim mapped the window before the device came up, register
        // it as the shared DMA region now (the host already pins the window
        // as a KVM memory slot, so DMA buffers carved from it need no
        // per-OS contigmalloc and are host-visible directly).
        let v = DMA_VIRT.load(Ordering::Acquire);
        if v != 0 && self.base != 0 && self.size != 0 {
            crate::dma_pool::register_shared_region(v as *mut u8, self.base, self.size as usize);
        }
        true
    }

    fn submit(&mut self, msg: &ShmemMsg) -> i32 {
        self.submit_batch(core::slice::from_ref(msg))
    }

    /// Phase I: batch doorbell. Post up to `MAX_BATCH` messages and ring the queue ONCE so the
    /// host drains all of them in a single notify round-trip. Returns 0 when all messages were
    /// acknowledged, or the first negative error.
    fn submit_batch(&mut self, msgs: &[ShmemMsg]) -> i32 {
        if msgs.is_empty() {
            return 0;
        }
        if msgs.len() > MAX_BATCH {
            return -22;
        }
        let Some(mb) = self.msg_buf else { return -19 };
        if self.q.is_none() {
            return -19;
        }
        // The single DMA msg_buf holds MAX_BATCH contiguous messages.
        let need = msgs.len() * MSG_LEN;
        if mb.len < need {
            return -12;
        }
        for (i, msg) in msgs.iter().enumerate() {
            let enc = msg.encode();
            unsafe {
                core::ptr::copy_nonoverlapping(enc.as_ptr(), mb.virt.add(i * MSG_LEN), MSG_LEN);
            }
        }
        unsafe { self.hal.dma_sync_for_device(&mb) };
        let mut heads = [0u16; MAX_BATCH];
        let mut posted = 0usize;
        for (i, _) in msgs.iter().enumerate() {
            let Some(head) = self.q.as_mut().and_then(|q| q.alloc_desc()) else { break };
            let Some(q) = self.q.as_mut() else { break };
            q.set_desc(head, mb.dma + (i * MSG_LEN) as u64, MSG_LEN as u32, 0, u16::MAX);
            heads[i] = head;
            posted += 1;
        }
        if posted == 0 {
            return -16;
        }
        // Publish all descriptors, then a single notify.
        if let Some(q) = self.q.as_mut() {
            unsafe {
                for h in heads.iter().take(posted) {
                    q.publish(&self.hal, *h);
                }
            }
        }
        if let Some(t) = transport(&self.hal, &self.cfg) {
            t.notify(0);
        }
        let mut done = 0usize;
        let mut spins = 0u32;
        while done < posted {
            if let Some((id, _)) = self.q.as_mut().and_then(|q| q.pop_used(&self.hal)) {
                if let Some(q) = self.q.as_mut() {
                    q.free_chain(id as u16);
                }
                done += 1;
                continue;
            }
            spins += 1;
            if spins > 5_000_000 {
                return -5;
            }
            self.hal.delay_us(50);
        }
        self.notify_count = self.notify_count.wrapping_add(posted as u32);
        if posted == msgs.len() { 0 } else { -16 }
    }
}

fn with_dev<R>(f: impl FnOnce(&mut ShmemState) -> R) -> Option<R> {
    unsafe {
        let ptr = core::ptr::addr_of_mut!(SHMEM);
        (*ptr).as_mut().map(f)
    }
}

unsafe fn init_with(hal: *const crate::hal::HalTable, cfg: ShmemTransportCfg) -> i32 {
    if hal.is_null() || IN_USE.swap(true, Ordering::SeqCst) {
        return -1;
    }
    let mut st = ShmemState {
        hal: HalPtr(hal),
        cfg,
        q: None,
        negotiated: 0,
        base: 0,
        size: 0,
        msg_buf: None,
        notify_count: 0,
    };
    if !st.init() {
        IN_USE.store(false, Ordering::SeqCst);
        return -2;
    }
    SHMEM = Some(st);
    0
}

#[no_mangle]
pub unsafe extern "C" fn evio_shmem_init_pci(
    hal: *const crate::hal::HalTable,
    bars: *const BarMap,
) -> i32 {
    if bars.is_null() {
        return -1;
    }
    init_with(hal, ShmemTransportCfg::Pci { bars: *bars })
}

#[no_mangle]
pub unsafe extern "C" fn evio_shmem_init(hal: *const crate::hal::HalTable, base: usize) -> i32 {
    init_with(hal, ShmemTransportCfg::Mmio { base })
}

#[no_mangle]
pub unsafe extern "C" fn evio_shmem_features() -> u64 {
    with_dev(|d| d.negotiated).unwrap_or(0)
}

/// C ABI: expose a guest mapping of the shared window (`virt`, `size` bytes at
/// the device's `base` GPA) as the core's preferred DMA region. Call it after
/// mapping the window; it may be called before or after `evio_shmem_init*`.
/// Returns 0 on success, -22 when the mapping or device window is invalid.
#[no_mangle]
pub unsafe extern "C" fn evio_shmem_use_as_dma(virt: *mut u8, len: usize) -> i32 {
    if virt.is_null() || len == 0 {
        return -22;
    }
    DMA_VIRT.store(virt as usize, Ordering::Release);
    let dev = with_dev(|d| (d.base, d.size)).unwrap_or((0, 0));
    if dev.0 != 0 && dev.1 != 0 {
        let n = core::cmp::min(len as u64, dev.1) as usize;
        crate::dma_pool::register_shared_region(virt, dev.0, n)
    } else {
        0
    }
}

#[no_mangle]
pub unsafe extern "C" fn evio_shmem_base() -> u64 {
    with_dev(|d| d.base).unwrap_or(0)
}

#[no_mangle]
pub unsafe extern "C" fn evio_shmem_size() -> u64 {
    with_dev(|d| d.size).unwrap_or(0)
}

/// C ABI: submit a NOTIFY doorbell for `[offset, offset+len)` inside the window.
#[no_mangle]
pub unsafe extern "C" fn evio_shmem_notify(offset: u64, len: u64) -> i32 {
    with_dev(|d| d.submit(&ShmemMsg { op: OP_NOTIFY, flags: 0, offset, len })).unwrap_or(-1)
}

/// C ABI: submit up to `MAX_BATCH` doorbell messages in one batch (one queue notify).
/// `ops`/`offsets`/`lens` are arrays of `count` entries. Returns 0 on success.
#[no_mangle]
pub unsafe extern "C" fn evio_shmem_notify_batch(
    ops: *const u32,
    offsets: *const u64,
    lens: *const u64,
    count: usize,
) -> i32 {
    if ops.is_null() || offsets.is_null() || lens.is_null() || count == 0 || count > MAX_BATCH {
        return -22;
    }
    let mut msgs = [ShmemMsg { op: 0, flags: 0, offset: 0, len: 0 }; MAX_BATCH];
    for i in 0..count {
        msgs[i] = ShmemMsg {
            op: *ops.add(i),
            flags: 0,
            offset: *offsets.add(i),
            len: *lens.add(i),
        };
    }
    with_dev(|d| d.submit_batch(&msgs[..count])).unwrap_or(-1)
}

/// C ABI: ask the host to sync a file-backed window.
#[no_mangle]
pub unsafe extern "C" fn evio_shmem_sync() -> i32 {
    with_dev(|d| d.submit(&ShmemMsg { op: OP_SYNC, flags: 0, offset: 0, len: d.size })).unwrap_or(-1)
}

#[no_mangle]
pub unsafe extern "C" fn evio_shmem_shutdown() {
    DMA_VIRT.store(0, Ordering::Release);
    crate::dma_pool::unregister_shared_region();
    if let Some(d) = SHMEM.take() {
        if let Some(t) = transport(&d.hal, &d.cfg) {
            t.reset();
        }
        if let Some(q) = d.q {
            d.hal.dma_free(*q.buffer());
        }
        if let Some(b) = d.msg_buf {
            d.hal.dma_free(b);
        }
    }
    IN_USE.store(false, Ordering::SeqCst);
}

/// C ABI: initialise/attach the frozen v1 window header in a guest-mapped window buffer.
/// Returns 0 on success, negative errno otherwise.
#[no_mangle]
pub unsafe extern "C" fn evio_shmem_win_init(
    buf: *mut u8,
    len: usize,
    ring_entries: u32,
    max_chunk: u32,
    file_backed: i32,
) -> i32 {
    if buf.is_null() || len < crate::evio_shmem::HDR_LEN {
        return crate::evio_shmem::E_INVAL;
    }
    let slice = core::slice::from_raw_parts_mut(buf, len);
    match crate::evio_shmem::window_init(slice, ring_entries, max_chunk, file_backed != 0) {
        Ok(_) => 0,
        Err(e) => e,
    }
}

/// C ABI: produce one guest->host descriptor (payload already written at data_off + off).
/// Returns the sequence number (>=0) or negative errno.
#[no_mangle]
pub unsafe extern "C" fn evio_shmem_win_produce_g2h(
    buf: *mut u8,
    len: usize,
    off: u64,
    plen: u32,
    kind: u32,
    flags: u32,
) -> i32 {
    if buf.is_null() {
        return crate::evio_shmem::E_INVAL;
    }
    let slice = core::slice::from_raw_parts_mut(buf, len);
    match crate::evio_shmem::window_produce_g2h(slice, off, plen, kind, flags) {
        Ok(seq) => seq as i32,
        Err(e) => e,
    }
}

/// C ABI: consume one host->guest descriptor. Returns 1 if a descriptor was consumed (fields
/// filled in), 0 if the ring is empty, or a negative errno.
#[no_mangle]
pub unsafe extern "C" fn evio_shmem_win_consume_h2g(
    buf: *mut u8,
    len: usize,
    off: *mut u64,
    plen: *mut u32,
    kind: *mut u32,
    seq: *mut u32,
    status: *mut i32,
) -> i32 {
    if buf.is_null() {
        return crate::evio_shmem::E_INVAL;
    }
    let slice = core::slice::from_raw_parts_mut(buf, len);
    let mut out = [crate::evio_shmem::WindowDesc::default(); 1];
    let n = crate::evio_shmem::window_consume_h2g(slice, 1, &mut out);
    if n == 0 {
        return 0;
    }
    if !off.is_null() { *off = out[0].off; }
    if !plen.is_null() { *plen = out[0].len; }
    if !kind.is_null() { *kind = out[0].kind; }
    if !seq.is_null() { *seq = out[0].seq; }
    if !status.is_null() { *status = out[0].status; }
    1
}

/// C ABI: update one direction credit (g2h != 0 for guest->host).
#[no_mangle]
pub unsafe extern "C" fn evio_shmem_win_add_credit(
    buf: *mut u8,
    len: usize,
    g2h: i32,
    delta: u32,
) -> i32 {
    if buf.is_null() {
        return crate::evio_shmem::E_INVAL;
    }
    let slice = core::slice::from_raw_parts_mut(buf, len);
    match crate::evio_shmem::window_add_credit(slice, g2h != 0, delta) {
        Ok(()) => 0,
        Err(e) => e,
    }
}
