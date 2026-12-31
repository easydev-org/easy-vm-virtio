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
/// Requested virtqueue size (the device clamps to QueueNumMax; Linux blk-mq uses
/// 128-256). Deep enough for many requests in flight.
pub const REQUEST_QUEUE_SIZE: u16 = 256;
/// Maximum outstanding asynchronous requests tracked by the submit/poll API.
pub const MAX_INFLIGHT: usize = 64;

/// One in-flight asynchronous request (`virtio_blk_submit` / `virtio_blk_poll`).
#[derive(Clone, Copy)]
struct Inflight {
    active: bool,
    head: u16,
    token: u64,
    write: bool,
    buf: *mut u8,
    len: usize,
    status: u8,
    done: bool,
}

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
    /// Cached notify MMIO address (modern PCI: notify_base + QUEUE_NOTIFY_OFF*multiplier)
    /// and notify value, resolved once at init. Calling `VirtioPci::probe()` on every submit
    /// walked the PCI capability list (PCI config reads = VM exits) and was the dominant
    /// per-I/O submit latency (measured ~200 us/IO at qd1).
    notify_addr: usize,
    notify_val: u16,
    use_cached_notify: bool,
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
    /// Outstanding asynchronous requests (submit/poll API): a small descriptor
    /// table with per-request header + status + data DMA buffers so multiple
    /// requests can be in the queue at once (deep queue, like Linux blk-mq).
    inflight: [Inflight; MAX_INFLIGHT],
    inflight_reqs: Option<DmaBuf>,
    inflight_stats: Option<DmaBuf>,
    inflight_data: Option<DmaBuf>,
    /// Preallocated per-slot buffers for SG/indirect requests: indirect tables
    /// (MAX_INFLIGHT * 64 entries), request headers (MAX_INFLIGHT * 16 B) and status
    /// bytes. Allocated once in init so the per-request path never calls dma_alloc.
    sg_tables: Option<DmaBuf>,
    sg_hdrs: Option<DmaBuf>,
    sg_stats: Option<DmaBuf>,
    sg_busy: [bool; MAX_INFLIGHT],
    sg_head: [u16; MAX_INFLIGHT],
    sg_token: [u64; MAX_INFLIGHT],
    next_token: u64,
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
        // Request the full standard virtio-blk feature set Linux asks for when offered
        // (FLUSH, DISCARD, WRITE_ZEROES, CONFIG_WCE, BLK_SIZE, SEG_MAX, SIZE_MAX, ...);
        // transport.init() only negotiates what the device offers, so older devices stay OK.
        let wanted = VERSION_1 | RING_INDIRECT_DESC | RING_EVENT_IDX | feat::BLK_SIZE | feat::SEG_MAX
            | feat::SIZE_MAX | feat::FLUSH | feat::DISCARD | feat::WRITE_ZEROES | feat::CONFIG_WCE
            | feat::TOPOLOGY | EVIO_ALL;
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
            match t.setup_queue(0, REQUEST_QUEUE_SIZE, event_idx, &self.hal) {
                Some(v) => v,
                None => return false,
            }
        };
        self.queue = Some(q);
        // Resolve the notify address once (modern PCI) so per-I/O submit does not re-probe
        // the capability list / PCI config space.
        if let Some(DevTransport::Pci(p)) = transport(&self.hal, &self.cfg) {
            if let Some(addr) = p.notify_addr(0) {
                self.notify_addr = addr;
                self.notify_val = 0;
                self.use_cached_notify = true;
            }
        }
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
        // Async submit/poll buffers: MAX_INFLIGHT headers (16 B each), status
        // bytes (8 B slot each) and per-request data buffers (MAX_IO_CHUNK each,
        // all in one contiguous DMA region).
        let ir = unsafe { self.hal.dma_alloc(MAX_INFLIGHT * REQ_HDR_LEN, 16) };
        let is = unsafe { self.hal.dma_alloc(MAX_INFLIGHT * 8, 8) };
        let id = unsafe { self.hal.dma_alloc(MAX_INFLIGHT * MAX_IO_CHUNK, 4096) };
        if let (Some(r), Some(st), Some(d)) = (ir, is, id) {
            self.inflight_reqs = Some(r);
            self.inflight_stats = Some(st);
            self.inflight_data = Some(d);
        }
        for i in 0..MAX_INFLIGHT {
            self.inflight[i] = Inflight { active: false, head: u16::MAX, token: 0, write: false, buf: core::ptr::null_mut(), len: 0, status: 0, done: false };
        }
        let sg_t = unsafe { self.hal.dma_alloc(MAX_INFLIGHT * 64 * 16, 64) };
        let sg_h = unsafe { self.hal.dma_alloc(MAX_INFLIGHT * REQ_HDR_LEN, 16) };
        let sg_s = unsafe { self.hal.dma_alloc(MAX_INFLIGHT * 8, 8) };
        if let (Some(t), Some(h), Some(st)) = (sg_t, sg_h, sg_s) {
            self.sg_tables = Some(t);
            self.sg_hdrs = Some(h);
            self.sg_stats = Some(st);
        }
        self.sg_busy = [false; MAX_INFLIGHT];
        self.sg_head = [u16::MAX; MAX_INFLIGHT];
        self.sg_token = [0; MAX_INFLIGHT];
        self.next_token = 1;
        self.config = self.read_config();
        self.in_use = false;
        self.last_status = 0;
        if let Some(t) = transport(&self.hal, &self.cfg) {
            t.driver_ok();
        }
        true
    }

    /// Ring the queue doorbell. Uses the cached MMIO address resolved at init when
    /// available (avoids re-probing PCI caps on every I/O).
    fn ring(&self) {
        if self.use_cached_notify && self.notify_addr != 0 {
            unsafe { self.hal.raw(self.notify_addr, self.notify_val) };
        } else if let Some(t) = transport(&self.hal, &self.cfg) {
            t.notify(0);
        }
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
        self.ring();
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

    /// Asynchronous submit: enqueue one request (up to MAX_IO_CHUNK bytes) into
    /// the virtqueue and return a token (>0) immediately, without waiting. Up to
    /// MAX_INFLIGHT requests may be outstanding; the device processes several at
    /// once (Linux blk-mq-style queue depth). Use `poll_async`/`wait_async` to reap.
    fn submit_async(&mut self, write: bool, sector: u64, buf: *mut u8, len: usize) -> i64 {
        if buf.is_null() || len == 0 || len > MAX_IO_CHUNK { return -22; }
        let (Some(rb), Some(sb), Some(db)) = (self.inflight_reqs, self.inflight_stats, self.inflight_data) else {
            return -19;
        };
        let mut slot = None;
        for i in 0..MAX_INFLIGHT {
            if !self.inflight[i].active { slot = Some(i); break; }
        }
        let Some(i) = slot else { return -16; };
        let Some(q) = self.queue.as_mut() else { return -19; };
        let data_dma = db.dma + (i * MAX_IO_CHUNK) as u64;
        let data_virt = unsafe { db.virt.add(i * MAX_IO_CHUNK) };
        if write {
            unsafe { core::ptr::copy_nonoverlapping(buf, data_virt, len); }
        }
        let Some(h_req) = q.alloc_desc() else { return -16; };
        let Some(h_data) = q.alloc_desc() else { q.free_chain(h_req); return -16; };
        let Some(h_stat) = q.alloc_desc() else { q.free_chain(h_req); return -16; };
        let req = Request::new(if write { req_type::OUT } else { req_type::IN }, sector);
        let enc = req.encode();
        unsafe {
            core::ptr::copy_nonoverlapping(enc.as_ptr(), rb.virt.add(i * REQ_HDR_LEN), enc.len());
            *sb.virt.add(i * 8) = 0xff;
        }
        let d = DmaBuf { virt: data_virt, dma: data_dma, len };
        let rh = DmaBuf { virt: unsafe { rb.virt.add(i * REQ_HDR_LEN) }, dma: rb.dma + (i * REQ_HDR_LEN) as u64, len: REQ_HDR_LEN };
        let sh = DmaBuf { virt: unsafe { sb.virt.add(i * 8) }, dma: sb.dma + (i * 8) as u64, len: 1 };
        unsafe {
            self.hal.dma_sync_for_device(&d);
            self.hal.dma_sync_for_device(&rh);
            self.hal.dma_sync_for_device(&sh);
        }
        q.set_desc(h_req, rh.dma, REQ_HDR_LEN as u32, DESC_F_NEXT, h_data);
        q.set_desc(h_data, data_dma, len as u32,
            if write { DESC_F_NEXT } else { DESC_F_NEXT | DESC_F_WRITE }, h_stat);
        q.set_desc(h_stat, sh.dma, 1, DESC_F_WRITE, u16::MAX);
        unsafe { q.publish(&self.hal, h_req) };
        self.ring();
        let token = self.next_token;
        self.next_token = self.next_token.wrapping_add(1).max(1);
        self.inflight[i] = Inflight { active: true, head: h_req, token, write, buf, len, status: 0xff, done: false };
        token as i64
    }

    /// Reap completed asynchronous requests without blocking. Returns the token of
    /// one completed request (freeing its slot; status in `out_status`), or 0
    /// when nothing has completed.
    fn poll_async(&mut self, out_status: &mut u8) -> u64 {
        while let Some((id, _len)) = self.queue.as_mut().and_then(|q| q.pop_used(&self.hal)) {
            let head = id as u16;
            if let Some(q) = self.queue.as_mut() { q.free_chain(head); }
            let mut hit = None;
            for i in 0..MAX_INFLIGHT {
                if self.inflight[i].active && self.inflight[i].head == head { hit = Some(i); break; }
            }
            if let Some(i) = hit {
                let st = match self.inflight_stats { Some(s) => unsafe { *s.virt.add(i * 8) }, None => 0xff };
                if !self.inflight[i].write && st == 0 {
                    if let Some(db) = self.inflight_data {
                        let d = DmaBuf { virt: unsafe { db.virt.add(i * MAX_IO_CHUNK) }, dma: db.dma + (i * MAX_IO_CHUNK) as u64, len: self.inflight[i].len };
                        unsafe { self.hal.dma_sync_for_cpu(&d); }
                        unsafe { core::ptr::copy_nonoverlapping(d.virt, self.inflight[i].buf, self.inflight[i].len); }
                    }
                }
                let tok = self.inflight[i].token;
                self.inflight[i].active = false;
                self.inflight[i].done = true;
                self.inflight[i].status = st;
                self.last_status = st;
                *out_status = st;
                return tok;
            }
        }
        0
    }

    /// Wait for the next async completion (bounded spin). Returns the token (status
    /// in `out_status`) or 0 when nothing is outstanding / timeout.
    fn wait_async(&mut self, out_status: &mut u8) -> u64 {
        let mut spins = 0u32;
        loop {
            let t = self.poll_async(out_status);
            if t != 0 { return t; }
            if !self.inflight.iter().any(|r| r.active) { return 0; }
            spins += 1;
            if spins > 5_000_000 { return 0; }
            self.hal.delay_us(50);
        }
    }

    /// Synchronous SG/indirect request: the data is a list of (dma_addr, len)
    /// segments (e.g. physically-discontiguous pages), submitted as a single
    /// indirect descriptor table (`[req][seg0][seg1]...[status]`), which is the
    /// Linux virtio-blk request shape. Returns bytes transferred or negative.
    fn submit_sg(&mut self, write: bool, sector: u64, segs: &[(u64, u32)]) -> i32 {
        self.submit_sg_vol(0, write, sector, segs)
    }

    /// SG/indirect request addressing evio volume `vol` (the volume id is placed in the
    /// virtio-blk request header `reserved` field, which standard drivers leave 0).
    /// Uses a preallocated slot (table + header + status DMA buffers), so the hot path does
    /// no DMA allocation: one indirect descriptor table, one queue notify, host DMA-to-DMA.
    fn submit_sg_vol(&mut self, vol: u32, write: bool, sector: u64, segs: &[(u64, u32)]) -> i32 {
        let (slot, head) = match self.sg_submit(vol, write, sector, segs, false) {
            Ok(v) => v,
            Err(e) => return e,
        };
        let stats = self.sg_stats.unwrap();
        let st_virt = unsafe { stats.virt.add(slot * 8) };
        let mut spins = 0u32;
        loop {
            if let Some((id, _)) = self.queue.as_mut().and_then(|q| q.pop_used(&self.hal)) {
                if let Some(q) = self.queue.as_mut() { q.free_chain(id as u16); }
                let st = unsafe { core::ptr::read_volatile(st_virt) };
                // another async slot may have completed; only clear ours
                if id as u16 == head {
                    self.sg_busy[slot] = false;
                    self.sg_head[slot] = u16::MAX;
                }
                self.last_status = st;
                if st != 0 { return -(st as i32); }
                return segs.iter().map(|&(_, l)| l as i32).sum();
            }
            spins += 1;
            if spins > 5_000_000 {
                self.sg_busy[slot] = false;
                self.sg_head[slot] = u16::MAX;
                return -5;
            }
            // Busy-poll the used ring for the first ~10000 iterations (host io_uring
            // completions arrive in a few microseconds for cached/ram-backed disks);
            // back off to a short sleep only for slower backends.
            if spins > 10_000 {
                self.hal.delay_us(20);
            }
        }
    }

    /// Non-blocking SG/indirect submit: returns the slot id (0..MAX_INFLIGHT-1) as a token.
    /// Reap completions with `poll_sg_vol`.
    fn submit_sg_vol_async(&mut self, vol: u32, write: bool, sector: u64, segs: &[(u64, u32)]) -> i64 {
        match self.sg_submit(vol, write, sector, segs, true) {
            Ok((slot, head)) => {
                self.sg_head[slot] = head;
                let tok = self.next_token;
                self.next_token = self.next_token.wrapping_add(1).max(1);
                self.sg_token[slot] = tok;
                tok as i64
            }
            Err(e) => e as i64,
        }
    }

    /// Non-blocking reap of ALL finished SG/indirect requests, calling `f(token, status)`.
    /// Returns the number reaped. Avoids the per-completion lock/notify overhead of
    /// `poll_sg_vol` when several IOs complete between two polls.
    fn poll_sg_vol_batch(&mut self, max: usize, out: &mut [(u64, u8); 64]) -> usize {
        let mut n = 0usize;
        while n < max {
            let Some((id, _)) = self.queue.as_mut().and_then(|q| q.pop_used(&self.hal)) else { break };
            let h = id as u16;
            if let Some(q) = self.queue.as_mut() { q.free_chain(h); }
            for i in 0..MAX_INFLIGHT {
                if self.sg_busy[i] && self.sg_head[i] == h {
                    let stats = self.sg_stats.unwrap();
                    let st = unsafe { core::ptr::read_volatile(stats.virt.add(i * 8)) };
                    self.sg_busy[i] = false;
                    self.sg_head[i] = u16::MAX;
                    self.last_status = st;
                    out[n] = (self.sg_token[i], st);
                    n += 1;
                    break;
                }
            }
        }
        n
    }

    /// Non-blocking reap of one finished SG/indirect request. Returns its token and writes the
    /// device status to `out_status`; 0 when nothing completed.
    fn poll_sg_vol(&mut self, out_status: &mut u8) -> u64 {
        while let Some((id, _)) = self.queue.as_mut().and_then(|q| q.pop_used(&self.hal)) {
            let h = id as u16;
            if let Some(q) = self.queue.as_mut() { q.free_chain(h); }
            for i in 0..MAX_INFLIGHT {
                if self.sg_busy[i] && self.sg_head[i] == h {
                    let stats = self.sg_stats.unwrap();
                    let st = unsafe { core::ptr::read_volatile(stats.virt.add(i * 8)) };
                    self.sg_busy[i] = false;
                    self.sg_head[i] = u16::MAX;
                    self.last_status = st;
                    *out_status = st;
                    return self.sg_token[i];
                }
            }
            // A completion not tracked as SG (e.g. sync path raced) was already freed above.
        }
        0
    }

    /// Build the indirect table / header for one SG request, publish it and (unless `async`)
    /// return immediately after notify. Returns (slot, head).
    fn sg_submit(&mut self, vol: u32, write: bool, sector: u64, segs: &[(u64, u32)], notify: bool) -> Result<(usize, u16), i32> {
        if segs.is_empty() || segs.len() > 62 { return Err(-22); }
        // Coalesce physically contiguous segments into one descriptor: the host device's
        // zero-copy io_uring fast path requires a single data descriptor for large I/O.
        let mut merged = [(0u64, 0u32); 62];
        let mut nm = 0usize;
        for &(addr, len) in segs.iter() {
            if nm > 0 && merged[nm - 1].0 + merged[nm - 1].1 as u64 == addr {
                merged[nm - 1].1 += len;
            } else {
                merged[nm] = (addr, len);
                nm += 1;
            }
        }
        let segs = &merged[..nm];
        let (Some(tables), Some(hdrs), Some(stats)) = (self.sg_tables, self.sg_hdrs, self.sg_stats) else {
            return Err(-19);
        };
        let mut slot = None;
        for i in 0..MAX_INFLIGHT {
            if !self.sg_busy[i] { slot = Some(i); break; }
        }
        let Some(i) = slot else { return Err(-16); };
        let n_entries = segs.len() + 2;
        let tbl_virt = unsafe { tables.virt.add(i * 64 * 16) };
        let tbl_dma = tables.dma + (i * 64 * 16) as u64;
        let hdr_virt = unsafe { hdrs.virt.add(i * REQ_HDR_LEN) };
        let hdr_dma = hdrs.dma + (i * REQ_HDR_LEN) as u64;
        let st_virt = unsafe { stats.virt.add(i * 8) };
        let st_dma = stats.dma + (i * 8) as u64;
        let mut entries: [crate::queue::IndirectDesc; 64] = [crate::queue::IndirectDesc::default(); 64];
        let mut req = Request::new(if write { req_type::OUT } else { req_type::IN }, sector);
        req.reserved = vol;
        let enc = req.encode();
        unsafe { core::ptr::copy_nonoverlapping(enc.as_ptr(), hdr_virt, enc.len()) };
        entries[0] = crate::queue::IndirectDesc { addr: hdr_dma, len: REQ_HDR_LEN as u32, flags: DESC_F_NEXT, next: 1 };
        for (k, &(addr, len)) in segs.iter().enumerate() {
            let last = k + 1 == segs.len();
            let mut flags = DESC_F_NEXT;
            if !write { flags |= DESC_F_WRITE; }
            entries[1 + k] = crate::queue::IndirectDesc {
                addr, len, flags,
                next: if last { (n_entries - 1) as u16 } else { (k + 2) as u16 },
            };
        }
        entries[1 + segs.len()] = crate::queue::IndirectDesc {
            addr: st_dma, len: 1, flags: DESC_F_WRITE, next: u16::MAX,
        };
        let tbl_view = DmaBuf { virt: tbl_virt, dma: tbl_dma, len: n_entries * 16 };
        if !crate::queue::write_indirect_table(&tbl_view, &entries[..n_entries]) {
            return Err(-22);
        }
        self.sg_busy[i] = true;
        unsafe { core::ptr::write_volatile(st_virt, 0xff) };
        unsafe {
            self.hal.dma_sync_for_device(&tbl_view);
            self.hal.dma_sync_for_device(&DmaBuf { virt: hdr_virt, dma: hdr_dma, len: REQ_HDR_LEN });
            self.hal.dma_sync_for_device(&DmaBuf { virt: st_virt, dma: st_dma, len: 1 });
        }
        let Some(head) = self.queue.as_mut().and_then(|q| q.set_indirect(tbl_dma, n_entries)) else {
            self.sg_busy[i] = false;
            return Err(-16);
        };
        if let Some(q) = self.queue.as_mut() { unsafe { q.publish(&self.hal, head) } };
        let _ = notify;
        self.ring();
        Ok((i, head))
    }

    /// Discard byte range [off, off+len) (if VIRTIO_BLK_F_DISCARD was negotiated).
    fn discard(&mut self, sector: u64, len_bytes: u32) -> i32 {
        if self.negotiated & feat::DISCARD == 0 { return -38; }
        // struct virtio_blk_discard_write_zeroes { u64 sector; u32 num_sectors; u32 flags; }
        let secs = (len_bytes / SECTOR_SIZE as u32).max(1);
        let mut range = [0u8; 16];
        range[0..8].copy_from_slice(&sector.to_le_bytes());
        range[8..12].copy_from_slice(&secs.to_le_bytes());
        let dma = match unsafe { self.hal.dma_alloc(16, 16) } { Some(b) => b, None => return -12 };
        unsafe { core::ptr::copy_nonoverlapping(range.as_ptr(), dma.virt, 16) };
        let req = Request::new(req_type::DISCARD, sector);
        let rc = self.submit_range(&req, dma.dma, 16);
        unsafe { self.hal.dma_free(dma) };
        rc
    }

    /// Write zeroes to [sector, sector+len_bytes) (if VIRTIO_BLK_F_WRITE_ZEROES negotiated).
    fn write_zeroes(&mut self, sector: u64, len_bytes: u32) -> i32 {
        if self.negotiated & feat::WRITE_ZEROES == 0 { return -38; }
        let secs = (len_bytes / SECTOR_SIZE as u32).max(1);
        let mut range = [0u8; 16];
        range[0..8].copy_from_slice(&sector.to_le_bytes());
        range[8..12].copy_from_slice(&secs.to_le_bytes());
        let dma = match unsafe { self.hal.dma_alloc(16, 16) } { Some(b) => b, None => return -12 };
        unsafe { core::ptr::copy_nonoverlapping(range.as_ptr(), dma.virt, 16) };
        let req = Request::new(req_type::WRITE_ZEROES, sector);
        let rc = self.submit_range(&req, dma.dma, 16);
        unsafe { self.hal.dma_free(dma) };
        rc
    }

    /// Submit a request whose single data descriptor is a DMA range at `data_dma`
    /// (used by discard/write_zeroes range records; the device only reads it).
    fn submit_range(&mut self, req: &Request, data_dma: u64, dlen: usize) -> i32 {
        if self.in_use { return -16; }
        let (Some(rb), Some(sb)) = (self.req_buf, self.status_buf) else { return -19; };
        let Some(q) = self.queue.as_mut() else { return -19; };
        let Some(h_req) = q.alloc_desc() else { return -16; };
        let Some(h_data) = q.alloc_desc() else { q.free_chain(h_req); return -16; };
        let Some(h_stat) = q.alloc_desc() else { q.free_chain(h_req); return -16; };
        let enc = req.encode();
        unsafe { core::ptr::copy_nonoverlapping(enc.as_ptr(), rb.virt, enc.len()); }
        unsafe { core::ptr::write_volatile(sb.virt, 0xff) };
        unsafe {
            self.hal.dma_sync_for_device(&rb);
            self.hal.dma_sync_for_device(&sb);
        }
        q.set_desc(h_req, rb.dma, REQ_HDR_LEN as u32, DESC_F_NEXT, h_data);
        q.set_desc(h_data, data_dma, dlen as u32, DESC_F_NEXT, h_stat);
        q.set_desc(h_stat, sb.dma, 1, DESC_F_WRITE, u16::MAX);
        unsafe { q.publish(&self.hal, h_req) };
        self.ring();
        self.in_use = true;
        let mut spins = 0u32;
        loop {
            if let Some((id, _)) = self.queue.as_mut().and_then(|q| q.pop_used(&self.hal)) {
                if let Some(q) = self.queue.as_mut() { q.free_chain(id as u16); }
                self.in_use = false;
                let st = unsafe { core::ptr::read_volatile(sb.virt) };
                self.last_status = st;
                return if st != 0 { -(st as i32) } else { 0 };
            }
            spins += 1;
            if spins > 5_000_000 { self.in_use = false; return -5; }
            self.hal.delay_us(50);
        }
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
        self.ring();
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
        if let Some(b) = self.inflight_reqs { self.hal.dma_free(b); }
        if let Some(b) = self.inflight_stats { self.hal.dma_free(b); }
        if let Some(b) = self.inflight_data { self.hal.dma_free(b); }
        if let Some(b) = self.sg_tables { self.hal.dma_free(b); }
        if let Some(b) = self.sg_hdrs { self.hal.dma_free(b); }
        if let Some(b) = self.sg_stats { self.hal.dma_free(b); }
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
        notify_addr: 0,
        notify_val: 0,
        use_cached_notify: false,
        queue: None,
        event_idx: false,
        config: Config::default(),
        negotiated: 0,
        req_buf: None,
        data_buf: None,
        status_buf: None,
        batch: None,
        inflight: [Inflight { active: false, head: u16::MAX, token: 0, write: false, buf: core::ptr::null_mut(), len: 0, status: 0, done: false }; MAX_INFLIGHT],
        inflight_reqs: None,
        inflight_stats: None,
        inflight_data: None,
        sg_tables: None,
        sg_hdrs: None,
        sg_stats: None,
        sg_busy: [false; MAX_INFLIGHT],
        sg_head: [u16::MAX; MAX_INFLIGHT],
        sg_token: [0; MAX_INFLIGHT],
        next_token: 1,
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
        notify_addr: 0,
        notify_val: 0,
        use_cached_notify: false,
        queue: None,
        event_idx: false,
        config: Config::default(),
        negotiated: 0,
        req_buf: None,
        data_buf: None,
        status_buf: None,
        batch: None,
        inflight: [Inflight { active: false, head: u16::MAX, token: 0, write: false, buf: core::ptr::null_mut(), len: 0, status: 0, done: false }; MAX_INFLIGHT],
        inflight_reqs: None,
        inflight_stats: None,
        inflight_data: None,
        sg_tables: None,
        sg_hdrs: None,
        sg_stats: None,
        sg_busy: [false; MAX_INFLIGHT],
        sg_head: [u16::MAX; MAX_INFLIGHT],
        sg_token: [0; MAX_INFLIGHT],
        next_token: 1,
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

/// C ABI: submit an asynchronous read (`write == 0`) or write (`write != 0`)
/// request on instance `inst`, returning a positive token or negative errno.
/// Up to MAX_INFLIGHT requests may be outstanding. Poll with
/// `virtio_blk_poll_async` / `virtio_blk_wait_async`.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_submit_async_inst(
    inst: i32, write: i32, sector: u64, buf: *mut u8, len: usize,
) -> i64 {
    with_inst(inst, |d| d.submit_async(write != 0, sector, buf, len)).unwrap_or(-1)
}

/// C ABI: submit an asynchronous read on the default instance 0.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_submit_async(write: i32, sector: u64, buf: *mut u8, len: usize) -> i64 {
    virtio_blk_submit_async_inst(0, write, sector, buf, len)
}

