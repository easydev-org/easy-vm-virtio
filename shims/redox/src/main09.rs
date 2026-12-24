//! Redox OS userspace driver shim for the portable Rust virtio core.
//!
//! Redox drivers are user-space processes: this binary implements the `HalTable` primitives
//! with the kernel's memory scheme (physical MMIO mappings + physically contiguous DMA) and
//! legacy PCI config-space port I/O (0xCF8/0xCFC, after acquiring I/O port rights from the
//! kernel), then drives every present virtio PCI device (modern non-transitional ids
//! 0x1040+type) through the shared Rust core and runs the same self-tests as the kernel shims.
//!
//! Build: see build.sh (needs the Redox relibc static sysroot from the support bundle).
//! Run as root: `evcore` (all present devices) or `evcore blk|rng|balloon|net|serial`.

use std::ffi::CString;
use std::io::Write;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Mutex;

use virtio_core::hal::{DmaBuf, HalTable};
use virtio_core::pci::BarMap;
use virtio_core::serial_rpc::{self, EvrpStr, FileOpsTable};

const PCI_CONFIG_ADDRESS: u16 = 0xCF8;
const PCI_CONFIG_DATA: u16 = 0xCFC;

/// Raw Redox syscall (rax=number, rdi/rsi/rdx/r10/r8 args, -errno on failure).
unsafe fn raw_syscall(num: usize, a: usize, b: usize, c: usize, d: usize, e: usize) -> isize {
    let ret: isize;
    core::arch::asm!(
        "syscall",
        inout("rax") num as isize => ret,
        in("rdi") a, in("rsi") b, in("rdx") c, in("r10") d, in("r8") e,
        out("rcx") _, out("r11") _,
        options(nostack)
    );
    ret
}

const SYS_CALL: usize = 0x2300_CA11;
const SYS_VIRTTOPHYS: usize = 949;

/// SYS_CALL on a scheme fd: read (flags=0) or write (flags=1) payload with metadata.
unsafe fn sys_call(fd: usize, buf: *mut u8, len: usize, flags: usize, meta: &[u64]) -> isize {
    raw_syscall(SYS_CALL, fd, buf as usize, len, flags, meta.as_ptr() as usize)
}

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

/// Open a path with relibc (Redox libc). Returns the raw fd or -1.
fn r_open(path: &str, flags: i32, mode: u16) -> isize {
    let c = std::ffi::CString::new(path).unwrap();
    unsafe { libc::open(c.as_ptr(), flags, mode as libc::c_uint) as isize }
}

