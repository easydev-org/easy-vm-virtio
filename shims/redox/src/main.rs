//! Redox OS userspace driver shim (`evcore`) for the portable Rust virtio core.
//!
//! Redox drivers are userspace scheme services.  This binary uses the modern
//! (`redox-scheme` 0.12 / namespace capability) API:
//!
//! * `Socket::create()` creates a scheme socket in the service's namespace; the
//!   root capability is handed to `init` through `INIT_NOTIFY` (`CallFlags::FD`),
//!   which registers it under the unit's `type = { scheme = "evcore" }` name
//!   (and calls `register_scheme_to_ns`).
//! * `EvScheme` implements `SchemeSync`, exposing:
//!     - `/scheme/evcore/report`   - self-test report (runs the tests once)
//!     - `/scheme/evcore/run`      - write a device name (blk/rng/.../vsock)
//!                                   to run that self-test again
//!     - `/scheme/evcore/status`   - one-line status
//!     - `/scheme/evcore/evrp`     - write `start`/`stop` to attach/detach the
//!                                   virtio-serial EVRP RPC endpoint; while
//!                                   attached the main loop services EVRP frames
//!                                   on the named port (same protocol as the
//!                                   kernel shims)
//! * The `HalTable` uses the modern Redox memory/PCI APIs:
//!     - I/O port access: `/scheme/thisproc/current/open_via_dup` + `Iopl` verb
//!     - BAR MMIO: `/scheme/memory/physical@uc` (`mmap` offset = physical addr)
//!     - DMA: `/scheme/memory/zeroed@wb?phys_contiguous` + `/scheme/memory/translation`
//! * `evcore selftest [blk|rng|balloon|net|serial|input|p9|scsi|gpu|snd|vsock]` runs a self-test once
//!   from a shell and exits.

use std::collections::VecDeque;
use std::ffi::CString;
use std::io::Write;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Mutex;

use libredox::call::MmapArgs;
use libredox::flag;
use redox_scheme::scheme::{SchemeState, SchemeSync};
use redox_scheme::{CallerCtx, OpenResult, RequestKind, Response, SignalBehavior, Socket};
use syscall::dirent::{DirEntry as DirentEntry, DirentBuf, DirentKind};
use syscall::error::{Error, Result};
use syscall::flag::{EventFlags, O_RDONLY, O_RDWR};
use syscall::schemev2::NewFdFlags;
use syscall::{
    Stat, EBADF, EISDIR, ENOENT, ENOTDIR, EOPNOTSUPP, ESPIPE, MODE_DIR, MODE_FILE,
};

use virtio_core::hal::{DmaBuf, HalTable};
use virtio_core::pci::BarMap;
use virtio_core::serial_rpc::{self, EvrpStr, FileOpsTable};

fn lerr(e: libredox::error::Error) -> Error {
    Error::new(e.errno())
}

const PCI_CONFIG_ADDRESS: u16 = 0xCF8;
const PCI_CONFIG_DATA: u16 = 0xCFC;

#[inline]
unsafe fn outl(port: u16, val: u32) {
    core::arch::asm!("out dx, eax", in("dx") port, in("eax") val, options(nomem, nostack));
}
#[inline]
unsafe fn inl(port: u16) -> u32 {
    let v: u32;
    core::arch::asm!("in eax, dx", out("eax") v, in("dx") port, options(nomem, nostack));
    v
}

fn pci_addr(bus: u8, dev: u8, func: u8, off: u16) -> u32 {
    0x8000_0000 | ((bus as u32) << 16) | ((dev as u32) << 11) | ((func as u32) << 8)
        | ((off as u32) & 0xFC)
}
unsafe fn cfg_read32(bus: u8, dev: u8, func: u8, off: u16) -> u32 {
    outl(PCI_CONFIG_ADDRESS, pci_addr(bus, dev, func, off));
    inl(PCI_CONFIG_DATA)
}
unsafe fn cfg_write32(bus: u8, dev: u8, func: u8, off: u16, v: u32) {
    outl(PCI_CONFIG_ADDRESS, pci_addr(bus, dev, func, off));
    outl(PCI_CONFIG_DATA, v);
}

/// Request I/O port access (IN/OUT) from the kernel using the modern
/// `proc` scheme verb (`ProcSchemeVerb::Iopl`).
fn acquire_ioport_rights() -> Result<()> {
    extern "C" {
        fn redox_cur_thrfd_v0() -> usize;
    }
    let kernel_fd = libredox::call::dup(unsafe { redox_cur_thrfd_v0() }, b"open_via_dup")
        .map_err(lerr)?;
    let rc = libredox::call::call_wo(
        kernel_fd,
        &[],
        syscall::CallFlags::empty(),
        &[syscall::ProcSchemeVerb::Iopl as u64],
    );
    let _ = libredox::call::close(kernel_fd);
    rc.map(|_| ()).map_err(lerr)
}

struct PciDev {
    bus: u8,
    dev: u8,
    func: u8,
    device_id: u16,
}

struct HalCtx {
    bus: u8,
    dev: u8,
    func: u8,
}

unsafe extern "C" fn h_mmio_read8(_ctx: *mut core::ffi::c_void, a: usize) -> u8 {
    core::ptr::read_volatile(a as *const u8)
}
unsafe extern "C" fn h_mmio_write8(_ctx: *mut core::ffi::c_void, a: usize, v: u8) {
    core::ptr::write_volatile(a as *mut u8, v);
}
unsafe extern "C" fn h_mmio_read16(_ctx: *mut core::ffi::c_void, a: usize) -> u16 {
    core::ptr::read_volatile(a as *const u16)
}
unsafe extern "C" fn h_mmio_write16(_ctx: *mut core::ffi::c_void, a: usize, v: u16) {
    core::ptr::write_volatile(a as *mut u16, v);
}
unsafe extern "C" fn h_mmio_read32(_ctx: *mut core::ffi::c_void, a: usize) -> u32 {
    core::ptr::read_volatile(a as *const u32)
}
unsafe extern "C" fn h_mmio_write32(_ctx: *mut core::ffi::c_void, a: usize, v: u32) {
    core::ptr::write_volatile(a as *mut u32, v);
}
unsafe extern "C" fn h_pci_read_config(ctx: *mut core::ffi::c_void, off: u16, len: u8) -> u32 {
    let c = &*(ctx as *const HalCtx);
    let raw = cfg_read32(c.bus, c.dev, c.func, off & !3);
    let shift = ((off & 3) * 8) as u32;
    match len {
        1 => (raw >> shift) & 0xff,
        2 => (raw >> shift) & 0xffff,
        _ => raw,
    }
}
unsafe extern "C" fn h_pci_write_config(ctx: *mut core::ffi::c_void, off: u16, len: u8, val: u32) {
    let c = &*(ctx as *const HalCtx);
    let aligned = off & !3;
    let shift = ((off & 3) * 8) as u32;
    let mut raw = cfg_read32(c.bus, c.dev, c.func, aligned);
    match len {
        1 => raw = (raw & !(0xff << shift)) | ((val & 0xff) << shift),
        2 => raw = (raw & !(0xffff << shift)) | ((val & 0xffff) << shift),
        _ => raw = val,
    }
    cfg_write32(c.bus, c.dev, c.func, aligned, raw);
}

fn memory_fd(name: &str) -> Result<libredox::Fd> {
    libredox::Fd::open(&format!("/scheme/memory/{}", name), flag::O_RDWR, 0).map_err(lerr)
}

unsafe fn mmap_memory(fd: &libredox::Fd, offset: u64, len: usize, flags: u32) -> *mut u8 {
    match libredox::call::mmap(MmapArgs {
        addr: core::ptr::null_mut(),
        length: len,
        prot: flag::PROT_READ | flag::PROT_WRITE,
        flags,
        fd: fd.raw(),
        offset,
    }) {
        Ok(p) => p as *mut u8,
        Err(_) => core::ptr::null_mut(),
    }
}

