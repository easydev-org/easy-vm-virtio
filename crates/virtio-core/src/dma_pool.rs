//! Unified DMA buffer pool, shared by every OS shim.
//!
//! The platform `HalTable::dma_alloc` / `dma_free` callbacks are the "raw" contiguous-memory
//! allocator for one OS (per-call kernel APIs: `dma_alloc_attrs`, `contigmalloc`,
//! `create_area`, `MmAllocateContiguousMemory`, `IOBufferMemoryDescriptor`,
//! `memory_fd(phys_contiguous)`, or a pre-mapped region bump on illumos / the BSDs).
//!
//! The virtio drivers allocate a ~4 KiB receive buffer for every request and free it on the
//! next poll, so on platforms whose raw allocator never reclaims memory (a pre-mapped region)
//! the device would run dry after ~250 replies.  This pool sits between the drivers and the
//! raw callbacks on every OS: it requests whole chunks (64 KiB) from the platform, carves
//! aligned buffers out of them, and returns freed buffers to a coalescing free list so they
//! are reused.  Chunks are released back to the platform only on [`reset`] (driver detach or
//! shutdown).
//!
//! # Shared DMA region (evio-shmem)
//!
//! When an evio-shmem window is present the guest can expose it to the core via
//! [`register_shared_region`] (C ABI [`virtio_dma_shared_register`]).  The window is a
//! contiguous guest-RAM range that the host also maps (and that is already pinned for the
//! device), so DMA buffers carved from it need no per-OS `contigmalloc` and no extra pages:
//! the pool prefers the shared region for every allocation and falls back to the platform
//! allocator otherwise.  Returned shared buffers simply go back to the pool's free list
//! (the region itself is never released by [`reset`]).

use crate::hal::{DmaBuf, HalTable};
use core::ptr;

const MAX_CHUNKS: usize = 32;
const MAX_FREE: usize = 128;
/// Minimum chunk requested from the platform (keeps small allocations from fragmenting).
const CHUNK_MIN: usize = 64 * 1024;
const PAGE: usize = 4096;
/// Free-list chunk tag for blocks carved from the shared DMA region.
const SHARED_CHUNK: u16 = u16::MAX;

#[derive(Clone, Copy)]
struct Chunk {
    virt: usize,
    dma: u64,
    len: usize,
    /// HAL that allocated this chunk; chunks are always released through it, so
    /// several devices with different `HalTable::ctx` values can share the pool.
    hal: HalTable,
}

#[derive(Clone, Copy, Default)]
struct FreeBlk {
    chunk: u16,
    off: usize,
    len: usize,
}

/// One externally supplied shared DMA region (e.g. the evio-shmem window).
struct SharedRegion {
    virt: usize,
    dma: u64,
    len: usize,
    /// Bytes handed out so far (bump cursor). Buffers returned to the pool are
    /// reused from `free` before the cursor advances.
    used: usize,
}

struct Pool {
    hal: HalTable,
    ready: bool,
    chunks: [Chunk; MAX_CHUNKS],
    nchunks: usize,
    free: [FreeBlk; MAX_FREE],
    nfree: usize,
    shared: Option<SharedRegion>,
}

const ZERO_HAL: HalTable = HalTable {
    ctx: core::ptr::null_mut(),
    mmio_read8: dummy_mmio_read8,
    mmio_write8: dummy_mmio_write8,
    mmio_read16: dummy_mmio_read16,
    mmio_write16: dummy_mmio_write16,
    mmio_read32: dummy_mmio_read32,
    mmio_write32: dummy_mmio_write32,
    pci_read_config: dummy_pci_read,
    pci_write_config: dummy_pci_write,
    dma_alloc: dummy_dma_alloc,
    dma_free: dummy_dma_free,
    dma_sync_for_device: dummy_dma_free,
    dma_sync_for_cpu: dummy_dma_free,
    now_us: dummy_now,
    delay_us: dummy_delay,
    page_size: dummy_page_size,
    log: dummy_log,
};
const ZERO_CHUNK: Chunk = Chunk { virt: 0, dma: 0, len: 0, hal: ZERO_HAL };

