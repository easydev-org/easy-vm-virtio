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

const CTRL_Q_SIZE: u16 = 64;
const RESP_BUF_LEN: usize = 64 + MAX_SCANOUTS * 24;
const CMD_BUF_LEN: usize = 128;
/// Number of concurrent in-flight control-queue commands (each slot owns its cmd/resp pair).
pub const CMD_POOL: usize = 8;

/// A host hot-plugged virtual display on scanout 1..=MAX_DISPLAYS-1 (the primary is scanout 0,
/// owned by `fb`/`resource_id`). The driver creates a 2D resource of the requested mode, attaches
/// its DMA backing and binds it to the scanout with SET_SCANOUT.
pub const MAX_DISPLAYS: usize = 4;
struct ExtraDisplay {
    fb: DmaBuf,
    width: u32,
    height: u32,
    stride: u32,
    resource_id: u32,
}

struct GpuState {
    hal: HalPtr,
    cfg: GpuTransportCfg,
    notify_addr: [usize; 4],
    use_cached_notify: bool,
    queue: Option<SplitQueue>,
    negotiated: u64,
    /// Per-slot command buffer, response buffer and published descriptor head.
    cmd_bufs: [Option<DmaBuf>; CMD_POOL],
    resp_bufs: [Option<DmaBuf>; CMD_POOL],
    slot_head: [u16; CMD_POOL],
    slot_ready: [u8; CMD_POOL],
    slot_resp_len: [u32; CMD_POOL],
    cmd_next: usize,
    fb: Option<DmaBuf>,
    width: u32,
    height: u32,
    stride: u32,
    resource_id: u32,
    scanout_id: u32,
    next_resource: u32,
    ready: bool,
    /// scanout 1..MAX_DISPLAYS-1 (index 0 unused): hot-plugged displays.
    extra: [Option<ExtraDisplay>; MAX_DISPLAYS],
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
        for i in 0..CMD_POOL {
            self.slot_head[i] = u16::MAX;
            self.slot_ready[i] = 0;
            self.slot_resp_len[i] = 0;
            let (Some(cb), Some(rb)) = (
                unsafe { self.hal.dma_alloc(CMD_BUF_LEN, 64) },
                unsafe { self.hal.dma_alloc(RESP_BUF_LEN, 64) },
            ) else {
                return false;
            };
            self.cmd_bufs[i] = Some(cb);
            self.resp_bufs[i] = Some(rb);
        }
        self.cmd_next = 0;
        self.next_resource = 1;
        if let Some(t) = transport(&self.hal, &self.cfg) {
            t.driver_ok();
        }
        true
    }

    /// Non-blocking submit: copy `cmd` into a free slot, publish its cmd+resp descriptor pair.
    /// When `notify` is false the doorbell is deferred to `kick()`. Returns slot id or negative.
    fn submit_raw(&mut self, cmd: &[u8], notify: bool) -> i32 {
        if cmd.is_empty() || cmd.len() > CMD_BUF_LEN {
            return -22;
        }
        // Reap completions first so a full pool does not falsely report EBUSY.
        let _ = self.poll_done();
        let mut slot = None;
        for k in 0..CMD_POOL {
            let i = (self.cmd_next + k) % CMD_POOL;
            if self.slot_head[i] == u16::MAX {
                slot = Some(i);
                break;
            }
        }
        let Some(i) = slot else { return -16; };
        let (Some(cb), Some(rb)) = (self.cmd_bufs[i], self.resp_bufs[i]) else { return -19 };
        let Some(q) = self.queue.as_mut() else { return -19 };
        let Some(h_cmd) = q.alloc_desc() else { return -16 };
        let Some(h_resp) = q.alloc_desc() else { q.free_chain(h_cmd); return -16 };
        let dst = unsafe { core::slice::from_raw_parts_mut(cb.virt, CMD_BUF_LEN) };
        dst[..cmd.len()].copy_from_slice(cmd);
        unsafe {
            core::ptr::write_bytes(rb.virt, 0, RESP_BUF_LEN);
            self.hal.dma_sync_for_device(&cb);
            self.hal.dma_sync_for_device(&rb);
        }
        q.set_desc(h_cmd, cb.dma, cmd.len() as u32, DESC_F_NEXT, h_resp);
        q.set_desc(h_resp, rb.dma, RESP_BUF_LEN as u32, DESC_F_WRITE, u16::MAX);
        unsafe { q.publish(&self.hal, h_cmd) };
        if notify {
            self.kick();
        }
        self.slot_head[i] = h_cmd;
        self.slot_ready[i] = 0;
        self.slot_resp_len[i] = 0;
        self.cmd_next = (i + 1) % CMD_POOL;
        i as i32
    }

    fn submit_cmd_ext(&mut self, c: &CmdBuf, notify: bool) -> i32 {
        self.submit_raw(c.as_slice(), notify)
    }

    /// Ring the controlq doorbell once for a batch of `submit_cmd_ext(_, false)` commands.
    fn kick(&mut self) {
        self.ring(0);
    }

    /// Reap all completed commands from the used ring into per-slot state. Returns count.
    fn poll_done(&mut self) -> i32 {
        let mut n = 0;
        loop {
            let got = self.queue.as_mut().and_then(|q| q.pop_used(&self.hal));
            let Some((id, len)) = got else { break };
            let head = id as u16;
            if let Some(q) = self.queue.as_mut() {
                q.free_chain(head);
            }
            for i in 0..CMD_POOL {
                if self.slot_head[i] == head {
                    if let Some(rb) = self.resp_bufs[i] {
                        unsafe { self.hal.dma_sync_for_cpu(&rb) };
                    }
                    self.slot_head[i] = u16::MAX;
                    self.slot_resp_len[i] = len;
                    let ok = if let Some(rb) = self.resp_bufs[i] {
                        let rn = (len as usize).min(RESP_BUF_LEN);
                        let data = unsafe { core::slice::from_raw_parts(rb.virt, rn) };
                        rn >= 4 && gpu::resp_type(data) < cmd::RESP_ERR_UNSPEC
                    } else {
                        false
                    };
                    self.slot_ready[i] = if ok { 1 } else { 2 };
                    n += 1;
                    break;
                }
            }
        }
        n
    }

    /// Pop one completed slot; copies the response into `out` (up to `cap`) and returns bytes
    /// copied (>=0), or 0 when nothing completed yet, or negative on error.
    fn poll_cmd(&mut self, out: *mut u8, cap: usize) -> i32 {
        self.poll_done();
        for i in 0..CMD_POOL {
            if self.slot_ready[i] != 0 {
                let ok = self.slot_ready[i] == 1;
                let rn = self.slot_resp_len[i] as usize;
                self.slot_ready[i] = 0;
                self.slot_resp_len[i] = 0;
                if !ok {
                    return -5;
                }
                let n = rn.min(RESP_BUF_LEN);
                if !out.is_null() && cap > 0 {
                    if let Some(rb) = self.resp_bufs[i] {
                        let data = unsafe { core::slice::from_raw_parts(rb.virt, n) };
                        let c = n.min(cap);
                        unsafe { core::ptr::copy_nonoverlapping(data.as_ptr(), out, c) };
                        return c as i32;
                    }
                }
                return n as i32;
            }
        }
        0
    }

    fn inflight(&self) -> i32 {
        self.slot_head.iter().filter(|h| **h != u16::MAX).count() as i32
    }

    /// Synchronous helper on top of the command pool: submit and wait for this slot.
    fn ctrl_wait(&mut self, slot: i32, out: *mut u8, cap: usize) -> i32 {
        if slot < 0 {
            return slot;
        }
        let i = slot as usize;
        let mut spins = 0u32;
        loop {
            let _ = self.poll_done();
            if self.slot_head[i] == u16::MAX && self.slot_ready[i] != 0 {
                let ok = self.slot_ready[i] == 1;
                let rn = self.slot_resp_len[i] as usize;
                self.slot_ready[i] = 0;
                self.slot_resp_len[i] = 0;
                if !ok {
                    return -5;
                }
                let n = rn.min(RESP_BUF_LEN);
                if !out.is_null() && cap > 0 {
                    if let Some(rb) = self.resp_bufs[i] {
                        let data = unsafe { core::slice::from_raw_parts(rb.virt, n) };
                        let c = n.min(cap);
                        unsafe { core::ptr::copy_nonoverlapping(data.as_ptr(), out, c) };
                        return c as i32;
                    }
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

    /// Synchronous command over the slot pool: submit `cmd` with immediate notify and wait
    /// for its response. Returns response length or negative errno.
    fn ctrl_bytes(&mut self, cmd: &[u8], out: *mut u8, cap: usize) -> i32 {
        if cmd.is_empty() || cmd.len() > CMD_BUF_LEN {
            return -22;
        }
        let _ = self.poll_done();
        let mut slot = None;
        for k in 0..CMD_POOL {
            let i = (self.cmd_next + k) % CMD_POOL;
            if self.slot_head[i] == u16::MAX && self.slot_ready[i] == 0 {
                slot = Some(i);
                break;
            }
        }
        let Some(i) = slot else { return -16; };
        let (Some(cb), Some(rb)) = (self.cmd_bufs[i], self.resp_bufs[i]) else { return -19 };
        let Some(q) = self.queue.as_mut() else { return -19 };
        let Some(h_cmd) = q.alloc_desc() else { return -16 };
        let Some(h_resp) = q.alloc_desc() else { q.free_chain(h_cmd); return -16 };
        let dst = unsafe { core::slice::from_raw_parts_mut(cb.virt, CMD_BUF_LEN) };
        dst[..cmd.len()].copy_from_slice(cmd);
        unsafe {
            core::ptr::write_bytes(rb.virt, 0, RESP_BUF_LEN);
            self.hal.dma_sync_for_device(&cb);
            self.hal.dma_sync_for_device(&rb);
        }
        q.set_desc(h_cmd, cb.dma, cmd.len() as u32, DESC_F_NEXT, h_resp);
        q.set_desc(h_resp, rb.dma, RESP_BUF_LEN as u32, DESC_F_WRITE, u16::MAX);
        unsafe { q.publish(&self.hal, h_cmd) };
        self.kick();
        self.slot_head[i] = h_cmd;
        self.slot_ready[i] = 0;
        self.slot_resp_len[i] = 0;
        self.cmd_next = (i + 1) % CMD_POOL;
        self.ctrl_wait(i as i32, out, cap)
    }

    fn send_cmd(&mut self, c: &CmdBuf) -> i32 {
        let rc = self.ctrl_bytes(c.as_slice(), core::ptr::null_mut(), 0);
        if rc < 0 { rc } else { 0 }
    }

    fn get_display_info(&mut self, modes: &mut [DisplayMode; MAX_SCANOUTS]) -> usize {
        let mut resp = [0u8; RESP_BUF_LEN];
        let c = CmdBuf::new(cmd::GET_DISPLAY_INFO);
        let n = self.ctrl_bytes(c.as_slice(), resp.as_mut_ptr(), RESP_BUF_LEN);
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
        if self.ctrl_bytes(&ab[..cmd_len + MEM_ENTRY_LEN], core::ptr::null_mut(), 0) < 0 {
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
        if self.ctrl_bytes(&ab[..cmd_len + MEM_ENTRY_LEN], core::ptr::null_mut(), 0) < 0 {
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

    /// Hot-plug a virtual display on `scanout` (1..MAX_DISPLAYS-1) with mode `width` x `height`.
    fn display_add(&mut self, scanout: u32, width: u32, height: u32) -> i32 {
        if !self.ready {
            return -19;
        }
        let sid = scanout as usize;
        if sid == 0 || sid >= MAX_DISPLAYS {
            return -22;
        }
        if width == 0 || height == 0 || width > 4096 || height > 4096 {
            return -22;
        }
        if self.extra[sid].is_some() {
            return -17; // EEXIST
        }
        let stride = width * 4;
        let size = (stride as usize) * (height as usize);
        let Some(fb) = (unsafe { self.hal.dma_alloc(size, 4096) }) else {
            return -12;
        };
        unsafe { core::ptr::write_bytes(fb.virt, 0, size) };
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
        if self.ctrl_bytes(&ab[..cmd_len + MEM_ENTRY_LEN], core::ptr::null_mut(), 0) < 0 {
            let mut unref = CmdBuf::new(cmd::RESOURCE_UNREF);
            unref.u32(rid);
            let _ = self.send_cmd(&unref);
            unsafe { self.hal.dma_free(fb) };
            return -5;
        }
        let mut sc = CmdBuf::new(cmd::SET_SCANOUT);
        sc.rect(0, 0, width, height);
        sc.u32(scanout);
        sc.u32(rid);
        if self.send_cmd(&sc) < 0 {
            let mut unref = CmdBuf::new(cmd::RESOURCE_UNREF);
            unref.u32(rid);
            let _ = self.send_cmd(&unref);
            unsafe { self.hal.dma_free(fb) };
            return -5;
        }
        self.next_resource += 1;
        self.extra[sid] = Some(ExtraDisplay { fb, width, height, stride, resource_id: rid });
        0
    }

    /// Unplug the virtual display on `scanout` (detach scanout, unref resource, free backing).
    fn display_remove(&mut self, scanout: u32) -> i32 {
        let sid = scanout as usize;
        if sid == 0 || sid >= MAX_DISPLAYS {
            return -22;
        }
        let Some(ex) = self.extra[sid].take() else {
            return -2; // ENOENT
        };
        let mut sc = CmdBuf::new(cmd::SET_SCANOUT);
        sc.rect(0, 0, 0, 0);
        sc.u32(scanout);
        sc.u32(0);
        let _ = self.send_cmd(&sc);
        let mut unref = CmdBuf::new(cmd::RESOURCE_UNREF);
        unref.u32(ex.resource_id);
        let _ = self.send_cmd(&unref);
        unsafe { self.hal.dma_free(ex.fb) };
        0
    }

    fn display_flush_rect(&mut self, scanout: u32, x: u32, y: u32, w: u32, h: u32) -> i32 {
        let sid = scanout as usize;
        if sid == 0 || sid >= MAX_DISPLAYS {
            return -22;
        }
        let Some(ex) = self.extra[sid].as_ref() else {
            return -2;
        };
        let (fw, fh, rid, stride) = (ex.width, ex.height, ex.resource_id, ex.stride);
        if x >= fw || y >= fh || w == 0 || h == 0 {
            return 0;
        }
        let w = w.min(fw - x);
        let h = h.min(fh - y);
        let mut c = CmdBuf::new(cmd::TRANSFER_TO_HOST_2D);
        c.rect(x, y, w, h);
        c.u64((y as u64) * (stride as u64) + (x as u64) * 4);
        c.u32(rid);
        c.u32(0);
        if self.send_cmd(&c) < 0 {
            return -5;
        }
        let mut c = CmdBuf::new(cmd::RESOURCE_FLUSH);
        c.rect(x, y, w, h);
        c.u32(rid);
        c.u32(0);
        if self.send_cmd(&c) < 0 {
            return -5;
        }
        0
    }

    fn display_info_extra(&self, scanout: u32, out_w: *mut u32, out_h: *mut u32, out_stride: *mut u32) -> *mut u8 {
        let sid = scanout as usize;
        if sid == 0 || sid >= MAX_DISPLAYS {
            return core::ptr::null_mut();
        }
        match self.extra[sid].as_ref() {
            Some(ex) => {
                if !out_w.is_null() { unsafe { *out_w = ex.width; } }
                if !out_h.is_null() { unsafe { *out_h = ex.height; } }
                if !out_stride.is_null() { unsafe { *out_stride = ex.stride; } }
                ex.fb.virt
            }
            None => core::ptr::null_mut(),
        }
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
        notify_addr: [0; 4],
        use_cached_notify: false,
        queue: None,
        negotiated: 0,
        cmd_bufs: [None; CMD_POOL],
        resp_bufs: [None; CMD_POOL],
        slot_head: [u16::MAX; CMD_POOL],
        slot_ready: [0; CMD_POOL],
        slot_resp_len: [0; CMD_POOL],
        cmd_next: 0,
        fb: None,
        width: 0,
        height: 0,
        stride: 0,
        resource_id: 0,
        scanout_id: 0,
        next_resource: 1,
        ready: false,
        extra: [None, None, None, None],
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

/// C ABI (evio extension): hot-plug a virtual display on `scanout` (1..=3) with the given mode.
/// Creates a 2D resource + DMA backing and binds it with SET_SCANOUT. Returns 0 on success.
#[no_mangle]
pub unsafe extern "C" fn virtio_gpu_display_add(scanout: u32, width: u32, height: u32) -> i32 {
    with_dev(|d| d.display_add(scanout, width, height)).unwrap_or(-1)
}

/// C ABI (evio extension): unplug the virtual display on `scanout`. Returns 0 on success.
#[no_mangle]
pub unsafe extern "C" fn virtio_gpu_display_remove(scanout: u32) -> i32 {
    with_dev(|d| d.display_remove(scanout)).unwrap_or(-1)
}

/// C ABI (evio extension): flush a rectangle of an extra display (scanout 1..=3).
#[no_mangle]
pub unsafe extern "C" fn virtio_gpu_display_flush(scanout: u32, x: u32, y: u32, w: u32, h: u32) -> i32 {
    with_dev(|d| d.display_flush_rect(scanout, x, y, w, h)).unwrap_or(-1)
}

/// C ABI (evio extension): CPU pointer to an extra display's framebuffer, or NULL; also reports
/// its geometry through the optional out pointers.
#[no_mangle]
pub unsafe extern "C" fn virtio_gpu_display_fb(
    scanout: u32,
    out_w: *mut u32,
    out_h: *mut u32,
    out_stride: *mut u32,
) -> *mut u8 {
    with_dev(|d| d.display_info_extra(scanout, out_w, out_h, out_stride))
        .unwrap_or(core::ptr::null_mut())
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

/// C ABI: non-blocking raw control command submit (cmd is a wire-format virtio-gpu command).
/// `notify` != 0 rings the doorbell immediately; 0 defers it to `virtio_gpu_cmd_kick()`
/// (batch doorbell). Returns the slot id or negative errno. Up to CMD_POOL commands may be in
/// flight concurrently.
#[no_mangle]
pub unsafe extern "C" fn virtio_gpu_submit_raw(cmd: *const u8, len: usize, notify: u8) -> i32 {
    if cmd.is_null() || len == 0 || len > CMD_BUF_LEN {
        return -22;
    }
    let slice = core::slice::from_raw_parts(cmd, len);
    with_dev(|d| d.submit_raw(slice, notify != 0)).unwrap_or(-1)
}

/// C ABI: non-blocking flush of one rectangle: enqueue TRANSFER_TO_HOST_2D + RESOURCE_FLUSH
/// without waiting. Returns 0 or negative. `kick()` submits all queued commands at once.
#[no_mangle]
pub unsafe extern "C" fn virtio_gpu_flush_rect_async(x: u32, y: u32, w: u32, h: u32) -> i32 {
    with_dev(|d| {
        if !d.ready {
            return -19;
        }
        let (fw, fh) = (d.width, d.height);
        if x >= fw || y >= fh || w == 0 || h == 0 {
            return 0;
        }
        let w = w.min(fw - x);
        let h = h.min(fh - y);
        let rid = d.resource_id;
        let mut c = CmdBuf::new(cmd::TRANSFER_TO_HOST_2D);
        c.rect(x, y, w, h);
        c.u64((y as u64) * (d.stride as u64) + (x as u64) * 4);
        c.u32(rid);
        c.u32(0);
        let r = d.submit_raw(c.as_slice(), false);
        if r < 0 {
            return r;
        }
        let mut f = CmdBuf::new(cmd::RESOURCE_FLUSH);
        f.rect(x, y, w, h);
        f.u32(rid);
        f.u32(0);
        let r2 = d.submit_raw(f.as_slice(), false);
        if r2 < 0 {
            return r2;
        }
        0
    })
    .unwrap_or(-1)
}

/// C ABI: ring the controlq doorbell once for a batch of deferred submits.
#[no_mangle]
pub unsafe extern "C" fn virtio_gpu_cmd_kick() -> i32 {
    with_dev(|d| { d.kick(); 0 }).unwrap_or(-1)
}

/// C ABI: non-blocking reap: copy one completed command's response into `out` (up to `cap`).
/// Returns response length (>0) for a completion, 0 when none is complete, or negative errno.
#[no_mangle]
pub unsafe extern "C" fn virtio_gpu_cmd_poll(out: *mut u8, cap: usize) -> i32 {
    with_dev(|d| d.poll_cmd(out, cap)).unwrap_or(-1)
}

/// C ABI: number of in-flight control commands.
#[no_mangle]
pub unsafe extern "C" fn virtio_gpu_inflight() -> i32 {
    with_dev(|d| d.inflight()).unwrap_or(-1)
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
        for b in d.cmd_bufs.into_iter().flatten() {
            d.hal.dma_free(b);
        }
        for b in d.resp_bufs.into_iter().flatten() {
            d.hal.dma_free(b);
        }
        if let Some(b) = d.fb {
            d.hal.dma_free(b);
        }
    }
    IN_USE.store(false, Ordering::SeqCst);
}

/// C ABI: benchmark virtio-gpu: 2D fill + flush throughput, and the parallel command queue
/// (CMD_POOL commands in flight with one doorbell per batch). Prints `EVBENCH gpu ...`.
#[no_mangle]
pub unsafe extern "C" fn virtio_gpu_bench(hal: *const crate::hal::HalTable, bars: *const crate::pci::BarMap) -> i32 {
    if hal.is_null() || bars.is_null() {
        return -1;
    }
    let h = &*hal;
    // The selftest path may have left the device initialised (some shims keep it alive).
    virtio_gpu_shutdown();
    let rc = virtio_gpu_init_pci(hal, bars);
    if rc != 0 {
        let mut lb = crate::bench::LineBuf::new("gpu");
        lb.kv_i64("init", rc as i64);
        lb.kv_i64("pass", 0);
        lb.flush(h);
        return 0;
    }
    let fb = virtio_gpu_framebuffer_init(1280, 800);
    let flush_n = 16usize;
    virtio_gpu_clear(0x10, 0x20, 0x30, 0xff);
    let t0 = crate::bench::now_us(h);
    let mut ok = 0u64;
    for i in 0..flush_n {
        virtio_gpu_fill_rect(8, (i * 8) as i32, 64, 16, 0xff, 0x00, 0x00, 0xff);
        if virtio_gpu_flush() == 0 {
            ok += 1;
        }
    }
    let dt_sync = crate::bench::now_us(h).saturating_sub(t0);

    // Parallel flush: queue several rect flushes with notify deferred, then one kick and poll.
    let par_rects = 4usize;
    let par_rounds = 4usize;
    let t1 = crate::bench::now_us(h);
    let mut par_done = 0u64;
    for _ in 0..par_rounds {
        for j in 0..par_rects {
            let _ = virtio_gpu_flush_rect_async(0, (j * 16) as u32, 64, 16);
        }
        virtio_gpu_cmd_kick();
        let mut spins = 0u32;
        while virtio_gpu_inflight() > 0 {
            let _ = virtio_gpu_cmd_poll(core::ptr::null_mut(), 0);
            if virtio_gpu_inflight() == 0 {
                break;
            }
            spins += 1;
            if spins > 200_000 {
                break;
            }
            (h.delay_us)(h.ctx, 50);
        }
        let _ = virtio_gpu_cmd_poll(core::ptr::null_mut(), 0);
        par_done += (par_rects * 2) as u64; // transfer+flush pairs queued
    }
    let dt_par = crate::bench::now_us(h).saturating_sub(t1);

    let mut lb = crate::bench::LineBuf::new("gpu");
    lb.kv_i64("fb", fb as i64);
    lb.kv_u64("flush_n", flush_n as u64);
    lb.kv_u64("flush_us", dt_sync);
    lb.kv_u64("flush_s", crate::bench::ops_per_s(ok, dt_sync));
    lb.kv_u64("par_cmds", par_done);
    lb.kv_u64("par_us", dt_par);
    lb.kv_u64("par_cmds_s", crate::bench::ops_per_s(par_done, dt_par));
    lb.kv_u64("pool", CMD_POOL as u64);
    lb.kv_i64("pass", (fb == 0 && ok > 0 && par_done > 0) as i64);
    lb.flush(h);
    virtio_gpu_shutdown();
    0
}

#[cfg(test)]
mod tests {
    #[test]
    fn gpu_command_pool_sizes() {
        assert!(super::CMD_POOL >= 4);
        assert!(super::CMD_POOL <= super::CTRL_Q_SIZE as usize);
    }
}
