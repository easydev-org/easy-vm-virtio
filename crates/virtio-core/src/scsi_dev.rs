//! virtio-scsi device driver with a C ABI for shims.
//!
//! Brings up a virtio-scsi device (PCI modern or MMIO), sets up requestq (0), and executes
//! synchronous SCSI commands via `virtio_scsi_command()`. Convenience helpers cover
//! TEST UNIT READY, INQUIRY, READ CAPACITY(10), READ(10), WRITE(10) and SYNCHRONIZE CACHE(10).

use crate::features::*;
use crate::hal::{DmaBuf, Hal};
use crate::pci::{BarMap, VirtioPci};
use crate::queue::{SplitQueue, DESC_F_NEXT, DESC_F_WRITE};
use crate::scsi::{self, cfg, CmdReq, CmdResp, CDB_SIZE, RESP_LEN, REQ_LEN, REQ_LEN_DEFAULT, RESP_LEN_DEFAULT};
use crate::serial_dev::HalPtr;
use crate::transport::DevTransport;
use core::sync::atomic::{AtomicBool, Ordering};

/// Where the virtio-scsi device lives.
#[derive(Clone, Copy)]
pub enum ScsiTransportCfg {
    Mmio { base: usize },
    Pci { bars: BarMap },
}

const Q_SIZE: u16 = 16;
const DATA_BUF_LEN: usize = 65536;

struct ScsiState {
    hal: HalPtr,
    cfg: ScsiTransportCfg,
    queue: Option<SplitQueue>,
    negotiated: u64,
    req_buf: Option<DmaBuf>,
    resp_buf: Option<DmaBuf>,
    data_buf: Option<DmaBuf>,
    next_tag: u64,
    last_resp: CmdResp,
    max_sectors: u32,
    sense_size: u32,
    cdb_size: u32,
}

static mut SCSI: Option<ScsiState> = None;
static IN_USE: AtomicBool = AtomicBool::new(false);

fn transport<'a>(hal: &'a HalPtr, cfg: &ScsiTransportCfg) -> Option<DevTransport<'a>> {
    match *cfg {
        ScsiTransportCfg::Mmio { base } => {
            Some(DevTransport::Mmio(unsafe { crate::mmio::Mmio::probe(hal, base) }?))
        }
        ScsiTransportCfg::Pci { bars } => {
            Some(DevTransport::Pci(unsafe { VirtioPci::probe(hal, bars) }?))
        }
    }
}

fn rd32(t: &DevTransport<'_>, off: usize) -> u32 {
    let mut b = [0u8; 4];
    for (i, s) in b.iter_mut().enumerate() {
        *s = t.config_read8(off + i).unwrap_or(0);
    }
    u32::from_le_bytes(b)
}

impl ScsiState {
    fn init(&mut self) -> bool {
        let wanted = VERSION_1 | RING_INDIRECT_DESC | RING_EVENT_IDX;
        let negotiated = {
            let t = match transport(&self.hal, &self.cfg) {
                Some(t) => t,
                None => return false,
            };
            if t.device_id() != crate::device_id::SCSI {
                return false;
            }
            match t.init(wanted) {
                Some(f) => f,
                None => return false,
            }
        };
        self.negotiated = negotiated;
        let event_idx = negotiated & RING_EVENT_IDX != 0;
        if let Some(t) = transport(&self.hal, &self.cfg) {
            self.max_sectors = rd32(&t, cfg::MAX_SECTORS).max(1);
            self.sense_size = rd32(&t, cfg::SENSE_SIZE).clamp(8, scsi::SENSE_SIZE as u32);
            self.cdb_size = rd32(&t, cfg::CDB_SIZE).clamp(6, CDB_SIZE as u32);
        }
        let (q, _) = {
            let t = match transport(&self.hal, &self.cfg) {
                Some(t) => t,
                None => return false,
            };
            // Queue 0 is controlq, queue 1 is eventq; the requestq is queue 2.
            match t.setup_queue(2, Q_SIZE, event_idx, &self.hal) {
                Some(v) => v,
                None => return false,
            }
        };
        self.queue = Some(q);
        let (Some(req), Some(resp), Some(data)) = (
            unsafe { self.hal.dma_alloc(REQ_LEN_DEFAULT.max(REQ_LEN), 64) },
            unsafe { self.hal.dma_alloc(RESP_LEN_DEFAULT.max(RESP_LEN), 64) },
            unsafe { self.hal.dma_alloc(DATA_BUF_LEN, 4096) },
        ) else {
            return false;
        };
        self.req_buf = Some(req);
        self.resp_buf = Some(resp);
        self.data_buf = Some(data);
        if let Some(t) = transport(&self.hal, &self.cfg) {
            t.driver_ok();
        }
        self.hal.log(3, "scsi: init ok");
        self.next_tag = 1;
        true
    }