/// Translate a userspace virtual address to a physical address through the
/// modern `/scheme/memory/translation` handle.
fn virt_to_phys(virt: usize) -> Result<usize> {
    let fd = memory_fd("translation")?;
    let mut buf = virt.to_ne_bytes();
    libredox::call::call_ro(fd.raw(), &mut buf, syscall::CallFlags::empty(), &[])
        .map_err(lerr)?;
    Ok(usize::from_ne_bytes(buf))
}

unsafe extern "C" fn h_dma_alloc(
    _ctx: *mut core::ffi::c_void,
    len: usize,
    align: usize,
    out: *mut DmaBuf,
) -> bool {
    let page = 4096usize;
    let size = (len.max(align).max(page) + page - 1) & !(page - 1);
    let fd = match memory_fd("zeroed@wb?phys_contiguous") {
        Ok(f) => f,
        Err(_) => return false,
    };
    let ptr = mmap_memory(&fd, 0, size, flag::MAP_PRIVATE);
    drop(fd);
    if ptr.is_null() {
        return false;
    }
    let phys = match virt_to_phys(ptr as usize) {
        Ok(p) => p,
        Err(_) => {
            let _ = unsafe { libredox::call::munmap(ptr as *mut (), size) };
            return false;
        }
    };
    *out = DmaBuf { virt: ptr, dma: phys as u64, len: size };
    true
}
unsafe extern "C" fn h_dma_free(_ctx: *mut core::ffi::c_void, b: *const DmaBuf) {
    let b = &*b;
    if !b.virt.is_null() && b.len > 0 {
        let _ = libredox::call::munmap(b.virt as *mut (), b.len);
    }
}
unsafe extern "C" fn h_dma_sync_for_device(_ctx: *mut core::ffi::c_void, _b: *const DmaBuf) {}
unsafe extern "C" fn h_dma_sync_for_cpu(_ctx: *mut core::ffi::c_void, _b: *const DmaBuf) {}

extern "C" fn h_now_us(_ctx: *mut core::ffi::c_void) -> u64 {
    let mut ts = libc::timespec { tv_sec: 0, tv_nsec: 0 };
    unsafe { libc::clock_gettime(libc::CLOCK_MONOTONIC, &mut ts) };
    ((ts.tv_sec as u64) * 1_000_000) + ((ts.tv_nsec as u64) / 1000)
}
extern "C" fn h_delay_us(_ctx: *mut core::ffi::c_void, us: u32) {
    let start = h_now_us(core::ptr::null_mut());
    while h_now_us(core::ptr::null_mut()) < start + us as u64 {
        core::hint::spin_loop();
    }
}
extern "C" fn h_page_size(_ctx: *mut core::ffi::c_void) -> usize {
    4096
}
extern "C" fn h_log(_ctx: *mut core::ffi::c_void, level: u8, msg: *const u8, len: usize) {
    let s = unsafe { core::slice::from_raw_parts(msg, len) };
    let s = String::from_utf8_lossy(s);
    // Mirror to a file under /tmp so headless tests can observe logs even after the VGA
    // console is taken over by a display driver (vesad).
    if let Ok(mut f) = std::fs::OpenOptions::new().create(true).append(true).open("/tmp/evcore.log") {
        let _ = writeln!(f, "[{}] {}", level, s.trim_end());
    }
    let _ = writeln!(std::io::stderr(), "evcore-redox[{}]: {}", level, s.trim_end());
}

fn map_bars(dev: &PciDev, bars: &mut BarMap) -> bool {
    let mut i = 0usize;
    while i < 6 {
        let off = (0x10 + i * 4) as u16;
        let bar = unsafe { cfg_read32(dev.bus, dev.dev, dev.func, off) };
        if bar & 1 != 0 {
            i += 1;
            continue; // I/O BAR
        }
        let kind = (bar >> 1) & 3;
        if kind == 1 {
            i += 1;
            continue;
        }
        let is64 = kind == 2;
        let (addr, size) = if is64 && i + 1 < 6 {
            let off_hi = (0x10 + (i + 1) * 4) as u16;
            let hi = unsafe { cfg_read32(dev.bus, dev.dev, dev.func, off_hi) };
            let full = ((hi as u64) << 32) | (bar as u64 & !0xf);
            if full == 0 {
                i += 2;
                continue;
            }
            unsafe {
                cfg_write32(dev.bus, dev.dev, dev.func, off, 0xffff_ffff);
                cfg_write32(dev.bus, dev.dev, dev.func, off_hi, 0xffff_ffff);
                let lo_mask = cfg_read32(dev.bus, dev.dev, dev.func, off) & !0xf;
                let hi_mask = cfg_read32(dev.bus, dev.dev, dev.func, off_hi);
                cfg_write32(dev.bus, dev.dev, dev.func, off, bar);
                cfg_write32(dev.bus, dev.dev, dev.func, off_hi, hi);
                let mask = ((hi_mask as u64) << 32) | (lo_mask as u64);
                (full, (!mask).wrapping_add(1))
            }
        } else {
            let full = bar as u64 & !0xf;
            if full == 0 {
                i += 1;
                continue;
            }
            unsafe {
                cfg_write32(dev.bus, dev.dev, dev.func, off, 0xffff_ffff);
                let lo_mask = cfg_read32(dev.bus, dev.dev, dev.func, off) & !0xf;
                cfg_write32(dev.bus, dev.dev, dev.func, off, bar);
                (full, lo_mask.wrapping_neg() as u64)
            }
        };
        let page = 4096usize;
        // Do not map huge device framebuffer BARs (e.g. virtio-gpu BAR0); the core only
        // uses the small common/notify/device-config BARs and allocates its own DMA buffers.
        if size > 1024 * 1024 {
            if is64 && i + 1 < 6 {
                i += 2;
            } else {
                i += 1;
            }
            continue;
        }
        let map_len = ((size as usize).max(page) + page - 1) & !(page - 1);
        let fd = match memory_fd("physical@uc") {
            Ok(f) => f,
            Err(_) => return false,
        };
        let ptr = unsafe { mmap_memory(&fd, addr, map_len, flag::MAP_SHARED) };
        drop(fd);
        if ptr.is_null() {
            return false;
        }
        bars.bases[i] = ptr as usize;
        if is64 && i + 1 < 6 {
            bars.bases[i + 1] = ptr as usize;
            i += 2;
        } else {
            i += 1;
        }
    }
    true
}

fn scan_pci() -> Vec<PciDev> {
    let mut out = Vec::new();
    for dev in 0..32u8 {
        for func in 0..8u8 {
            let id = unsafe { cfg_read32(0, dev, func, 0) };
            let vendor = (id & 0xffff) as u16;
            if vendor == 0xffff {
                if func == 0 {
                    break;
                }
                continue;
            }
            let device = (id >> 16) as u16;
            if vendor == 0x1af4 && (0x1040..=0x107f).contains(&device) {
                out.push(PciDev { bus: 0, dev, func, device_id: device });
            }
            let hdr = unsafe { cfg_read32(0, dev, func, 0x0c) };
            if func == 0 && ((hdr >> 16) & 0xff) & 0x80 == 0 {
                break;
            }
        }
    }
    out
}

fn make_hal(ctx_ptr: *mut HalCtx) -> HalTable {
    HalTable {
        ctx: ctx_ptr as *mut core::ffi::c_void,
        mmio_read8: h_mmio_read8,
        mmio_write8: h_mmio_write8,
        mmio_read16: h_mmio_read16,
        mmio_write16: h_mmio_write16,
        mmio_read32: h_mmio_read32,
        mmio_write32: h_mmio_write32,
        pci_read_config: h_pci_read_config,
        pci_write_config: h_pci_write_config,
        dma_alloc: h_dma_alloc,
        dma_free: h_dma_free,
        dma_sync_for_device: h_dma_sync_for_device,
        dma_sync_for_cpu: h_dma_sync_for_cpu,
        now_us: h_now_us,
        delay_us: h_delay_us,
        page_size: h_page_size,
        log: h_log,
    }
}

