//! virtio-blk device driver with a C ABI for shims.
//!
//! Brings up a virtio-blk device (PCI modern or MMIO), negotiates features, exposes capacity and
//! block size, and provides synchronous (polled) read/write/flush requests over queue 0 using a
//! 3-descriptor chain: `[req hdr (readable)] -> [data (readable or writable)] -> [status (1 byte, writable)]`.
//!
//! All state lives in a single static (`DEV`), so shims can call from a kernel thread with a
//! small stack; no large buffers are placed on the stack.
//!
//! Polled only (no interrupts): the caller pumps `virtio_blk_poll()` while waiting, or the
//! synchronous request functions poll internally with `delay_us`.

use crate::blk::{feat, req_type, Config, Geometry, Request, Topology, REQ_HDR_LEN};
use crate::features::*;
use crate::hal::{DmaBuf, Hal};
use crate::pci::{BarMap, VirtioPci};
use crate::queue::{SplitQueue, DESC_F_NEXT, DESC_F_WRITE};
use crate::serial_dev::HalPtr;
use crate::transport::DevTransport;
use core::sync::atomic::{AtomicBool, AtomicU32, Ordering};

/// Where the virtio-blk device lives.
#[derive(Clone, Copy)]
pub enum BlkTransportCfg {
    Mmio { base: usize },
    Pci { bars: BarMap },
}

const SECTOR_SIZE: u64 = 512;
/// Maximum bytes per synchronous virtio-blk request. 64 KiB (16 blocks) makes a
/// full linuxserver/vfsd 64 KiB read one submit and fits the host's zero-copy
/// fast path (`data_descs.len() == 1`, length >= 16 KiB, 4 KiB aligned), and
/// the DMA pool's default 64 KiB chunk.
pub const MAX_IO_CHUNK: usize = 65536;

/// Maximum requests submitted together in one sync batch (`virtio_blk_read_batch`).
pub const MAX_BATCH: usize = 8;

/// One pending request of a synchronous batch: sector, byte length and destination/scratch.
struct BatchSlot {
    sector: u64,
    len: u32,
    buf: *mut u8,
    is_write: bool,
}

struct BlkState {
    hal: HalPtr,
    cfg: BlkTransportCfg,
    queue: Option<SplitQueue>,
    event_idx: bool,
    config: Config,
    negotiated: u64,
    req_buf: Option<DmaBuf>,
    data_buf: Option<DmaBuf>,
    status_buf: Option<DmaBuf>,
    /// Per-slot request headers + status bytes for the batched path (heap-free
    /// fixed arrays in one DMA allocation so the shim can submit up to
    /// MAX_BATCH requests with a single queue notify).
    batch: Option<BatchBufs>,
    in_use: bool,
    last_status: u8,
}

/// DMA buffers for one batch: MAX_BATCH request headers (16 B each) followed
/// by MAX_BATCH status bytes (each in its own 8-byte slot).
struct BatchBufs {
    reqs: Option<DmaBuf>,
    stats: Option<DmaBuf>,
}

/// Maximum number of simultaneously initialised virtio-blk instances.
pub const MAX_BLK_INSTANCES: usize = 4;

static mut BLKS: [Option<BlkState>; MAX_BLK_INSTANCES] = [None, None, None, None];
static INST_USED: AtomicU32 = AtomicU32::new(0);

fn transport<'a>(hal: &'a HalPtr, cfg: &BlkTransportCfg) -> Option<DevTransport<'a>> {
    match *cfg {
        BlkTransportCfg::Mmio { base } => {
            Some(DevTransport::Mmio(unsafe { crate::mmio::Mmio::probe(hal, base) }?))
        }
        BlkTransportCfg::Pci { bars } => {
            Some(DevTransport::Pci(unsafe { VirtioPci::probe(hal, bars) }?))
        }
    }
}