    /// Execute one SCSI command. `data_in`: 0=none, 1=device-to-driver (read), 2=driver-to-device
    /// (write). Returns bytes transferred or negative errno; details in `self.last_resp`.
    fn command(&mut self, cdb: &[u8], data: *mut u8, dlen: usize, dir: u8) -> i32 {
        let (Some(rb), Some(sb), Some(db)) = (self.req_buf, self.resp_buf, self.data_buf) else {
            return -19;
        };
        let Some(q) = self.queue.as_mut() else { return -19 };
        let tag = self.next_tag;
        self.next_tag += 1;
        let dlen = dlen.min(db.len).min((self.max_sectors as usize) * 512);
        let req = CmdReq::new(tag, cdb);
        let enc = req.encode();
        let req_len = REQ_LEN_DEFAULT;
        let resp_len = RESP_LEN_DEFAULT;
        // Zero the request header then copy the 51-byte command (lun..cdb[32]); cdb_size from
        // device config is 32 by default (see scsi::CDB_SIZE).
        unsafe {
            core::ptr::write_bytes(rb.virt, 0, req_len);
            core::ptr::copy_nonoverlapping(enc.as_ptr(), rb.virt, enc.len().min(req_len));
        }
        if dir == 2 && dlen > 0 && !data.is_null() {
            unsafe { core::ptr::copy_nonoverlapping(data, db.virt, dlen) };
        }
        unsafe {
            core::ptr::write_bytes(sb.virt, 0, resp_len);
            self.hal.dma_sync_for_device(&rb);
            self.hal.dma_sync_for_device(&sb);
            if dlen > 0 {
                self.hal.dma_sync_for_device(&db);
            }
        }
        let Some(h_req) = q.alloc_desc() else { return -16 };
        let Some(h_resp) = q.alloc_desc() else { q.free_chain(h_req); return -16 };
        // Per spec 5.6.6 and Linux virtio_scsi: request header -> data-out -> response ->
        // data-in (response precedes data-in, and the sense area is inside the response buffer).
        let mut h_data = None;
        if dlen > 0 {
            let Some(hd) = q.alloc_desc() else { q.free_chain(h_req); q.free_chain(h_resp); return -16 };
            h_data = Some(hd);
        }
        if dir == 2 && dlen > 0 {
            let hd = h_data.unwrap();
            q.set_desc(h_req, rb.dma, req_len as u32, DESC_F_NEXT, hd);
            q.set_desc(hd, db.dma, dlen as u32, DESC_F_NEXT, h_resp);
            q.set_desc(h_resp, sb.dma, resp_len as u32, DESC_F_WRITE, u16::MAX);
        } else if dir == 1 && dlen > 0 {
            let hd = h_data.unwrap();
            q.set_desc(h_req, rb.dma, req_len as u32, DESC_F_NEXT, h_resp);
            q.set_desc(h_resp, sb.dma, resp_len as u32, DESC_F_NEXT | DESC_F_WRITE, hd);
            q.set_desc(hd, db.dma, dlen as u32, DESC_F_WRITE, u16::MAX);
        } else {
            q.set_desc(h_req, rb.dma, req_len as u32, DESC_F_NEXT, h_resp);
            q.set_desc(h_resp, sb.dma, resp_len as u32, DESC_F_WRITE, u16::MAX);
        }
        unsafe { q.publish(&self.hal, h_req) };
        if let Some(t) = transport(&self.hal, &self.cfg) {
            t.notify(2);
        }
        let mut spins = 0u32;
        loop {
            if let Some((id, _used_len)) = self.queue.as_mut().and_then(|q| q.pop_used(&self.hal)) {
                if let Some(q) = self.queue.as_mut() {
                    q.free_chain(id as u16);
                }
                unsafe {
                    self.hal.dma_sync_for_cpu(&sb);
                    self.hal.dma_sync_for_cpu(&rb);
                    if dlen > 0 {
                        self.hal.dma_sync_for_cpu(&db);
                    }
                }
                let resp_slice = unsafe { core::slice::from_raw_parts(sb.virt, resp_len) };
                let resp = CmdResp::decode(resp_slice).unwrap_or_default();
                self.last_resp = resp;
                if resp.response != scsi::response::OK {
                    return -5;
                }
                if dir == 1 && dlen > 0 && !data.is_null() {
                    unsafe { core::ptr::copy_nonoverlapping(db.virt, data, dlen) };
                }
                return dlen as i32;
            }
            spins += 1;
            if spins > 200_000 {
                self.hal.log(0, "scsi: request timed out");
                return -5;
            }
            self.hal.delay_us(50);
        }
    }
}

