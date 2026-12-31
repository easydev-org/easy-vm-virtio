//! virtio-rng device driver with a C ABI for shims.
//!
//! Brings up a virtio-rng device (PCI modern or MMIO), negotiates features, and provides a
//! synchronous (polled) `virtio_rng_read()` over queue 0 as well as a parallel async API:
//! `RNG_POOL` device-writable buffers can be posted to the queue at once, so a caller can
//! issue several requests before reaping any completion (no single-in-flight serialisation).
//! Multiple instances (`*_inst`) let one shim server drive several rng functions.

use crate::features::*;
use crate::hal::{DmaBuf, Hal};
use crate::pci::{BarMap, VirtioPci};
use crate::queue::{SplitQueue, DESC_F_WRITE};
use crate::rng::MAX_REQUEST;
use crate::serial_dev::HalPtr;
use crate::transport::DevTransport;
use core::sync::atomic::{AtomicBool, AtomicU32, Ordering};

/// Number of concurrently posted random-request buffers per instance.
pub const RNG_POOL: usize = 16;
/// Maximum number of rng device instances.
pub const MAX_RNG_INSTANCES: usize = 4;

/// Where the virtio-rng device lives.
#[derive(Clone, Copy)]
pub enum RngTransportCfg {
    Mmio { base: usize },
    Pci { bars: BarMap },
}

struct RngState {
    hal: HalPtr,
    cfg: RngTransportCfg,
    notify_addr: [usize; 4],
    use_cached_notify: bool,
    queue: Option<SplitQueue>,
    event_idx: bool,
    negotiated: u64,
    /// Pool of device-writable request buffers.
    bufs: [Option<DmaBuf>; RNG_POOL],
    /// Descriptor head currently posted for slot i, or u16::MAX when the slot is free.
    descs: [u16; RNG_POOL],
    /// Last completion length for slot i (valid after poll/reap).
    lens: [u32; RNG_POOL],
    /// Number of live completions not yet consumed by `poll`.
    ready: u32,
}

static mut RNGS: [Option<RngState>; MAX_RNG_INSTANCES] = [None, None, None, None];
static RNG_USED: AtomicU32 = AtomicU32::new(0);

fn transport<'a>(hal: &'a HalPtr, cfg: &RngTransportCfg) -> Option<DevTransport<'a>> {
    match *cfg {
        RngTransportCfg::Mmio { base } => {
            Some(DevTransport::Mmio(unsafe { crate::mmio::Mmio::probe(hal, base) }?))
        }
        RngTransportCfg::Pci { bars } => {
            Some(DevTransport::Pci(unsafe { VirtioPci::probe(hal, bars) }?))
        }
    }
}