impl BlkState {
    fn read_config(&self) -> Config {
        let mut c = Config::default();
        match &self.cfg {
            BlkTransportCfg::Pci { .. } => {
                if let Some(DevTransport::Pci(p)) = transport(&self.hal, &self.cfg) {
                    let mut b = [0u8; 8];
                    for (i, slot) in b.iter_mut().enumerate() {
                        *slot = p.device_config_read8(i).unwrap_or(0);
                    }
                    c.capacity = u64::from_le_bytes(b);
                    if self.negotiated & feat::SIZE_MAX != 0 {
                        c.size_max = rd32_pci(&p, 8);
                    }
                    if self.negotiated & feat::SEG_MAX != 0 {
                        c.seg_max = rd32_pci(&p, 12);
                    }
                    if self.negotiated & feat::GEOMETRY != 0 {
                        let mut g = [0u8; 4];
                        for (i, slot) in g.iter_mut().enumerate() {
                            *slot = p.device_config_read8(16 + i).unwrap_or(0);
                        }
                        c.geometry = Geometry::decode(&g).unwrap_or_default();
                    }
                    if self.negotiated & feat::BLK_SIZE != 0 {
                        c.blk_size = rd32_pci(&p, 24);
                    }
                    if self.negotiated & feat::TOPOLOGY != 0 {
                        let mut t = [0u8; 8];
                        for (i, slot) in t.iter_mut().enumerate() {
                            *slot = p.device_config_read8(32 + i).unwrap_or(0);
                        }
                        c.topology = Topology::decode(&t).unwrap_or_default();
                    }
                    if self.negotiated & feat::CONFIG_WCE != 0 {
                        c.writeback = p.device_config_read8(40).unwrap_or(0);
                    }
                    if self.negotiated & feat::MQ != 0 {
                        c.num_queues = rd32_pci(&p, 44);
                    }
                }
            }
            BlkTransportCfg::Mmio { base: _ } => {
                if let Some(DevTransport::Mmio(m)) = transport(&self.hal, &self.cfg) {
                    let lo = m.config_read32(0) as u64;
                    let hi = m.config_read32(4) as u64;
                    c.capacity = lo | (hi << 32);
                    if self.negotiated & feat::SIZE_MAX != 0 {
                        c.size_max = m.config_read32(8);
                    }
                    if self.negotiated & feat::SEG_MAX != 0 {
                        c.seg_max = m.config_read32(12);
                    }
                    if self.negotiated & feat::GEOMETRY != 0 {
                        let g = [m.config_read8(16), m.config_read8(17), m.config_read8(18), m.config_read8(19)];
                        c.geometry = Geometry::decode(&g).unwrap_or_default();
                    }
                    if self.negotiated & feat::BLK_SIZE != 0 {
                        c.blk_size = m.config_read32(24);
                    }
                    if self.negotiated & feat::TOPOLOGY != 0 {
                        let t = [
                            m.config_read8(32), m.config_read8(33), m.config_read8(34), m.config_read8(35),
                            m.config_read8(36), m.config_read8(37), m.config_read8(38), m.config_read8(39),
                        ];
                        c.topology = Topology::decode(&t).unwrap_or_default();
                    }
                    if self.negotiated & feat::CONFIG_WCE != 0 {
                        c.writeback = m.config_read8(40);
                    }
                    if self.negotiated & feat::MQ != 0 {
                        c.num_queues = m.config_read32(44);
                    }
                }
            }
        }
        c
    }