fn with_dev<R>(f: impl FnOnce(&mut ScsiState) -> R) -> Option<R> {
    unsafe {
        let ptr = core::ptr::addr_of_mut!(SCSI);
        (*ptr).as_mut().map(f)
    }
}

unsafe fn init_with(hal: *const crate::hal::HalTable, cfg: ScsiTransportCfg) -> i32 {
    if hal.is_null() || IN_USE.swap(true, Ordering::SeqCst) {
        return -1;
    }
    let mut st = ScsiState {
        hal: HalPtr(hal),
        cfg,
        queue: None,
        negotiated: 0,
        req_buf: None,
        resp_buf: None,
        data_buf: None,
        next_tag: 1,
        last_resp: CmdResp::default(),
        max_sectors: 128,
        sense_size: scsi::SENSE_SIZE as u32,
        cdb_size: CDB_SIZE as u32,
    };
    if !st.init() {
        IN_USE.store(false, Ordering::SeqCst);
        return -2;
    }
    SCSI = Some(st);
    0
}

/// C ABI: initialise a virtio-scsi PCI modern device. Returns 0 on success.
#[no_mangle]
pub unsafe extern "C" fn virtio_scsi_init_pci(
    hal: *const crate::hal::HalTable,
    bars: *const BarMap,
) -> i32 {
    if bars.is_null() {
        return -1;
    }
    init_with(hal, ScsiTransportCfg::Pci { bars: *bars })
}

/// C ABI: initialise a virtio-scsi MMIO device at `base`.
#[no_mangle]
pub unsafe extern "C" fn virtio_scsi_init(hal: *const crate::hal::HalTable, base: usize) -> i32 {
    init_with(hal, ScsiTransportCfg::Mmio { base })
}

#[no_mangle]
pub unsafe extern "C" fn virtio_scsi_features() -> u64 {
    with_dev(|d| d.negotiated).unwrap_or(0)
}

#[no_mangle]
pub unsafe extern "C" fn virtio_scsi_max_sectors() -> u32 {
    with_dev(|d| d.max_sectors).unwrap_or(0)
}

/// C ABI: execute a raw SCSI CDB (`cdb_len` bytes) with optional data buffer.
/// `dir`: 0 = no data, 1 = data-in (read), 2 = data-out (write).
/// Returns bytes transferred, or negative errno. The last response is available via
/// `virtio_scsi_last_resp`.
#[no_mangle]
pub unsafe extern "C" fn virtio_scsi_command(
    cdb: *const u8,
    cdb_len: usize,
    data: *mut u8,
    dlen: usize,
    dir: u8,
) -> i32 {
    if cdb.is_null() || cdb_len == 0 || cdb_len > CDB_SIZE {
        return -1;
    }
    let cdb_slice = core::slice::from_raw_parts(cdb, cdb_len);
    with_dev(|d| d.command(cdb_slice, data, dlen, dir)).unwrap_or(-1)
}

/// C ABI: TEST UNIT READY. Returns 0 on success.
#[no_mangle]
pub unsafe extern "C" fn virtio_scsi_test_unit_ready() -> i32 {
    let cdb = [scsi::op::TEST_UNIT_READY, 0, 0, 0, 0, 0];
    let rc = virtio_scsi_command(cdb.as_ptr(), 6, core::ptr::null_mut(), 0, 0);
    if rc < 0 { rc } else { 0 }
}

/// C ABI: INQUIRY. Copies up to `len` bytes into `out`; returns bytes transferred or negative.
#[no_mangle]
pub unsafe extern "C" fn virtio_scsi_inquiry(out: *mut u8, len: usize) -> i32 {
    if out.is_null() || len == 0 {
        return -1;
    }
    let alloc = len.min(255) as u8;
    let cdb = scsi::cdb_inquiry(alloc);
    virtio_scsi_command(cdb.as_ptr(), 6, out, alloc as usize, 1)
}

/// C ABI: READ CAPACITY(10). Writes `last_lba` and `block_len`; returns 0 on success.
#[no_mangle]
pub unsafe extern "C" fn virtio_scsi_read_capacity(last_lba: *mut u32, block_len: *mut u32) -> i32 {
    let cdb = scsi::cdb_read_capacity();
    let mut buf = [0u8; 8];
    let rc = virtio_scsi_command(cdb.as_ptr(), 10, buf.as_mut_ptr(), 8, 1);
    if rc < 0 {
        return rc;
    }
    match scsi::read_capacity_10(&buf) {
        Some((lba, bs)) => {
            if !last_lba.is_null() {
                *last_lba = lba;
            }
            if !block_len.is_null() {
                *block_len = bs;
            }
            0
        }
        None => -5,
    }
}