const SELFTESTS: [&str; 11] = ["blk", "rng", "balloon", "net", "serial", "input", "p9", "scsi", "gpu", "snd", "vsock"];

/// Run the shared core self-tests for every present virtio device (or the
/// selected device when `only` is set), appending results to `report`.
fn run_selftests(only: Option<&str>, report: &mut String) {
    let devs = scan_pci();
    if devs.is_empty() {
        report.push_str("no virtio PCI devices found\n");
        return;
    }
    for dev in devs {
        let typ = (dev.device_id - 0x1040) as u32;
        let name = match typ {
            virtio_core::device_id::NET => "net",
            virtio_core::device_id::BLOCK => "blk",
            virtio_core::device_id::CONSOLE => "serial",
            virtio_core::device_id::RNG => "rng",
            virtio_core::device_id::BALLOON => "balloon",
            virtio_core::device_id::INPUT => "input",
            virtio_core::device_id::P9 => "p9",
            virtio_core::device_id::SCSI => "scsi",
            virtio_core::device_id::GPU => "gpu",
            virtio_core::device_id::SND => "snd",
            virtio_core::device_id::SOCKET => "vsock",
            _ => continue,
        };
        if let Some(o) = only {
            if o != name {
                continue;
            }
        }
        let ctx = Box::new(HalCtx { bus: dev.bus, dev: dev.dev, func: dev.func });
        let ctx_ptr = Box::into_raw(ctx);
        let hal = make_hal(ctx_ptr);
        let mut bars = BarMap::default();
        if !map_bars(&dev, &mut bars) {
            report.push_str(&format!("{}_TEST FAIL (bar map)\n", name.to_uppercase()));
            unsafe { drop(Box::from_raw(ctx_ptr)) };
            continue;
        }
        let cmd = unsafe { cfg_read32(dev.bus, dev.dev, dev.func, 0x04) } & 0xffff;
        unsafe { cfg_write32(dev.bus, dev.dev, dev.func, 0x04, (cmd | 0x6) & !(0x400 | 0x700)) };
        let line = run_one(&dev, &hal, &bars, name, report);
        report.push_str(&line);
        if let Some(o) = only {
            if o == name {
                // keep going to test all matching devices of that type
            }
        }
        unsafe { drop(Box::from_raw(ctx_ptr)) };
    }
}

