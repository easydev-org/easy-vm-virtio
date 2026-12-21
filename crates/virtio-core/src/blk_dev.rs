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
use core::sync::atomic::{AtomicBool, Ordering};

/// Where the virtio-blk device lives.
#[derive(Clone, Copy)]
pub enum BlkTransportCfg {
    Mmio { base: usize },
    Pci { bars: BarMap },
}

const SECTOR_SIZE: u64 = 512;
const MAX_IO_CHUNK: usize = 32768;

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
    in_use: bool,
    last_status: u8,
}

static mut BLK: Option<BlkState> = None;
static IN_USE: AtomicBool = AtomicBool::new(false);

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
        let wanted = VERSION_1 | RING_INDIRECT_DESC | RING_EVENT_IDX | feat::BLK_SIZE | feat::SEG_MAX | feat::SIZE_MAX;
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
        self.config = self.read_config();
        self.in_use = false;
        self.last_status = 0;
        if let Some(t) = transport(&self.hal, &self.cfg) {
            t.driver_ok();
        }
        true
    }

    fn submit(&mut self, req: &Request, data: *mut u8, dlen_in: usize, data_write_to_device: bool) -> i32 {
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
        let enc = req.encode();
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

    fn flush(&mut self) -> i32 {
        let req = Request::new(req_type::FLUSH, 0);
        self.submit(&req, core::ptr::null_mut(), 0, false)
    }
}

fn rd32_pci(p: &VirtioPci, off: usize) -> u32 {
    let mut b = [0u8; 4];
    for (i, slot) in b.iter_mut().enumerate() {
        *slot = p.device_config_read8(off + i).unwrap_or(0);
    }
    u32::from_le_bytes(b)
}

fn with_dev<R>(f: impl FnOnce(&mut BlkState) -> R) -> Option<R> {
    unsafe {
        let ptr = core::ptr::addr_of_mut!(BLK);
        (*ptr).as_mut().map(f)
    }
}

/// C ABI: initialise a virtio-blk PCI modern device. Returns 0 on success, negative on error.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_init_pci(hal: *const crate::hal::HalTable, bars: *const BarMap) -> i32 {
    if hal.is_null() || bars.is_null() || IN_USE.swap(true, Ordering::SeqCst) {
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
        in_use: false,
        last_status: 0,
    };
    if !st.init() {
        IN_USE.store(false, Ordering::SeqCst);
        return -2;
    }
    BLK = Some(st);
    0
}

/// C ABI: initialise a virtio-blk MMIO device at `base`. Returns 0 on success, negative on error.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_init(hal: *const crate::hal::HalTable, base: usize) -> i32 {
    if hal.is_null() || IN_USE.swap(true, Ordering::SeqCst) {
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
        in_use: false,
        last_status: 0,
    };
    if !st.init() {
        IN_USE.store(false, Ordering::SeqCst);
        return -2;
    }
    BLK = Some(st);
    0
}

/// C ABI: capacity in 512-byte sectors (0 when not initialised).
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_capacity() -> u64 {
    with_dev(|d| d.config.capacity).unwrap_or(0)
}

/// C ABI: logical block size in bytes (defaults to 512).
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_block_size() -> u32 {
    with_dev(|d| if d.config.blk_size == 0 { 512 } else { d.config.blk_size }).unwrap_or(512)
}

/// C ABI: negotiated feature bits (low 64).
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_features() -> u64 {
    with_dev(|d| d.negotiated).unwrap_or(0)
}

/// C ABI: synchronous read of `len` bytes at `sector` (512-byte units). Returns bytes read or negative.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_read(sector: u64, buf: *mut u8, len: usize) -> i32 {
    if buf.is_null() || len == 0 {
        return -1;
    }
    let out = core::slice::from_raw_parts_mut(buf, len);
    with_dev(|d| d.read(sector, out)).unwrap_or(-1)
}

/// C ABI: synchronous write of `len` bytes at `sector` (512-byte units). Returns bytes written or negative.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_write(sector: u64, buf: *const u8, len: usize) -> i32 {
    if buf.is_null() || len == 0 {
        return -1;
    }
    let data = core::slice::from_raw_parts(buf, len);
    with_dev(|d| d.write(sector, data)).unwrap_or(-1)
}

/// C ABI: flush the device write cache. Returns 0 on success or negative.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_flush() -> i32 {
    with_dev(|d| d.flush()).unwrap_or(-1)
}

/// C ABI: last request status byte (0 = OK).
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_last_status() -> u8 {
    with_dev(|d| d.last_status).unwrap_or(0xff)
}

/// C ABI: tear down the device.
#[no_mangle]
pub unsafe extern "C" fn virtio_blk_shutdown() {
    if let Some(d) = BLK.take() {
        if let Some(t) = transport(&d.hal, &d.cfg) {
            t.reset();
        }
        if let Some(q) = d.queue {
            d.hal.dma_free(*q.buffer());
        }
        if let Some(b) = d.req_buf {
            d.hal.dma_free(b);
        }
        if let Some(b) = d.data_buf {
            d.hal.dma_free(b);
        }
        if let Some(b) = d.status_buf {
            d.hal.dma_free(b);
        }
    }
    IN_USE.store(false, Ordering::SeqCst);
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