impl RngState {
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
        let wanted = VERSION_1 | RING_INDIRECT_DESC | RING_EVENT_IDX | EVIO_ALL;
        let negotiated = {
            let t = match transport(&self.hal, &self.cfg) {
                Some(t) => t,
                None => return false,
            };
            if t.device_id() != crate::device_id::RNG {
                return false;
            }
            match t.init(wanted) {
                Some(f) => f,
                None => return false,
            }
        };
        self.negotiated = negotiated;
        self.event_idx = negotiated & RING_EVENT_IDX != 0;
        let event_idx = self.event_idx;
        let (q, _) = {
            let t = match transport(&self.hal, &self.cfg) {
                Some(t) => t,
                None => return false,
            };
            match t.setup_queue(0, 64, event_idx, &self.hal) {
                Some(v) => v,
                None => return false,
            }
        };
        self.queue = Some(q);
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
        for i in 0..RNG_POOL {
            self.descs[i] = u16::MAX;
            self.lens[i] = 0;
            let Some(buf) = (unsafe { self.hal.dma_alloc(MAX_REQUEST, 16) }) else {
                return false;
            };
            self.bufs[i] = Some(buf);
        }
        self.ready = 0;
        if let Some(t) = transport(&self.hal, &self.cfg) {
            t.driver_ok();
        }
        true
    }

    /// Non-blocking submit: post one request on a free pool slot. Returns the slot id
    /// (0..RNG_POOL-1) or negative errno (-16 when the pool is full). Completion is reaped by
    /// `poll()` (or a later `read()`).
    fn submit(&mut self) -> i32 {
        let Some(q) = self.queue.as_mut() else { return -19 };
        let mut slot = None;
        for i in 0..RNG_POOL {
            if self.descs[i] == u16::MAX {
                slot = Some(i);
                break;
            }
        }
        let Some(i) = slot else { return -16; };
        let Some(b) = self.bufs[i] else { return -19 };
        let Some(head) = q.alloc_desc() else { return -16; };
        q.set_desc(head, b.dma, MAX_REQUEST as u32, DESC_F_WRITE, u16::MAX);
        unsafe { q.publish(&self.hal, head) };
        self.descs[i] = head;
        self.ring(0);
        i as i32
    }

    /// Reap all completed descriptors into `ready` (non-blocking). Returns completions reaped.
    fn reap(&mut self) -> i32 {
        let mut n = 0;
        loop {
            let got = self.queue.as_mut().and_then(|q| q.pop_used(&self.hal));
            let Some((id, len)) = got else { break };
            let head = id as u16;
            if let Some(q) = self.queue.as_mut() {
                q.free_chain(head);
            }
            for i in 0..RNG_POOL {
                if self.descs[i] == head {
                    if let Some(b) = self.bufs[i] {
                        unsafe { self.hal.dma_sync_for_cpu(&b) };
                    }
                    self.descs[i] = u16::MAX;
                    self.lens[i] = len;
                    self.ready = self.ready.saturating_add(1);
                    n += 1;
                    break;
                }
            }
        }
        n
    }

    /// Copy up to `out.len()` random bytes from a completed slot into `out`. Reaps first.
    /// Returns bytes copied, 0 when none ready, or negative errno.
    fn poll(&mut self, out: &mut [u8]) -> i32 {
        self.reap();
        for i in 0..RNG_POOL {
            if self.descs[i] == u16::MAX && self.lens[i] != 0 {
                let len = self.lens[i] as usize;
                self.lens[i] = 0;
                if self.ready > 0 {
                    self.ready -= 1;
                }
                let Some(b) = self.bufs[i] else { return -19 };
                let n = len.min(MAX_REQUEST).min(out.len());
                if n > 0 {
                    unsafe { core::ptr::copy_nonoverlapping(b.virt, out.as_mut_ptr(), n) };
                }
                return n as i32;
            }
        }
        0
    }

    /// Number of in-flight (submitted, not yet reaped) requests.
    fn inflight(&self) -> i32 {
        self.descs.iter().filter(|d| **d != u16::MAX).count() as i32
    }

    /// Submit up to the whole pool without ringing the doorbell (caller rings once).
    fn fill_pool(&mut self, max: usize) -> usize {
        let mut n = 0usize;
        while n < max {
            let mut slot = None;
            for i in 0..RNG_POOL {
                if self.descs[i] == u16::MAX && self.lens[i] == 0 { slot = Some(i); break; }
            }
            let Some(i) = slot else { break; };
            let Some(b) = self.bufs[i] else { break; };
            let Some(head) = self.queue.as_mut().and_then(|q| q.alloc_desc()) else { break };
            if let Some(q) = self.queue.as_mut() {
                q.set_desc(head, b.dma, MAX_REQUEST as u32, DESC_F_WRITE, u16::MAX);
                unsafe { q.publish(&self.hal, head) };
            }
            self.descs[i] = head;
            n += 1;
        }
        if n > 0 { self.ring(0); }
        n
    }

    fn read(&mut self, out: &mut [u8]) -> i32 {
        // Use any outstanding completion first, otherwise post a fresh request.
        self.reap();
        if self.ready > 0 {
            let n = self.poll(out);
            // Keep the pool topped up so the next read() finds a completed request
            // immediately (hwrng reads 32-byte chunks; a full pool hides the round trip).
            let _ = self.fill_pool(RNG_POOL);
            if n > 0 {
                return n;
            }
        }
        // Find a free slot (parallel requests may be in flight from `submit`).
        let mut slot = None;
        for i in 0..RNG_POOL {
            if self.descs[i] == u16::MAX && self.lens[i] == 0 {
                slot = Some(i);
                break;
            }
        }
        let Some(i) = slot else { return -16; };
        let Some(b) = self.bufs[i] else { return -19 };
        let Some(q) = self.queue.as_mut() else { return -19 };
        let Some(head) = q.alloc_desc() else { return -16 };
        q.set_desc(head, b.dma, MAX_REQUEST as u32, DESC_F_WRITE, u16::MAX);
        unsafe { q.publish(&self.hal, head) };
        self.ring(0);
        self.descs[i] = head;
        // Parallel prefill: park requests for the rest of the pool so subsequent reads
        // complete without another round trip.
        let _ = self.fill_pool(RNG_POOL - 1);

        let t_start = self.hal.now_us();
        let mut spins = 0u32;
        loop {
            if self.descs[i] == u16::MAX && self.lens[i] != 0 {
                // This slot completed (reap may have filled its lens).
                let len = self.lens[i] as usize;
                self.lens[i] = 0;
                if let Some(bb) = self.bufs[i] {
                    let n = len.min(MAX_REQUEST).min(out.len());
                    if n > 0 {
                        unsafe { core::ptr::copy_nonoverlapping(bb.virt, out.as_mut_ptr(), n) };
                    }
                    return n as i32;
                }
                return -19;
            }
            // Also reap any other slots that completed meanwhile.
            if self.descs[i] != u16::MAX {
                let _ = self.reap();
                if self.descs[i] == u16::MAX {
                    continue;
                }
            }
            spins += 1;
            if spins > 5_000_000 || self.hal.now_us().saturating_sub(t_start) > 3_000_000 {
                return -5; // EIO timeout
            }
            if spins > 2000 {
                self.hal.delay_us(50);
            } else {
                core::hint::spin_loop();
            }
        }
    }
}