fn run_one(dev: &PciDev, hal: &HalTable, bars: &BarMap, name: &str, report: &mut String) -> String {
    match name {
        "blk" => {
            let rc = unsafe { virtio_core::blk_dev::virtio_blk_init_pci(hal, bars) };
            if rc != 0 {
                return format!("blk id={:04x} init={} -> BLK_TEST FAIL\n", dev.device_id, rc);
            }
            let cap = unsafe { virtio_core::blk_dev::virtio_blk_capacity() };
            let bs = unsafe { virtio_core::blk_dev::virtio_blk_block_size() };
            let feats = unsafe { virtio_core::blk_dev::virtio_blk_features() };
            let mut buf = [0u8; 512];
            let rn = unsafe { virtio_core::blk_dev::virtio_blk_read(0, buf.as_mut_ptr(), 512) };
            buf.fill(0x5a);
            buf[..22].copy_from_slice(b"BLK-WRITE-TEST-REDOX!!");
            let wn = unsafe { virtio_core::blk_dev::virtio_blk_write(8, buf.as_ptr(), 512) };
            let fl = unsafe { virtio_core::blk_dev::virtio_blk_flush() };
            let mut cmp = [0u8; 512];
            let rn2 = unsafe { virtio_core::blk_dev::virtio_blk_read(8, cmp.as_mut_ptr(), 512) };
            let pass = rn == 512 && wn == 512 && fl == 0 && rn2 == 512 && cmp[..22] == buf[..22];
            unsafe { virtio_core::blk_dev::virtio_blk_shutdown() };
            format!(
                "blk id={:04x} cap={} blksize={} feats=0x{:x} read0={} write={} flush={} readback={} data={} -> BLK_TEST {}\n",
                dev.device_id, cap, bs, feats, rn, wn, fl, rn2,
                String::from_utf8_lossy(&cmp[..22]), if pass { "PASS" } else { "FAIL" }
            )
        }
        "rng" => {
            let rc = unsafe { virtio_core::rng_dev::virtio_rng_init_pci(hal, bars) };
            if rc != 0 {
                return format!("rng id={:04x} init={} -> RNG_TEST FAIL\n", dev.device_id, rc);
            }
            let feats = unsafe { virtio_core::rng_dev::virtio_rng_features() };
            let mut a = [0u8; 32];
            let mut b = [0u8; 32];
            let n1 = unsafe { virtio_core::rng_dev::virtio_rng_read(a.as_mut_ptr(), 32) };
            let n2 = unsafe { virtio_core::rng_dev::virtio_rng_read(b.as_mut_ptr(), 32) };
            let pass = n1 == 32 && n2 == 32 && a != [0u8; 32] && a != b;
            unsafe { virtio_core::rng_dev::virtio_rng_shutdown() };
            format!(
                "rng id={:04x} feats=0x{:x} n1={} n2={} data={:02x}{:02x}{:02x}{:02x} -> RNG_TEST {}\n",
                dev.device_id, feats, n1, n2, a[0], a[1], a[2], a[3],
                if pass { "PASS" } else { "FAIL" }
            )
        }
        "balloon" => {
            let rc = unsafe { virtio_core::balloon_dev::virtio_balloon_init_pci(hal, bars) };
            if rc != 0 {
                return format!("balloon id={:04x} init={} -> BALLOON_TEST FAIL\n", dev.device_id, rc);
            }
            let feats = unsafe { virtio_core::balloon_dev::virtio_balloon_features() };
            let num = unsafe { virtio_core::balloon_dev::virtio_balloon_num_pages() };
            let mut page = DmaBuf { virt: core::ptr::null_mut(), dma: 0, len: 0 };
            let mut ok = false;
            let mut detail = String::new();
            if unsafe { (hal.dma_alloc)(hal.ctx, 4096, 4096, &mut page) } {
                let pfn = (page.dma >> 12) as u32;
                let inf = unsafe { virtio_core::balloon_dev::virtio_balloon_inflate(&pfn, 1) };
                let ai = unsafe { virtio_core::balloon_dev::virtio_balloon_actual() };
                let def = unsafe { virtio_core::balloon_dev::virtio_balloon_deflate(&pfn, 1) };
                let ad = unsafe { virtio_core::balloon_dev::virtio_balloon_actual() };
                let cfg = unsafe { virtio_core::balloon_dev::virtio_balloon_config_actual() };
                ok = inf == 1 && def == 1 && ai == 1 && ad == 0 && cfg == ad;
                detail = format!("inf={} actual_inf={} def={} actual_def={}", inf, ai, def, ad);
                unsafe { (hal.dma_free)(hal.ctx, &page) };
            }
            unsafe { virtio_core::balloon_dev::virtio_balloon_shutdown() };
            format!(
                "balloon id={:04x} feats=0x{:x} num={} {} -> BALLOON_TEST {}\n",
                dev.device_id, feats, num, detail, if ok { "PASS" } else { "FAIL" }
            )
        }
        "net" => {
            let rc = unsafe { virtio_core::net_dev::virtio_net_init_pci(hal, bars) };
            if rc != 0 {
                return format!("net id={:04x} init={} -> NET_TEST FAIL\n", dev.device_id, rc);
            }
            let feats = unsafe { virtio_core::net_dev::virtio_net_features() };
            let mut mac = [0u8; 6];
            unsafe { virtio_core::net_dev::virtio_net_mac(mac.as_mut_ptr()) };
            let link = unsafe { virtio_core::net_dev::virtio_net_link_up() };
            let mut frame = [0u8; 60];
            frame[..6].copy_from_slice(&[0xff; 6]);
            frame[6..12].copy_from_slice(&mac);
            frame[12] = 0x08;
            frame[13] = 0x06;
            frame[14] = 0x00;
            frame[15] = 0x01;
            frame[16] = 0x08;
            frame[17] = 0x00;
            frame[18] = 0x06;
            frame[19] = 0x04;
            frame[20] = 0x00;
            frame[21] = 0x01;
            frame[22..28].copy_from_slice(&mac);
            frame[28..32].copy_from_slice(&[10, 0, 2, 15]);
            frame[38..42].copy_from_slice(&[10, 0, 2, 2]);
            let tx = unsafe { virtio_core::net_dev::virtio_net_tx(frame.as_ptr(), 60) };
            let mut rxbuf = [0u8; 64];
            let rx = unsafe { virtio_core::net_dev::virtio_net_rx(rxbuf.as_mut_ptr(), rxbuf.len()) };
            unsafe { virtio_core::net_dev::virtio_net_shutdown() };
            let pass = tx == 60 && rx >= 0 && mac.iter().any(|&b| b != 0);
            format!(
                "net id={:04x} feats=0x{:x} mac={:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x} link={} tx={} rx={} -> NET_TEST {}\n",
                dev.device_id, feats, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5],
                link, tx, rx, if pass { "PASS" } else { "FAIL" }
            )
        }
        "serial" => {
            let rc = unsafe { virtio_core::serial_dev::virtio_serial_init_pci(hal, bars) };
            eprintln!("evcore-redox: serial init rc={}", rc);
            let mut port = -1;
            if rc == 0 {
                for i in 0..2000 {
                    unsafe { virtio_core::serial_dev::virtio_serial_poll() };
                    port = unsafe { virtio_core::serial_dev::virtio_serial_port() };
                    if port > 0 {
                        break;
                    }
                    if i % 500 == 0 {
                        eprintln!("evcore-redox: serial poll i={} port={}", i, port);
                    }
                    std::thread::sleep(std::time::Duration::from_millis(1));
                }
                unsafe { virtio_core::serial_dev::virtio_serial_shutdown() };
            }
            let pass = rc == 0 && port > 0;
            format!(
                "serial id={:04x} init={} port={} -> SERIAL_TEST {}\n",
                dev.device_id, rc, port, if pass { "PASS" } else { "FAIL" }
            )
        }
        "input" => {
            let rc = unsafe { virtio_core::input_dev::virtio_input_init_pci(hal, bars) };
            if rc != 0 {
                return format!("input id={:04x} init={} -> INPUT_TEST FAIL\n", dev.device_id, rc);
            }
            let feats = unsafe { virtio_core::input_dev::virtio_input_features() };
            let mut name = [0u8; 64];
            let nlen = unsafe { virtio_core::input_dev::virtio_input_name(name.as_mut_ptr(), name.len()) };
            let mut bits = [0u8; 128];
            let brc = unsafe { virtio_core::input_dev::virtio_input_evbits(1, bits.as_mut_ptr()) };
            let has_key = brc == 0 && bits.iter().any(|&b| b != 0);
            let nstr = String::from_utf8_lossy(&name[..nlen.max(0) as usize]).trim_end_matches('\0').to_string();
            unsafe { virtio_core::input_dev::virtio_input_shutdown() };
            let pass = nlen > 0 && has_key;
            format!("input id={:04x} feats=0x{:x} name={:?} has_key={} -> INPUT_TEST {}\n",
                dev.device_id, feats, nstr, has_key, if pass { "PASS" } else { "FAIL" })
        }
        "p9" => {
            let rc = unsafe { virtio_core::p9_dev::virtio_p9_init_pci(hal, bars) };
            if rc != 0 {
                return format!("p9 id={:04x} init={} -> P9_TEST FAIL\n", dev.device_id, rc);
            }
            let feats = unsafe { virtio_core::p9_dev::virtio_p9_features() };
            let mut tag = [0u8; 64];
            let tlen = unsafe { virtio_core::p9_dev::virtio_p9_tag(tag.as_mut_ptr(), tag.len()) };
            let tstr = String::from_utf8_lossy(&tag[..tlen.max(0) as usize]).trim_end_matches('\0').to_string();
            let ver = unsafe { virtio_core::p9_dev::virtio_p9_version(4096) };
            let root_fid = unsafe { virtio_core::p9_dev::virtio_p9_fid() };
            let attach = unsafe {
                virtio_core::p9_dev::virtio_p9_attach(root_fid, 0xffff_ffff, b"".as_ptr(), 0, b"".as_ptr(), 0)
            };
            let mut read_rc = -1;
            let mut data = [0u8; 32];
            if attach == 0 {
                let file_fid = unsafe { virtio_core::p9_dev::virtio_p9_fid() };
                let name = b"hello.txt";
                let names = [name.as_ptr()];
                let lens = [name.len()];
                let w = unsafe {
                    virtio_core::p9_dev::virtio_p9_walk(root_fid, file_fid, names.as_ptr(), lens.as_ptr(), 1, core::ptr::null_mut(), 0)
                };
                if w == 1 {
                    unsafe { virtio_core::p9_dev::virtio_p9_lopen(file_fid, 0) };
                    read_rc = unsafe { virtio_core::p9_dev::virtio_p9_read(file_fid, 0, data.as_mut_ptr(), 32) };
                    unsafe { virtio_core::p9_dev::virtio_p9_clunk(file_fid) };
                }
                let mut mode = 0u32;
                let mut size = 0u64;
                let mut mtime = 0u64;
                unsafe { virtio_core::p9_dev::virtio_p9_getattr(root_fid, &mut mode, &mut size, &mut mtime) };
                unsafe { virtio_core::p9_dev::virtio_p9_clunk(root_fid) };
            }
            let dstr = String::from_utf8_lossy(&data[..read_rc.max(0) as usize]).trim().to_string();
            unsafe { virtio_core::p9_dev::virtio_p9_shutdown() };
            let pass = ver == 0 && attach == 0 && !tstr.is_empty();
            format!("p9 id={:04x} feats=0x{:x} tag={} ver={} attach={} read={} data={:?} -> P9_TEST {}\n",
                dev.device_id, feats, tstr, ver, attach, read_rc, dstr, if pass { "PASS" } else { "FAIL" })
        }
        "scsi" => {
            let rc = unsafe { virtio_core::scsi_dev::virtio_scsi_init_pci(hal, bars) };
            if rc != 0 {
                return format!("scsi id={:04x} init={} -> SCSI_TEST FAIL\n", dev.device_id, rc);
            }
            let feats = unsafe { virtio_core::scsi_dev::virtio_scsi_features() };
            let tur = unsafe { virtio_core::scsi_dev::virtio_scsi_test_unit_ready() };
            let mut inq = [0u8; 36];
            let inq_rc = unsafe { virtio_core::scsi_dev::virtio_scsi_inquiry(inq.as_mut_ptr(), inq.len()) };
            let mut lba = 0u32;
            let mut bs = 0u32;
            let cap = unsafe { virtio_core::scsi_dev::virtio_scsi_read_capacity(&mut lba, &mut bs) };
            let mut wr = 0;
            let mut rd = 0;
            let mut sync = 0;
            let mut data = [0u8; 512];
            let mut match_ok = false;
            if cap == 0 && bs == 512 && lba > 16 {
                let msg = b"SCSI-WRITE-TEST-REDOX";
                data[..msg.len()].copy_from_slice(msg);
                wr = unsafe { virtio_core::scsi_dev::virtio_scsi_write10(8, 1, data.as_ptr(), 512) };
                sync = unsafe { virtio_core::scsi_dev::virtio_scsi_sync_cache() };
                let mut cmp = [0u8; 512];
                rd = unsafe { virtio_core::scsi_dev::virtio_scsi_read10(8, 1, cmp.as_mut_ptr(), 512) };
                match_ok = rd > 0 && cmp[..msg.len()] == *msg;
            }
            unsafe { virtio_core::scsi_dev::virtio_scsi_shutdown() };
            let pass = tur == 0 && inq_rc >= 36 && cap == 0 && wr > 0 && sync == 0 && rd > 0 && match_ok;
            format!("scsi id={:04x} feats=0x{:x} tur={} inq={} cap={} lba={} bs={} wr={} rd={} sync={} -> SCSI_TEST {}\n",
                dev.device_id, feats, tur, inq_rc, cap, lba, bs, wr, rd, sync, if pass { "PASS" } else { "FAIL" })
        }
        "gpu" => {
            eprintln!("evcore-redox: gpu init start");
            let rc = unsafe { virtio_core::gpu_dev::virtio_gpu_init_pci(hal, bars) };
            eprintln!("evcore-redox: gpu init rc={}", rc);
            if rc != 0 {
                return format!("gpu id={:04x} init={} -> GPU_TEST FAIL\n", dev.device_id, rc);
            }
            let feats = unsafe { virtio_core::gpu_dev::virtio_gpu_features() };
            let (mut x, mut y, mut w, mut h) = (0u32, 0u32, 0u32, 0u32);
            let disp = unsafe { virtio_core::gpu_dev::virtio_gpu_display_info(&mut x, &mut y, &mut w, &mut h) };
            eprintln!("evcore-redox: gpu disp rc={} {}x{}", disp, w, h);
            let fb = unsafe { virtio_core::gpu_dev::virtio_gpu_framebuffer_init_noscanout(64, 32) };
            eprintln!("evcore-redox: gpu fb rc={}", fb);
            let mut flush = -1;
            let mut fw = 0;
            let mut fh = 0;
            if fb == 0 {
                fw = unsafe { virtio_core::gpu_dev::virtio_gpu_width() };
                fh = unsafe { virtio_core::gpu_dev::virtio_gpu_height() };
                unsafe { virtio_core::gpu_dev::virtio_gpu_clear(0x10, 0x20, 0x30, 0xff) };
                unsafe { virtio_core::gpu_dev::virtio_gpu_fill_rect(8, 8, 16, 8, 0xff, 0x00, 0x00, 0xff) };
                flush = unsafe { virtio_core::gpu_dev::virtio_gpu_flush() };
            }
            // Leave the device configured: Redox's vesad may already be scanning out our
            // framebuffer, and resetting the device would blank the console.
            let pass = disp == 0 && w > 0 && h > 0 && fb == 0 && flush == 0;
            format!("gpu id={:04x} feats=0x{:x} disp={}x{} fb={}x{} flush={} -> GPU_TEST {}\n",
                dev.device_id, feats, w, h, fw, fh, flush, if pass { "PASS" } else { "FAIL" })
        }
        "snd" => {
            let rc = unsafe { virtio_core::snd_dev::virtio_snd_init_pci(hal, bars) };
            if rc != 0 {
                return format!("snd id={:04x} init={} -> SND_TEST FAIL\n", dev.device_id, rc);
            }
            let feats = unsafe { virtio_core::snd_dev::virtio_snd_features() };
            let (mut jacks, mut streams, mut chmaps, mut controls) = (0u32, 0u32, 0u32, 0u32);
            unsafe { virtio_core::snd_dev::virtio_snd_counts(&mut jacks, &mut streams, &mut chmaps, &mut controls) };
            let mut stream_id = 0u32;
            let mut found = false;
            let mut dir = 0u8;
            for i in 0..streams.min(8) {
                let mut d = 0u8;
                let mut pf = 0u32;
                let mut fm = 0u64;
                let mut rt = 0u64;
                let mut cmin = 0u8;
                let mut cmax = 0u8;
                if unsafe { virtio_core::snd_dev::virtio_snd_pcm_info(i, &mut d, &mut pf, &mut fm, &mut rt, &mut cmin, &mut cmax) } == 0 && d == 0 {
                    stream_id = i;
                    dir = d;
                    found = true;
                    break;
                }
            }
            let mut setup = -1;
            let mut start = -1;
            let mut play = -1;
            let mut stop = -1;
            let mut release = -1;
            if found {
                setup = unsafe { virtio_core::snd_dev::virtio_snd_pcm_setup(stream_id, 4096, 1024, 2, 5, 7) };
                if setup == 0 {
                    start = unsafe { virtio_core::snd_dev::virtio_snd_pcm_start(stream_id, 1) };
                    play = unsafe { virtio_core::snd_dev::virtio_snd_play_silence(stream_id, 256) };
                    stop = unsafe { virtio_core::snd_dev::virtio_snd_pcm_start(stream_id, 0) };
                    release = unsafe { virtio_core::snd_dev::virtio_snd_pcm_release(stream_id) };
                }
            }
            unsafe { virtio_core::snd_dev::virtio_snd_shutdown() };
            let pass = found && setup == 0 && start == 0 && play == 0;
            format!("snd id={:04x} feats=0x{:x} streams={} dir={} setup={} start={} play={} stop={} release={} -> SND_TEST {}\n",
                dev.device_id, feats, streams, dir, setup, start, play, stop, release, if pass { "PASS" } else { "FAIL" })
        }
        "vsock" => {
            let rc = unsafe { virtio_core::vsock_dev::virtio_vsock_init_pci(hal, bars) };
            if rc != 0 {
                return format!("vsock id={:04x} init={} -> VSOCK_TEST FAIL\n", dev.device_id, rc);
            }
            let feats = unsafe { virtio_core::vsock_dev::virtio_vsock_features() };
            let cid = unsafe { virtio_core::vsock_dev::virtio_vsock_guest_cid() };
            let connect = unsafe { virtio_core::vsock_dev::virtio_vsock_connect(1234, 0) };
            let mut state = -1;
            let mut send = -1;
            let mut recv = -1;
            let mut data = [0u8; 64];
            if connect == 0 {
                for _ in 0..200 {
                    unsafe { virtio_core::vsock_dev::virtio_vsock_poll() };
                    state = unsafe { virtio_core::vsock_dev::virtio_vsock_state() };
                    if state == 2 {
                        break;
                    }
                    std::thread::sleep(std::time::Duration::from_millis(2));
                }
                if state == 2 {
                    let msg = b"evcore-vsock-hello";
                    send = unsafe { virtio_core::vsock_dev::virtio_vsock_send(msg.as_ptr(), msg.len()) };
                    for _ in 0..200 {
                        let n = unsafe { virtio_core::vsock_dev::virtio_vsock_poll() };
                        if n > 0 {
                            break;
                        }
                        std::thread::sleep(std::time::Duration::from_millis(2));
                    }
                    recv = unsafe { virtio_core::vsock_dev::virtio_vsock_recv(data.as_mut_ptr(), data.len()) };
                    unsafe { virtio_core::vsock_dev::virtio_vsock_shutdown_stream() };
                }
            }
            let dstr = String::from_utf8_lossy(&data[..recv.max(0) as usize]).to_string();
            unsafe { virtio_core::vsock_dev::virtio_vsock_shutdown() };
            let pass = connect == 0 && state == 2 && send == 18 && recv > 0;
            format!("vsock id={:04x} feats=0x{:x} cid={} state={} send={} recv={} data={:?} -> VSOCK_TEST {}\n",
                dev.device_id, feats, cid, state, send, recv, dstr, if pass { "PASS" } else { "FAIL" })
        }
        _ => String::new(),
    }
}

