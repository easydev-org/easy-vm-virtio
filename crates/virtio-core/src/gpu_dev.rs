//! virtio-gpu 2D device driver (pure software linear framebuffer, no 3D/virgl) with a C ABI.
//!
//! Brings up a virtio-gpu device (PCI modern or MMIO), uses the controlq (0) for 2D commands and
//! the cursorq (1) is unused. The framebuffer is a single DMA allocation that is attached to a
//! 2D resource, transferred to the host and scanned out. A tiny 5x7 software font is included so
//! shims can paint text into the framebuffer without any GPU acceleration.

use crate::features::*;
use crate::gpu::{self, cfg, cmd, format, CmdBuf, DisplayMode, HDR_LEN, MAX_SCANOUTS, MEM_ENTRY_LEN};
use crate::hal::{DmaBuf, Hal};
use crate::pci::{BarMap, VirtioPci};
use crate::queue::{SplitQueue, DESC_F_NEXT, DESC_F_WRITE};
use crate::serial_dev::HalPtr;
use crate::transport::DevTransport;
use core::sync::atomic::{AtomicBool, Ordering};

/// Where the virtio-gpu device lives.
#[derive(Clone, Copy)]
pub enum GpuTransportCfg {
    Mmio { base: usize },
    Pci { bars: BarMap },
}

const CTRL_Q_SIZE: u16 = 16;
const RESP_BUF_LEN: usize = 64 + MAX_SCANOUTS * 24;
const CMD_BUF_LEN: usize = 128;

struct GpuState {
    hal: HalPtr,
    cfg: GpuTransportCfg,
    queue: Option<SplitQueue>,
    negotiated: u64,
    cmd_buf: Option<DmaBuf>,
    resp_buf: Option<DmaBuf>,
    fb: Option<DmaBuf>,
    width: u32,
    height: u32,
    stride: u32,
    resource_id: u32,
    scanout_id: u32,
    next_resource: u32,
    ready: bool,
}

static mut GPU: Option<GpuState> = None;
static IN_USE: AtomicBool = AtomicBool::new(false);

fn transport<'a>(hal: &'a HalPtr, cfg: &GpuTransportCfg) -> Option<DevTransport<'a>> {
    match *cfg {
        GpuTransportCfg::Mmio { base } => {
            Some(DevTransport::Mmio(unsafe { crate::mmio::Mmio::probe(hal, base) }?))
        }
        GpuTransportCfg::Pci { bars } => {
            Some(DevTransport::Pci(unsafe { VirtioPci::probe(hal, bars) }?))
        }
    }
}