    fn init(&mut self) -> bool {
        // Queue depth 16 lets several requests be in flight (the host drains all
        // available chains per notify, and io_uring submits them together).
        let wanted = VERSION_1 | RING_INDIRECT_DESC | RING_EVENT_IDX | feat::BLK_SIZE | feat::SEG_MAX | feat::SIZE_MAX | EVIO_ALL;
        let negotiated = {
            let t = match transport(&self.hal, &self.cfg) {
                Some(t) => t,
                None => return false,
            };
            if t.device_id() != crate::device_id::BLOCK {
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
            match t.setup_queue(0, 16, event_idx, &self.hal) {
                Some(v) => v,
                None => return false,
            }
        };
        self.queue = Some(q);
        let (Some(req), Some(data), Some(status)) = (
            unsafe { self.hal.dma_alloc(REQ_HDR_LEN, 16) },
            unsafe { self.hal.dma_alloc(MAX_IO_CHUNK, 4096) },
            unsafe { self.hal.dma_alloc(8, 8) },
        ) else {
            return false;
        };
        self.req_buf = Some(req);
        self.data_buf = Some(data);
        self.status_buf = Some(status);
        // Batch path buffers (issue #24 follow-up): MAX_BATCH headers and
        // status slots in two small DMA allocations.
        let breqs = unsafe { self.hal.dma_alloc(MAX_BATCH * REQ_HDR_LEN, 16) };
        let bstats = unsafe { self.hal.dma_alloc(MAX_BATCH * 8, 8) };
        if let (Some(r), Some(st)) = (breqs, bstats) {
            self.batch = Some(BatchBufs { reqs: Some(r), stats: Some(st) });
        }
        self.config = self.read_config();
        self.in_use = false;
        self.last_status = 0;
        if let Some(t) = transport(&self.hal, &self.cfg) {
            t.driver_ok();
        }
        true
    }

    fn submit(&mut self, req: &Request, data: *mut u8, dlen_in: usize, data_write_to_device: bool) -> i32 {
        self.submit_vol(0, req, data, dlen_in, data_write_to_device)
    }

    /// Submit a request addressing evio volume `vol` (0 = default volume). The volume id travels in
    /// the virtio-blk request header `reserved` field, which standard drivers always leave 0.
    fn submit_vol(&mut self, vol: u32, req: &Request, data: *mut u8, dlen_in: usize, data_write_to_device: bool) -> i32 {
        if self.in_use {
            return -16; // EBUSY
        }
        let (Some(rb), Some(db), Some(sb)) = (self.req_buf, self.data_buf, self.status_buf) else {
            return -19; // ENODEV
        };
        let Some(q) = self.queue.as_mut() else { return -19 };
        let Some(h_req) = q.alloc_desc() else { return -16 };
        let (h_data, h_stat) = if dlen_in > 0 {
            let Some(h_data) = q.alloc_desc() else { q.free_chain(h_req); return -16 };
            let Some(h_stat) = q.alloc_desc() else { q.free_chain(h_req); return -16 };
            q.set_desc(h_data, db.dma, dlen_in.min(db.len) as u32,
                if data_write_to_device { DESC_F_NEXT } else { DESC_F_NEXT | DESC_F_WRITE }, h_stat);
            (Some(h_data), h_stat)
        } else {
            let Some(h_stat) = q.alloc_desc() else { q.free_chain(h_req); return -16 };
            (None, h_stat)
        };
        let mut rq = *req;
        rq.reserved = vol;
        let enc = rq.encode();
        unsafe { core::ptr::copy_nonoverlapping(enc.as_ptr(), rb.virt, enc.len()) };
        unsafe { *sb.virt = 0xff };
        let dlen = dlen_in.min(db.len);
        if dlen > 0 && data_write_to_device {
            // REQ type OUT: device reads from guest buffer.
            unsafe { core::ptr::copy_nonoverlapping(data, db.virt, dlen) };
        }
        unsafe {
            self.hal.dma_sync_for_device(&rb);
            self.hal.dma_sync_for_device(&db);
            self.hal.dma_sync_for_device(&sb);
        }
        q.set_desc(h_req, rb.dma, REQ_HDR_LEN as u32, DESC_F_NEXT, h_data.unwrap_or(h_stat));
        q.set_desc(h_stat, sb.dma, 1, DESC_F_WRITE, u16::MAX);
        unsafe { q.publish(&self.hal, h_req) };
        if let Some(t) = transport(&self.hal, &self.cfg) {
            t.notify(0);
        }
        self.in_use = true;

        // Poll until the used ring reports completion (bounded wait).
        let mut spins = 0u32;
        loop {
            if let Some((id, _len)) = self.queue.as_mut().and_then(|q| q.pop_used(&self.hal)) {
                let head = id as u16;
                if let Some(q) = self.queue.as_mut() {
                    q.free_chain(head);
                }
                unsafe {
                    self.hal.dma_sync_for_cpu(&sb);
                    self.hal.dma_sync_for_cpu(&db);
                }
                self.in_use = false;
                let st = unsafe { *sb.virt };
                self.last_status = st;
                if st != 0 {
                    return -(st as i32);
                }
                if dlen > 0 && !data_write_to_device && !data.is_null() {
                    unsafe { core::ptr::copy_nonoverlapping(db.virt, data, dlen) };
                }
                return dlen as i32;
            }
            spins += 1;
            if spins > 5_000_000 {
                self.in_use = false;
                return -5; // EIO timeout
            }
            self.hal.delay_us(50);
        }
    }

    fn read(&mut self, sector: u64, buf: &mut [u8]) -> i32 {
        let mut done = 0usize;
        while done < buf.len() {
            let n = (buf.len() - done).min(MAX_IO_CHUNK);
            let sec = sector + (done as u64 / SECTOR_SIZE);
            let req = Request::new(req_type::IN, sec);
            let rc = self.submit(&req, buf[done..done + n].as_mut_ptr(), n, false);
            if rc < 0 {
                return if done > 0 { done as i32 } else { rc };
            }
            done += rc as usize;
            if rc == 0 {
                break;
            }
        }
        done as i32
    }

    fn write(&mut self, sector: u64, buf: &[u8]) -> i32 {
        let mut done = 0usize;
        while done < buf.len() {
            let n = (buf.len() - done).min(MAX_IO_CHUNK);
            let sec = sector + (done as u64 / SECTOR_SIZE);
            let req = Request::new(req_type::OUT, sec);
            let rc = self.submit(&req, buf[done..done + n].as_ptr() as *mut u8, n, true);
            if rc < 0 {
                return if done > 0 { done as i32 } else { rc };
            }
            done += rc as usize;
            if rc == 0 {
                break;
            }
        }
        done as i32
    }

    fn read_vol(&mut self, vol: u32, sector: u64, buf: &mut [u8]) -> i32 {
        let mut done = 0usize;
        while done < buf.len() {
            let n = (buf.len() - done).min(MAX_IO_CHUNK);
            let sec = sector + (done as u64 / SECTOR_SIZE);
            let req = Request::new(req_type::IN, sec);
            let rc = self.submit_vol(vol, &req, buf[done..done + n].as_mut_ptr(), n, false);
            if rc < 0 {
                return if done > 0 { done as i32 } else { rc };
            }
            done += rc as usize;
            if rc == 0 {
                break;
            }
        }
        done as i32
    }

    fn write_vol(&mut self, vol: u32, sector: u64, buf: &[u8]) -> i32 {
        let mut done = 0usize;
        while done < buf.len() {
            let n = (buf.len() - done).min(MAX_IO_CHUNK);
            let sec = sector + (done as u64 / SECTOR_SIZE);
            let req = Request::new(req_type::OUT, sec);
            let rc = self.submit_vol(vol, &req, buf[done..done + n].as_ptr() as *mut u8, n, true);
            if rc < 0 {
                return if done > 0 { done as i32 } else { rc };
            }
            done += rc as usize;
            if rc == 0 {
                break;
            }
        }
        done as i32
    }

    fn flush_vol(&mut self, vol: u32) -> i32 {
        let req = Request::new(req_type::FLUSH, 0);
        self.submit_vol(vol, &req, core::ptr::null_mut(), 0, false)
    }

    fn flush(&mut self) -> i32 {
        let req = Request::new(req_type::FLUSH, 0);
        self.submit(&req, core::ptr::null_mut(), 0, false)
    }

    /// Submit up to MAX_BATCH synchronous read/write requests in one batch
    /// (one queue notify, then poll until all complete). Each request is up to
    /// `MAX_IO_CHUNK` bytes in a single data descriptor, which is the host's
    /// io_uring zero-copy fast path (`data_descs.len() == 1`). On success each
    /// slot's data is copied to/from `slot.buf`; returns 0 or a negative errno.
    fn submit_batch(&mut self, slots: &mut [BatchSlot]) -> i32 {
        if slots.is_empty() { return 0; }
        if slots.len() > MAX_BATCH { return -22; }
        if self.in_use { return -16; }
        let (Some(rb), Some(sb)) = (self.batch.as_ref().and_then(|b| b.reqs), self.batch.as_ref().and_then(|b| b.stats)) else {
            return -19;
        };
        if rb.len < slots.len() * REQ_HDR_LEN || sb.len < slots.len() * 8 { return -12; }
        let Some(q) = self.queue.as_mut() else { return -19 };
        // Build one 3-descriptor chain per slot: [req][data][status].
        let mut heads = [0u16; MAX_BATCH];
        let mut n = 0usize;
        for (i, sl) in slots.iter().enumerate() {
            let len = sl.len as usize;
            if len == 0 || len > MAX_IO_CHUNK || sl.buf.is_null() { break; }
            let Some(h_req) = q.alloc_desc() else { break };
            let Some(h_data) = q.alloc_desc() else { q.free_chain(h_req); break };
            let Some(h_stat) = q.alloc_desc() else { q.free_chain(h_req); break };
            let req = Request::new(if sl.is_write { req_type::OUT } else { req_type::IN }, sl.sector);
            let enc = req.encode();
            unsafe { core::ptr::copy_nonoverlapping(enc.as_ptr(), rb.virt.add(i * REQ_HDR_LEN), enc.len()) };
            unsafe { *sb.virt.add(i * 8) = 0xff };
            let data_dma = sl.buf as u64;
            let data_len = len as u32;
            let data_flags = if sl.is_write { DESC_F_NEXT } else { DESC_F_NEXT | DESC_F_WRITE };
            q.set_desc(h_req, rb.dma + (i * REQ_HDR_LEN) as u64, REQ_HDR_LEN as u32, DESC_F_NEXT, h_data);
            q.set_desc(h_data, data_dma, data_len, data_flags, h_stat);
            q.set_desc(h_stat, sb.dma + (i * 8) as u64, 1, DESC_F_WRITE, u16::MAX);
            heads[i] = h_req;
            n += 1;
        }
        if n == 0 { return -22; }
        unsafe {
            self.hal.dma_sync_for_device(&rb);
            self.hal.dma_sync_for_device(&sb);
            for sl in &slots[..n] {
                let b = DmaBuf { virt: sl.buf, dma: sl.buf as u64, len: sl.len as usize };
                if sl.is_write { self.hal.dma_sync_for_device(&b); }
            }
        }
        for h in heads.iter().take(n) {
            unsafe { q.publish(&self.hal, *h) };
        }
        if let Some(t) = transport(&self.hal, &self.cfg) {
            t.notify(0);
        }
        self.in_use = true;
        // Poll until all n requests complete.
        let mut completed = [false; MAX_BATCH];
        let mut done = 0usize;
        let mut first_err = 0i32;
        let mut spins = 0u32;
        while done < n {
            if let Some((id, _len)) = self.queue.as_mut().and_then(|q| q.pop_used(&self.hal)) {
                let head = id as u16;
                let mut idx = None;
                for i in 0..n { if heads[i] == head { idx = Some(i); break; } }
                if let Some(q) = self.queue.as_mut() { q.free_chain(head); }
                if let Some(i) = idx {
                    if !completed[i] {
                        completed[i] = true;
                        done += 1;
                        unsafe {
                            let st = *sb.virt.add(i * 8);
                            if st != 0 && first_err == 0 { first_err = -(st as i32); }
                            if st == 0 && !slots[i].is_write {
                                let b = DmaBuf { virt: slots[i].buf, dma: slots[i].buf as u64, len: slots[i].len as usize };
                                self.hal.dma_sync_for_cpu(&b);
                            }
                        }
                    }
                }
                continue;
            }
            spins += 1;
            if spins > 5_000_000 { self.in_use = false; return -5; }
            self.hal.delay_us(50);
        }
        self.in_use = false;
        first_err
    }

    fn shutdown(self) {
        unsafe {
        if let Some(t) = transport(&self.hal, &self.cfg) {
            t.reset();
        }
        if let Some(q) = self.queue {
            self.hal.dma_free(*q.buffer());
        }
        if let Some(b) = self.req_buf {
            self.hal.dma_free(b);
        }
        if let Some(b) = self.data_buf {
            self.hal.dma_free(b);
        }
        if let Some(b) = self.status_buf {
            self.hal.dma_free(b);
        }
        if let Some(bb) = self.batch {
            if let Some(b) = bb.reqs { self.hal.dma_free(b); }
            if let Some(b) = bb.stats { self.hal.dma_free(b); }
        }
        }
    }
}

fn rd32_pci(p: &VirtioPci, off: usize) -> u32 {
    let mut b = [0u8; 4];
    for (i, slot) in b.iter_mut().enumerate() {
        *slot = p.device_config_read8(off + i).unwrap_or(0);
    }
    u32::from_le_bytes(b)
}

fn with_inst<R>(inst: i32, f: impl FnOnce(&mut BlkState) -> R) -> Option<R> {
    if inst < 0 || inst as usize >= MAX_BLK_INSTANCES {
        return None;
    }
    unsafe {
        let arr = &mut *core::ptr::addr_of_mut!(BLKS);
        arr[inst as usize].as_mut().map(f)
    }
}

fn alloc_inst() -> i32 {
    for i in 0..MAX_BLK_INSTANCES {
        let bit = 1u32 << i;
        if INST_USED.fetch_or(bit, Ordering::SeqCst) & bit == 0 {
            return i as i32;
        }
    }
    -1
}

fn free_inst(inst: i32) {
    if inst >= 0 && (inst as usize) < MAX_BLK_INSTANCES {
        INST_USED.fetch_and(!(1u32 << (inst as usize)), Ordering::SeqCst);
    }
}

/// C ABI: allocate a virtio-blk instance handle (0..MAX_BLK_INSTANCES-1) or a negative error.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_alloc_inst() -> i32 {
    alloc_inst()
}