fn format_selftest_report(only: Option<&str>) -> String {
    let mut report = String::new();
    run_selftests(only, &mut report);
    report
}

// ---------------------------------------------------------------------------
// EVRP over virtio-serial (the full RPC: files, exec/job/kill, shutdown)
// ---------------------------------------------------------------------------

struct ProcRec {
    pid: i32,
    out_fd: i32,
    err_fd: i32,
    reaped: bool,
    code: i32,
    sig: i32,
}

static PROCS: Mutex<Vec<ProcRec>> = Mutex::new(Vec::new());

unsafe fn cstr_from(p: *const u8, len: usize) -> String {
    let s = core::slice::from_raw_parts(p, len);
    String::from_utf8_lossy(s).into_owned()
}

unsafe extern "C" fn ops_read_file(
    _c: *mut core::ffi::c_void,
    path: *const u8,
    plen: usize,
    off: u64,
    buf: *mut u8,
    len: usize,
) -> i32 {
    use std::os::unix::fs::FileExt;
    let p = cstr_from(path, plen);
    let f = match std::fs::File::open(&p) {
        Ok(f) => f,
        Err(_) => return -2,
    };
    let mut out = vec![0u8; len];
    match f.read_at(&mut out, off) {
        Ok(n) => {
            core::ptr::copy_nonoverlapping(out.as_ptr(), buf, n);
            n as i32
        }
        Err(_) => -5,
    }
}