fn with_dev<R>(inst: i32, f: impl FnOnce(&mut RngState) -> R) -> Option<R> {
    unsafe {
        if inst < 0 || (inst as usize) >= MAX_RNG_INSTANCES {
            return None;
        }
        let ptr = core::ptr::addr_of_mut!(RNGS);
        (*ptr)[inst as usize].as_mut().map(f)
    }
}

/// Allocate an instance slot (0..MAX_RNG_INSTANCES-1) or negative when full.
fn alloc_inst() -> i32 {
    for i in 0..MAX_RNG_INSTANCES {
        let bit = 1u32 << i;
        if RNG_USED.fetch_or(bit, Ordering::SeqCst) & bit == 0 {
            return i as i32;
        }
    }
    -1
}

fn free_inst(inst: i32) {
    if inst >= 0 && (inst as usize) < MAX_RNG_INSTANCES {
        RNG_USED.fetch_and(!(1u32 << inst), Ordering::SeqCst);
    }
}

/// C ABI: allocate an instance handle (0..MAX_RNG_INSTANCES-1) or negative when full.
#[no_mangle]
pub unsafe extern "C" fn virtio_rng_alloc_inst() -> i32 {
    alloc_inst()
}

/// C ABI: release an instance handle without touching the device.
#[no_mangle]
pub unsafe extern "C" fn virtio_rng_free_inst(inst: i32) {
    if inst >= 0 && (inst as usize) < MAX_RNG_INSTANCES {
        let arr = &mut *core::ptr::addr_of_mut!(RNGS);
        arr[inst as usize] = None;
    }
    free_inst(inst);
}

unsafe fn init_inst_with(inst: i32, hal: *const crate::hal::HalTable, cfg: RngTransportCfg) -> i32 {
    if hal.is_null() || inst < 0 || (inst as usize) >= MAX_RNG_INSTANCES {
        return -1;
    }
    let mut st = RngState {
        hal: HalPtr(hal),
        cfg,
        notify_addr: [0; 4],
        use_cached_notify: false,
        queue: None,
        event_idx: false,
        negotiated: 0,
        bufs: [None; RNG_POOL],
        descs: [u16::MAX; RNG_POOL],
        lens: [0; RNG_POOL],
        ready: 0,
    };
    if !st.init() {
        return -2;
    }
    let arr = &mut *core::ptr::addr_of_mut!(RNGS);
    arr[inst as usize] = Some(st);
    0
}