/// C ABI: release an instance handle without touching the device (used after init failure).
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_free_inst(inst: i32) {
    let arr = &mut *core::ptr::addr_of_mut!(BLKS);
    if inst >= 0 && (inst as usize) < MAX_BLK_INSTANCES {
        arr[inst as usize] = None;
    }
    free_inst(inst);
}

/// C ABI: initialise a virtio-blk PCI modern device on instance `inst`. Returns 0 on success.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_init_pci_inst(
    inst: i32,
    hal: *const crate::hal::HalTable,
    bars: *const BarMap,
) -> i32 {
    if hal.is_null() || bars.is_null() || inst < 0 || (inst as usize) >= MAX_BLK_INSTANCES {
        return -1;
    }
    let mut st = BlkState {
        hal: HalPtr(hal),
        cfg: BlkTransportCfg::Pci { bars: *bars },
        queue: None,
        event_idx: false,
        config: Config::default(),
        negotiated: 0,
        req_buf: None,
        data_buf: None,
        status_buf: None,
        batch: None,
        in_use: false,
        last_status: 0,
    };
    if !st.init() {
        st.shutdown();
        return -2;
    }
    let arr = &mut *core::ptr::addr_of_mut!(BLKS);
    arr[inst as usize] = Some(st);
    0
}