static mut POOL: Pool = Pool {
    hal: ZERO_HAL,
    ready: false,
    chunks: [ZERO_CHUNK; MAX_CHUNKS],
    nchunks: 0,
    free: [FreeBlk { chunk: 0, off: 0, len: 0 }; MAX_FREE],
    nfree: 0,
    shared: None,
};

unsafe extern "C" fn dummy_mmio_read8(_c: *mut core::ffi::c_void, _a: usize) -> u8 { 0 }
unsafe extern "C" fn dummy_mmio_write8(_c: *mut core::ffi::c_void, _a: usize, _v: u8) {}
unsafe extern "C" fn dummy_mmio_read16(_c: *mut core::ffi::c_void, _a: usize) -> u16 { 0 }
unsafe extern "C" fn dummy_mmio_write16(_c: *mut core::ffi::c_void, _a: usize, _v: u16) {}
unsafe extern "C" fn dummy_mmio_read32(_c: *mut core::ffi::c_void, _a: usize) -> u32 { 0 }
unsafe extern "C" fn dummy_mmio_write32(_c: *mut core::ffi::c_void, _a: usize, _v: u32) {}
unsafe extern "C" fn dummy_pci_read(_c: *mut core::ffi::c_void, _o: u16, _l: u8) -> u32 { 0 }
unsafe extern "C" fn dummy_pci_write(_c: *mut core::ffi::c_void, _o: u16, _l: u8, _v: u32) {}
unsafe extern "C" fn dummy_dma_alloc(_c: *mut core::ffi::c_void, _len: usize, _a: usize, out: *mut DmaBuf) -> bool {
    *out = DmaBuf { virt: core::ptr::null_mut(), dma: 0, len: 0 };
    false
}
unsafe extern "C" fn dummy_dma_free(_c: *mut core::ffi::c_void, _b: *const DmaBuf) {}
extern "C" fn dummy_now(_c: *mut core::ffi::c_void) -> u64 { 0 }
extern "C" fn dummy_delay(_c: *mut core::ffi::c_void, _u: u32) {}
extern "C" fn dummy_page_size(_c: *mut core::ffi::c_void) -> usize { 4096 }
extern "C" fn dummy_log(_c: *mut core::ffi::c_void, _l: u8, _m: *const u8, _n: usize) {}

fn align_up(v: usize, a: usize) -> usize {
    (v + a - 1) & !(a - 1)
}

impl Pool {
    fn insert_free(&mut self, b: FreeBlk) {
        if b.len == 0 || self.nfree >= MAX_FREE {
            return;
        }
        // keep the free list sorted by (chunk, off)
        let mut at = self.nfree;
        while at > 0 {
            let p = self.free[at - 1];
            if p.chunk < b.chunk || (p.chunk == b.chunk && p.off <= b.off) {
                break;
            }
            self.free[at] = p;
            at -= 1;
        }
        self.free[at] = b;
        self.nfree += 1;
    }

    fn merge_free(&mut self) {
        let mut out = 0usize;
        for i in 0..self.nfree {
            let b = self.free[i];
            if out > 0 {
                let p = self.free[out - 1];
                if p.chunk == b.chunk && p.off + p.len == b.off {
                    self.free[out - 1].len += b.len;
                    continue;
                }
            }
            self.free[out] = b;
            out += 1;
        }
        self.nfree = out;
    }

    fn find_free(&mut self, len: usize, align: usize) -> Option<DmaBuf> {
        for i in 0..self.nfree {
            let b = self.free[i];
            // Shared-region free blocks are served by `alloc_shared`, not the
            // chunk table (they have no platform Chunk index).
            if b.chunk as usize == SHARED_CHUNK as usize { continue; }
            let c = self.chunks[b.chunk as usize];
            let start = align_up(c.virt + b.off, align) - c.virt;
            if start >= b.off && start + len <= b.off + b.len {
                self.free[i] = self.free[self.nfree - 1];
                self.nfree -= 1;
                let end = start + len;
                let b_end = b.off + b.len;
                if start > b.off {
                    self.insert_free(FreeBlk { chunk: b.chunk, off: b.off, len: start - b.off });
                }
                if end < b_end {
                    self.insert_free(FreeBlk { chunk: b.chunk, off: end, len: b_end - end });
                }
                return Some(DmaBuf {
                    virt: (c.virt + start) as *mut u8,
                    dma: c.dma + start as u64,
                    len,
                });
            }
        }
        None
    }