unsafe extern "C" fn ops_write_file(
    _c: *mut core::ffi::c_void,
    path: *const u8,
    plen: usize,
    off: u64,
    data: *const u8,
    len: usize,
) -> i32 {
    use std::os::unix::fs::FileExt;
    let p = cstr_from(path, plen);
    let f = match std::fs::OpenOptions::new().write(true).create(true).open(&p) {
        Ok(f) => f,
        Err(_) => return -2,
    };
    let slice = core::slice::from_raw_parts(data, len);
    match f.write_at(slice, off) {
        Ok(n) => n as i32,
        Err(_) => -5,
    }
}

unsafe extern "C" fn ops_stat_file(
    _c: *mut core::ffi::c_void,
    path: *const u8,
    plen: usize,
    size: *mut u64,
    mode: *mut u32,
    mtime: *mut u64,
    is_dir: *mut u8,
    symlink: *mut u8,
) -> i32 {
    use std::os::unix::fs::MetadataExt;
    let p = cstr_from(path, plen);
    let md = match std::fs::symlink_metadata(&p) {
        Ok(m) => m,
        Err(_) => return -2,
    };
    *size = md.size();
    *mode = md.mode();
    *mtime = md.mtime() as u64;
    *is_dir = if md.is_dir() { 1 } else { 0 };
    *symlink = if md.file_type().is_symlink() { 1 } else { 0 };
    0
}

unsafe extern "C" fn ops_list_dir(
    _c: *mut core::ffi::c_void,
    path: *const u8,
    plen: usize,
    out: *mut u8,
    cap: usize,
) -> i32 {
    let p = cstr_from(path, plen);
    let rd = match std::fs::read_dir(&p) {
        Ok(r) => r,
        Err(_) => return -2,
    };
    let mut names: Vec<String> = Vec::new();
    for e in rd.flatten() {
        if let Some(n) = e.file_name().to_str() {
            if n != "." && n != ".." {
                names.push(n.to_string());
            }
        }
    }
    let mut pos = 4usize;
    let mut count = 0u32;
    let outbuf = core::slice::from_raw_parts_mut(out, cap);
    for n in &names {
        let b = n.as_bytes();
        if pos + 4 + b.len() > cap {
            break;
        }
        outbuf[pos..pos + 4].copy_from_slice(&(b.len() as u32).to_le_bytes());
        pos += 4;
        outbuf[pos..pos + b.len()].copy_from_slice(b);
        pos += b.len();
        count += 1;
    }
    outbuf[0..4].copy_from_slice(&count.to_le_bytes());
    pos as i32
}

unsafe fn delete_recursive(p: &str, recursive: bool) -> i32 {
    let md = match std::fs::symlink_metadata(p) {
        Ok(m) => m,
        Err(_) => return -2,
    };
    if md.is_dir() {
        if recursive {
            if let Ok(rd) = std::fs::read_dir(p) {
                for e in rd.flatten() {
                    let sub = e.path();
                    if let Some(s) = sub.to_str() {
                        let _ = delete_recursive(s, true);
                    }
                }
            }
        }
        match std::fs::remove_dir(p) {
            Ok(_) => 0,
            Err(_) => -5,
        }
    } else if std::fs::remove_file(p).is_ok() {
        0
    } else {
        -5
    }
}

unsafe extern "C" fn ops_delete_file(
    _c: *mut core::ffi::c_void,
    path: *const u8,
    plen: usize,
    recursive: u8,
) -> i32 {
    delete_recursive(&cstr_from(path, plen), recursive != 0)
}

unsafe extern "C" fn ops_proc_spawn(
    _c: *mut core::ffi::c_void,
    shell: *const u8,
    shell_len: usize,
    argv: *const EvrpStr,
    argc: usize,
    cwd: *const u8,
    cwd_len: usize,
    env: *const EvrpStr,
    envc: usize,
    _timeout_sec: u32,
    out_pid: *mut u64,
) -> i32 {
    let mut ofd = [0i32; 2];
    let mut efd = [0i32; 2];
    if libc::pipe(ofd.as_mut_ptr()) != 0 {
        return -12;
    }
    if libc::pipe(efd.as_mut_ptr()) != 0 {
        libc::close(ofd[0]);
        libc::close(ofd[1]);
        return -12;
    }
    // Prepare the argument vector / environment before fork so the child does
    // not allocate.
    let mut cstrings: Vec<CString> = Vec::new();
    let shell_s = cstr_from(shell, shell_len);
    let mut args: Vec<CString> = Vec::new();
    if argc > 0 && !argv.is_null() {
        for i in 0..argc {
            let a = &*argv.add(i);
            args.push(CString::new(cstr_from(a.p, a.len)).unwrap_or(CString::new("").unwrap()));
        }
    } else {
        args.push(CString::new("/bin/sh").unwrap());
        args.push(CString::new("-c").unwrap());
        args.push(CString::new(shell_s.clone()).unwrap_or(CString::new("").unwrap()));
    }
    let mut envs: Vec<CString> = Vec::new();
    if envc > 0 && !env.is_null() {
        for i in 0..envc {
            let a = &*env.add(i);
            envs.push(CString::new(cstr_from(a.p, a.len)).unwrap_or(CString::new("").unwrap()));
        }
    }
    let mut arg_ptrs: Vec<*const libc::c_char> = args.iter().map(|s| s.as_ptr()).collect();
    arg_ptrs.push(core::ptr::null());
    let mut env_ptrs: Vec<*const libc::c_char> = envs.iter().map(|s| s.as_ptr()).collect();
    env_ptrs.push(core::ptr::null());
    let cwd_s = cstr_from(cwd, cwd_len);
    let cwd_c = CString::new(cwd_s.clone()).unwrap_or(CString::new("").unwrap());
    let prog = args[0].as_ptr();

    let pid = libc::fork();
    if pid < 0 {
        libc::close(ofd[0]);
        libc::close(ofd[1]);
        libc::close(efd[0]);
        libc::close(efd[1]);
        return -12;
    }
    if pid == 0 {
        libc::dup2(ofd[1], 1);
        libc::dup2(efd[1], 2);
        libc::close(ofd[0]);
        libc::close(ofd[1]);
        libc::close(efd[0]);
        libc::close(efd[1]);
        if !cwd_s.is_empty() {
            if libc::chdir(cwd_c.as_ptr()) != 0 {
                libc::_exit(126);
            }
        }
        if !envs.is_empty() {
            libc::execve(prog, arg_ptrs.as_ptr(), env_ptrs.as_ptr());
        } else {
            libc::execvp(prog, arg_ptrs.as_ptr());
        }
        libc::_exit(127);
    }
    libc::close(ofd[1]);
    libc::close(efd[1]);
    for fd in [ofd[0], efd[0]] {
        let fl = libc::fcntl(fd, libc::F_GETFL, 0);
        libc::fcntl(fd, libc::F_SETFL, fl | libc::O_NONBLOCK);
    }
    let mut procs = PROCS.lock().unwrap();
    procs.push(ProcRec {
        pid,
        out_fd: ofd[0],
        err_fd: efd[0],
        reaped: false,
        code: 0,
        sig: 0,
    });
    *out_pid = pid as u64;
    let _ = cstrings.pop();
    0
}