/// C ABI: initialise a virtio-blk MMIO device at `base` on instance `inst`.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_init_mmio_inst(
    inst: i32,
    hal: *const crate::hal::HalTable,
    base: usize,
) -> i32 {
    if hal.is_null() || inst < 0 || (inst as usize) >= MAX_BLK_INSTANCES {
        return -1;
    }
    let mut st = BlkState {
        hal: HalPtr(hal),
        cfg: BlkTransportCfg::Mmio { base },
        queue: None,
        event_idx: false,
        config: Config::default(),
        negotiated: 0,
        req_buf: None,
        data_buf: None,
        status_buf: None,
        batch: None,
        in_use: false,
        last_status: 0,
    };
    if !st.init() {
        st.shutdown();
        return -2;
    }
    let arr = &mut *core::ptr::addr_of_mut!(BLKS);
    arr[inst as usize] = Some(st);
    0
}

/// C ABI: capacity in 512-byte sectors for instance `inst`.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_capacity_inst(inst: i32) -> u64 {
    with_inst(inst, |d| d.config.capacity).unwrap_or(0)
}

/// C ABI: logical block size in bytes for instance `inst`.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_block_size_inst(inst: i32) -> u32 {
    with_inst(inst, |d| if d.config.blk_size == 0 { 512 } else { d.config.blk_size }).unwrap_or(512)
}