/// C ABI: non-blocking reap of one completed async request on instance `inst`.
/// Returns the token (>0) with the request status written to `*status`, or 0 if
/// none has completed.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_poll_async_inst(inst: i32, status: *mut u8) -> u64 {
    if status.is_null() { return 0; }
    with_inst(inst, |d| d.poll_async(&mut *status)).unwrap_or(0)
}

/// C ABI: blocking (bounded-spin) wait for the next async completion on `inst`.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_wait_async_inst(inst: i32, status: *mut u8) -> u64 {
    if status.is_null() { return 0; }
    with_inst(inst, |d| d.wait_async(&mut *status)).unwrap_or(0)
}

/// C ABI: SG/indirect read into physically-discontiguous DMA segments (Linux
/// virtio-blk request shape: one indirect table with one data descriptor per
/// segment). `addrs`/`lens` are arrays of `nsegs` (<= 62) entries. Returns bytes
/// read or negative.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_read_sg_inst(
    inst: i32, sector: u64, addrs: *const u64, lens: *const u32, nsegs: usize,
) -> i32 {
    if addrs.is_null() || lens.is_null() || nsegs == 0 { return -22; }
    let mut segs = [(0u64, 0u32); 64];
    let n = nsegs.min(64);
    for i in 0..n { segs[i] = (*addrs.add(i), *lens.add(i)); }
    with_inst(inst, |d| d.submit_sg(false, sector, &segs[..n])).unwrap_or(-1)
}