    unsafe fn add_chunk(&mut self, hal: &HalTable, len: usize, align: usize) -> bool {
        if self.nchunks >= MAX_CHUNKS {
            return false;
        }
        let mut raw = DmaBuf { virt: ptr::null_mut(), dma: 0, len: 0 };
        if !(hal.dma_alloc)(hal.ctx, len, align, &mut raw) {
            return false;
        }
        if raw.virt.is_null() || raw.len < len {
            return false;
        }
        let idx = self.nchunks;
        self.chunks[idx] = Chunk { virt: raw.virt as usize, dma: raw.dma, len: raw.len, hal: *hal };
        self.nchunks += 1;
        self.insert_free(FreeBlk { chunk: idx as u16, off: 0, len: raw.len });
        self.merge_free();
        true
    }

    /// Carve `len` bytes (aligned to `align`) from the shared region, if one is
    /// registered and has room. A bump cursor + reuse of freed shared buffers
    /// (their free entries are in `self.free` keyed to `SHARED_CHUNK`).
    fn alloc_shared(&mut self, len: usize, align: usize) -> Option<DmaBuf> {
        let (base, dma_base, rlen, used) = match self.shared.as_ref() {
            Some(r) => (r.virt, r.dma, r.len, r.used),
            None => return None,
        };
        if rlen == 0 || len == 0 || len > rlen {
            return None;
        }
        // 1) reuse a free block that lies inside the shared region
        for i in 0..self.nfree {
            let b = self.free[i];
            if b.chunk as usize != SHARED_CHUNK as usize {
                continue;
            }
            let cur = base + b.off;
            let start = (cur + align - 1) & !(align - 1);
            let off = start - base;
            if start >= cur && off + len <= b.off + b.len {
                self.free[i] = self.free[self.nfree - 1];
                self.nfree -= 1;
                let end = off + len;
                let b_end = b.off + b.len;
                if off > b.off {
                    self.insert_free(FreeBlk { chunk: SHARED_CHUNK, off: b.off, len: off - b.off });
                }
                if end < b_end {
                    self.insert_free(FreeBlk { chunk: SHARED_CHUNK, off: end, len: b_end - end });
                }
                return Some(DmaBuf {
                    virt: (base + off) as *mut u8,
                    dma: dma_base + off as u64,
                    len,
                });
            }
        }
        // 2) bump the cursor
        let cur = base + used;
        let start = (cur + align - 1) & !(align - 1);
        let off = start - base;
        let end = off.checked_add(len)?;
        if end > rlen {
            return None;
        }
        if let Some(r) = self.shared.as_mut() {
            r.used = end;
        }
        Some(DmaBuf { virt: (base + off) as *mut u8, dma: dma_base + off as u64, len })
    }

    unsafe fn alloc(&mut self, hal: &HalTable, len: usize, align: usize) -> Option<DmaBuf> {
        if len == 0 {
            return None;
        }
        let align = if align < 64 { 64 } else { align };
        // The shared DMA region (evio-shmem window) is already contiguous,
        // host-visible and pinned: prefer it so no platform contigmalloc is
        // needed (and the host can read the buffers directly).
        if self.shared.is_some() {
            if let Some(b) = self.alloc_shared(len, align) {
                return Some(b);
            }
        }
        if let Some(b) = self.find_free(len, align) {
            return Some(b);
        }
        // request a whole chunk from the platform allocator, then carve from it
        let chunk_align = if align > PAGE { align } else { PAGE };
        let mut chunk_len = align_up(if len > CHUNK_MIN { len } else { CHUNK_MIN }, PAGE);
        loop {
            if self.add_chunk(hal, chunk_len, chunk_align) {
                break;
            }
            let min_len = align_up(len, PAGE);
            if chunk_len <= min_len {
                return None;
            }
            chunk_len = min_len;
        }
        self.find_free(len, align)
    }