/// C ABI: negotiated feature bits for instance `inst`.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_features_inst(inst: i32) -> u64 {
    with_inst(inst, |d| d.negotiated).unwrap_or(0)
}

/// C ABI: synchronous read on instance `inst`. Returns bytes read or negative.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_read_inst(inst: i32, sector: u64, buf: *mut u8, len: usize) -> i32 {
    if buf.is_null() || len == 0 {
        return -1;
    }
    let out = core::slice::from_raw_parts_mut(buf, len);
    with_inst(inst, |d| d.read(sector, out)).unwrap_or(-1)
}

/// C ABI: synchronous write on instance `inst`. Returns bytes written or negative.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_write_inst(inst: i32, sector: u64, buf: *const u8, len: usize) -> i32 {
    if buf.is_null() || len == 0 {
        return -1;
    }
    let data = core::slice::from_raw_parts(buf, len);
    with_inst(inst, |d| d.write(sector, data)).unwrap_or(-1)
}

/// C ABI: flush the device write cache on instance `inst`.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_flush_inst(inst: i32) -> i32 {
    with_inst(inst, |d| d.flush()).unwrap_or(-1)
}

/// C ABI: synchronous read from evio volume `vol` (0 = default volume) on instance `inst`.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_read_vol_inst(inst: i32, vol: u32, sector: u64, buf: *mut u8, len: usize) -> i32 {
    if buf.is_null() || len == 0 {
        return -1;
    }
    let out = core::slice::from_raw_parts_mut(buf, len);
    with_inst(inst, |d| d.read_vol(vol, sector, out)).unwrap_or(-1)
}

