//! virtio-9p device driver with a C ABI for shims.
//!
//! Brings up a virtio-9p device (PCI modern or MMIO), reads the mount tag from device config
//! space, and exposes synchronous 9P2000.L operations (version/attach/walk/lopen/read/write/
//! getattr/readdir/clunk/statfs) over the single virtqueue (0): each request frame is sent as
//! `[out frame][in buffer]`.

use crate::features::*;
use crate::hal::{DmaBuf, Hal};
use crate::p9::{self, msg, P9Error, P9Result, Qid, Reader, Writer};
use crate::pci::{BarMap, VirtioPci};
use crate::queue::{SplitQueue, DESC_F_NEXT, DESC_F_WRITE};
use crate::serial_dev::HalPtr;
use crate::transport::DevTransport;
use core::sync::atomic::{AtomicBool, Ordering};

/// Where the virtio-9p device lives.
#[derive(Clone, Copy)]
pub enum P9TransportCfg {
    Mmio { base: usize },
    Pci { bars: BarMap },
}

const Q_SIZE: u16 = 16;
const OUT_BUF_LEN: usize = p9::MAX_MSG;
const IN_BUF_LEN: usize = p9::MAX_MSG + 256;

struct P9State {
    hal: HalPtr,
    cfg: P9TransportCfg,
    queue: Option<SplitQueue>,
    negotiated: u64,
    out_buf: Option<DmaBuf>,
    in_buf: Option<DmaBuf>,
    tag: [u8; 64],
    tag_len: usize,
    next_tag: u16,
    next_fid: u32,
}

static mut P9: Option<P9State> = None;
static IN_USE: AtomicBool = AtomicBool::new(false);

fn transport<'a>(hal: &'a HalPtr, cfg: &P9TransportCfg) -> Option<DevTransport<'a>> {
    match *cfg {
        P9TransportCfg::Mmio { base } => {
            Some(DevTransport::Mmio(unsafe { crate::mmio::Mmio::probe(hal, base) }?))
        }
        P9TransportCfg::Pci { bars } => {
            Some(DevTransport::Pci(unsafe { VirtioPci::probe(hal, bars) }?))
        }
    }
}