fn acquire_ioport_rights() {
    // Redox kernel SYS_IOPL (110), root only: grants the process I/O port access.
    let _ = unsafe { raw_syscall(110, 3, 0, 0, 0, 0) };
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

/// Open a file relative to a scheme root fd via SYS_OPENAT_INTO... but relibc's `open` on the
/// absolute scheme path works too. The memory scheme is registered as /scheme/memory.
fn open_memory_file(name: &str, flags: i32) -> isize {
    r_open(&format!("/scheme/memory/{}", name), flags, 0)
}

unsafe fn mmap_redox(fd: isize, offset: usize, len: usize, prot: i32, flags: i32) -> *mut u8 {
    // relibc mmap(addr, len, prot, flags, fd, offset)
    let p = libc::mmap(core::ptr::null_mut(), len, prot, flags, fd as i32, offset as i64);
    if p == libc::MAP_FAILED { core::ptr::null_mut() } else { p as *mut u8 }
}

unsafe extern "C" fn h_dma_alloc(
    ctx: *mut core::ffi::c_void,
    len: usize,
    align: usize,
    out: *mut DmaBuf,
) -> bool {
    let c = &*(ctx as *const HalCtx);
    let page = 4096usize;
    let size = (len.max(align).max(page) + page - 1) & !(page - 1);
    let fd = open_memory_file("zeroed@wb?phys_contiguous", libc::O_RDWR);
    if fd < 0 {
        return false;
    }
    let ptr = mmap_redox(fd, 0, size, libc::PROT_READ | libc::PROT_WRITE, libc::MAP_PRIVATE);
    libc::close(fd as i32);
    if ptr.is_null() {
        return false;
    }
    let phys = unsafe { raw_syscall(SYS_VIRTTOPHYS, ptr as usize, 0, 0, 0, 0) };
    if phys < 0 {
        let _ = libc::munmap(ptr as *mut libc::c_void, size);
        return false;
    }
    let phys = phys as usize;
    *out = DmaBuf { virt: ptr, dma: phys as u64, len: size };
    true
}
unsafe extern "C" fn h_dma_free(_ctx: *mut core::ffi::c_void, b: *const DmaBuf) {
    let b = &*b;
    if !b.virt.is_null() && b.len > 0 {
        let _ = libc::munmap(b.virt as *mut libc::c_void, b.len);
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
    let _ = writeln!(std::io::stderr(), "evcore-redox[{}]: {}", level, s);
    let _ = std::io::stderr().flush();
}

#[repr(C)]
struct libc_timespec {
    tv_sec: i64,
    tv_nsec: i64,
}

pub fn map_bars(_hal_ctx: &HalCtx, dev: &PciDev, bars: &mut BarMap) -> bool {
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
            continue; // reserved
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
        let map_len = ((size as usize).max(page) + page - 1) & !(page - 1);
        let fd = open_memory_file("physical@uc", libc::O_RDWR);
        if fd < 0 {
            return false;
        }
        let ptr = unsafe { mmap_redox(fd, addr as usize, map_len, libc::PROT_READ | libc::PROT_WRITE, libc::MAP_SHARED) };
        unsafe { libc::close(fd as i32); }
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
                break; // single-function device
            }
        }
    }
    out
}

struct SelftestResult {
    name: &'static str,
    pass: bool,
}