/// C ABI: synchronous write to evio volume `vol` (0 = default volume) on instance `inst`.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_write_vol_inst(inst: i32, vol: u32, sector: u64, buf: *const u8, len: usize) -> i32 {
    if buf.is_null() || len == 0 {
        return -1;
    }
    let data = core::slice::from_raw_parts(buf, len);
    with_inst(inst, |d| d.write_vol(vol, sector, data)).unwrap_or(-1)
}

/// C ABI: flush evio volume `vol` (0 = default volume) on instance `inst`.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_flush_vol_inst(inst: i32, vol: u32) -> i32 {
    with_inst(inst, |d| d.flush_vol(vol)).unwrap_or(-1)
}

/// C ABI: last request status byte for instance `inst`.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_last_status_inst(inst: i32) -> u8 {
    with_inst(inst, |d| d.last_status).unwrap_or(0xff)
}

/// C ABI: submit a batch of `count` (<= `MAX_BATCH`) synchronous read requests,
/// each up to `MAX_IO_CHUNK` bytes, with ONE queue notify. `sectors`, `bufs`
/// and `lens` are arrays of `count` entries. Returns 0 when all completed OK or
/// the first negative request status / errno.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_read_batch_inst(
    inst: i32,
    sectors: *const u64,
    bufs: *const *mut u8,
    lens: *const u32,
    count: usize,
) -> i32 {
    if sectors.is_null() || bufs.is_null() || lens.is_null() || count == 0 {
        return -22;
    }
    if count > MAX_BATCH { return -22; }
    let mut slots: [BatchSlot; MAX_BATCH] = [const {
        BatchSlot { sector: 0, len: 0, buf: core::ptr::null_mut(), is_write: false }
    }; MAX_BATCH];
    for i in 0..count {
        slots[i] = BatchSlot {
            sector: *sectors.add(i),
            len: *lens.add(i),
            buf: *bufs.add(i),
            is_write: false,
        };
    }
    with_inst(inst, |d| d.submit_batch(&mut slots[..count])).unwrap_or(-1)
}