/// C ABI: initialise a virtio-rng PCI modern device on instance `inst`. Returns 0 or negative.
#[no_mangle]
pub unsafe extern "C" fn virtio_rng_init_pci_inst(
    inst: i32,
    hal: *const crate::hal::HalTable,
    bars: *const BarMap,
) -> i32 {
    if bars.is_null() {
        return -1;
    }
    init_inst_with(inst, hal, RngTransportCfg::Pci { bars: *bars })
}

/// C ABI: initialise a virtio-rng MMIO device at `base` on instance `inst`.
#[no_mangle]
pub unsafe extern "C" fn virtio_rng_init_mmio_inst(
    inst: i32,
    hal: *const crate::hal::HalTable,
    base: usize,
) -> i32 {
    init_inst_with(inst, hal, RngTransportCfg::Mmio { base })
}

/// C ABI: initialise a virtio-rng PCI modern device on the default instance 0.
/// Returns 0 on success, negative on error (legacy single-instance contract).
/// C ABI: initialise a virtio-rng MMIO device at `base` on the default instance 0.
/// C ABI: block-fill `buf[..len]` with random bytes on `inst`. Returns bytes filled or negative.
#[no_mangle]
pub unsafe extern "C" fn virtio_rng_read_inst(inst: i32, buf: *mut u8, len: usize) -> i32 {
    if buf.is_null() || len == 0 {
        return -1;
    }
    let out = core::slice::from_raw_parts_mut(buf, len);
    let mut done = 0usize;
    while done < len {
        let n = (len - done).min(MAX_REQUEST);
        let rc = with_dev(inst, |d| d.read(&mut out[done..done + n])).unwrap_or(-1);
        if rc < 0 {
            return if done > 0 { done as i32 } else { rc };
        }
        if rc == 0 {
            break;
        }
        done += rc as usize;
    }
    done as i32
}

/// C ABI: block-fill `buf[..len]` on instance 0 (legacy single-instance callers).
/// C ABI: non-blocking submit on `inst`; returns the slot id (0..RNG_POOL-1) or negative (-16
/// full). Post up to RNG_POOL requests before calling `virtio_rng_poll_inst`.
#[no_mangle]
pub unsafe extern "C" fn virtio_rng_submit_inst(inst: i32) -> i32 {
    with_dev(inst, |d| d.submit()).unwrap_or(-1)
}

/// C ABI: non-blocking: copy one completed random block into `buf` on `inst`; returns bytes
/// copied, 0 when none ready.
#[no_mangle]
pub unsafe extern "C" fn virtio_rng_poll_inst(inst: i32, buf: *mut u8, len: usize) -> i32 {
    if buf.is_null() || len == 0 {
        return -1;
    }
    let out = core::slice::from_raw_parts_mut(buf, len);
    with_dev(inst, |d| d.poll(out)).unwrap_or(-1)
}

/// C ABI: number of in-flight requests on `inst`.
#[no_mangle]
pub unsafe extern "C" fn virtio_rng_inflight_inst(inst: i32) -> i32 {
    with_dev(inst, |d| d.inflight()).unwrap_or(-1)
}

/// C ABI: submit/poll/inflight on instance 0.
/// C ABI: negotiated feature bits (low 64) on `inst`.
#[no_mangle]
pub unsafe extern "C" fn virtio_rng_features_inst(inst: i32) -> u64 {
    with_dev(inst, |d| d.negotiated).unwrap_or(0)
}

/// C ABI: tear down instance `inst`.
#[no_mangle]
pub unsafe extern "C" fn virtio_rng_shutdown_inst(inst: i32) {
    if inst < 0 || (inst as usize) >= MAX_RNG_INSTANCES {
        return;
    }
    let arr = &mut *core::ptr::addr_of_mut!(RNGS);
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
    free_inst(inst);
}