impl GpuState {
    fn init(&mut self) -> bool {
        let wanted = VERSION_1 | RING_INDIRECT_DESC | RING_EVENT_IDX | EVIO_ALL;
        let negotiated = {
            let t = match transport(&self.hal, &self.cfg) {
                Some(t) => t,
                None => return false,
            };
            if t.device_id() != crate::device_id::GPU {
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
            match t.setup_queue(0, CTRL_Q_SIZE, event_idx, &self.hal) {
                Some(v) => v,
                None => return false,
            }
        };
        self.queue = Some(q);
        let (Some(cb), Some(rb)) = (
            unsafe { self.hal.dma_alloc(CMD_BUF_LEN, 64) },
            unsafe { self.hal.dma_alloc(RESP_BUF_LEN, 64) },
        ) else {
            return false;
        };
        self.cmd_buf = Some(cb);
        self.resp_buf = Some(rb);
        self.next_resource = 1;
        if let Some(t) = transport(&self.hal, &self.cfg) {
            t.driver_ok();
        }
        true
    }

    /// Send one control command (`cmd_len` bytes in cmd_buf), wait for the response, and copy
    /// it into `out` (up to `cap` bytes). Returns response length or negative errno.
    fn ctrl(&mut self, cmd_len: usize, out: *mut u8, cap: usize) -> i32 {
        let (Some(cb), Some(rb)) = (self.cmd_buf, self.resp_buf) else {
            return -19;
        };
        let Some(q) = self.queue.as_mut() else { return -19 };
        let Some(h_cmd) = q.alloc_desc() else { return -16 };
        let Some(h_resp) = q.alloc_desc() else { q.free_chain(h_cmd); return -16 };
        unsafe { core::ptr::write_bytes(rb.virt, 0, RESP_BUF_LEN) };
        unsafe {
            self.hal.dma_sync_for_device(&cb);
            self.hal.dma_sync_for_device(&rb);
        }
        q.set_desc(h_cmd, cb.dma, cmd_len as u32, DESC_F_NEXT, h_resp);
        q.set_desc(h_resp, rb.dma, RESP_BUF_LEN as u32, DESC_F_WRITE, u16::MAX);
        unsafe { q.publish(&self.hal, h_cmd) };
        if let Some(t) = transport(&self.hal, &self.cfg) {
            t.notify(0);
        }
        let mut spins = 0u32;
        loop {
            if let Some((id, len)) = self.queue.as_mut().and_then(|q| q.pop_used(&self.hal)) {
                if let Some(q) = self.queue.as_mut() {
                    q.free_chain(id as u16);
                }
                unsafe { self.hal.dma_sync_for_cpu(&rb) };
                let n = (len as usize).min(RESP_BUF_LEN);
                let data = unsafe { core::slice::from_raw_parts(rb.virt, n) };
                let ty = gpu::resp_type(data);
                if ty >= cmd::RESP_ERR_UNSPEC {
                    return -5;
                }
                if !out.is_null() && cap > 0 {
                    let c = n.min(cap);
                    unsafe { core::ptr::copy_nonoverlapping(data.as_ptr(), out, c) };
                }
                return n as i32;
            }
            spins += 1;
            if spins > 200_000 {
                self.hal.log(0, "gpu: controlq timeout");
                return -5;
            }
            self.hal.delay_us(50);
        }
    }

    fn send_cmd(&mut self, c: &CmdBuf) -> i32 {
        let Some(cb) = self.cmd_buf else { return -19 };
        let slice = unsafe { core::slice::from_raw_parts_mut(cb.virt, CMD_BUF_LEN) };
        let s = c.as_slice();
        slice[..s.len()].copy_from_slice(s);
        self.ctrl(s.len(), core::ptr::null_mut(), 0)
    }

    fn get_display_info(&mut self, modes: &mut [DisplayMode; MAX_SCANOUTS]) -> usize {
        let mut resp = [0u8; RESP_BUF_LEN];
        let c = CmdBuf::new(cmd::GET_DISPLAY_INFO);
        let Some(cb) = self.cmd_buf else { return 0 };
        let slice = unsafe { core::slice::from_raw_parts_mut(cb.virt, CMD_BUF_LEN) };
        let s = c.as_slice();
        slice[..s.len()].copy_from_slice(s);
        let n = self.ctrl(s.len(), resp.as_mut_ptr(), RESP_BUF_LEN);
        if n < 0 {
            return 0;
        }
        gpu::decode_display_info(&resp[..n as usize], modes)
    }

    fn setup_fb(&mut self, width: u32, height: u32, scanout: bool) -> i32 {
        let stride = width * 4;
        let size = (stride as usize) * (height as usize);
        let Some(fb) = (unsafe { self.hal.dma_alloc(size, 4096) }) else {
            return -12;
        };
        self.fb = Some(fb);
        self.width = width;
        self.height = height;
        self.stride = stride;
        let rid = self.next_resource;
        self.next_resource += 1;
        self.resource_id = rid;
        self.scanout_id = 0;

        // RESOURCE_CREATE_2D
        let mut c = CmdBuf::new(cmd::RESOURCE_CREATE_2D);
        c.u32(rid);
        c.u32(format::B8G8R8A8_UNORM);
        c.u32(width);
        c.u32(height);
        if self.send_cmd(&c) < 0 {
            return -5;
        }
        // RESOURCE_ATTACH_BACKING: cmd + mem_entry in one buffer.
        let mut ab = [0u8; 128];
        let mut c = CmdBuf::new(cmd::RESOURCE_ATTACH_BACKING);
        c.u32(rid);
        c.u32(1);
        let cmd_len = c.as_slice().len();
        ab[..cmd_len].copy_from_slice(c.as_slice());
        ab[cmd_len..cmd_len + 8].copy_from_slice(&fb.dma.to_le_bytes());
        ab[cmd_len + 8..cmd_len + 12].copy_from_slice(&(size as u32).to_le_bytes());
        ab[cmd_len + 12..cmd_len + 16].copy_from_slice(&0u32.to_le_bytes());
        let Some(cb) = self.cmd_buf else { return -19 };
        let dst = unsafe { core::slice::from_raw_parts_mut(cb.virt, CMD_BUF_LEN) };
        dst[..cmd_len + MEM_ENTRY_LEN].copy_from_slice(&ab[..cmd_len + MEM_ENTRY_LEN]);
        if self.ctrl(cmd_len + MEM_ENTRY_LEN, core::ptr::null_mut(), 0) < 0 {
            return -5;
        }
        // SET_SCANOUT (optional: a shim that has its own console display can keep the
        // framebuffer off-screen and still exercise the 2D transfer/flush path)
        if scanout {
            let mut c = CmdBuf::new(cmd::SET_SCANOUT);
            c.rect(0, 0, width, height);
            c.u32(0); // scanout id
            c.u32(rid);
            if self.send_cmd(&c) < 0 {
                return -5;
            }
        }
        self.ready = true;
        self.flush();
        0
    }

    /// Replace the current scanout resource with a new width x height surface.
    /// Creates a new 2D resource + DMA backing, binds it to scanout 0, then drops the old one.
    /// On failure the old framebuffer/resource stays active.
    fn resize_fb(&mut self, width: u32, height: u32) -> i32 {
        if !self.ready {
            return -19;
        }
        if width == 0 || height == 0 || width > 4096 || height > 4096 {
            return -22;
        }
        if width == self.width && height == self.height {
            return 0;
        }
        let stride = width * 4;
        let size = (stride as usize) * (height as usize);
        let Some(fb) = (unsafe { self.hal.dma_alloc(size, 4096) }) else {
            return -12;
        };
        let rid = self.next_resource;
        let mut c = CmdBuf::new(cmd::RESOURCE_CREATE_2D);
        c.u32(rid);
        c.u32(format::B8G8R8A8_UNORM);
        c.u32(width);
        c.u32(height);
        if self.send_cmd(&c) < 0 {
            unsafe { self.hal.dma_free(fb) };
            return -5;
        }
        let mut ab = [0u8; 128];
        let mut c = CmdBuf::new(cmd::RESOURCE_ATTACH_BACKING);
        c.u32(rid);
        c.u32(1);
        let cmd_len = c.as_slice().len();
        ab[..cmd_len].copy_from_slice(c.as_slice());
        ab[cmd_len..cmd_len + 8].copy_from_slice(&fb.dma.to_le_bytes());
        ab[cmd_len + 8..cmd_len + 12].copy_from_slice(&(size as u32).to_le_bytes());
        ab[cmd_len + 12..cmd_len + 16].copy_from_slice(&0u32.to_le_bytes());
        let Some(cb) = self.cmd_buf else {
            unsafe { self.hal.dma_free(fb) };
            return -19;
        };
        let dst = unsafe { core::slice::from_raw_parts_mut(cb.virt, CMD_BUF_LEN) };
        dst[..cmd_len + MEM_ENTRY_LEN].copy_from_slice(&ab[..cmd_len + MEM_ENTRY_LEN]);
        if self.ctrl(cmd_len + MEM_ENTRY_LEN, core::ptr::null_mut(), 0) < 0 {
            let mut unref = CmdBuf::new(cmd::RESOURCE_UNREF);
            unref.u32(rid);
            let _ = self.send_cmd(&unref);
            unsafe { self.hal.dma_free(fb) };
            return -5;
        }
        let mut sc = CmdBuf::new(cmd::SET_SCANOUT);
        sc.rect(0, 0, width, height);
        sc.u32(0);
        sc.u32(rid);
        if self.send_cmd(&sc) < 0 {
            let mut unref = CmdBuf::new(cmd::RESOURCE_UNREF);
            unref.u32(rid);
            let _ = self.send_cmd(&unref);
            unsafe { self.hal.dma_free(fb) };
            return -5;
        }
        // Commit the new resource; release the old backing/resource after the scanout moved.
        let old_rid = self.resource_id;
        let old_fb = self.fb.replace(fb);
        self.next_resource += 1;
        self.resource_id = rid;
        self.scanout_id = 0;
        self.width = width;
        self.height = height;
        self.stride = stride;
        if old_rid != 0 {
            let mut unref = CmdBuf::new(cmd::RESOURCE_UNREF);
            unref.u32(old_rid);
            let _ = self.send_cmd(&unref);
        }
        if let Some(old) = old_fb {
            if old.virt != fb.virt {
                unsafe { self.hal.dma_free(old) };
            }
        }
        self.flush();
        0
    }

    fn flush(&mut self) -> i32 {
        self.flush_rect(0, 0, self.width, self.height)
    }

    fn flush_rect(&mut self, x: u32, y: u32, w: u32, h: u32) -> i32 {
        if !self.ready {
            return -19;
        }
        let (fw, fh) = (self.width, self.height);
        if x >= fw || y >= fh || w == 0 || h == 0 {
            return 0;
        }
        let w = w.min(fw - x);
        let h = h.min(fh - y);
        let rid = self.resource_id;
        // TRANSFER_TO_HOST_2D: rect + offset + resource id + reserved.
        // The host copies the rectangle from the backing at (y*stride + x*4).
        let mut c = CmdBuf::new(cmd::TRANSFER_TO_HOST_2D);
        c.rect(x, y, w, h);
        c.u64((y as u64) * (self.stride as u64) + (x as u64) * 4);
        c.u32(rid);
        c.u32(0);
        if self.send_cmd(&c) < 0 {
            return -5;
        }
        // RESOURCE_FLUSH
        let mut c = CmdBuf::new(cmd::RESOURCE_FLUSH);
        c.rect(x, y, w, h);
        c.u32(rid);
        c.u32(0);
        if self.send_cmd(&c) < 0 {
            return -5;
        }
        0
    }

    fn fb_mut(&mut self) -> Option<&mut [u8]> {
        let fb = self.fb?;
        Some(unsafe { core::slice::from_raw_parts_mut(fb.virt, fb.len) })
    }
}

fn with_dev<R>(f: impl FnOnce(&mut GpuState) -> R) -> Option<R> {
    unsafe {
        let ptr = core::ptr::addr_of_mut!(GPU);
        (*ptr).as_mut().map(f)
    }
}

unsafe fn init_with(hal: *const crate::hal::HalTable, cfg: GpuTransportCfg) -> i32 {
    if hal.is_null() || IN_USE.swap(true, Ordering::SeqCst) {
        return -1;
    }
    let mut st = GpuState {
        hal: HalPtr(hal),
        cfg,
        queue: None,
        negotiated: 0,
        cmd_buf: None,
        resp_buf: None,
        fb: None,
        width: 0,
        height: 0,
        stride: 0,
        resource_id: 0,
        scanout_id: 0,
        next_resource: 1,
        ready: false,
    };
    if !st.init() {
        IN_USE.store(false, Ordering::SeqCst);
        return -2;
    }
    GPU = Some(st);
    0
}

/// C ABI: initialise a virtio-gpu PCI modern device. Returns 0 on success.
#[no_mangle]
pub unsafe extern "C" fn virtio_gpu_init_pci(
    hal: *const crate::hal::HalTable,
    bars: *const BarMap,
) -> i32 {
    if bars.is_null() {
        return -1;
    }
    init_with(hal, GpuTransportCfg::Pci { bars: *bars })
}

/// C ABI: initialise a virtio-gpu MMIO device at `base`.
#[no_mangle]
pub unsafe extern "C" fn virtio_gpu_init(hal: *const crate::hal::HalTable, base: usize) -> i32 {
    init_with(hal, GpuTransportCfg::Mmio { base })
}

#[no_mangle]
pub unsafe extern "C" fn virtio_gpu_features() -> u64 {
    with_dev(|d| d.negotiated).unwrap_or(0)
}

/// C ABI: query the first enabled display mode. Returns 0 on success.
#[no_mangle]
pub unsafe extern "C" fn virtio_gpu_display_info(x: *mut u32, y: *mut u32, w: *mut u32, h: *mut u32) -> i32 {
    with_dev(|d| {
        let mut modes = [DisplayMode::default(); MAX_SCANOUTS];
        let n = d.get_display_info(&mut modes);
        let mut chosen = None;
        for m in modes.iter().take(n) {
            if m.enabled != 0 && m.width > 0 && m.height > 0 {
                chosen = Some(*m);
                break;
            }
        }
        let Some(m) = chosen else { return -2 };
        if !x.is_null() {
            *x = m.x;
        }
        if !y.is_null() {
            *y = m.y;
        }
        if !w.is_null() {
            *w = m.width;
        }
        if !h.is_null() {
            *h = m.height;
        }
        0
    })
    .unwrap_or(-1)
}

/// C ABI: create a linear 2D framebuffer of `width` x `height` pixels (B8G8R8A8) and scan it out.
/// Returns 0 on success.
#[no_mangle]
pub unsafe extern "C" fn virtio_gpu_framebuffer_init(width: u32, height: u32) -> i32 {
    if width == 0 || height == 0 || width > 4096 || height > 4096 {
        return -22;
    }
    with_dev(|d| d.setup_fb(width, height, true)).unwrap_or(-1)
}

/// C ABI: change the active framebuffer resolution (recreate the 2D resource and re-bind
/// scanout 0). Dimensions must be 1..=4096. Returns 0 on success.
#[no_mangle]
pub unsafe extern "C" fn virtio_gpu_resize(width: u32, height: u32) -> i32 {
    with_dev(|d| d.resize_fb(width, height)).unwrap_or(-1)
}

/// C ABI: like `virtio_gpu_framebuffer_init` but does not bind the resource to a scanout
/// (for hosts/shim consoles that already own the display).
#[no_mangle]
pub unsafe extern "C" fn virtio_gpu_framebuffer_init_noscanout(width: u32, height: u32) -> i32 {
    if width == 0 || height == 0 || width > 4096 || height > 4096 {
        return -22;
    }
    with_dev(|d| d.setup_fb(width, height, false)).unwrap_or(-1)
}

#[no_mangle]
pub unsafe extern "C" fn virtio_gpu_width() -> u32 {
    with_dev(|d| d.width).unwrap_or(0)
}
#[no_mangle]
pub unsafe extern "C" fn virtio_gpu_height() -> u32 {
    with_dev(|d| d.height).unwrap_or(0)
}
#[no_mangle]
pub unsafe extern "C" fn virtio_gpu_stride() -> u32 {
    with_dev(|d| d.stride).unwrap_or(0)
}

/// C ABI: pointer to the CPU-visible framebuffer (stride * height bytes), or NULL.
#[no_mangle]
pub unsafe extern "C" fn virtio_gpu_framebuffer() -> *mut u8 {
    with_dev(|d| d.fb.map(|b| b.virt).unwrap_or(core::ptr::null_mut()))
        .unwrap_or(core::ptr::null_mut())
}

/// C ABI: bus/guest-physical address of the current framebuffer DMA allocation (0 when none).
/// Windows' WDDM display-only miniport reports this as the scanout surface PhysicAddress.
#[no_mangle]
pub unsafe extern "C" fn virtio_gpu_framebuffer_phys() -> u64 {
    with_dev(|d| d.fb.map(|b| b.dma).unwrap_or(0)).unwrap_or(0)
}

/// C ABI: fill the whole framebuffer with one B8G8R8A8 colour (no host transfer).
#[no_mangle]
pub unsafe extern "C" fn virtio_gpu_clear(b: u8, g: u8, r: u8, a: u8) {
    with_dev(|d| {
        let Some(fb) = d.fb_mut() else { return };
        for px in fb.chunks_exact_mut(4) {
            px[0] = b;
            px[1] = g;
            px[2] = r;
            px[3] = a;
        }
    });
}

/// C ABI: fill a rectangle with a B8G8R8A8 colour (clipped to the framebuffer).
#[no_mangle]
pub unsafe extern "C" fn virtio_gpu_fill_rect(x: i32, y: i32, w: i32, h: i32, b: u8, g: u8, r: u8, a: u8) {
    with_dev(|d| {
        let (fw, fh, stride) = (d.width as i32, d.height as i32, d.stride as i32);
        let Some(fb) = d.fb_mut() else { return };
        let x0 = x.max(0).min(fw);
        let y0 = y.max(0).min(fh);
        let x1 = (x + w).max(0).min(fw);
        let y1 = (y + h).max(0).min(fh);
        for yy in y0..y1 {
            for xx in x0..x1 {
                let o = (yy * stride + xx * 4) as usize;
                fb[o] = b;
                fb[o + 1] = g;
                fb[o + 2] = r;
                fb[o + 3] = a;
            }
        }
    });
}

/// C ABI: transfer the framebuffer to the host and flush it to the scanout.
#[no_mangle]
pub unsafe extern "C" fn virtio_gpu_flush() -> i32 {
    with_dev(|d| d.flush()).unwrap_or(-1)
}

/// C ABI: transfer and flush one rectangle (x, y, w, h) of the framebuffer.
#[no_mangle]
pub unsafe extern "C" fn virtio_gpu_flush_rect(x: u32, y: u32, w: u32, h: u32) -> i32 {
    with_dev(|d| d.flush_rect(x, y, w, h)).unwrap_or(-1)
}

/// C ABI: tear down the device.
#[no_mangle]
pub unsafe extern "C" fn virtio_gpu_shutdown() {
    if let Some(d) = GPU.take() {
        if let Some(t) = transport(&d.hal, &d.cfg) {
            t.reset();
        }
        if let Some(q) = d.queue {
            d.hal.dma_free(*q.buffer());
        }
        for b in [d.cmd_buf, d.resp_buf, d.fb].into_iter().flatten() {
            d.hal.dma_free(b);
        }
    }
    IN_USE.store(false, Ordering::SeqCst);
}