/// C ABI: SG/indirect read on evio volume `vol` (volume id in the request header reserved field).
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_read_sg_vol_inst(
    inst: i32, vol: u32, sector: u64, addrs: *const u64, lens: *const u32, nsegs: usize,
) -> i32 {
    if addrs.is_null() || lens.is_null() || nsegs == 0 { return -22; }
    let mut segs = [(0u64, 0u32); 64];
    let n = nsegs.min(64);
    for i in 0..n { segs[i] = (*addrs.add(i), *lens.add(i)); }
    with_inst(inst, |d| d.submit_sg_vol(vol, false, sector, &segs[..n])).unwrap_or(-1)
}

/// C ABI: SG/indirect write on evio volume `vol`.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_write_sg_vol_inst(
    inst: i32, vol: u32, sector: u64, addrs: *const u64, lens: *const u32, nsegs: usize,
) -> i32 {
    if addrs.is_null() || lens.is_null() || nsegs == 0 { return -22; }
    let mut segs = [(0u64, 0u32); 64];
    let n = nsegs.min(64);
    for i in 0..n { segs[i] = (*addrs.add(i), *lens.add(i)); }
    with_inst(inst, |d| d.submit_sg_vol(vol, true, sector, &segs[..n])).unwrap_or(-1)
}

/// C ABI: non-blocking SG/indirect read on evio volume `vol`. Returns a positive token (or
/// negative errno); completion is reaped with `virtio_blk_poll_sg_vol_inst`.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_submit_sg_vol_async_inst(
    inst: i32, write: i32, vol: u32, sector: u64, addrs: *const u64, lens: *const u32, nsegs: usize,
) -> i64 {
    if addrs.is_null() || lens.is_null() || nsegs == 0 { return -22; }
    let mut segs = [(0u64, 0u32); 64];
    let n = nsegs.min(64);
    for i in 0..n { segs[i] = (*addrs.add(i), *lens.add(i)); }
    with_inst(inst, |d| d.submit_sg_vol_async(vol, write != 0, sector, &segs[..n])).unwrap_or(-1)
}