/// C ABI: tear down instance 0 (legacy).
/// C ABI: benchmark the virtio-rng device. Measures (a) synchronous byte stream, and
/// (b) parallel submit/poll using the RNG_POOL (up to 16 requests in flight). Prints one
/// `EVBENCH rng ...` line via the HAL log and returns 0.
#[no_mangle]
pub unsafe extern "C" fn virtio_rng_bench(
    hal: *const crate::hal::HalTable,
    bars: *const crate::pci::BarMap,
) -> i32 {
    if hal.is_null() || bars.is_null() {
        return -1;
    }
    let h = &*hal;
    let rc = virtio_rng_init_pci_inst(0, hal, bars);
    if rc != 0 {
        let mut lb = crate::bench::LineBuf::new("rng");
        lb.kv_i64("init", rc as i64);
        lb.kv_i64("pass", 0);
        lb.flush(h);
        return 0;
    }
    let n_sync: usize = 32;
    let mut buf = [0u8; MAX_REQUEST];
    let t0 = crate::bench::now_us(h);
    let mut got_sync = 0u64;
    for _ in 0..n_sync {
        let n = virtio_rng_read_inst(0, buf.as_mut_ptr(), MAX_REQUEST);
        if n > 0 {
            got_sync += n as u64;
        } else if n < 0 {
            break;
        }
        if crate::bench::now_us(h).saturating_sub(t0) > 1_000_000 {
            break;
        }
    }
    let dt_sync = crate::bench::now_us(h).saturating_sub(t0);

    // Parallel: keep RNG_POOL requests in flight and reap as they complete.
    let rounds: usize = 4;
    let t1 = crate::bench::now_us(h);
    let mut got_par = 0u64;
    let mut submitted = 0usize;
    let mut polled = 0usize;
    let mut spins = 0u32;
    while polled < rounds * RNG_POOL {
        while submitted < rounds * RNG_POOL && virtio_rng_submit_inst(0) >= 0 {
            submitted += 1;
        }
        let n = virtio_rng_poll_inst(0, buf.as_mut_ptr(), MAX_REQUEST);
        if n > 0 {
            got_par += n as u64;
            polled += 1;
            spins = 0;
            continue;
        }
        spins += 1;
        if spins > 20_000_000 || crate::bench::now_us(h).saturating_sub(t1) > 300_000 {
            break;
        }
    }
    let dt_par = crate::bench::now_us(h).saturating_sub(t1);

    let mut lb = crate::bench::LineBuf::new("rng");
    lb.kv_u64("sync_bytes", got_sync);
    lb.kv_u64("sync_us", dt_sync);
    lb.kv_u64("sync_bps", if dt_sync > 0 { got_sync.saturating_mul(1_000_000) / dt_sync } else { 0 });
    lb.kv_u64("sync_kib_s", if dt_sync > 0 { got_sync.saturating_mul(1_000_000) / dt_sync / 1024 } else { 0 });
    lb.kv_u64("par_bytes", got_par);
    lb.kv_u64("par_us", dt_par);
    lb.kv_u64("par_bps", if dt_par > 0 { got_par.saturating_mul(1_000_000) / dt_par } else { 0 });
    lb.kv_u64("par_kib_s", if dt_par > 0 { got_par.saturating_mul(1_000_000) / dt_par / 1024 } else { 0 });
    lb.kv_u64("par_ops", polled as u64);
    lb.kv_u64("par_ops_s", crate::bench::ops_per_s(polled as u64, dt_par));
    lb.kv_u64("inflight_max", RNG_POOL as u64);
    lb.kv_i64("pass", (got_sync == (n_sync * MAX_REQUEST) as u64 && polled > 0) as i64);
    lb.flush(h);
    virtio_rng_shutdown_inst(0);
    0
}

#[cfg(test)]
mod tests {
    #[test]
    fn rng_abi_links() {
        // Host unit tests only check the protocol helpers; the device needs QEMU.
        assert_eq!(super::MAX_REQUEST, 64);
        assert!(super::RNG_POOL >= 8);
    }
}