unsafe extern "C" fn ops_proc_poll(
    _c: *mut core::ffi::c_void,
    pid: u64,
    out: *mut u8,
    outcap: usize,
    outlen: *mut usize,
    err: *mut u8,
    errcap: usize,
    errlen: *mut usize,
    exited: *mut u8,
    code: *mut i32,
    sig: *mut i32,
) -> i32 {
    let mut procs = PROCS.lock().unwrap();
    let p = match procs.iter_mut().find(|p| p.pid as u64 == pid) {
        Some(p) => p,
        None => return -3,
    };
    let mut o = 0usize;
    let mut e = 0usize;
    if p.out_fd >= 0 {
        let n = libc::read(p.out_fd, out as *mut libc::c_void, outcap);
        if n > 0 {
            o = n as usize;
        }
    }
    if p.err_fd >= 0 {
        let n = libc::read(p.err_fd, err as *mut libc::c_void, errcap);
        if n > 0 {
            e = n as usize;
        }
    }
    if !p.reaped {
        let mut st = 0i32;
        let r = libc::waitpid(p.pid, &mut st, libc::WNOHANG);
        if r == p.pid {
            p.reaped = true;
            if libc::WIFEXITED(st) {
                p.code = libc::WEXITSTATUS(st);
                p.sig = 0;
            } else if libc::WIFSIGNALED(st) {
                p.code = -1;
                p.sig = libc::WTERMSIG(st);
            }
        }
    }
    if p.reaped {
        if p.out_fd >= 0 {
            libc::close(p.out_fd);
            p.out_fd = -1;
        }
        if p.err_fd >= 0 {
            libc::close(p.err_fd);
            p.err_fd = -1;
        }
    }
    *outlen = o;
    *errlen = e;
    *exited = if p.reaped { 1 } else { 0 };
    *code = p.code;
    *sig = p.sig;
    0
}

unsafe extern "C" fn ops_proc_kill(_c: *mut core::ffi::c_void, pid: u64) -> i32 {
    let procs = PROCS.lock().unwrap();
    if !procs.iter().any(|p| p.pid as u64 == pid) {
        return -3;
    }
    if libc::kill(pid as i32, libc::SIGKILL) == 0 {
        0
    } else {
        -3
    }
}

static SHUTDOWN_MODE: Mutex<Option<u8>> = Mutex::new(None);

unsafe extern "C" fn ops_shutdown(_c: *mut core::ffi::c_void, mode: u8) -> i32 {
    *SHUTDOWN_MODE.lock().unwrap() = Some(mode);
    0
}

struct OpsBox(FileOpsTable);
unsafe impl Send for OpsBox {}
static EVRP_OPS: Mutex<Option<OpsBox>> = Mutex::new(None);
static EVRP_ACTIVE: AtomicBool = AtomicBool::new(false);

fn evrp_start() -> bool {
    if EVRP_ACTIVE.load(Ordering::SeqCst) {
        return true;
    }
    // find a modern virtio-serial function (0x1043)
    let devs = scan_pci();
    let dev = match devs.into_iter().find(|d| d.device_id == 0x1043) {
        Some(d) => d,
        None => return false,
    };
    let ctx = Box::new(HalCtx { bus: dev.bus, dev: dev.dev, func: dev.func });
    let ctx_ptr = Box::into_raw(ctx);
    let hal = make_hal(ctx_ptr);
    let mut bars = BarMap::default();
    if !map_bars(&dev, &mut bars) {
        unsafe { drop(Box::from_raw(ctx_ptr)) };
        return false;
    }
    let cmd = unsafe { cfg_read32(dev.bus, dev.dev, dev.func, 0x04) } & 0xffff;
    unsafe { cfg_write32(dev.bus, dev.dev, dev.func, 0x04, (cmd | 0x6) & !(0x400 | 0x700)) };
    let rc = unsafe { virtio_core::serial_dev::virtio_serial_init_pci(&hal, &bars) };
    if rc != 0 {
        unsafe { drop(Box::from_raw(ctx_ptr)) };
        return false;
    }
    let mut port = -1;
    for _ in 0..2000 {
        unsafe { virtio_core::serial_dev::virtio_serial_poll() };
        port = unsafe { virtio_core::serial_dev::virtio_serial_port() };
        if port > 0 {
            break;
        }
        std::thread::sleep(std::time::Duration::from_millis(1));
    }
    if port <= 0 {
        unsafe { virtio_core::serial_dev::virtio_serial_shutdown() };
        unsafe { drop(Box::from_raw(ctx_ptr)) };
        return false;
    }
    let table = FileOpsTable {
        ctx: core::ptr::null_mut(),
        read_file: ops_read_file,
        write_file: ops_write_file,
        stat_file: ops_stat_file,
        list_dir: ops_list_dir,
        delete_file: Some(ops_delete_file),
        proc_spawn: Some(ops_proc_spawn),
        proc_poll: Some(ops_proc_poll),
        proc_kill: Some(ops_proc_kill),
        shutdown: Some(ops_shutdown),
    };
    *EVRP_OPS.lock().unwrap() = Some(OpsBox(table));
    // virtio_serial_init_pci stored a COPY of `hal` inside the Rust device, so
    // the HalCtx must stay alive: leak the box deliberately.
    let _ = ctx_ptr;
    unsafe {
        let ops = &EVRP_OPS.lock().unwrap().as_ref().unwrap().0 as *const FileOpsTable;
        serial_rpc::virtio_rpc_init(ops, b"redox\0".as_ptr(), b"fileos-redox-1\0".as_ptr());
    }
    EVRP_ACTIVE.store(true, Ordering::SeqCst);
    true
}

fn evrp_poll() {
    if !EVRP_ACTIVE.load(Ordering::SeqCst) {
        return;
    }
    unsafe {
        virtio_core::serial_dev::virtio_serial_poll();
        let _ = serial_rpc::virtio_rpc_poll();
    }
    if let Some(mode) = SHUTDOWN_MODE.lock().unwrap().take() {
        let target = match mode {
            1 => "halt",
            2 => "reboot",
            _ => "powerdown",
        };
        let _ = std::fs::write("/scheme/system/shutdown", target);
    }
}

// ---------------------------------------------------------------------------
// Scheme service
// ---------------------------------------------------------------------------

const ROOT_ID: usize = 1;
const REPORT_ID: usize = 2;
const RUN_ID: usize = 3;
const STATUS_ID: usize = 4;
const EVRP_ID: usize = 5;

struct EvScheme {
    report: String,
    status: String,
    run_result: String,
}

impl EvScheme {
    fn new() -> Self {
        Self {
            report: String::new(),
            status: "ready".into(),
            run_result: String::new(),
        }
    }
}