/// C ABI: reap up to `max` completed async SG/indirect requests into `tokens[i]` and
/// `statuses[i]`; returns the count reaped (0 when none). One call per poll batch.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_poll_sg_vol_batch_inst(
    inst: i32, tokens: *mut u64, statuses: *mut u8, max: usize,
) -> i32 {
    if tokens.is_null() || statuses.is_null() || max == 0 { return -1; }
    with_inst(inst, |d| {
        let mut out = [(0u64, 0u8); 64];
        let cap = max.min(64);
        let n = d.poll_sg_vol_batch(cap, &mut out);
        for i in 0..n {
            *tokens.add(i) = out[i].0;
            *statuses.add(i) = out[i].1;
        }
        n as i32
    }).unwrap_or(-1)
}

/// C ABI: reap one completed async SG/indirect request. Returns its token (>0) and writes the
/// device status to `*status`, or 0 when nothing completed yet.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_poll_sg_vol_inst(inst: i32, status: *mut u8) -> u64 {
    if status.is_null() { return 0; }
    with_inst(inst, |d| d.poll_sg_vol(&mut *status)).unwrap_or(0)
}

/// C ABI: SG/indirect write from physically-discontiguous DMA segments.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_write_sg_inst(
    inst: i32, sector: u64, addrs: *const u64, lens: *const u32, nsegs: usize,
) -> i32 {
    if addrs.is_null() || lens.is_null() || nsegs == 0 { return -22; }
    let mut segs = [(0u64, 0u32); 64];
    let n = nsegs.min(64);
    for i in 0..n { segs[i] = (*addrs.add(i), *lens.add(i)); }
    with_inst(inst, |d| d.submit_sg(true, sector, &segs[..n])).unwrap_or(-1)
}