    fn free(&mut self, b: DmaBuf) {
        if b.virt.is_null() || b.len == 0 {
            return;
        }
        let virt = b.virt as usize;
        let shared_range = self.shared.as_ref().map(|r| (r.virt, r.len));
        if let Some((svirt, slen)) = shared_range {
            if virt >= svirt && virt < svirt + slen {
                let off = virt - svirt;
                for f in 0..self.nfree {
                    if self.free[f].chunk as usize == SHARED_CHUNK as usize && self.free[f].off <= off
                        && off < self.free[f].off + self.free[f].len
                    {
                        return; // already free (double free guard)
                    }
                }
                self.insert_free(FreeBlk { chunk: SHARED_CHUNK, off, len: b.len });
                self.merge_free();
                return;
            }
        }
        let mut ci = None;
        for i in 0..self.nchunks {
            let c = self.chunks[i];
            if virt >= c.virt && virt < c.virt + c.len {
                ci = Some(i);
                break;
            }
        }
        let Some(i) = ci else { return };
        let off = virt - self.chunks[i].virt;
        for f in 0..self.nfree {
            if self.free[f].chunk as usize == i && self.free[f].off <= off
                && off < self.free[f].off + self.free[f].len
            {
                return; // already free (double free guard)
            }
        }
        self.insert_free(FreeBlk { chunk: i as u16, off, len: b.len });
        self.merge_free();
    }

    unsafe fn release_chunks(&mut self) {
        for i in 0..self.nchunks {
            let c = self.chunks[i];
            let raw = DmaBuf { virt: c.virt as *mut u8, dma: c.dma, len: c.len };
            (c.hal.dma_free)(c.hal.ctx, &raw);
        }
        self.nchunks = 0;
        self.nfree = 0;
    }
}

/// Get the global pool, ignoring which HAL is calling.
///
/// Several devices may be active at the same time and each one carries its own
/// `HalTable` (different `ctx`).  The pool must NOT release existing chunks when
/// another device's HAL shows up: those chunks belong to live virtqueues.  Chunks
/// record their allocating HAL and are released only via [`reset`] (or when the
/// pool is explicitly reset at driver shutdown).
/// (No large stack temporaries: kernel poll threads have small stacks.)
unsafe fn pool_with(hal: &HalTable) -> &'static mut Pool {
    let pp = ptr::addr_of_mut!(POOL);
    if !(*pp).ready {
        (*pp).hal = *hal;
        (*pp).nchunks = 0;
        (*pp).nfree = 0;
        (*pp).ready = true;
    }
    &mut *pp
}

/// Allocate a DMA buffer through the unified pool.
pub unsafe fn alloc(hal: &HalTable, len: usize, align: usize) -> Option<DmaBuf> {
    let p = pool_with(hal);
    p.alloc(hal, len, align)
}

/// Return a DMA buffer to the unified pool (reused by later allocations).
pub unsafe fn free(hal: &HalTable, buf: DmaBuf) {
    pool_with(hal).free(buf);
}

/// Register a pre-mapped contiguous DMA region (the evio-shmem shared window)
/// that the pool should prefer over platform allocations.
///
/// `virt` is the guest virtual address mapped to `dma` (guest-physical base)
/// with `len` bytes. Returns 0 on success, -22 for a null/short region.
pub fn register_shared_region(virt: *mut u8, dma: u64, len: usize) -> i32 {
    if virt.is_null() || len < PAGE {
        return -22;
    }
    unsafe {
        let p = ptr::addr_of_mut!(POOL);
        (*p).shared = Some(SharedRegion { virt: virt as usize, dma, len, used: 0 });
        // Drop free-list entries that pointed into an older shared region: they
        // are meaningless for the new one (the new region starts entirely free).
        let mut out = 0usize;
        for i in 0..(*p).nfree {
            if (*p).free[i].chunk as usize != SHARED_CHUNK as usize {
                (*p).free[out] = (*p).free[i];
                out += 1;
            }
        }
        (*p).nfree = out;
    }
    0
}

/// Clear the shared DMA region (evio-shmem shutdown / detach).
pub fn unregister_shared_region() {
    unsafe {
        let p = ptr::addr_of_mut!(POOL);
        (*p).shared = None;
        let mut out = 0usize;
        for i in 0..(*p).nfree {
            if (*p).free[i].chunk as usize != SHARED_CHUNK as usize {
                (*p).free[out] = (*p).free[i];
                out += 1;
            }
        }
        (*p).nfree = out;
    }
}