/// C ABI: submit a batch of `count` (<= `MAX_BATCH`) synchronous write requests
/// with ONE queue notify.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_write_batch_inst(
    inst: i32,
    sectors: *const u64,
    bufs: *const *const u8,
    lens: *const u32,
    count: usize,
) -> i32 {
    if sectors.is_null() || bufs.is_null() || lens.is_null() || count == 0 {
        return -22;
    }
    if count > MAX_BATCH { return -22; }
    let mut slots: [BatchSlot; MAX_BATCH] = [const {
        BatchSlot { sector: 0, len: 0, buf: core::ptr::null_mut(), is_write: true }
    }; MAX_BATCH];
    for i in 0..count {
        slots[i] = BatchSlot {
            sector: *sectors.add(i),
            len: *lens.add(i),
            buf: *bufs.add(i) as *mut u8,
            is_write: true,
        };
    }
    with_inst(inst, |d| d.submit_batch(&mut slots[..count])).unwrap_or(-1)
}

/// C ABI: batch read on the default instance 0.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_read_batch(
    sectors: *const u64, bufs: *const *mut u8, lens: *const u32, count: usize,
) -> i32 {
    virtio_blk_read_batch_inst(0, sectors, bufs, lens, count)
}

/// C ABI: batch write on the default instance 0.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_write_batch(
    sectors: *const u64, bufs: *const *const u8, lens: *const u32, count: usize,
) -> i32 {
    virtio_blk_write_batch_inst(0, sectors, bufs, lens, count)
}

/// C ABI: tear down and release instance `inst`.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_shutdown_inst(inst: i32) {
    if inst < 0 || (inst as usize) >= MAX_BLK_INSTANCES {
        return;
    }
    let arr = &mut *core::ptr::addr_of_mut!(BLKS);
    if let Some(d) = arr[inst as usize].take() {
        d.shutdown();
    }
    free_inst(inst);
}

/// C ABI: initialise a virtio-blk PCI modern device on the default instance 0.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_init_pci(hal: *const crate::hal::HalTable, bars: *const BarMap) -> i32 {
    let inst = alloc_inst();
    if inst < 0 {
        return -1;
    }
    let rc = virtio_blk_init_pci_inst(inst, hal, bars);
    if rc != 0 {
        free_inst(inst);
    }
    rc
}

/// C ABI: initialise a virtio-blk MMIO device at `base` on default instance 0.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_init(hal: *const crate::hal::HalTable, base: usize) -> i32 {
    let inst = alloc_inst();
    if inst < 0 {
        return -1;
    }
    let rc = virtio_blk_init_mmio_inst(inst, hal, base);
    if rc != 0 {
        free_inst(inst);
    }
    rc
}

/// C ABI: capacity in 512-byte sectors (default instance 0).
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_capacity() -> u64 {
    virtio_blk_capacity_inst(0)
}

/// C ABI: logical block size in bytes (default instance 0).
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_block_size() -> u32 {
    virtio_blk_block_size_inst(0)
}

/// C ABI: negotiated feature bits (default instance 0).
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_features() -> u64 {
    virtio_blk_features_inst(0)
}

/// C ABI: maximum bytes per virtio-blk request (the driver's DMA buffer size).
#[no_mangle]
pub extern "C" fn virtio_blk_max_chunk() -> usize {
    MAX_IO_CHUNK
}

/// C ABI: synchronous read (default instance 0).
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_read(sector: u64, buf: *mut u8, len: usize) -> i32 {
    virtio_blk_read_inst(0, sector, buf, len)
}

/// C ABI: synchronous write (default instance 0).
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_write(sector: u64, buf: *const u8, len: usize) -> i32 {
    virtio_blk_write_inst(0, sector, buf, len)
}

/// C ABI: flush (default instance 0).
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_flush() -> i32 {
    virtio_blk_flush_inst(0)
}

/// C ABI: last request status byte (default instance 0).
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_last_status() -> u8 {
    virtio_blk_last_status_inst(0)
}

/// C ABI: tear down the default instance 0.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_shutdown() {
    virtio_blk_shutdown_inst(0);
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::blk::{req_type, Request};

    // The device-level state machine needs a real device; unit tests cover the pure helpers.
    #[test]
    fn blk_request_types() {
        assert_eq!(req_type::IN, 0);
        assert_eq!(req_type::OUT, 1);
        assert_eq!(req_type::FLUSH, 4);
        let r = Request::new(req_type::IN, 7);
        assert_eq!(Request::decode(&r.encode()).unwrap().sector, 7);
    }
}