impl SchemeSync for EvScheme {
    fn scheme_root(&mut self) -> Result<usize> {
        Ok(ROOT_ID)
    }
    fn openat(
        &mut self,
        fd: usize,
        path: &str,
        _flags: usize,
        _fcntl: u32,
        _ctx: &CallerCtx,
    ) -> Result<OpenResult> {
        if fd != ROOT_ID {
            return Err(Error::new(EBADF));
        }
        let p = path.trim_start_matches('/');
        let id = match p {
            "" | "." => ROOT_ID,
            "report" => REPORT_ID,
            "run" => RUN_ID,
            "status" => STATUS_ID,
            "evrp" => EVRP_ID,
            _ => return Err(Error::new(ENOENT)),
        };
        Ok(OpenResult::ThisScheme { number: id, flags: NewFdFlags::empty() })
    }
    fn read(
        &mut self,
        id: usize,
        buf: &mut [u8],
        _offset: u64,
        _fcntl: u32,
        _ctx: &CallerCtx,
    ) -> Result<usize> {
        let data: &[u8] = match id {
            REPORT_ID => {
                if self.report.is_empty() {
                    self.report = format_selftest_report(None);
                }
                self.report.as_bytes()
            }
            RUN_ID => self.run_result.as_bytes(),
            STATUS_ID => self.status.as_bytes(),
            EVRP_ID => {
                if EVRP_ACTIVE.load(Ordering::SeqCst) {
                    b"evrp active\n"
                } else {
                    b"evrp inactive\n"
                }
            }
            _ => return Err(Error::new(EBADF)),
        };
        let n = data.len().min(buf.len());
        buf[..n].copy_from_slice(&data[..n]);
        Ok(n)
    }
    fn write(
        &mut self,
        id: usize,
        buf: &[u8],
        _offset: u64,
        _fcntl: u32,
        _ctx: &CallerCtx,
    ) -> Result<usize> {
        let s = String::from_utf8_lossy(buf).trim().to_string();
        match id {
            RUN_ID => {
                let arg = if s.is_empty() { None } else { Some(s.as_str()) };
                if let Some(a) = arg {
                    if !SELFTESTS.contains(&a) {
                        return Err(Error::new(syscall::EINVAL));
                    }
                }
                self.run_result = format_selftest_report(arg);
                self.report = self.run_result.clone();
                Ok(buf.len())
            }
            EVRP_ID => {
                if s == "start" {
                    if evrp_start() {
                        self.status = "evrp started".into();
                    } else {
                        self.status = "evrp start failed".into();
                    }
                } else if s == "stop" {
                    if EVRP_ACTIVE.swap(false, Ordering::SeqCst) {
                        unsafe { virtio_core::serial_dev::virtio_serial_shutdown() };
                    }
                    self.status = "evrp stopped".into();
                } else {
                    return Err(Error::new(syscall::EINVAL));
                }
                Ok(buf.len())
            }
            _ => Err(Error::new(EBADF)),
        }
    }
    fn fstat(&mut self, id: usize, stat: &mut Stat, _ctx: &CallerCtx) -> Result<()> {
        let (mode, size) = match id {
            ROOT_ID => (MODE_DIR | 0o555, 0u64),
            REPORT_ID => (MODE_FILE | 0o444, self.report.len() as u64),
            RUN_ID => (MODE_FILE | 0o644, 0),
            STATUS_ID => (MODE_FILE | 0o444, self.status.len() as u64),
            EVRP_ID => (MODE_FILE | 0o644, 0),
            _ => return Err(Error::new(EBADF)),
        };
        *stat = Stat::default();
        stat.st_mode = mode;
        stat.st_size = size;
        stat.st_nlink = 1;
        stat.st_uid = 0;
        stat.st_gid = 0;
        Ok(())
    }
    fn fsize(&mut self, id: usize, _ctx: &CallerCtx) -> Result<u64> {
        match id {
            REPORT_ID => {
                if self.report.is_empty() {
                    self.report = format_selftest_report(None);
                }
                Ok(self.report.len() as u64)
            }
            RUN_ID => Ok(self.run_result.len() as u64),
            STATUS_ID => Ok(self.status.len() as u64),
            ROOT_ID | EVRP_ID => Ok(0),
            _ => Err(Error::new(EBADF)),
        }
    }
    fn fpath(&mut self, id: usize, buf: &mut [u8], _ctx: &CallerCtx) -> Result<usize> {
        let name = match id {
            ROOT_ID => "evcore",
            REPORT_ID => "report",
            RUN_ID => "run",
            STATUS_ID => "status",
            EVRP_ID => "evrp",
            _ => return Err(Error::new(EBADF)),
        };
        let p = format!("/scheme/{}", name).into_bytes();
        let n = p.len().min(buf.len());
        buf[..n].copy_from_slice(&p[..n]);
        Ok(n)
    }
    fn getdents<'buf>(
        &mut self,
        id: usize,
        mut buf: DirentBuf<&'buf mut [u8]>,
        opaque_offset: u64,
    ) -> Result<DirentBuf<&'buf mut [u8]>> {
        if id != ROOT_ID {
            return Err(Error::new(ENOTDIR));
        }
        let entries: [(&str, usize, DirentKind); 4] = [
            ("report", REPORT_ID as u64 as usize, DirentKind::Regular),
            ("run", RUN_ID as usize, DirentKind::Regular),
            ("status", STATUS_ID as usize, DirentKind::Regular),
            ("evrp", EVRP_ID as usize, DirentKind::Regular),
        ];
        let start = opaque_offset as usize;
        for (i, (name, ino, kind)) in entries.iter().enumerate().skip(start) {
            buf.entry(DirentEntry {
                inode: *ino as u64,
                next_opaque_id: (i + 1) as u64,
                name,
                kind: *kind,
            })?;
        }
        Ok(buf)
    }
    fn on_close(&mut self, _id: usize) {}
}

fn service_main() -> Result<()> {
    let socket = Socket::nonblock()?;
    let mut scheme = EvScheme::new();
    // Register the scheme: hand the root capability to init via INIT_NOTIFY if
    // started as a service unit, otherwise register it in the current namespace.
    let cap_id = scheme.scheme_root()?;
    let cap_fd = socket.create_this_scheme_fd(0, cap_id, 0, 0)?;
    match std::env::var("INIT_NOTIFY") {
        Ok(v) => {
            let notify: usize = v.parse().unwrap_or(0);
            libredox::call::call_wo(
                notify,
                &cap_fd.to_ne_bytes(),
                syscall::CallFlags::FD,
                &[],
            )
            .map_err(lerr)?;
        }
        Err(_) => {
            let ns = libredox::call::getns().map_err(lerr)?;
            libredox::call::register_scheme_to_ns(ns, "evcore", cap_fd).map_err(lerr)?;
        }
    }
    // If a virtio-serial device is attached, start the EVRP endpoint right away
    // (the host side may already be waiting for it).
    let _ = evrp_start();
    let mut state = SchemeState::new();
    let mut requests: Vec<redox_scheme::Request> = Vec::with_capacity(16);
    let mut responses: VecDeque<Response> = VecDeque::with_capacity(16);
    loop {
        evrp_poll();
        match socket.read_requests(&mut requests, SignalBehavior::Restart) {
            Ok(()) => {}
            Err(e)
                if e.errno == syscall::EAGAIN
                    || e.errno == syscall::EWOULDBLOCK
                    || e.errno == syscall::EINTR => {}
            Err(e) => return Err(e),
        }
        for req in requests.drain(..) {
            match req.kind() {
                RequestKind::Call(call) => {
                    responses.push_back(call.handle_sync(&mut scheme, &mut state));
                }
                RequestKind::OnClose { id } => scheme.on_close(id),
                _ => {}
            }
        }
        if !responses.is_empty() {
            socket.write_responses(&mut responses, SignalBehavior::Restart)?;
        }
        std::thread::sleep(std::time::Duration::from_millis(1));
    }
}

fn selftest_main(only: Option<&str>) -> i32 {
    if let Err(e) = acquire_ioport_rights() {
        eprintln!("evcore-redox: I/O port permission failed: {:?}", e);
    }
    let report = format_selftest_report(only);
    for line in report.lines() {
        eprintln!("evcore-redox: {}", line);
    }
    let all_pass = !report.is_empty()
        && !report.contains(" FAIL")
        && report.lines().all(|l| l.contains("PASS") || l.is_empty());
    if all_pass { 0 } else { 1 }
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    if args.get(1).map(|s| s.as_str()) == Some("selftest") {
        let only = args.get(2).map(|s| s.as_str()).filter(|s| !s.is_empty());
        std::process::exit(selftest_main(only));
    }
    if let Err(e) = acquire_ioport_rights() {
        eprintln!("evcore-redox: I/O port permission failed: {:?}", e);
    }
    if let Err(e) = service_main() {
        eprintln!("evcore-redox: scheme service exited: {:?}", e);
        std::process::exit(1);
    }
}