fn run_selftests(dev: &PciDev, hal_ctx: &HalCtx, hal: &HalTable, bars: &BarMap, only: Option<&str>) -> Vec<SelftestResult> {
    let mut out = Vec::new();
    let typ = (dev.device_id - 0x1040) as u32;
    let want = |n: &str| only.map(|o| o == n).unwrap_or(true);
    match typ {
        virtio_core::device_id::BLOCK => {
            if !want("blk") { return out; }
            let rc = unsafe { virtio_core::blk_dev::virtio_blk_init_pci(hal, bars) };
            if rc != 0 {
                out.push(SelftestResult { name: "BLK", pass: false });
                return out;
            }
            let cap = unsafe { virtio_core::blk_dev::virtio_blk_capacity() };
            let bs = unsafe { virtio_core::blk_dev::virtio_blk_block_size() };
            let feats = unsafe { virtio_core::blk_dev::virtio_blk_features() };
            let mut buf = [0u8; 512];
            let rn = unsafe { virtio_core::blk_dev::virtio_blk_read(0, buf.as_mut_ptr(), 512) };
            buf.fill(0x5a);
            buf[..23].copy_from_slice(b"BLK-WRITE-TEST-REDOX-OS");
            let wn = unsafe { virtio_core::blk_dev::virtio_blk_write(8, buf.as_ptr(), 512) };
            let fl = unsafe { virtio_core::blk_dev::virtio_blk_flush() };
            let mut cmp = [0u8; 512];
            let rn2 = unsafe { virtio_core::blk_dev::virtio_blk_read(8, cmp.as_mut_ptr(), 512) };
            let pass = rn == 512 && wn == 512 && fl == 0 && rn2 == 512 && cmp[..23] == buf[..23];
            eprintln!("evcore-redox: blk cap={} blksize={} feats=0x{:x} read0={} write={} flush={} readback={} data={}",
                cap, bs, feats, rn, wn, fl, rn2, String::from_utf8_lossy(&cmp[..23]));
            unsafe { virtio_core::blk_dev::virtio_blk_shutdown() };
            out.push(SelftestResult { name: "BLK", pass });
        }
        virtio_core::device_id::RNG => {
            if !want("rng") { return out; }
            let rc = unsafe { virtio_core::rng_dev::virtio_rng_init_pci(hal, bars) };
            if rc != 0 {
                out.push(SelftestResult { name: "RNG", pass: false });
                return out;
            }
            let feats = unsafe { virtio_core::rng_dev::virtio_rng_features() };
            let mut a = [0u8; 32];
            let mut b = [0u8; 32];
            let n1 = unsafe { virtio_core::rng_dev::virtio_rng_read(a.as_mut_ptr(), 32) };
            let n2 = unsafe { virtio_core::rng_dev::virtio_rng_read(b.as_mut_ptr(), 32) };
            let pass = n1 == 32 && n2 == 32 && a != [0u8; 32] && a != b;
            eprintln!("evcore-redox: rng feats=0x{:x} n1={} n2={} data={:02x}{:02x}{:02x}{:02x}",
                feats, n1, n2, a[0], a[1], a[2], a[3]);
            unsafe { virtio_core::rng_dev::virtio_rng_shutdown() };
            out.push(SelftestResult { name: "RNG", pass });
        }
        virtio_core::device_id::BALLOON => {
            if !want("balloon") { return out; }
            let rc = unsafe { virtio_core::balloon_dev::virtio_balloon_init_pci(hal, bars) };
            if rc != 0 {
                out.push(SelftestResult { name: "BALLOON", pass: false });
                return out;
            }
            let feats = unsafe { virtio_core::balloon_dev::virtio_balloon_features() };
            let num = unsafe { virtio_core::balloon_dev::virtio_balloon_num_pages() };
            let mut page = DmaBuf { virt: core::ptr::null_mut(), dma: 0, len: 0 };
            let mut pfn = 0u32;
            let mut ok = false;
            if unsafe { (hal.dma_alloc)(hal.ctx, 4096, 4096, &mut page) } {
                pfn = (page.dma >> 12) as u32;
                let inf = unsafe { virtio_core::balloon_dev::virtio_balloon_inflate(&pfn, 1) };
                let ai = unsafe { virtio_core::balloon_dev::virtio_balloon_actual() };
                let def = unsafe { virtio_core::balloon_dev::virtio_balloon_deflate(&pfn, 1) };
                let ad = unsafe { virtio_core::balloon_dev::virtio_balloon_actual() };
                let cfg = unsafe { virtio_core::balloon_dev::virtio_balloon_config_actual() };
                eprintln!("evcore-redox: balloon feats=0x{:x} num={} inf={} actual_inf={} def={} actual_def={}",
                    feats, num, inf, ai, def, ad);
                ok = inf == 1 && def == 1 && ai == 1 && ad == 0 && cfg == ad;
                unsafe { (hal.dma_free)(hal.ctx, &page) };
            }
            unsafe { virtio_core::balloon_dev::virtio_balloon_shutdown() };
            out.push(SelftestResult { name: "BALLOON", pass: ok });
        }
        virtio_core::device_id::NET => {
            if !want("net") { return out; }
            let rc = unsafe { virtio_core::net_dev::virtio_net_init_pci(hal, bars) };
            if rc != 0 {
                out.push(SelftestResult { name: "NET", pass: false });
                return out;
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
            eprintln!("evcore-redox: net feats=0x{:x} mac={:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x} link={} tx={} rx={}",
                feats, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], link, tx, rx);
            unsafe { virtio_core::net_dev::virtio_net_shutdown() };
            out.push(SelftestResult { name: "NET", pass: tx == 60 && rx >= 0 && mac.iter().any(|&b| b != 0) });
        }
        virtio_core::device_id::CONSOLE => {
            if !want("serial") { return out; }
            let rc = unsafe { virtio_core::serial_dev::virtio_serial_init_pci(hal, bars) };
            if rc != 0 {
                out.push(SelftestResult { name: "SERIAL", pass: false });
                return out;
            }
            let mut port = -1;
            for _ in 0..2000 {
                unsafe { virtio_core::serial_dev::virtio_serial_poll() };
                port = unsafe { virtio_core::serial_dev::virtio_serial_port() };
                if port > 0 { break; }
                std::thread::sleep(std::time::Duration::from_millis(1));
            }
            eprintln!("evcore-redox: serial port={}", port);
            unsafe { virtio_core::serial_dev::virtio_serial_shutdown() };
            out.push(SelftestResult { name: "SERIAL", pass: port > 0 });
        }
        _ => {}
    }
    let _ = hal_ctx;
    out
}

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

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let only = args.get(1).map(|s| s.as_str());
    acquire_ioport_rights();
    if only == Some("selftest") {
        let devs = scan_pci();
        let mut all_pass = true;
        for dev in devs {
            let ctx = Box::new(HalCtx { bus: dev.bus, dev: dev.dev, func: dev.func });
            let ctx_ptr = Box::into_raw(ctx);
            let c = unsafe { &*ctx_ptr };
            let hal = make_hal(ctx_ptr);
            let mut bars = BarMap::default();
            if !map_bars(c, &dev, &mut bars) { all_pass = false; unsafe { drop(Box::from_raw(ctx_ptr)); } continue; }
            let cmd = unsafe { cfg_read32(dev.bus, dev.dev, dev.func, 0x04) } & 0xffff;
            unsafe { cfg_write32(dev.bus, dev.dev, dev.func, 0x04, (cmd | 0x6) & !(0x400 | 0x700)) };
            for r in run_selftests(&dev, c, &hal, &bars, None) {
                eprintln!("evcore-redox: {}_TEST {}", r.name, if r.pass { "PASS" } else { "FAIL" });
                if !r.pass { all_pass = false; }
            }
            unsafe { drop(Box::from_raw(ctx_ptr)); }
        }
        std::process::exit(if all_pass { 0 } else { 1 });
    }
    let devs = scan_pci();
    let dev = match devs.into_iter().find(|d| d.device_id == 0x1043) {
        Some(d) => d,
        None => { eprintln!("evcore-redox: no virtio-serial device"); std::process::exit(1); }
    };
    let ctx = Box::new(HalCtx { bus: dev.bus, dev: dev.dev, func: dev.func });
    let ctx_ptr = Box::into_raw(ctx);
    let c = unsafe { &*ctx_ptr };
    let hal = make_hal(ctx_ptr);
    let mut bars = BarMap::default();
    if !map_bars(c, &dev, &mut bars) { eprintln!("evcore-redox: BAR map failed"); std::process::exit(1); }
    let cmd = unsafe { cfg_read32(dev.bus, dev.dev, dev.func, 0x04) } & 0xffff;
    unsafe { cfg_write32(dev.bus, dev.dev, dev.func, 0x04, (cmd | 0x6) & !(0x400 | 0x700)) };
    let rc = unsafe { virtio_core::serial_dev::virtio_serial_init_pci(&hal, &bars) };
    if rc != 0 { eprintln!("evcore-redox: serial init rc={}", rc); std::process::exit(1); }
    let mut port = -1;
    for _ in 0..2000 {
        unsafe { virtio_core::serial_dev::virtio_serial_poll() };
        port = unsafe { virtio_core::serial_dev::virtio_serial_port() };
        if port > 0 { break; }
        std::thread::sleep(std::time::Duration::from_millis(1));
    }
    if port <= 0 { eprintln!("evcore-redox: no serial port"); std::process::exit(1); }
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
    unsafe {
        let ops = &EVRP_OPS.lock().unwrap().as_ref().unwrap().0 as *const FileOpsTable;
        serial_rpc::virtio_rpc_init(ops, b"redox\0".as_ptr(), b"fileos-redox-1\0".as_ptr());
    }
    eprintln!("evcore-redox: EVRP server running on port {}", port);
    loop {
        unsafe {
            virtio_core::serial_dev::virtio_serial_poll();
            let _ = serial_rpc::virtio_rpc_poll();
        }
        if let Some(mode) = SHUTDOWN_MODE.lock().unwrap().take() {
            let target = match mode { 1 => "halt", 2 => "reboot", _ => "powerdown" };
            let _ = std::fs::write("/scheme/system/shutdown", target);
        }
        std::thread::sleep(std::time::Duration::from_millis(1));
    }
}