/// C ABI: READ(10) `blocks` sectors starting at `lba` into `buf`; returns bytes read or <0.
#[no_mangle]
pub unsafe extern "C" fn virtio_scsi_read10(lba: u32, blocks: u16, buf: *mut u8, len: usize) -> i32 {
    if buf.is_null() || len == 0 || blocks == 0 {
        return -1;
    }
    let want = (blocks as usize) * 512;
    let n = want.min(len);
    let cdb = scsi::cdb_rw10(false, lba, blocks);
    virtio_scsi_command(cdb.as_ptr(), 10, buf, n, 1)
}

/// C ABI: WRITE(10) `blocks` sectors starting at `lba` from `buf`; returns bytes written or <0.
#[no_mangle]
pub unsafe extern "C" fn virtio_scsi_write10(lba: u32, blocks: u16, buf: *const u8, len: usize) -> i32 {
    if buf.is_null() || len == 0 || blocks == 0 {
        return -1;
    }
    let want = (blocks as usize) * 512;
    let n = want.min(len);
    let cdb = scsi::cdb_rw10(true, lba, blocks);
    virtio_scsi_command(cdb.as_ptr(), 10, buf as *mut u8, n, 2)
}

/// C ABI: SYNCHRONIZE CACHE(10). Returns 0 on success.
#[no_mangle]
pub unsafe extern "C" fn virtio_scsi_sync_cache() -> i32 {
    let cdb = scsi::cdb_sync_cache();
    let rc = virtio_scsi_command(cdb.as_ptr(), 10, core::ptr::null_mut(), 0, 0);
    if rc < 0 { rc } else { 0 }
}

/// C ABI: copy the last sense data (up to `cap` bytes) into `out`; returns sense_len.
#[no_mangle]
pub unsafe extern "C" fn virtio_scsi_last_sense(out: *mut u8, cap: usize) -> i32 {
    with_dev(|d| {
        let Some(sb) = d.resp_buf else { return -1 };
        let n = (d.last_resp.sense_len as usize).min(cap).min(scsi::SENSE_SIZE);
        if n > 0 && !out.is_null() {
            core::ptr::copy_nonoverlapping(sb.virt.add(scsi::RESP_FIXED_LEN), out, n);
        }
        n as i32
    })
    .unwrap_or(-1)
}

/// C ABI: copy the raw last response buffer (`RESP_LEN_DEFAULT` bytes) into `out`.
#[no_mangle]
pub unsafe extern "C" fn virtio_scsi_last_resp_raw(out: *mut u8, cap: usize) -> i32 {
    with_dev(|d| {
        let Some(sb) = d.resp_buf else { return -1 };
        let n = RESP_LEN_DEFAULT.min(cap);
        if !out.is_null() && n > 0 {
            core::ptr::copy_nonoverlapping(sb.virt, out, n);
        }
        n as i32
    })
    .unwrap_or(-1)
}

/// C ABI: residual byte count of the last response.
#[no_mangle]
pub unsafe extern "C" fn virtio_scsi_last_resid() -> u32 {
    with_dev(|d| d.last_resp.resid).unwrap_or(0)
}

/// C ABI: last SCSI response `response` code (0 = OK) and SCSI `status`.
#[no_mangle]
pub unsafe extern "C" fn virtio_scsi_last_resp(response: *mut u8, status: *mut u8, sense_len: *mut u32) -> i32 {
    with_dev(|d| {
        if !response.is_null() {
            *response = d.last_resp.response;
        }
        if !status.is_null() {
            *status = d.last_resp.status;
        }
        if !sense_len.is_null() {
            *sense_len = d.last_resp.sense_len;
        }
        0
    })
    .unwrap_or(-1)
}

/// C ABI: tear down the device.
#[no_mangle]
pub unsafe extern "C" fn virtio_scsi_shutdown() {
    if let Some(d) = SCSI.take() {
        if let Some(t) = transport(&d.hal, &d.cfg) {
            t.reset();
        }
        if let Some(q) = d.queue {
            d.hal.dma_free(*q.buffer());
        }
        for b in [d.req_buf, d.resp_buf, d.data_buf].into_iter().flatten() {
            d.hal.dma_free(b);
        }
    }
    IN_USE.store(false, Ordering::SeqCst);
}