impl P9State {
    fn init(&mut self) -> bool {
        // Only negotiate VERSION_1: DragonFly's DMA bounce allocation can place the queue
        // buffers at physical addresses that need more than one descriptor, and EVENT_IDX
        // requires the device to respect the used/avail event fields which is not needed for
        // synchronous polling.
        let wanted = VERSION_1;
        let negotiated = {
            let t = match transport(&self.hal, &self.cfg) {
                Some(t) => t,
                None => return false,
            };
            if t.device_id() != crate::device_id::P9 {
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
            match t.setup_queue(0, Q_SIZE, event_idx, &self.hal) {
                Some(v) => v,
                None => return false,
            }
        };
        self.queue = Some(q);
        let (Some(out), Some(inb)) = (
            unsafe { self.hal.dma_alloc(OUT_BUF_LEN, 4096) },
            unsafe { self.hal.dma_alloc(IN_BUF_LEN, 4096) },
        ) else {
            return false;
        };
        self.out_buf = Some(out);
        self.in_buf = Some(inb);
        // Read the mount tag from config space: u16 tag_len + bytes.
        if let Some(t) = transport(&self.hal, &self.cfg) {
            let lo = t.config_read8(0).unwrap_or(0) as usize;
            let hi = t.config_read8(1).unwrap_or(0) as usize;
            let mut len = lo | (hi << 8);
            if len > self.tag.len() {
                len = self.tag.len();
            }
            for i in 0..len {
                self.tag[i] = t.config_read8(2 + i).unwrap_or(0);
            }
            self.tag_len = len;
        }
        if let Some(t) = transport(&self.hal, &self.cfg) {
            t.driver_ok();
        }
        self.next_tag = 1;
        self.next_fid = 1;
        true
    }

    /// Send one 9P frame (`out_len` bytes in `out_buf`) and wait for the response. Returns the
    /// response length in `in_buf`.
    fn transact(&mut self, out_len: usize) -> P9Result<usize> {
        let (Some(ob), Some(ib)) = (self.out_buf, self.in_buf) else {
            return Err(P9Error(5));
        };
        let Some(q) = self.queue.as_mut() else { return Err(P9Error(19)) };
        let Some(h_out) = q.alloc_desc() else { return Err(P9Error(16)) };
        let Some(h_in) = q.alloc_desc() else { q.free_chain(h_out); return Err(P9Error(16)) };
        q.set_desc(h_out, ob.dma, out_len as u32, DESC_F_NEXT, h_in);
        q.set_desc(h_in, ib.dma, IN_BUF_LEN as u32, DESC_F_WRITE, u16::MAX);
        unsafe {
            self.hal.dma_sync_for_device(&ob);
            self.hal.dma_sync_for_device(&ib);
        }
        unsafe { q.publish(&self.hal, h_out) };

        if let Some(t) = transport(&self.hal, &self.cfg) {
            t.notify(0);
        }

        let mut spins = 0u32;
        loop {
            if let Some((id, len)) = self.queue.as_mut().and_then(|q| q.pop_used(&self.hal)) {
                if let Some(q) = self.queue.as_mut() {
                    q.free_chain(id as u16);
                }
                unsafe { self.hal.dma_sync_for_cpu(&ib) };
                return Ok((len as usize).min(IN_BUF_LEN));
            }
            spins += 1;
            if spins > 1_000_000 {
                self.hal.log(0, "p9: request timed out");
                return Err(P9Error(5));
            }
            self.hal.delay_us(50);
        }
    }

    /// Build a request frame (`rtype`, current tag, body written by `body`), send it, validate
    /// the response header (turning `Rlerror` into `Err`), and return the response length in
    /// `in_buf`. The response frame stays in `in_buf` for the caller to decode.
    fn call(&mut self, rtype: u8, body: impl FnOnce(&mut Writer<'_>)) -> P9Result<usize> {
        let Some(ob) = self.out_buf else { return Err(P9Error(5)) };
        let tag = self.next_tag;
        self.next_tag = self.next_tag.wrapping_add(1).max(1);
        let out_len = {
            let slice = unsafe { core::slice::from_raw_parts_mut(ob.virt, OUT_BUF_LEN) };
            let mut w = Writer::new(slice);
            w.u32(0);
            w.u8(rtype);
            w.u16(tag);
            body(&mut w);
            let len = w.pos as u32;
            w.buf[0..4].copy_from_slice(&len.to_le_bytes());
            w.pos
        };
        let n = self.transact(out_len)?;
        let Some(ib) = self.in_buf else { return Err(P9Error(5)) };
        let data = unsafe { core::slice::from_raw_parts(ib.virt, n) };
        if n < p9::HDR_LEN {
            return Err(P9Error(5));
        }
        let size = u32::from_le_bytes([data[0], data[1], data[2], data[3]]) as usize;
        if size < p9::HDR_LEN || size > n {
            return Err(P9Error(5));
        }
        if data[4] == msg::RLERROR {
            let mut r = Reader::new(&data[p9::HDR_LEN..size]);
            return Err(P9Error(r.u32().unwrap_or(5)));
        }
        Ok(size)
    }

    fn resp(&self, len: usize) -> &[u8] {
        match self.in_buf {
            Some(ib) => unsafe { core::slice::from_raw_parts(ib.virt, len) },
            None => &[],
        }
    }
}

fn with_dev<R>(f: impl FnOnce(&mut P9State) -> R) -> Option<R> {
    unsafe {
        let ptr = core::ptr::addr_of_mut!(P9);
        (*ptr).as_mut().map(f)
    }
}

unsafe fn init_with(hal: *const crate::hal::HalTable, cfg: P9TransportCfg) -> i32 {
    if hal.is_null() || IN_USE.swap(true, Ordering::SeqCst) {
        return -1;
    }
    let mut st = P9State {
        hal: HalPtr(hal),
        cfg,
        queue: None,
        negotiated: 0,
        out_buf: None,
        in_buf: None,
        tag: [0; 64],
        tag_len: 0,
        next_tag: 1,
        next_fid: 1,
    };
    if !st.init() {
        IN_USE.store(false, Ordering::SeqCst);
        return -2;
    }
    P9 = Some(st);
    0
}

/// C ABI: initialise a virtio-9p PCI modern device. Returns 0 on success.
#[no_mangle]
pub unsafe extern "C" fn virtio_p9_init_pci(
    hal: *const crate::hal::HalTable,
    bars: *const BarMap,
) -> i32 {
    if bars.is_null() {
        return -1;
    }
    init_with(hal, P9TransportCfg::Pci { bars: *bars })
}

/// C ABI: initialise a virtio-9p MMIO device at `base`.
#[no_mangle]
pub unsafe extern "C" fn virtio_p9_init(hal: *const crate::hal::HalTable, base: usize) -> i32 {
    init_with(hal, P9TransportCfg::Mmio { base })
}

/// C ABI: copy the mount tag into `out` (NUL-terminated when it fits). Returns length or <0.
#[no_mangle]
pub unsafe extern "C" fn virtio_p9_tag(out: *mut u8, cap: usize) -> i32 {
    if out.is_null() || cap == 0 {
        return -1;
    }
    with_dev(|d| {
        let n = d.tag_len.min(cap - 1);
        for i in 0..n {
            *out.add(i) = d.tag[i];
        }
        *out.add(n) = 0;
        n as i32
    })
    .unwrap_or(-1)
}

#[no_mangle]
pub unsafe extern "C" fn virtio_p9_features() -> u64 {
    with_dev(|d| d.negotiated).unwrap_or(0)
}

/// C ABI: allocate a new 9P fid.
#[no_mangle]
pub unsafe extern "C" fn virtio_p9_fid() -> u32 {
    with_dev(|d| {
        let f = d.next_fid;
        d.next_fid += 1;
        f
    })
    .unwrap_or(0)
}

/// C ABI: send a raw 9P frame (complete frame in `out`); the response frame is copied into
/// `in_buf` (up to `cap` bytes). Returns response length or negative errno.
#[no_mangle]
pub unsafe extern "C" fn virtio_p9_request(out: *const u8, out_len: usize, in_buf: *mut u8, cap: usize) -> i32 {
    if out.is_null() || in_buf.is_null() || out_len < p9::HDR_LEN || out_len > OUT_BUF_LEN {
        return -1;
    }
    with_dev(|d| {
        let Some(ob) = d.out_buf else { return -5 };
        let dst = core::slice::from_raw_parts_mut(ob.virt, OUT_BUF_LEN);
        dst[..out_len].copy_from_slice(core::slice::from_raw_parts(out, out_len));
        match d.transact(out_len) {
            Ok(n) => {
                let Some(ib) = d.in_buf else { return -5 };
                let src = core::slice::from_raw_parts(ib.virt, n);
                let c = n.min(cap);
                core::ptr::copy_nonoverlapping(src.as_ptr(), in_buf, c);
                c as i32
            }
            Err(e) => -(e.0 as i32),
        }
    })
    .unwrap_or(-1)
}

/// C ABI: TVERSION. Returns 0 when the server accepts 9P2000.L.
#[no_mangle]
pub unsafe extern "C" fn virtio_p9_version(msize: u32) -> i32 {
    with_dev(|d| match d.call(msg::TVERSION, |w| {
        w.u32(msize);
        w.str("9P2000.L");
    }) {
        Ok(n) => {
            let frame = d.resp(n);
            let mut r = Reader::new(&frame[p9::HDR_LEN..]);
            let _msize = r.u32().unwrap_or(0);
            if r.str().unwrap_or("") == "9P2000.L" { 0 } else { -5 }
        }
        Err(e) => -(e.0 as i32),
    })
    .unwrap_or(-1)
}

/// C ABI: TATTACH. Returns 0 on success.
#[no_mangle]
pub unsafe extern "C" fn virtio_p9_attach(
    fid: u32,
    afid: u32,
    uname: *const u8,
    uname_len: usize,
    aname: *const u8,
    aname_len: usize,
) -> i32 {
    let uname_s = if uname.is_null() {
        ""
    } else {
        core::str::from_utf8(core::slice::from_raw_parts(uname, uname_len)).unwrap_or("")
    };
    let aname_s = if aname.is_null() {
        ""
    } else {
        core::str::from_utf8(core::slice::from_raw_parts(aname, aname_len)).unwrap_or("")
    };
    with_dev(|d| match d.call(msg::TATTACH, |w| {
        w.u32(fid);
        w.u32(afid);
        w.str(uname_s);
        w.str(aname_s);
        w.u32(0); // n_uname
    }) {
        Ok(_) => 0,
        Err(e) => -(e.0 as i32),
    })
    .unwrap_or(-1)
}

/// C ABI: TWALK. Writes the resulting qids (13 bytes each) into `qids` (capacity `max_qids`).
/// Returns the number of qids or negative errno.
#[no_mangle]
pub unsafe extern "C" fn virtio_p9_walk(
    fid: u32,
    newfid: u32,
    names: *const *const u8,
    name_lens: *const usize,
    n_names: usize,
    qids: *mut u8,
    max_qids: usize,
) -> i32 {
    if n_names > 64 {
        return -22;
    }
    let mut names_v: [&str; 64] = [""; 64];
    for i in 0..n_names {
        let p = *names.add(i);
        let l = *name_lens.add(i);
        if !p.is_null() {
            names_v[i] = core::str::from_utf8(core::slice::from_raw_parts(p, l)).unwrap_or("");
        }
    }
    with_dev(|d| match d.call(msg::TWALK, |w| {
        w.u32(fid);
        w.u32(newfid);
        w.u16(n_names as u16);
        for n in names_v.iter().take(n_names) {
            w.str(n);
        }
    }) {
        Ok(len) => {
            let frame = d.resp(len);
            let mut r = Reader::new(&frame[p9::HDR_LEN..]);
            let n = r.u16().unwrap_or(0) as usize;
            let count = n.min(max_qids);
            for i in 0..count {
                let Some(q) = r.qid() else { break };
                if !qids.is_null() {
                    let mut b = [0u8; 13];
                    q.encode(&mut b);
                    core::ptr::copy_nonoverlapping(b.as_ptr(), qids.add(i * 13), 13);
                }
            }
            n as i32
        }
        Err(e) => -(e.0 as i32),
    })
    .unwrap_or(-1)
}

/// C ABI: TLOPEN. Returns the iounit (or 0) or negative errno.
#[no_mangle]
pub unsafe extern "C" fn virtio_p9_lopen(fid: u32, flags: u32) -> i32 {
    with_dev(|d| match d.call(msg::TLOPEN, |w| {
        w.u32(fid);
        w.u32(flags);
    }) {
        Ok(len) => {
            let frame = d.resp(len);
            let mut r = Reader::new(&frame[p9::HDR_LEN..]);
            let _qid = r.qid();
            r.u32().unwrap_or(0) as i32
        }
        Err(e) => -(e.0 as i32),
    })
    .unwrap_or(-1)
}

/// C ABI: TREAD. Reads up to `len` bytes into `out`; returns bytes read or negative errno.
#[no_mangle]
pub unsafe extern "C" fn virtio_p9_read(fid: u32, offset: u64, out: *mut u8, len: u32) -> i32 {
    if out.is_null() || len == 0 {
        return -1;
    }
    with_dev(|d| match d.call(msg::TREAD, |w| {
        w.u32(fid);
        w.u64(offset);
        w.u32(len);
    }) {
        Ok(rlen) => {
            let frame = d.resp(rlen);
            let mut r = Reader::new(&frame[p9::HDR_LEN..]);
            let n = r.u32().unwrap_or(0) as usize;
            if let Some(data) = r.take(n) {
                let c = n.min(len as usize);
                core::ptr::copy_nonoverlapping(data.as_ptr(), out, c);
                c as i32
            } else {
                -5
            }
        }
        Err(e) => -(e.0 as i32),
    })
    .unwrap_or(-1)
}

/// C ABI: TWRITE. Writes `data[..len]` at `offset`; returns bytes written or negative errno.
#[no_mangle]
pub unsafe extern "C" fn virtio_p9_write(fid: u32, offset: u64, data: *const u8, len: u32) -> i32 {
    if data.is_null() || len == 0 {
        return -1;
    }
    let slice = core::slice::from_raw_parts(data, len as usize);
    with_dev(|d| match d.call(msg::TWRITE, |w| {
        w.u32(fid);
        w.u64(offset);
        w.u32(len);
        w.bytes(slice);
    }) {
        Ok(rlen) => {
            let frame = d.resp(rlen);
            let mut r = Reader::new(&frame[p9::HDR_LEN..]);
            r.u32().unwrap_or(0) as i32
        }
        Err(e) => -(e.0 as i32),
    })
    .unwrap_or(-1)
}

/// C ABI: TGETATTR. Writes mode, size, mtime into the output pointers. Returns 0 on success.
#[no_mangle]
pub unsafe extern "C" fn virtio_p9_getattr(
    fid: u32,
    mode: *mut u32,
    size: *mut u64,
    mtime: *mut u64,
) -> i32 {
    with_dev(|d| match d.call(msg::TGETATTR, |w| {
        w.u32(fid);
        w.u64(0xffff_ffff); // request_mask_all (P9_GETATTR_* bits)
    }) {
        Ok(rlen) => {
            let frame = d.resp(rlen);
            let mut r = Reader::new(&frame[p9::HDR_LEN..]);
            let _valid = r.u64();
            let _qid = r.qid();
            let Some(attr) = r.attr() else { return -5 };
            if !mode.is_null() {
                *mode = attr.mode;
            }
            if !size.is_null() {
                *size = attr.size;
            }
            if !mtime.is_null() {
                *mtime = attr.mtime_sec;
            }
            0
        }
        Err(e) => -(e.0 as i32),
    })
    .unwrap_or(-1)
}

/// C ABI: TCLUNK.
#[no_mangle]
pub unsafe extern "C" fn virtio_p9_clunk(fid: u32) -> i32 {
    with_dev(|d| match d.call(msg::TCLUNK, |w| {
        w.u32(fid);
    }) {
        Ok(_) => 0,
        Err(e) => -(e.0 as i32),
    })
    .unwrap_or(-1)
}

/// C ABI: TREADDIR. Calls `cb(ctx, name_ptr, name_len, qid_type, qid_path)` for each entry.
/// Returns the number of entries or negative errno.
#[no_mangle]
pub unsafe extern "C" fn virtio_p9_readdir(
    fid: u32,
    offset: u64,
    count: u32,
    cb: unsafe extern "C" fn(*mut core::ffi::c_void, *const u8, usize, u8, u64),
    ctx: *mut core::ffi::c_void,
) -> i32 {
    with_dev(|d| match d.call(msg::TREADDIR, |w| {
        w.u32(fid);
        w.u64(offset);
        w.u32(count);
    }) {
        Ok(rlen) => {
            let frame = d.resp(rlen);
            let mut r = Reader::new(&frame[p9::HDR_LEN..]);
            let n = r.u32().unwrap_or(0) as usize;
            let Some(mut data) = r.take(n) else { return -5 };
            let mut entries = 0i32;
            while data.len() >= 13 + 8 + 1 + 2 {
                let q = Qid::decode(data);
                let mut er = Reader::new(data);
                let _qid = er.qid();
                let _off = er.u64();
                let _ty = er.u8();
                let Some(name) = er.str() else { break };
                let consumed = er.pos;
                if let Some(q) = q {
                    cb(ctx, name.as_ptr(), name.len(), q.ty, q.path);
                }
                entries += 1;
                data = &data[consumed..];
            }
            entries
        }
        Err(e) => -(e.0 as i32),
    })
    .unwrap_or(-1)
}

/// C ABI: TSTATFS. Writes total blocks/free/blocksize/files into out pointers. Returns 0.
#[no_mangle]
pub unsafe extern "C" fn virtio_p9_statfs(
    fid: u32,
    blocks: *mut u64,
    bfree: *mut u64,
    bsize: *mut u32,
    files: *mut u64,
) -> i32 {
    with_dev(|d| match d.call(msg::TSTATFS, |w| {
        w.u32(fid);
    }) {
        Ok(rlen) => {
            let frame = d.resp(rlen);
            let mut r = Reader::new(&frame[p9::HDR_LEN..]);
            let _ty = r.u32().unwrap_or(0);
            let bs = r.u32().unwrap_or(0);
            let b = r.u64().unwrap_or(0);
            let bf = r.u64().unwrap_or(0);
            let _ba = r.u64().unwrap_or(0);
            let f = r.u64().unwrap_or(0);
            if !blocks.is_null() {
                *blocks = b;
            }
            if !bfree.is_null() {
                *bfree = bf;
            }
            if !bsize.is_null() {
                *bsize = bs;
            }
            if !files.is_null() {
                *files = f;
            }
            0
        }
        Err(e) => -(e.0 as i32),
    })
    .unwrap_or(-1)
}

/// C ABI: tear down the device.
#[no_mangle]
pub unsafe extern "C" fn virtio_p9_shutdown() {
    if let Some(d) = P9.take() {
        if let Some(t) = transport(&d.hal, &d.cfg) {
            t.reset();
        }
        if let Some(q) = d.queue {
            d.hal.dma_free(*q.buffer());
        }
        if let Some(b) = d.out_buf {
            d.hal.dma_free(b);
        }
        if let Some(b) = d.in_buf {
            d.hal.dma_free(b);
        }
    }
    IN_USE.store(false, Ordering::SeqCst);
}