/// C ABI: register the evio-shmem window as the preferred DMA region.
#[no_mangle]
pub extern "C" fn virtio_dma_shared_register(virt: *mut u8, dma: u64, len: usize) -> i32 {
    register_shared_region(virt, dma, len)
}

/// C ABI: clear the shared DMA region.
#[no_mangle]
pub extern "C" fn virtio_dma_shared_unregister() {
    unregister_shared_region();
}

/// True when a shared DMA region is registered.
pub fn shared_region_active() -> bool {
    unsafe { (*ptr::addr_of_mut!(POOL)).shared.is_some() }
}

/// Release every chunk back to the platform allocator (driver detach / shutdown).
pub unsafe fn reset() {
    let p = ptr::addr_of_mut!(POOL);
    if (*p).ready {
        (*p).release_chunks();
    }
    (*p).shared = None;
}

/// C ABI: release all pooled chunks back to the platform allocator.
#[no_mangle]
pub unsafe extern "C" fn virtio_dma_pool_reset() {
    reset();
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::hal::DmaBuf as Buf;
    use core::ffi::c_void;

    static mut BUF: [u8; 1 << 20] = [0; 1 << 20];
    static mut NEXT: usize = 0;
    static mut FREES: usize = 0;

    unsafe extern "C" fn t_alloc(_c: *mut c_void, len: usize, align: usize, out: *mut Buf) -> bool {
        let a = if align < 64 { 64 } else { align };
        let base = ptr::addr_of_mut!(BUF) as usize;
        let at = (base + NEXT + a - 1) & !(a - 1);
        if at - base + len > (1 << 20) {
            return false;
        }
        NEXT = (at - base) + len;
        *out = Buf { virt: at as *mut u8, dma: at as u64, len };
        true
    }
    unsafe extern "C" fn t_free(_c: *mut c_void, _b: *const Buf) {
        FREES += 1;
    }
    unsafe extern "C" fn t_mm(_c: *mut c_void, _a: usize) -> u8 { 0 }
    unsafe extern "C" fn t_mw(_c: *mut c_void, _a: usize, _v: u8) {}
    unsafe extern "C" fn t_r16(_c: *mut c_void, _a: usize) -> u16 { 0 }
    unsafe extern "C" fn t_w16(_c: *mut c_void, _a: usize, _v: u16) {}
    unsafe extern "C" fn t_r32(_c: *mut c_void, _a: usize) -> u32 { 0 }
    unsafe extern "C" fn t_w32(_c: *mut c_void, _a: usize, _v: u32) {}
    unsafe extern "C" fn t_pc(_c: *mut c_void, _o: u16, _l: u8) -> u32 { 0 }
    unsafe extern "C" fn t_pw(_c: *mut c_void, _o: u16, _l: u8, _v: u32) {}
    extern "C" fn t_now(_c: *mut c_void) -> u64 { 0 }
    extern "C" fn t_delay(_c: *mut c_void, _u: u32) {}
    extern "C" fn t_ps(_c: *mut c_void) -> usize { 4096 }
    extern "C" fn t_log(_c: *mut c_void, _l: u8, _m: *const u8, _n: usize) {}

    fn hal() -> HalTable {
        HalTable {
            ctx: core::ptr::null_mut(),
            mmio_read8: t_mm, mmio_write8: t_mw,
            mmio_read16: t_r16, mmio_write16: t_w16,
            mmio_read32: t_r32, mmio_write32: t_w32,
            pci_read_config: t_pc, pci_write_config: t_pw,
            dma_alloc: t_alloc, dma_free: t_free,
            dma_sync_for_device: t_free, dma_sync_for_cpu: t_free,
            now_us: t_now, delay_us: t_delay, page_size: t_ps, log: t_log,
        }
    }

    #[test]
    fn multiple_hal_ctx_share_pool_without_release() {
        unsafe {
            reset();
            NEXT = 0;
            FREES = 0;
            let mut h1 = hal();
            let mut h2 = hal();
            let mut c1 = 0u32;
            let mut c2 = 0u32;
            h1.ctx = &mut c1 as *mut u32 as *mut core::ffi::c_void;
            h2.ctx = &mut c2 as *mut u32 as *mut core::ffi::c_void;
            let a = alloc(&h1, 4096, 4096).unwrap();
            let b = alloc(&h2, 4096, 4096).unwrap();
            // switching HAL must not release (or invalidate) h1's live chunk
            assert_eq!(FREES, 0);
            assert_ne!(a.virt, b.virt);
            free(&h1, a);
            free(&h2, b);
            // subsequent allocation reuses the same chunk
            let c = alloc(&h2, 4096, 4096).unwrap();
            assert_eq!(FREES, 0);
            assert!(c.virt == a.virt || c.virt == b.virt);
            reset();
            assert_eq!(FREES, 1);
        }
    }

    #[test]
    fn multi_device_alloc_no_overlap() {
        unsafe {
            reset();
            NEXT = 0;
            FREES = 0;
            let h = hal();
            let a = [
                alloc(&h, 0x1a8, 16).unwrap(),
                alloc(&h, 0x10, 8).unwrap(),
                alloc(&h, 0x8000, 4096).unwrap(),
                alloc(&h, 8, 8).unwrap(),
            ];
            let b = [
                alloc(&h, 0x1a8, 4096).unwrap(),
                alloc(&h, 0x1a8, 4096).unwrap(),
                alloc(&h, 0x1000, 4096).unwrap(),
                alloc(&h, 0x1000, 4096).unwrap(),
                alloc(&h, 0x1000, 4096).unwrap(),
                alloc(&h, 0x1000, 4096).unwrap(),
            ];
            let mut all: Vec<Buf> = a.iter().chain(b.iter()).cloned().collect();
            for i in 0..all.len() {
                for j in (i + 1)..all.len() {
                    let x = (all[i].virt as usize, all[i].virt as usize + all[i].len);
                    let y = (all[j].virt as usize, all[j].virt as usize + all[j].len);
                    assert!(!(x.0 < y.1 && y.0 < x.1), "overlap {:?} {:?}", x, y);
                }
            }
            // free blk buffers then realloc: must not overlap evio's live buffers
            for x in &a { free(&h, *x); }
            let c = alloc(&h, 0x1a8, 4096).unwrap();
            for x in &b {
                let y = (x.virt as usize, x.virt as usize + x.len);
                let z = (c.virt as usize, c.virt as usize + c.len);
                assert!(!(y.0 < z.1 && z.0 < y.1), "realloc overlap {:?} {:?}", y, z);
            }
            reset();
        }
    }

    #[test]
    fn pool_reuses_and_bounds_growth() {
        unsafe {
            // NOTE: the pool is a process-global; keep all assertions in one test.
            reset();
            NEXT = 0;
            FREES = 0;
            let h = hal();
            // 1) freed blocks are reused before any new chunk is requested
            let mut live = [Buf { virt: ptr::null_mut(), dma: 0, len: 0 }; 4];
            for i in 0..4 {
                live[i] = alloc(&h, 4096, 4096).unwrap();
                assert_eq!((live[i].virt as usize) & 4095, 0);
                assert_eq!(live[i].len, 4096);
            }
            for i in 0..4 {
                free(&h, live[i]);
            }
            let used_before = NEXT;
            let mut reused = 0;
            for _ in 0..4 {
                let b = alloc(&h, 4096, 4096).unwrap();
                if live.iter().any(|l| l.virt == b.virt) {
                    reused += 1;
                }
                free(&h, b);
            }
            assert_eq!(reused, 4, "freed blocks must be reused");
            assert_eq!(used_before, NEXT, "no new platform allocations (used={} next={})", used_before, NEXT);
            assert_eq!(FREES, 0, "no chunk released before reset");
            reset();
            assert_eq!(FREES, 1, "one chunk released on reset");

            // 2) 2000 RPC-like alloc/free cycles stay within one 64 KiB chunk
            NEXT = 0;
            for _ in 0..2000 {
                let b = alloc(&h, 4096, 4096).unwrap();
                assert_eq!(b.len, 4096);
                free(&h, b);
            }
            assert!(NEXT <= CHUNK_MIN + PAGE, "only one chunk should be requested (got {})", NEXT);
            reset();
        }
    }

}