/// C ABI: discard [sector, sector + len_bytes) on instance `inst` (requires
/// VIRTIO_BLK_F_DISCARD; returns -38 ENOSYS otherwise).
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_discard_inst(inst: i32, sector: u64, len_bytes: u32) -> i32 {
    with_inst(inst, |d| d.discard(sector, len_bytes)).unwrap_or(-1)
}

/// C ABI: write zeroes to [sector, sector + len_bytes) on instance `inst` (requires
/// VIRTIO_BLK_F_WRITE_ZEROES; returns -38 ENOSYS otherwise).
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_write_zeroes_inst(inst: i32, sector: u64, len_bytes: u32) -> i32 {
    with_inst(inst, |d| d.write_zeroes(sector, len_bytes)).unwrap_or(-1)
}

/// C ABI: SG read on the default instance 0.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_read_sg(sector: u64, addrs: *const u64, lens: *const u32, nsegs: usize) -> i32 {
    virtio_blk_read_sg_inst(0, sector, addrs, lens, nsegs)
}

/// C ABI: SG write on the default instance 0.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_write_sg(sector: u64, addrs: *const u64, lens: *const u32, nsegs: usize) -> i32 {
    virtio_blk_write_sg_inst(0, sector, addrs, lens, nsegs)
}

/// C ABI: discard on the default instance 0.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_discard(sector: u64, len_bytes: u32) -> i32 {
    virtio_blk_discard_inst(0, sector, len_bytes)
}

/// C ABI: write zeroes on the default instance 0.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_write_zeroes(sector: u64, len_bytes: u32) -> i32 {
    virtio_blk_write_zeroes_inst(0, sector, len_bytes)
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

/// C ABI: benchmark virtio-blk: (a) synchronous 4 KiB reads, (b) batched 8x4 KiB reads through
/// `read_batch_inst` (one queue notify per batch), (c) deep async queue (`submit_async_inst`).
/// Data buffers come from the device DMA allocator (no big kernel-stack arrays).
/// Prints `EVBENCH blk ...`.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_bench(
    hal: *const crate::hal::HalTable,
    bars: *const crate::pci::BarMap,
) -> i32 {
    if hal.is_null() || bars.is_null() {
        return -1;
    }
    let h = &*hal;
    let mut dma = [core::ptr::null_mut::<u8>(); 9];
    for d in dma.iter_mut() {
        let mut b = crate::hal::DmaBuf { virt: core::ptr::null_mut(), dma: 0, len: 0 };
        let ok = (h.dma_alloc)(h.ctx, 4096, 4096, &mut b);
        if !ok || b.virt.is_null() {
            for x in dma.iter().take_while(|x| !x.is_null()) {
                (h.dma_free)(h.ctx, &crate::hal::DmaBuf { virt: *x, dma: 0, len: 4096 });
            }
            return -12;
        }
        *d = b.virt;
    }
    let buf = dma[0];
    let inst = virtio_blk_alloc_inst();
    if inst < 0 {
        return -1;
    }
    let rc = virtio_blk_init_pci_inst(inst, hal, bars);
    if rc != 0 {
        let mut lb = crate::bench::LineBuf::new("blk");
        lb.kv_i64("init", rc as i64);
        lb.kv_i64("pass", 0);
        lb.flush(h);
        virtio_blk_free_inst(inst);
        return 0;
    }
    let n_ops: usize = 32;
    let t0 = crate::bench::now_us(h);
    let mut rd_ok = 0u64;
    for i in 0..n_ops {
        let rc = virtio_blk_read_inst(inst, (i as u64) * 8, buf, 4096);
        if rc == 4096 {
            rd_ok += 1;
        }
    }
    let dt_rd = crate::bench::now_us(h).saturating_sub(t0);

    // Batched read: 8 requests per batch, one notify per batch.
    let mut ptrs = [core::ptr::null_mut::<u8>(); 8];
    let mut lens = [4096u32; 8];
    let mut secs = [0u64; 8];
    for k in 0..8 {
        ptrs[k] = dma[k + 1];
    }
    let t1 = crate::bench::now_us(h);
    let mut batch_ok = 0u64;
    let batches = 8usize;
    for b in 0..batches {
        for k in 0..8 {
            secs[k] = ((b * 8 + k) * 8) as u64;
        }
        let rc = virtio_blk_read_batch_inst(inst, secs.as_ptr(), ptrs.as_ptr(), lens.as_ptr(), 8);
        if rc >= 0 {
            batch_ok += 8;
        }
    }
    let dt_batch = crate::bench::now_us(h).saturating_sub(t1);

    // Async deep queue: submit 8 requests without waiting, then poll all.
    let t2 = crate::bench::now_us(h);
    let mut async_ok = 0u64;
    let mut spins = 0u32;
    let mut submitted = 0usize;
    let mut completed = 0usize;
    while completed < 8 {
        while submitted < 8 {
            let r = virtio_blk_submit_async_inst(
                inst, 0, ((submitted) * 8) as u64, dma[submitted + 1], 4096,
            );
            if r < 0 {
                break;
            }
            submitted += 1;
        }
        let mut st = 0u8;
        let tok = virtio_blk_poll_async_inst(inst, &mut st);
        if tok != 0 {
            if st == 0 {
                async_ok += 1;
            }
            completed += 1;
            spins = 0;
            continue;
        }
        spins += 1;
        if spins > 500_000 || crate::bench::now_us(h).saturating_sub(t2) > 1_000_000 {
            break;
        }
        (h.delay_us)(h.ctx, 100);
    }
    let dt_async = crate::bench::now_us(h).saturating_sub(t2);

    let mut lb = crate::bench::LineBuf::new("blk");
    lb.kv_u64("sync_ops", rd_ok);
    lb.kv_u64("sync_us", dt_rd);
    lb.kv_u64("sync_mib_s", crate::bench::mib_per_s(rd_ok * 4096, dt_rd));
    lb.kv_u64("sync_iops", crate::bench::ops_per_s(rd_ok, dt_rd));
    lb.kv_u64("batch_ops", batch_ok);
    lb.kv_u64("batch_us", dt_batch);
    lb.kv_u64("batch_iops", crate::bench::ops_per_s(batch_ok, dt_batch));
    lb.kv_u64("async_ops", async_ok);
    lb.kv_u64("async_us", dt_async);
    lb.kv_u64("async_iops", crate::bench::ops_per_s(async_ok, dt_async));
    lb.kv_i64("pass", (rd_ok == n_ops as u64 && batch_ok > 0 && async_ok > 0) as i64);
    lb.flush(h);
    virtio_blk_shutdown_inst(inst);
    0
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
