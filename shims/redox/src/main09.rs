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

use std::cell::Cell;
use std::collections::{BTreeMap, VecDeque};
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

#[derive(Clone, Copy)]
struct PciDev {
    bus: u8,
    dev: u8,
    func: u8,
    device_id: u16,
}

thread_local! {
    static CUR_PCI: Cell<u32> = Cell::new(0);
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
    let cur = CUR_PCI.with(|c| c.get());
    let raw = if cur != 0 {
        cfg_read32((cur & 0xff) as u8, ((cur >> 8) & 0xff) as u8, ((cur >> 16) & 0xff) as u8, off & !3)
    } else {
        let c = &*(ctx as *const HalCtx);
        cfg_read32(c.bus, c.dev, c.func, off & !3)
    };
    let shift = ((off & 3) * 8) as u32;
    match len {
        1 => (raw >> shift) & 0xff,
        2 => (raw >> shift) & 0xffff,
        _ => raw,
    }
}
unsafe extern "C" fn h_pci_write_config(ctx: *mut core::ffi::c_void, off: u16, len: u8, val: u32) {
    let cur = CUR_PCI.with(|c| c.get());
    let (b, d, f) = if cur != 0 {
        ((cur & 0xff) as u8, ((cur >> 8) & 0xff) as u8, ((cur >> 16) & 0xff) as u8)
    } else {
        let c = &*(ctx as *const HalCtx);
        (c.bus, c.dev, c.func)
    };
    let aligned = off & !3;
    let shift = ((off & 3) * 8) as u32;
    let mut raw = cfg_read32(b, d, f, aligned);
    match len {
        1 => raw = (raw & !(0xff << shift)) | ((val & 0xff) << shift),
        2 => raw = (raw & !(0xffff << shift)) | ((val & 0xffff) << shift),
        _ => raw = val,
    }
    cfg_write32(b, d, f, aligned, raw);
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
    let _ = ctx;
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
            if vendor == 0x1af4 && ((0x1040..=0x107f).contains(&device) || device == 0x1000) {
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
    let typ = if dev.device_id == 0x1000 { virtio_core::device_id::NET } else { (dev.device_id - 0x1040) as u32 };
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
            unsafe { virtio_core::blk_dev::virtio_blk_bench(hal, bars); }
        }
        virtio_core::device_id::RNG => {
            if !want("rng") { return out; }
            let rc = unsafe { virtio_core::rng_dev::virtio_rng_init_pci_inst(0, hal, bars) };
            if rc != 0 {
                out.push(SelftestResult { name: "RNG", pass: false });
                return out;
            }
            let feats = unsafe { virtio_core::rng_dev::virtio_rng_features_inst(0) };
            let mut a = [0u8; 32];
            let mut b = [0u8; 32];
            let n1 = unsafe { virtio_core::rng_dev::virtio_rng_read_inst(0, a.as_mut_ptr(), 32) };
            let n2 = unsafe { virtio_core::rng_dev::virtio_rng_read_inst(0, b.as_mut_ptr(), 32) };
            let pass = n1 == 32 && n2 == 32 && a != [0u8; 32] && a != b;
            eprintln!("evcore-redox: rng feats=0x{:x} n1={} n2={} data={:02x}{:02x}{:02x}{:02x}",
                feats, n1, n2, a[0], a[1], a[2], a[3]);
            unsafe { virtio_core::rng_dev::virtio_rng_shutdown_inst(0) };
            out.push(SelftestResult { name: "RNG", pass });
            unsafe { virtio_core::rng_dev::virtio_rng_bench(hal, bars); }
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
            let rc = unsafe { virtio_core::net_dev::virtio_net_init_pci_inst(0, hal, bars) };
            if rc != 0 {
                out.push(SelftestResult { name: "NET", pass: false });
                return out;
            }
            let feats = unsafe { virtio_core::net_dev::virtio_net_features_inst(0) };
            let mut mac = [0u8; 6];
            unsafe { virtio_core::net_dev::virtio_net_mac_inst(0, mac.as_mut_ptr()) };
            let link = unsafe { virtio_core::net_dev::virtio_net_link_up_inst(0) };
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
            let tx = unsafe { virtio_core::net_dev::virtio_net_tx_inst(0, frame.as_ptr(), 60) };
            let mut rxbuf = [0u8; 64];
            let rx = unsafe { virtio_core::net_dev::virtio_net_rx_inst(0, rxbuf.as_mut_ptr(), rxbuf.len()) };
            eprintln!("evcore-redox: net feats=0x{:x} mac={:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x} link={} tx={} rx={}",
                feats, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], link, tx, rx);
            unsafe { virtio_core::net_dev::virtio_net_shutdown_inst(0) };
            out.push(SelftestResult { name: "NET", pass: tx == 60 && rx >= 0 && mac.iter().any(|&b| b != 0) });
            unsafe { virtio_core::net_dev::virtio_net_bench(hal, bars); }
        }
        virtio_core::device_id::EVIO_CHANNEL => {
            if !want("evio") { return out; }
            let rc = unsafe { virtio_core::evio_channel_dev::evio_channel_init_pci(hal, bars) };
            if rc != 0 {
                out.push(SelftestResult { name: "EVIO_CHANNEL", pass: false });
                return out;
            }
            let feats = unsafe { virtio_core::evio_channel_dev::evio_channel_features() };
            let connect = unsafe { virtio_core::evio_channel_dev::evio_channel_connect(1) };
            let mut state = -1;
            let mut send = -1;
            let mut recv = -1;
            let mut data = [0u8; 64];
            if connect == 0 {
                for _ in 0..200 {
                    unsafe { virtio_core::evio_channel_dev::evio_channel_poll() };
                    state = unsafe { virtio_core::evio_channel_dev::evio_channel_state() };
                    if state == 2 { break; }
                    std::thread::sleep(std::time::Duration::from_millis(2));
                }
                if state == 2 {
                    let msg = b"evcore-evio-hello";
                    send = unsafe { virtio_core::evio_channel_dev::evio_channel_send(msg.as_ptr(), msg.len()) };
                    for _ in 0..200 {
                        let n = unsafe { virtio_core::evio_channel_dev::evio_channel_poll() };
                        if n > 0 { break; }
                        std::thread::sleep(std::time::Duration::from_millis(2));
                    }
                    recv = unsafe { virtio_core::evio_channel_dev::evio_channel_recv(data.as_mut_ptr(), data.len()) };
                    unsafe { virtio_core::evio_channel_dev::evio_channel_shutdown_stream() };
                }
            }
            let dstr = String::from_utf8_lossy(&data[..recv.max(0) as usize]).to_string();
            unsafe { virtio_core::evio_channel_dev::evio_channel_shutdown() };
            let pass = connect == 0 && state == 2 && send == 17 && recv > 0;
            eprintln!("evcore-redox: evio-channel feats=0x{:x} state={} send={} recv={} data={:?}",
                feats, state, send, recv, dstr);
            out.push(SelftestResult { name: "EVIO_CHANNEL", pass });
        }
        virtio_core::device_id::EVIO_SHMEM => {
            if !want("evioshm") { return out; }
            let rc = unsafe { virtio_core::evio_shmem_dev::evio_shmem_init_pci(hal, bars) };
            if rc != 0 {
                out.push(SelftestResult { name: "EVIO_SHMEM", pass: false });
                return out;
            }
            let base = unsafe { virtio_core::evio_shmem_dev::evio_shmem_base() };
            let size = unsafe { virtio_core::evio_shmem_dev::evio_shmem_size() };
            let notify = unsafe { virtio_core::evio_shmem_dev::evio_shmem_notify(0, 64) };
            unsafe { virtio_core::evio_shmem_dev::evio_shmem_shutdown() };
            let pass = base != 0 && size >= 4096 && notify == 0;
            eprintln!("evcore-redox: evio-shmem base={:#x} size={} notify={}", base, size, notify);
            out.push(SelftestResult { name: "EVIO_SHMEM", pass });
        }
        virtio_core::device_id::INPUT => {
            if !want("input") { return out; }
            let rc = unsafe { virtio_core::input_dev::virtio_input_init_pci(hal, bars) };
            if rc != 0 {
                out.push(SelftestResult { name: "INPUT", pass: false });
                return out;
            }
            let feats = unsafe { virtio_core::input_dev::virtio_input_features() };
            let mut name = [0u8; 64];
            let nlen = unsafe { virtio_core::input_dev::virtio_input_name(name.as_mut_ptr(), name.len()) };
            let mut bits = [0u8; 128];
            let brc = unsafe { virtio_core::input_dev::virtio_input_evbits(1, bits.as_mut_ptr()) };
            let has_key = brc == 0 && bits.iter().any(|&b| b != 0);
            let nstr = String::from_utf8_lossy(&name[..nlen.max(0) as usize]).trim_end_matches('\0').to_string();
            unsafe { virtio_core::input_dev::virtio_input_shutdown() };
            eprintln!("evcore-redox: input feats=0x{:x} name={:?} has_key={}", feats, nstr, has_key);
            out.push(SelftestResult { name: "INPUT", pass: nlen > 0 && has_key });
        }
        virtio_core::device_id::GPU => {
            if !want("gpu") { return out; }
            let rc = unsafe { virtio_core::gpu_dev::virtio_gpu_init_pci(hal, bars) };
            if rc != 0 {
                out.push(SelftestResult { name: "GPU", pass: false });
                return out;
            }
            let feats = unsafe { virtio_core::gpu_dev::virtio_gpu_features() };
            let (mut x, mut y, mut w, mut h) = (0u32, 0u32, 0u32, 0u32);
            let disp = unsafe { virtio_core::gpu_dev::virtio_gpu_display_info(&mut x, &mut y, &mut w, &mut h) };
            let fb = unsafe { virtio_core::gpu_dev::virtio_gpu_framebuffer_init_noscanout(64, 32) };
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
            eprintln!("evcore-redox: gpu feats=0x{:x} disp={}x{} fb={}x{} flush={}", feats, w, h, fw, fh, flush);
            let pass = disp == 0 && w > 0 && h > 0 && fb == 0 && flush == 0;
            out.push(SelftestResult { name: "GPU", pass });
            unsafe { virtio_core::gpu_dev::virtio_gpu_bench(hal, bars); }
        }
        virtio_core::device_id::SND => {
            if !want("snd") { return out; }
            let rc = unsafe { virtio_core::snd_dev::virtio_snd_init_pci_inst(0, hal, bars) };
            if rc != 0 {
                out.push(SelftestResult { name: "SND", pass: false });
                return out;
            }
            let feats = unsafe { virtio_core::snd_dev::virtio_snd_features_inst(0) };
            let (mut jacks, mut streams, mut chmaps, mut controls) = (0u32, 0u32, 0u32, 0u32);
            unsafe { virtio_core::snd_dev::virtio_snd_counts_inst(0, &mut jacks, &mut streams, &mut chmaps, &mut controls) };
            let mut stream_id = 0u32;
            let mut found = false;
            for i in 0..streams.min(8) {
                let mut d = 0u8;
                let mut pf = 0u32;
                let mut fm = 0u64;
                let mut rt = 0u64;
                let mut cmin = 0u8;
                let mut cmax = 0u8;
                if unsafe { virtio_core::snd_dev::virtio_snd_pcm_info_inst(0, i, &mut d, &mut pf, &mut fm, &mut rt, &mut cmin, &mut cmax) } == 0 && d == 0 {
                    stream_id = i;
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
                setup = unsafe { virtio_core::snd_dev::virtio_snd_pcm_setup_inst(0, stream_id, 4096, 1024, 2, 5, 7) };
                if setup == 0 {
                    start = unsafe { virtio_core::snd_dev::virtio_snd_pcm_start_inst(0, stream_id, 1) };
                    play = unsafe { virtio_core::snd_dev::virtio_snd_play_silence_inst(0, stream_id, 256) };
                    stop = unsafe { virtio_core::snd_dev::virtio_snd_pcm_start_inst(0, stream_id, 0) };
                    release = unsafe { virtio_core::snd_dev::virtio_snd_pcm_release_inst(0, stream_id) };
                }
            }
            unsafe { virtio_core::snd_dev::virtio_snd_shutdown_inst(0) };
            eprintln!("evcore-redox: snd feats=0x{:x} streams={} setup={} start={} play={} stop={} release={}", feats, streams, setup, start, play, stop, release);
            let pass = found && setup == 0 && start == 0 && play == 0;
            out.push(SelftestResult { name: "SND", pass });
            unsafe { virtio_core::snd_dev::virtio_snd_bench(hal, bars); }
        }
        virtio_core::device_id::CONSOLE => {
            if !want("serial") { return out; }
            let rc = unsafe { virtio_core::serial_dev::virtio_serial_init_pci(hal, bars) };
            if rc != 0 {
                eprintln!("evcore-redox: serial init rc={}", rc);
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

/// A HAL with no EVRP transport device; per-device PCI config comes from the
/// thread-local CUR_PCI set by with_core().
fn hal_for_native() -> HalTable {
    let ctx: &'static mut HalCtx = Box::leak(Box::new(HalCtx { bus: 0, dev: 0, func: 0 }));
    make_hal(ctx as *mut HalCtx)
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

/* ---- real block + network schemes (Redox 0.9) ----
 *
 * We register the schemes by opening ":<name>" with O_CREAT|O_FSYNC (the kernel RootScheme
 * creates a v2 user scheme and delivers Sqe/Cqe frames on that fd).  Everything else is
 * kernel-facing protocol code shared with the core ABI (`virtio_blk_*_inst` /
 * `virtio_net_*_inst`).
 */

const OP_OPEN: u8 = 0;
const OP_CLOSE: u8 = 3;
const OP_DUP: u8 = 4;
const OP_READ: u8 = 5;
const OP_WRITE: u8 = 6;
const OP_FSIZE: u8 = 7;
const OP_FCNTL: u8 = 10;
const OP_FEVENT: u8 = 11;
const OP_FPATH: u8 = 13;
const OP_FSTAT: u8 = 15;
const OP_FSTATVFS: u8 = 16;
const OP_FSYNC: u8 = 17;
const OP_FTRUNCATE: u8 = 18;
const OP_FUTIMENS: u8 = 19;
const OP_CANCEL: u8 = 25;

const ERR_EINTR: i32 = 4;
const ERR_EPERM: i32 = 1;
const ERR_ENOENT: i32 = 2;
const ERR_EIO: i32 = 5;
const ERR_EBADF: i32 = 9;
const ERR_EACCES: i32 = 13;
const ERR_EEXIST: i32 = 17;
const ERR_ENOTDIR: i32 = 20;
const ERR_EISDIR: i32 = 21;
const ERR_EINVAL: i32 = 22;
const ERR_ENOSPC: i32 = 28;
const ERR_ESPIPE: i32 = 29;
const ERR_ENOSYS: i32 = 38;
const ERR_EWOULDBLOCK: i32 = 41;

const FLAG_O_NONBLOCK: u32 = 0x0004_0000;
const FLAG_O_DIRECTORY: u32 = 0x1000_0000;
const FLAG_O_STAT: u32 = 0x2000_0000;
const FLAG_O_WRONLY: u32 = 0x0002_0000;
const FLAG_O_RDWR: u32 = 0x0003_0000;

const MODE_FILE: u16 = 0x8000;
const MODE_DIR: u16 = 0x4000;
const NEWFD_POSITIONED: u8 = 1;

#[repr(C)]
#[derive(Clone, Copy, Default)]
struct Sqe {
    opcode: u8,
    sqe_flags: u8,
    _rsvd: u16,
    tag: u32,
    args: [u64; 6],
    caller: u64,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
struct Cqe {
    flags: u8,
    extra_raw: [u8; 3],
    tag: u32,
    result: u64,
}

#[repr(C)]
#[derive(Default, Clone, Copy)]
struct RStat {
    st_dev: u64,
    st_ino: u64,
    st_mode: u16,
    st_nlink: u32,
    st_uid: u32,
    st_gid: u32,
    st_size: u64,
    st_blksize: u32,
    st_blocks: u64,
    st_mtime: u64,
    st_mtime_nsec: u32,
    st_atime: u64,
    st_atime_nsec: u32,
    st_ctime: u64,
    st_ctime_nsec: u32,
}

#[repr(C)]
#[derive(Default, Clone, Copy)]
struct RStatVfs {
    f_bsize: u32,
    f_blocks: u64,
    f_bfree: u64,
    f_bavail: u64,
}

static CORE_LOCK: Mutex<()> = Mutex::new(());

fn pci_pack(dev: &PciDev) -> u32 {
    (dev.bus as u32) | ((dev.dev as u32) << 8) | ((dev.func as u32) << 16)
}

/// Run one call into the shared Rust core while holding the global core lock and selecting the
/// PCI function that the HAL config-space callbacks should address (the core probes PCI config
/// space on every transport construction).
fn with_core<T>(bus: u8, dev: u8, func: u8, f: impl FnOnce() -> T) -> T {
    let _g = CORE_LOCK.lock().unwrap_or_else(|e| e.into_inner());
    CUR_PCI.with(|c| c.set((bus as u32) | ((dev as u32) << 8) | ((func as u32) << 16)));
    f()
}

fn emux(r: Result<usize, i32>) -> u64 {
    match r {
        Ok(v) => v as u64,
        Err(e) => (-(e as i64)) as u64,
    }
}

fn send_cqe(fd: i32, cqe: &Cqe) {
    let p = cqe as *const Cqe as *const libc::c_void;
    let _ = unsafe { libc::write(fd, p, core::mem::size_of::<Cqe>()) };
}

fn reply(fd: i32, req: &Sqe, res: Result<usize, i32>, extra: u8) {
    let cqe = Cqe {
        flags: 0, // RespondRegular
        extra_raw: [extra, 0, 0],
        tag: req.tag,
        result: emux(res),
    };
    send_cqe(fd, &cqe);
}

/// Read one Sqe from a scheme fd.  Returns false on EAGAIN/EOF/error (caller retries/sleeps).
fn read_sqe(fd: i32, nonblock: bool, out: &mut Sqe) -> bool {
    let p = out as *mut Sqe as *mut libc::c_void;
    let sz = core::mem::size_of::<Sqe>();
    loop {
        let n = unsafe { libc::read(fd, p, sz) };
        if n == sz as isize {
            return true;
        }
        if n < 0 {
            let e = std::io::Error::last_os_error().raw_os_error().unwrap_or(0);
            if e == ERR_EINTR {
                continue;
            }
            if nonblock && (e == ERR_EWOULDBLOCK || e == 11) {
                return false;
            }
            // Blocking scheme fd should not return EAGAIN; treat any error as transient.
            std::thread::sleep(std::time::Duration::from_millis(1));
            return false;
        }
        if n == 0 {
            std::thread::sleep(std::time::Duration::from_millis(1));
            return false;
        }
    }
}

fn open_scheme(name: &str, nonblock: bool) -> i32 {
    let c = CString::new(format!(":{}", name)).unwrap();
    let mut flags = libc::O_RDWR | libc::O_CREAT | libc::O_FSYNC | libc::O_CLOEXEC;
    if nonblock {
        flags |= 0x0004_0000; // O_NONBLOCK
    }
    unsafe { libc::open(c.as_ptr(), flags, 0) as i32 }
}

fn sqe_path(req: &Sqe) -> Option<String> {
    let ptr = req.args[0] as *const u8;
    let len = req.args[1] as usize;
    if ptr.is_null() || len == 0 || len > 4096 {
        if len == 0 {
            return Some(String::new());
        }
        return None;
    }
    let bytes = unsafe { core::slice::from_raw_parts(ptr, len) };
    Some(String::from_utf8_lossy(bytes).into_owned())
}

fn copy_to_user(dst: u64, src: &[u8]) -> Result<usize, i32> {
    if dst == 0 {
        return Err(ERR_EINVAL);
    }
    if src.is_empty() {
        return Ok(0);
    }
    unsafe { core::ptr::copy_nonoverlapping(src.as_ptr(), dst as *mut u8, src.len()) };
    Ok(src.len())
}

fn fill_stat(dst: u64, dst_len: u64, mode: u16, size: u64, blocks: u64) -> Result<usize, i32> {
    if dst == 0 || (dst_len as usize) < core::mem::size_of::<RStat>() {
        return Err(ERR_EINVAL);
    }
    let st = RStat {
        st_dev: 0,
        st_ino: 1,
        st_mode: mode,
        st_nlink: 1,
        st_uid: 0,
        st_gid: 0,
        st_size: size,
        st_blksize: 512,
        st_blocks: blocks,
        ..Default::default()
    };
    unsafe { core::ptr::write(dst as *mut RStat, st) };
    Ok(0)
}

/* ---- virtio-blk scheme ---- */

struct BlkDev {
    bus: u8,
    dev: u8,
    func: u8,
    inst: i32,
    cap: u64,
}

#[derive(Clone, Copy, PartialEq)]
enum BlkHandle {
    List,
    Disk,
}

fn blk_read_range(d: &BlkDev, off: u64, dst: u64, len: usize) -> Result<usize, i32> {
    let total = d.cap.saturating_mul(512);
    if off >= total || len == 0 {
        return Ok(0);
    }
    let want = (len as u64).min(total - off) as usize;
    if dst == 0 {
        return Err(ERR_EINVAL);
    }
    let mut bounce = vec![0u8; 32768];
    let mut done = 0usize;
    while done < want {
        let cur = off + done as u64;
        let sec = cur / 512;
        let skip = (cur % 512) as usize;
        let mut take = (want - done).min(32768 - skip);
        let nbytes = (skip + take + 511) / 512 * 512;
        let rc = with_core(d.bus, d.dev, d.func, || unsafe {
            virtio_core::blk_dev::virtio_blk_read_inst(d.inst, sec, bounce.as_mut_ptr(), nbytes)
        });
        if rc < 0 {
            return if done > 0 { Ok(done) } else { Err(ERR_EIO) };
        }
        let got = (rc as usize).min(nbytes);
        if got <= skip {
            break;
        }
        take = take.min(got - skip);
        unsafe {
            core::ptr::copy_nonoverlapping(
                bounce.as_ptr().add(skip),
                (dst as *mut u8).add(done),
                take,
            );
        }
        done += take;
        if got < nbytes {
            break;
        }
    }
    Ok(done)
}

fn blk_write_range(d: &BlkDev, off: u64, src: u64, len: usize) -> Result<usize, i32> {
    let total = d.cap.saturating_mul(512);
    if off >= total {
        return Err(ERR_ENOSPC);
    }
    let want = (len as u64).min(total - off) as usize;
    if src == 0 {
        return Err(ERR_EINVAL);
    }
    let mut bounce = vec![0u8; 32768];
    let mut done = 0usize;
    while done < want {
        let cur = off + done as u64;
        let sec = cur / 512;
        let skip = (cur % 512) as usize;
        let take = (want - done).min(32768 - skip);
        let nbytes = (skip + take + 511) / 512 * 512;
        let partial = skip != 0 || take % 512 != 0;
        if partial {
            let rc = with_core(d.bus, d.dev, d.func, || unsafe {
                virtio_core::blk_dev::virtio_blk_read_inst(d.inst, sec, bounce.as_mut_ptr(), nbytes)
            });
            if rc < 0 {
                return if done > 0 { Ok(done) } else { Err(ERR_EIO) };
            }
        } else {
            bounce[..nbytes].fill(0);
        }
        unsafe {
            core::ptr::copy_nonoverlapping(
                (src as *const u8).add(done),
                bounce.as_mut_ptr().add(skip),
                take,
            );
        }
        let rc = with_core(d.bus, d.dev, d.func, || unsafe {
            virtio_core::blk_dev::virtio_blk_write_inst(d.inst, sec, bounce.as_ptr(), nbytes)
        });
        if rc < 0 {
            return if done > 0 { Ok(done) } else { Err(ERR_EIO) };
        }
        done += take;
    }
    Ok(done)
}

fn serve_blk(fd: i32, d: BlkDev) {
    let mut handles: std::collections::BTreeMap<usize, BlkHandle> = std::collections::BTreeMap::new();
    let mut next_id: usize = 1;
    let list_data: &[u8] = b"0\n";
    loop {
        let mut req = Sqe::default();
        if !read_sqe(fd, false, &mut req) {
            continue;
        }
        let op = req.opcode;
        let a0 = req.args[0] as usize;
        let a1 = req.args[1];
        let a2 = req.args[2] as usize;
        let a3 = req.args[3];
        let a4 = req.args[4] as u32;
        match op {
            OP_OPEN => {
                let path = match sqe_path(&req) {
                    Some(p) => p,
                    None => {
                        reply(fd, &req, Err(ERR_EINVAL), 0);
                        continue;
                    }
                };
                let p = path.trim_matches('/');
                let kind = if p.is_empty() { BlkHandle::List } else if p == "0" { BlkHandle::Disk } else {
                    reply(fd, &req, Err(ERR_ENOENT), 0);
                    continue;
                };
                let id = next_id;
                next_id += 1;
                handles.insert(id, kind);
                reply(fd, &req, Ok(id), NEWFD_POSITIONED);
            }
            OP_CLOSE => {
                handles.remove(&a0);
                reply(fd, &req, Ok(0), 0);
            }
            OP_READ => {
                let kind = match handles.get(&a0) {
                    Some(k) => *k,
                    None => {
                        reply(fd, &req, Err(ERR_EBADF), 0);
                        continue;
                    }
                };
                match kind {
                    BlkHandle::List => {
                        let off = a3 as usize;
                        let src = list_data.get(off..).unwrap_or(&[]);
                        let n = src.len().min(a2);
                        let r = copy_to_user(a1, &src[..n]).map(|_| n);
                        reply(fd, &req, r, 0);
                    }
                    BlkHandle::Disk => {
                        let r = blk_read_range(&d, a3, a1, a2);
                        reply(fd, &req, r, 0);
                    }
                }
            }
            OP_WRITE => {
                let kind = match handles.get(&a0) {
                    Some(k) => *k,
                    None => {
                        reply(fd, &req, Err(ERR_EBADF), 0);
                        continue;
                    }
                };
                if kind != BlkHandle::Disk {
                    reply(fd, &req, Err(ERR_EBADF), 0);
                    continue;
                }
                let r = blk_write_range(&d, a3, a1, a2);
                reply(fd, &req, r, 0);
            }
            OP_FSIZE => {
                match handles.get(&a0) {
                    Some(BlkHandle::List) => reply(fd, &req, Ok(list_data.len()), 0),
                    Some(BlkHandle::Disk) => reply(fd, &req, Ok((d.cap * 512) as usize), 0),
                    None => reply(fd, &req, Err(ERR_EBADF), 0),
                }
            }
            OP_FSTAT => {
                let r = match handles.get(&a0) {
                    Some(BlkHandle::List) => fill_stat(a1, a2 as u64, MODE_DIR | 0o755, list_data.len() as u64, 0),
                    Some(BlkHandle::Disk) => fill_stat(a1, a2 as u64, MODE_FILE | 0o600, d.cap * 512, d.cap),
                    None => Err(ERR_EBADF),
                };
                reply(fd, &req, r, 0);
            }
            OP_FSTATVFS => {
                if a1 == 0 || a2 < core::mem::size_of::<RStatVfs>() {
                    reply(fd, &req, Err(ERR_EINVAL), 0);
                } else {
                    let v = RStatVfs { f_bsize: 512, f_blocks: d.cap, f_bfree: 0, f_bavail: 0 };
                    unsafe { core::ptr::write(a1 as *mut RStatVfs, v) };
                    reply(fd, &req, Ok(0), 0);
                }
            }
            OP_FPATH => {
                let suffix = match handles.get(&a0) {
                    Some(BlkHandle::List) => "",
                    Some(BlkHandle::Disk) => "0",
                    None => {
                        reply(fd, &req, Err(ERR_EBADF), 0);
                        continue;
                    }
                };
                let full = format!("disk.evio-blk:{}", suffix);
                let bytes = full.as_bytes();
                let n = bytes.len().min(a2);
                let r = copy_to_user(a1, &bytes[..n]).map(|_| n);
                reply(fd, &req, r, 0);
            }
            OP_FSYNC => {
                let r = with_core(d.bus, d.dev, d.func, || unsafe {
                    virtio_core::blk_dev::virtio_blk_flush_inst(d.inst)
                });
                reply(fd, &req, if r < 0 { Err(ERR_EIO) } else { Ok(0) }, 0);
            }
            OP_FCNTL => reply(fd, &req, Ok(0), 0),
            OP_FEVENT => reply(fd, &req, Ok(0), 0),
            OP_FTRUNCATE => reply(fd, &req, Ok(0), 0),
            OP_FUTIMENS => reply(fd, &req, Ok(0), 0),
            OP_DUP => reply(fd, &req, Err(ERR_EINVAL), 0),
            OP_CANCEL => {}
            _ => reply(fd, &req, Err(ERR_ENOSYS), 0),
        }
    }
}

/* ---- virtio-net scheme ---- */

struct NetDev {
    bus: u8,
    dev: u8,
    func: u8,
    inst: i32,
    mac: [u8; 6],
}

#[derive(Clone, Copy, PartialEq)]
enum NetHandle {
    Data,
    Mac,
    List,
}

fn net_tx(d: &NetDev, ptr: u64, len: usize) -> Result<usize, i32> {
    if ptr == 0 || len < 14 || len > 1514 {
        return Err(ERR_EINVAL);
    }
    let rc = with_core(d.bus, d.dev, d.func, || unsafe {
        virtio_core::net_dev::virtio_net_tx_inst(d.inst, ptr as *const u8, len)
    });
    if rc < 0 {
        Err(ERR_EIO)
    } else {
        Ok(len)
    }
}

fn net_poll_rx(d: &NetDev) -> Option<Vec<u8>> {
    let mut buf = [0u8; 2048];
    let rc = with_core(d.bus, d.dev, d.func, || unsafe {
        virtio_core::net_dev::virtio_net_rx_inst(d.inst, buf.as_mut_ptr(), buf.len())
    });
    if rc > 0 {
        Some(buf[..rc as usize].to_vec())
    } else {
        None
    }
}

fn serve_net(fd: i32, d: NetDev) {
    let mac_data = d.mac;
    let mut handles: std::collections::BTreeMap<usize, NetHandle> = std::collections::BTreeMap::new();
    let mut next_id: usize = 1;
    let mut frames: VecDeque<Vec<u8>> = VecDeque::new();
    let mut pending: Vec<Sqe> = Vec::new();
    let list_data: &[u8] = b"mac\n";
    let event_tag = 1u32; // EVENT_READ

    let flush_events = |handles: &std::collections::BTreeMap<usize, NetHandle>| {
        for (id, kind) in handles.iter() {
            if *kind == NetHandle::Data {
                let cqe = Cqe {
                    flags: 2, // CqeOpcode::SendFevent
                    extra_raw: [0, 0, 0],
                    tag: event_tag,
                    result: *id as u64,
                };
                send_cqe(fd, &cqe);
            }
        }
    };

    loop {
        // Drain receive queue before serving pending reads.
        while let Some(frame) = net_poll_rx(&d) {
            frames.push_back(frame);
        }
        if !frames.is_empty() && !pending.is_empty() {
            let mut i = 0;
            while i < pending.len() && !frames.is_empty() {
                let req = pending[i];
                if let Some(frame) = frames.front().cloned() {
                    let dst = req.args[1];
                    let len = req.args[2] as usize;
                    let n = frame.len().min(len);
                    let r = copy_to_user(dst, &frame[..n]).map(|_| n);
                    frames.pop_front();
                    reply(fd, &req, r, 0);
                    pending.remove(i);
                } else {
                    break;
                }
            }
        }
        if !frames.is_empty() {
            flush_events(&handles);
        }

        let mut req = Sqe::default();
        if !read_sqe(fd, true, &mut req) {
            std::thread::sleep(std::time::Duration::from_millis(1));
            continue;
        }
        let op = req.opcode;
        let a0 = req.args[0] as usize;
        let a1 = req.args[1];
        let a2 = req.args[2] as usize;
        let a3 = req.args[3];
        let a4 = req.args[4] as u32;
        match op {
            OP_OPEN => {
                let path = match sqe_path(&req) {
                    Some(p) => p,
                    None => {
                        reply(fd, &req, Err(ERR_EINVAL), 0);
                        continue;
                    }
                };
                let p = path.trim_matches('/');
                let is_dir = (a4 & FLAG_O_DIRECTORY) != 0 || (a4 & FLAG_O_STAT) != 0;
                let (kind, extra) = if p.is_empty() && is_dir {
                    (NetHandle::List, NEWFD_POSITIONED)
                } else if p.is_empty() {
                    (NetHandle::Data, 0)
                } else if p == "mac" {
                    (NetHandle::Mac, NEWFD_POSITIONED)
                } else {
                    reply(fd, &req, Err(ERR_ENOENT), 0);
                    continue;
                };
                let id = next_id;
                next_id += 1;
                handles.insert(id, kind);
                reply(fd, &req, Ok(id), extra);
            }
            OP_CLOSE => {
                handles.remove(&a0);
                pending.retain(|r| r.args[0] as usize != a0);
                reply(fd, &req, Ok(0), 0);
            }
            OP_READ => {
                let kind = match handles.get(&a0) {
                    Some(k) => *k,
                    None => {
                        reply(fd, &req, Err(ERR_EBADF), 0);
                        continue;
                    }
                };
                match kind {
                    NetHandle::List => {
                        let off = a3 as usize;
                        let src = list_data.get(off..).unwrap_or(&[]);
                        let n = src.len().min(a2);
                        let r = copy_to_user(a1, &src[..n]).map(|_| n);
                        reply(fd, &req, r, 0);
                    }
                    NetHandle::Mac => {
                        let off = a3 as usize;
                        let src = mac_data.get(off..).unwrap_or(&[]);
                        let n = src.len().min(a2);
                        let r = copy_to_user(a1, &src[..n]).map(|_| n);
                        reply(fd, &req, r, 0);
                    }
                    NetHandle::Data => {
                        while let Some(frame) = net_poll_rx(&d) {
                            frames.push_back(frame);
                        }
                        if let Some(frame) = frames.pop_front() {
                            let n = frame.len().min(a2);
                            let r = copy_to_user(a1, &frame[..n]).map(|_| n);
                            reply(fd, &req, r, 0);
                        } else if (a4 & FLAG_O_NONBLOCK) != 0 {
                            reply(fd, &req, Err(ERR_EWOULDBLOCK), 0);
                        } else {
                            pending.push(req);
                        }
                    }
                }
            }
            OP_WRITE => {
                match handles.get(&a0) {
                    Some(NetHandle::Data) => {
                        let r = net_tx(&d, a1, a2);
                        reply(fd, &req, r, 0);
                    }
                    Some(_) => reply(fd, &req, Err(ERR_EINVAL), 0),
                    None => reply(fd, &req, Err(ERR_EBADF), 0),
                }
            }
            OP_FSIZE => match handles.get(&a0) {
                Some(NetHandle::List) => reply(fd, &req, Ok(list_data.len()), 0),
                Some(NetHandle::Mac) => reply(fd, &req, Ok(mac_data.len()), 0),
                Some(NetHandle::Data) => reply(fd, &req, Err(ERR_ESPIPE), 0),
                None => reply(fd, &req, Err(ERR_EBADF), 0),
            },
            OP_FSTAT => match handles.get(&a0) {
                Some(NetHandle::List) => {
                    reply(fd, &req, fill_stat(a1, a2 as u64, MODE_DIR | 0o755, list_data.len() as u64, 0), 0)
                }
                Some(NetHandle::Mac) => {
                    reply(fd, &req, fill_stat(a1, a2 as u64, MODE_FILE | 0o400, mac_data.len() as u64, 0), 0)
                }
                Some(NetHandle::Data) => {
                    reply(fd, &req, fill_stat(a1, a2 as u64, MODE_FILE | 0o600, 0, 0), 0)
                }
                None => reply(fd, &req, Err(ERR_EBADF), 0),
            },
            OP_FPATH => {
                let suffix = match handles.get(&a0) {
                    Some(NetHandle::List) => "",
                    Some(NetHandle::Mac) => "mac",
                    Some(NetHandle::Data) => "",
                    None => {
                        reply(fd, &req, Err(ERR_EBADF), 0);
                        continue;
                    }
                };
                let full = format!("network.evio-net:{}", suffix);
                let bytes = full.as_bytes();
                let n = bytes.len().min(a2);
                let r = copy_to_user(a1, &bytes[..n]).map(|_| n);
                reply(fd, &req, r, 0);
            }
            OP_FEVENT => reply(fd, &req, Ok(0), 0),
            OP_FCNTL => reply(fd, &req, Ok(0), 0),
            OP_FSYNC => reply(fd, &req, Ok(0), 0),
            OP_FTRUNCATE => reply(fd, &req, Ok(0), 0),
            OP_FUTIMENS => reply(fd, &req, Ok(0), 0),
            OP_DUP => reply(fd, &req, Err(ERR_EINVAL), 0),
            OP_CANCEL => {
                let tag = a0 as u32;
                pending.retain(|r| r.tag != tag);
            }
            _ => reply(fd, &req, Err(ERR_ENOSYS), 0),
        }
    }
}

struct BlkCfg {
    dev: PciDev,
    inst: i32,
    cap: u64,
}

struct NetCfg {
    dev: PciDev,
    inst: i32,
    mac: [u8; 6],
}

fn init_extra_devices(devs: &[PciDev], hal: &HalTable) -> (Option<BlkCfg>, Option<NetCfg>) {
    let mut blk = None;
    let mut net = None;
    for dev in devs {
        let typ = if dev.device_id == 0x1000 { virtio_core::device_id::NET } else { dev.device_id.wrapping_sub(0x1040) as u32 };
        if typ != 2 && typ != 1 {
            continue; // only blk (2) / net (1); serial (3) already handled
        }
        let mut bars = BarMap::default();
        if !map_bars(&HalCtx { bus: dev.bus, dev: dev.dev, func: dev.func }, dev, &mut bars) {
            eprintln!("evcore-redox: BAR map failed for {:04x}", dev.device_id);
            continue;
        }
        let cmd = unsafe { cfg_read32(dev.bus, dev.dev, dev.func, 0x04) } & 0xffff;
        unsafe { cfg_write32(dev.bus, dev.dev, dev.func, 0x04, (cmd | 0x6) & !(0x400 | 0x700)) };
        if typ == 2 && blk.is_none() {
            let inst = with_core(dev.bus, dev.dev, dev.func, || unsafe {
                virtio_core::blk_dev::virtio_blk_alloc_inst()
            });
            if inst < 0 {
                continue;
            }
            let rc = with_core(dev.bus, dev.dev, dev.func, || unsafe {
                virtio_core::blk_dev::virtio_blk_init_pci_inst(inst, hal, &bars)
            });
            if rc != 0 {
                with_core(dev.bus, dev.dev, dev.func, || unsafe {
                    virtio_core::blk_dev::virtio_blk_free_inst(inst)
                });
                eprintln!("evcore-redox: virtio-blk init failed rc={}", rc);
                continue;
            }
            let cap = with_core(dev.bus, dev.dev, dev.func, || unsafe {
                virtio_core::blk_dev::virtio_blk_capacity_inst(inst)
            });
            if cap == 0 {
                with_core(dev.bus, dev.dev, dev.func, || unsafe {
                    virtio_core::blk_dev::virtio_blk_shutdown_inst(inst)
                });
                continue;
            }
            blk = Some(BlkCfg { dev: dev.clone(), inst, cap });
        } else if typ == 1 && net.is_none() {
            let inst = with_core(dev.bus, dev.dev, dev.func, || unsafe {
                virtio_core::net_dev::virtio_net_alloc_inst()
            });
            if inst < 0 {
                continue;
            }
            let rc = with_core(dev.bus, dev.dev, dev.func, || unsafe {
                virtio_core::net_dev::virtio_net_init_pci_inst(inst, hal, &bars)
            });
            if rc != 0 {
                with_core(dev.bus, dev.dev, dev.func, || unsafe {
                    virtio_core::net_dev::virtio_net_free_inst(inst)
                });
                eprintln!("evcore-redox: virtio-net init failed rc={}", rc);
                continue;
            }
            let mut mac = [0u8; 6];
            let mrc = with_core(dev.bus, dev.dev, dev.func, || unsafe {
                virtio_core::net_dev::virtio_net_mac_inst(inst, mac.as_mut_ptr())
            });
            if mrc != 0 || mac.iter().all(|&b| b == 0) {
                mac = [0x52, 0x54, 0x00, 0x12, 0x34, 0x40];
            }
            net = Some(NetCfg { dev: dev.clone(), inst, mac });
        }
    }
    (blk, net)
}

/// Native entropy registration on Redox: read 64 bytes from the virtio-rng device and
/// write them into the system `rand` scheme (/scheme/rand), which reseeds randd's
/// ChaCha20 CSPRNG (see randd's SchemeMut::write).
fn register_native_rng(devs: &[PciDev]) -> Option<String> {
    let dev = devs.iter().copied().find(|d| d.device_id == 0x1044)?;
    let ctx = Box::new(HalCtx { bus: dev.bus, dev: dev.dev, func: dev.func });
    let ctx_ptr = Box::into_raw(ctx);
    let c = unsafe { &*ctx_ptr };
    let hal = make_hal(ctx_ptr);
    let mut bars = BarMap::default();
    if !map_bars(c, &dev, &mut bars) {
        eprintln!("evcore-redox: rng BAR map failed");
        unsafe { drop(Box::from_raw(ctx_ptr)); }
        return None;
    }
    let cmd = unsafe { cfg_read32(dev.bus, dev.dev, dev.func, 0x04) } & 0xffff;
    unsafe { cfg_write32(dev.bus, dev.dev, dev.func, 0x04, (cmd | 0x6) & !(0x400 | 0x700)) };
    let rc = with_core(dev.bus, dev.dev, dev.func, || unsafe {
        virtio_core::rng_dev::virtio_rng_init_pci_inst(0, &hal, &bars)
    });
    if rc != 0 {
        eprintln!("evcore-redox: virtio-rng init failed rc={}", rc);
        unsafe { drop(Box::from_raw(ctx_ptr)); }
        return None;
    }
    let mut buf = [0u8; 64];
    let n = with_core(dev.bus, dev.dev, dev.func, || unsafe {
        virtio_core::rng_dev::virtio_rng_read_inst(0, buf.as_mut_ptr(), buf.len())
    });
    with_core(dev.bus, dev.dev, dev.func, || unsafe {
        virtio_core::rng_dev::virtio_rng_shutdown_inst(0)
    });
    unsafe { drop(Box::from_raw(ctx_ptr)); }
    if n <= 0 {
        eprintln!("evcore-redox: virtio-rng read failed rc={}", n);
        return None;
    }
    let path = std::ffi::CString::new("/scheme/rand").unwrap();
    let fd = unsafe {
        libc::open(path.as_ptr(), libc::O_RDWR | libc::O_CLOEXEC, 0)
    };
    if fd < 0 {
        eprintln!("evcore-redox: virtio-rng: open /scheme/rand failed errno={}",
            std::io::Error::last_os_error());
        return None;
    }
    let wr = unsafe { libc::write(fd, buf.as_ptr() as *const libc::c_void, n as libc::size_t) };
    unsafe { libc::close(fd) };
    let msg = format!("virtio-rng added {} bytes to randd (write ret={})", n, wr);
    eprintln!("evcore-redox: {}", msg);
    Some(msg)
}

/// Map a Linux evdev keycode (virtio-input EV_KEY `code`) to the Redox/orbclient
/// PS/2 set-1 scancode used by `orbclient::KeyEvent.scancode`.
/// Linux KEY_* values for the main key block equal the PC scancode set 1 numbering
/// (KEY_A=30=0x1e, KEY_B=48=0x30, KEY_ENTER=28=0x1c, ...).
fn orb_scancode(linux_key: u16) -> Option<u8> {
    match linux_key {
        1..=88 => Some(linux_key as u8),
        96 => Some(0x7f),
        97 => Some(0x64),
        100 => Some(0x64),
        103 => Some(0x48),
        105 => Some(0x4b),
        106 => Some(0x4d),
        108 => Some(0x50),
        _ => None,
    }
}

/// US-layout char for a Linux evdev keycode (legacy `KeyEvent.character` field).
fn orb_char(linux_key: u16, shift: bool) -> char {
    let base = match linux_key {
        2 => '1', 3 => '2', 4 => '3', 5 => '4', 6 => '5', 7 => '6', 8 => '7',
        9 => '8', 10 => '9', 11 => '0', 12 => '-', 13 => '=',
        16 => 'q', 17 => 'w', 18 => 'e', 19 => 'r', 20 => 't', 21 => 'y',
        22 => 'u', 23 => 'i', 24 => 'o', 25 => 'p', 26 => '[', 27 => ']',
        30 => 'a', 31 => 's', 32 => 'd', 33 => 'f', 34 => 'g', 35 => 'h',
        36 => 'j', 37 => 'k', 38 => 'l', 39 => ';', 40 => '\'', 41 => '`',
        43 => '\\', 44 => 'z', 45 => 'x', 46 => 'c', 47 => 'v', 48 => 'b',
        49 => 'n', 50 => 'm', 51 => ',', 52 => '.', 53 => '/', 57 => ' ',
        28 => '\n', 15 => '\t', 14 => '\x08', 1 => '\x1b',
        _ => '\0',
    };
    if !shift {
        return base;
    }
    match base {
        '1' => '!', '2' => '@', '3' => '#', '4' => '$', '5' => '%', '6' => '^',
        '7' => '&', '8' => '*', '9' => '(', '0' => ')', '-' => '_', '=' => '+',
        '[' => '{', ']' => '}', ';' => ':', '\'' => '"', '`' => '~',
        '\\' => '|', ',' => '<', '.' => '>', '/' => '?',
        c if c.is_ascii_lowercase() => c.to_ascii_uppercase(),
        c => c,
    }
}

/// Native virtio-input (1af4:1052): one poller per present input device.  Each device gets its
/// own virtio-input instance (virtio_input_init_pci_inst) and converts EV_KEY events into
/// orbclient `Event { code: 1, a: character, b: scancode | pressed<<8 }` (24 bytes, 3 x LE i64).
/// Events are written to `/scheme/input/producer` when an input scheme exists, else they are
/// appended to `/var/log/evcore-input.log` (and always summarised on the serial console).
struct InputPoller {
    bus: u8,
    dev: u8,
    func: u8,
    inst: i32,
    shift: bool,
    logged: u32,
}

fn register_native_inputs(devs: &[PciDev]) -> Vec<InputPoller> {
    let mut out = Vec::new();
    for dev in devs.iter().copied().filter(|d| d.device_id == 0x1052) {
        let ctx = Box::new(HalCtx { bus: dev.bus, dev: dev.dev, func: dev.func });
        let ctx_ptr = Box::into_raw(ctx);
        let c = unsafe { &*ctx_ptr };
        // The core keeps a pointer to the HalTable for the lifetime of the device,
        // so it must live at a stable address (not on this stack frame).
        let hal: &'static HalTable = Box::leak(Box::new(make_hal(ctx_ptr)));
        let mut bars = BarMap::default();
        if !map_bars(c, &dev, &mut bars) {
            eprintln!("evcore-redox: input BAR map failed");
            continue;
        }
        let cmd = unsafe { cfg_read32(dev.bus, dev.dev, dev.func, 0x04) } & 0xffff;
        unsafe { cfg_write32(dev.bus, dev.dev, dev.func, 0x04, (cmd | 0x6) & !(0x400 | 0x700)) };
        let inst = with_core(dev.bus, dev.dev, dev.func, || unsafe {
            let i = virtio_core::input_dev::virtio_input_alloc_inst();
            if i < 0 { return i; }
            let rc = virtio_core::input_dev::virtio_input_init_pci_inst(i, hal as *const HalTable, &bars);
            if rc != 0 { virtio_core::input_dev::virtio_input_free_inst(i); return rc; }
            i
        });
        if inst < 0 {
            eprintln!("evcore-redox: virtio-input init failed rc={}", inst);
            continue;
        }
        let mut name = [0u8; 128];
        let nlen = with_core(dev.bus, dev.dev, dev.func, || unsafe {
            virtio_core::input_dev::virtio_input_name_inst(inst, name.as_mut_ptr(), name.len())
        });
        let name_s = String::from_utf8_lossy(&name[..nlen.max(0) as usize]).into_owned();
        let mut bits = [0u8; 128];
        let brc = with_core(dev.bus, dev.dev, dev.func, || unsafe {
            virtio_core::input_dev::virtio_input_evbits_inst(inst, 1, bits.as_mut_ptr())
        });
        let has_key = brc >= 0 && bits.iter().any(|b| *b != 0);
        let feats = with_core(dev.bus, dev.dev, dev.func, || unsafe {
            virtio_core::input_dev::virtio_input_features_inst(inst)
        });
        eprintln!("evcore-redox: input id={:04x} feats=0x{:x} name={:?} has_key={} -> orbclient Event producer",
            dev.device_id, feats, name_s, has_key as u8);
        out.push(InputPoller { bus: dev.bus, dev: dev.dev, func: dev.func, inst, shift: false, logged: 0 });
    }
    out
}

impl InputPoller {
    /// Poll one EV_KEY event and record the orbclient Event (24 bytes) in the input ring
    /// exposed by `/scheme/input/events` (and consumed by an inputd's producer when present).
    fn poll_one(&mut self) {
        let mut ev = [0u8; 8];
        let n = with_core(self.bus, self.dev, self.func, || unsafe {
            virtio_core::input_dev::virtio_input_read_inst(self.inst, ev.as_mut_ptr())
        });
        if n != 1 {
            return;
        }
        let ty = u16::from_le_bytes([ev[0], ev[1]]);
        let code = u16::from_le_bytes([ev[2], ev[3]]);
        let val = u32::from_le_bytes([ev[4], ev[5], ev[6], ev[7]]);
        if ty != 1 {
            return;
        }
        let pressed = val != 0;
        if code == 42 || code == 54 {
            self.shift = pressed;
            return;
        }
        let Some(sc) = orb_scancode(code) else { return; };
        let ch = if pressed { orb_char(code, self.shift) } else { '\0' };
        let ev24: [i64; 3] = [1, ch as i64, (sc as i64) | ((pressed as i64) << 8)];
        let bytes = unsafe { core::slice::from_raw_parts(ev24.as_ptr() as *const u8, 24) };
        let wrote: isize = {
            let mut ring = INPUT_EVENTS.lock().unwrap_or_else(|e| e.into_inner());
            ring.extend_from_slice(bytes);
            if ring.len() > INPUT_EVENTS_MAX {
                let drop = ring.len() - INPUT_EVENTS_MAX;
                ring.drain(..drop);
            }
            24
        };
        if self.logged < 16 {
            self.logged += 1;
            // Fixed-size serial line: "evcore-redox: input Event code=1 a=<dec> b=0x<hex> prod=<n>"
            let mut line = [0u8; 96];
            let mut o = 0usize;
            let pre = b"evcore-redox: input Event code=1 a=";
            line[..pre.len()].copy_from_slice(pre); o += pre.len();
            let mut tmp = [0u8; 10]; let mut t = 0usize;
            let mut v = ch as u32;
            if v == 0 { tmp[0] = b'0'; t = 1; } else {
                while v > 0 { tmp[t] = b'0' + (v % 10) as u8; t += 1; v /= 10; }
            }
            while t > 0 { t -= 1; line[o] = tmp[t]; o += 1; }
            let mid = b" b=0x";
            line[o..o+mid.len()].copy_from_slice(mid); o += mid.len();
            let mut hv = ev24[2] as u64;
            let mut ht = [0u8; 16]; let mut h = 0usize;
            if hv == 0 { ht[0] = b'0'; h = 1; } else {
                while hv > 0 { let d = (hv & 15) as u8; ht[h] = if d < 10 { b'0'+d } else { b'a'+d-10 }; h += 1; hv >>= 4; }
            }
            while h > 0 { h -= 1; line[o] = ht[h]; o += 1; }
            let post = b" prod=";
            line[o..o+post.len()].copy_from_slice(post); o += post.len();
            let mut pv = wrote.max(0) as u32;
            let mut pt = [0u8; 10]; let mut q = 0usize;
            if pv == 0 { pt[0] = b'0'; q = 1; } else {
                while pv > 0 { pt[q] = b'0' + (pv % 10) as u8; q += 1; pv /= 10; }
            }
            while q > 0 { q -= 1; line[o] = pt[q]; o += 1; }
            line[o] = b'\n'; o += 1;
            unsafe { libc::write(2, line.as_ptr() as *const libc::c_void, o) };
        }
    }
}

/// Native virtio-balloon (1af4:1045) on Redox: a userspace poll loop follows the device
/// config `num_pages` target and allocates/frees contiguous Redox user pages, passing
/// their PFNs (physical_address >> 12) to `virtio_balloon_inflate` / `virtio_balloon_deflate`.
struct Balloon {
    bus: u8,
    dev: u8,
    func: u8,
    hal: &'static HalTable,
    pages: Vec<(u64, u64, usize)>, // (virt, dma, len)
    logged: u32,
}

fn register_native_balloon(devs: &[PciDev]) -> Option<Balloon> {
    let dev = devs.iter().copied().find(|d| d.device_id == 0x1045)?;
    let ctx = Box::new(HalCtx { bus: dev.bus, dev: dev.dev, func: dev.func });
    let ctx_ptr = Box::into_raw(ctx);
    let c = unsafe { &*ctx_ptr };
    let hal: &'static HalTable = Box::leak(Box::new(make_hal(ctx_ptr)));
    let mut bars = BarMap::default();
    if !map_bars(c, &dev, &mut bars) {
        eprintln!("evcore-redox: balloon BAR map failed");
        return None;
    }
    let cmd = unsafe { cfg_read32(dev.bus, dev.dev, dev.func, 0x04) } & 0xffff;
    unsafe { cfg_write32(dev.bus, dev.dev, dev.func, 0x04, (cmd | 0x6) & !(0x400 | 0x700)) };
    let rc = with_core(dev.bus, dev.dev, dev.func, || unsafe {
        virtio_core::balloon_dev::virtio_balloon_init_pci(hal as *const HalTable, &bars)
    });
    if rc != 0 {
        eprintln!("evcore-redox: virtio-balloon init failed rc={}", rc);
        return None;
    }
    eprintln!("evcore-redox: virtio-balloon registered as native balloon device");
    Some(Balloon { bus: dev.bus, dev: dev.dev, func: dev.func, hal, pages: Vec::new(), logged: 0 })
}

impl Balloon {
    /// One poll step: refresh config and inflate/deflate towards `num_pages`.
    fn poll(&mut self) {
        let target = with_core(self.bus, self.dev, self.func, || unsafe {
            virtio_core::balloon_dev::virtio_balloon_config_actual();
            virtio_core::balloon_dev::virtio_balloon_num_pages()
        });
        let mut actual = with_core(self.bus, self.dev, self.func, || unsafe {
            virtio_core::balloon_dev::virtio_balloon_actual()
        });
        if self.logged < 6 && (target != 0 || self.logged == 0) {
            self.logged += 1;
            eprintln!("evcore-redox: balloon target={} actual={} npages={}", target, actual, self.pages.len());
        }
        while actual < target && self.pages.len() < 4096 {
            let mut buf = DmaBuf { virt: core::ptr::null_mut(), dma: 0, len: 0 };
            if !(unsafe { (self.hal.dma_alloc)(self.hal.ctx, 4096, 4096, &mut buf) }) {
                break;
            }
            let pfn = (buf.dma >> 12) as u32;
            let rc = with_core(self.bus, self.dev, self.func, || unsafe {
                virtio_core::balloon_dev::virtio_balloon_inflate(&pfn, 1)
            });
            if rc != 1 {
                eprintln!("evcore-redox: balloon inflate pfn={} rc={}", pfn, rc);
                unsafe { (self.hal.dma_free)(self.hal.ctx, &buf) };
                break;
            }
            self.pages.push((buf.virt as u64, buf.dma, buf.len));
            actual += 1;
        }
        while actual > target && !self.pages.is_empty() {
            let (virt, dma, len) = self.pages[self.pages.len() - 1];
            let pfn = (dma >> 12) as u32;
            let rc = with_core(self.bus, self.dev, self.func, || unsafe {
                virtio_core::balloon_dev::virtio_balloon_deflate(&pfn, 1)
            });
            if rc != 1 {
                eprintln!("evcore-redox: balloon deflate pfn={} rc={}", pfn, rc);
                break;
            }
            let buf = DmaBuf { virt: virt as *mut u8, dma, len };
            unsafe { (self.hal.dma_free)(self.hal.ctx, &buf) };
            self.pages.pop();
            actual -= 1;
        }
    }
}

/* ---- native Redox input scheme (/scheme/input) on virtio-input ----
 *
 * Redox images without inputd have no /scheme/input at all, so the orbclient producer path
 * (/scheme/input/producer) would fail with ENOENT.  We register a minimal `input` scheme
 * exposing:
 *   /scheme/input/producer  (write: 24-byte orbclient Event {code,a,b}, appended to a ring)
 *   /scheme/input/events    (read:  the recorded 24-byte events, for inspection/tests)
 * When an inputd is present its producer is used instead.
 */

static INPUT_EVENTS: Mutex<Vec<u8>> = Mutex::new(Vec::new());
const INPUT_EVENTS_MAX: usize = 64 * 1024;

#[derive(Clone, Copy, PartialEq)]
enum InputHandle {
    Producer,
    Events,
}

fn serve_input(fd: i32) {
    let mut handles: std::collections::BTreeMap<usize, InputHandle> = std::collections::BTreeMap::new();
    let mut next_id: usize = 1;
    loop {
        let mut req = Sqe::default();
        if !read_sqe(fd, false, &mut req) {
            continue;
        }
        let op = req.opcode;
        let a0 = req.args[0] as usize;
        let a1 = req.args[1];
        let a2 = req.args[2] as usize;
        let a3 = req.args[3];
        match op {
            OP_OPEN => {
                let path = match sqe_path(&req) {
                    Some(p) => p,
                    None => { reply(fd, &req, Err(ERR_EINVAL), 0); continue; }
                };
                let p = path.trim_matches('/');
                let kind = if p == "producer" {
                    InputHandle::Producer
                } else if p.is_empty() || p == "events" || p == "consumer" {
                    InputHandle::Events
                } else {
                    reply(fd, &req, Err(ERR_ENOENT), 0);
                    continue;
                };
                let id = next_id;
                next_id += 1;
                handles.insert(id, kind);
                reply(fd, &req, Ok(id), NEWFD_POSITIONED);
            }
            OP_CLOSE => {
                handles.remove(&a0);
                reply(fd, &req, Ok(0), 0);
            }
            OP_WRITE => {
                if handles.get(&a0) != Some(&InputHandle::Producer) {
                    reply(fd, &req, Err(ERR_EBADF), 0);
                    continue;
                }
                if a1 == 0 || a2 == 0 {
                    reply(fd, &req, Err(ERR_EINVAL), 0);
                    continue;
                }
                let data = unsafe { core::slice::from_raw_parts(a1 as *const u8, a2) };
                let mut ev = INPUT_EVENTS.lock().unwrap_or_else(|e| e.into_inner());
                ev.extend_from_slice(data);
                if ev.len() > INPUT_EVENTS_MAX {
                    let drop = ev.len() - INPUT_EVENTS_MAX;
                    ev.drain(..drop);
                }
                reply(fd, &req, Ok(a2), 0);
            }
            OP_READ => {
                if handles.get(&a0) != Some(&InputHandle::Events) {
                    reply(fd, &req, Err(ERR_EBADF), 0);
                    continue;
                }
                let ev = INPUT_EVENTS.lock().unwrap_or_else(|e| e.into_inner());
                let off = a3 as usize;
                let src = ev.get(off..).unwrap_or(&[]);
                let n = src.len().min(a2);
                let r = copy_to_user(a1, &src[..n]).map(|_| n);
                reply(fd, &req, r, 0);
            }
            OP_FSIZE => {
                let r = match handles.get(&a0) {
                    Some(InputHandle::Events) => {
                        let ev = INPUT_EVENTS.lock().unwrap_or_else(|e| e.into_inner());
                        Ok(ev.len())
                    }
                    Some(InputHandle::Producer) => Err(ERR_ESPIPE),
                    None => Err(ERR_EBADF),
                };
                reply(fd, &req, r, 0);
            }
            OP_FSTAT => {
                let r = match handles.get(&a0) {
                    Some(InputHandle::Events) => {
                        let ev = INPUT_EVENTS.lock().unwrap_or_else(|e| e.into_inner());
                        fill_stat(a1, a2 as u64, MODE_FILE | 0o666, ev.len() as u64, 0)
                    }
                    Some(InputHandle::Producer) => fill_stat(a1, a2 as u64, MODE_FILE | 0o666, 0, 0),
                    None => Err(ERR_EBADF),
                };
                reply(fd, &req, r, 0);
            }
            OP_FSTATVFS => {
                if a1 == 0 || a2 < core::mem::size_of::<RStatVfs>() {
                    reply(fd, &req, Err(ERR_EINVAL), 0);
                } else {
                    let v = RStatVfs { f_bsize: 4096, f_blocks: 0, f_bfree: 0, f_bavail: 0 };
                    unsafe { core::ptr::write(a1 as *mut RStatVfs, v) };
                    reply(fd, &req, Ok(0), 0);
                }
            }
            OP_FPATH => {
                let suffix = match handles.get(&a0) {
                    Some(InputHandle::Producer) => "producer",
                    Some(InputHandle::Events) => "events",
                    None => { reply(fd, &req, Err(ERR_EBADF), 0); continue; }
                };
                let full = format!("input:{}", suffix);
                let bytes = full.as_bytes();
                let n = bytes.len().min(a2);
                let r = copy_to_user(a1, &bytes[..n]).map(|_| n);
                reply(fd, &req, r, 0);
            }
            OP_FCNTL => reply(fd, &req, Ok(0), 0),
            OP_FEVENT => reply(fd, &req, Ok(0), 0),
            OP_FSYNC | OP_FTRUNCATE | OP_FUTIMENS => reply(fd, &req, Ok(0), 0),
            OP_DUP => reply(fd, &req, Err(ERR_EINVAL), 0),
            OP_CANCEL => {}
            _ => reply(fd, &req, Err(ERR_ENOSYS), 0),
        }
    }
}

/// Make `/scheme/input` available for the input poller(s).  When no inputd is present (the
/// Redox image ships none) register our own minimal `/scheme/input` scheme (producer +
/// events).  Returns the producer fd if an external inputd is serving it, else -1 (events are
/// always recorded in the in-process ring exposed at `/scheme/input/events`).
fn open_input_producer(have_input: bool) -> i32 {
    if !have_input {
        return -1;
    }
    let p = CString::new("/scheme/input/producer").unwrap();
    let fd = unsafe { libc::open(p.as_ptr(), libc::O_WRONLY | libc::O_CLOEXEC, 0) } as i32;
    if fd >= 0 {
        eprintln!("evcore-redox: input: /scheme/input/producer fd={} (inputd)", fd);
        return fd;
    }
    let sfd = open_scheme("input", false);
    if sfd >= 0 {
        eprintln!("evcore-redox: registered native /scheme/input (producer + events)");
        std::thread::spawn(move || {
            acquire_ioport_rights();
            serve_input(sfd);
        });
        return -1;
    }
    eprintln!("evcore-redox: input: could not register /scheme/input (errno={})",
        std::io::Error::last_os_error().raw_os_error().unwrap_or(0));
    -1
}

/* ---- native Redox audio scheme (/scheme/audio) on virtio-snd ---- */

/// Native Redox audio device: registers the OS-visible `audio` scheme (the same
/// v2 scheme interface that `audiod` exposes for Redox audio clients) backed by
/// the shared core's virtio-snd driver.  Supports the `/scheme/audio` PCM stream
/// (S16LE stereo 48 kHz, raw i16 pairs) and `/scheme/audio/volume`.
#[derive(Clone, Copy)]
struct SndDev {
    bus: u8,
    dev: u8,
    func: u8,
    stream_id: u32,
}

fn register_native_snd(devs: &[PciDev]) -> Option<SndDev> {
    let dev = devs.iter().copied().find(|d| d.device_id == 0x1059)?;
    let ctx = Box::new(HalCtx { bus: dev.bus, dev: dev.dev, func: dev.func });
    let ctx_ptr = Box::into_raw(ctx);
    let c = unsafe { &*ctx_ptr };
    let hal: &'static HalTable = Box::leak(Box::new(make_hal(ctx_ptr)));
    let mut bars = BarMap::default();
    if !map_bars(c, &dev, &mut bars) {
        eprintln!("evcore-redox: snd BAR map failed");
        return None;
    }
    let cmd = unsafe { cfg_read32(dev.bus, dev.dev, dev.func, 0x04) } & 0xffff;
    unsafe { cfg_write32(dev.bus, dev.dev, dev.func, 0x04, (cmd | 0x6) & !(0x400 | 0x700)) };
    let rc = with_core(dev.bus, dev.dev, dev.func, || unsafe {
        virtio_core::snd_dev::virtio_snd_init_pci_inst(0, hal as *const HalTable, &bars)
    });
    if rc != 0 {
        eprintln!("evcore-redox: virtio-snd init failed rc={}", rc);
        unsafe { drop(Box::from_raw(ctx_ptr)); }
        return None;
    }
    let (mut jacks, mut streams, mut chmaps, mut controls) = (0u32, 0u32, 0u32, 0u32);
    with_core(dev.bus, dev.dev, dev.func, || unsafe {
        virtio_core::snd_dev::virtio_snd_counts_inst(0, &mut jacks, &mut streams, &mut chmaps, &mut controls)
    });
    let mut stream_id = 0u32;
    let mut found = false;
    for i in 0..streams.min(8) {
        let mut d = 0u8;
        let mut pf = 0u32;
        let mut fm = 0u64;
        let mut rt = 0u64;
        let mut cmin = 0u8;
        let mut cmax = 0u8;
        let got = with_core(dev.bus, dev.dev, dev.func, || unsafe {
            virtio_core::snd_dev::virtio_snd_pcm_info_inst(0, i, &mut d, &mut pf, &mut fm, &mut rt, &mut cmin, &mut cmax)
        });
        if got == 0 && d == 0 {
            stream_id = i;
            found = true;
            break;
        }
    }
    if !found {
        with_core(dev.bus, dev.dev, dev.func, || unsafe { virtio_core::snd_dev::virtio_snd_shutdown_inst(0) });
        eprintln!("evcore-redox: virtio-snd has no playback stream");
        return None;
    }
    let rc = with_core(dev.bus, dev.dev, dev.func, || unsafe {
        virtio_core::snd_dev::virtio_snd_pcm_setup_inst(0, stream_id, 32768, 1920, 2, 5 /* S16LE */, 7 /* 48000 */)
    });
    if rc != 0 {
        eprintln!("evcore-redox: virtio-snd pcm_setup failed rc={}", rc);
        with_core(dev.bus, dev.dev, dev.func, || unsafe { virtio_core::snd_dev::virtio_snd_shutdown_inst(0) });
        return None;
    }
    let rc = with_core(dev.bus, dev.dev, dev.func, || unsafe {
        virtio_core::snd_dev::virtio_snd_pcm_start_inst(0, stream_id, 1)
    });
    if rc != 0 {
        eprintln!("evcore-redox: virtio-snd pcm_start failed rc={}", rc);
        with_core(dev.bus, dev.dev, dev.func, || unsafe { virtio_core::snd_dev::virtio_snd_shutdown_inst(0) });
        return None;
    }
    eprintln!("evcore-redox: virtio-snd registered as native Redox /scheme/audio (stream={} 48kHz stereo S16LE)", stream_id);
    Some(SndDev { bus: dev.bus, dev: dev.dev, func: dev.func, stream_id })
}

#[derive(Clone, Copy, PartialEq)]
enum AudioHandle {
    Stream,
    Volume,
}

fn serve_audio(fd: i32, d: SndDev) {
    let mut handles: std::collections::BTreeMap<usize, AudioHandle> = std::collections::BTreeMap::new();
    let mut next_id: usize = 1;
    let mut volume: i32 = 50;
    let mut total_bytes = 0u64;
    loop {
        let mut req = Sqe::default();
        if !read_sqe(fd, false, &mut req) {
            continue;
        }
        let op = req.opcode;
        let a0 = req.args[0] as usize;
        let a1 = req.args[1];
        let a2 = req.args[2] as usize;
        let a3 = req.args[3];
        match op {
            OP_OPEN => {
                let path = match sqe_path(&req) {
                    Some(p) => p,
                    None => { reply(fd, &req, Err(ERR_EINVAL), 0); continue; }
                };
                let p = path.trim_matches('/');
                let kind = if p.is_empty() {
                    AudioHandle::Stream
                } else if p == "volume" {
                    AudioHandle::Volume
                } else {
                    reply(fd, &req, Err(ERR_ENOENT), 0);
                    continue;
                };
                let id = next_id;
                next_id += 1;
                handles.insert(id, kind);
                reply(fd, &req, Ok(id), NEWFD_POSITIONED);
            }
            OP_CLOSE => {
                handles.remove(&a0);
                reply(fd, &req, Ok(0), 0);
            }
            OP_READ => {
                match handles.get(&a0) {
                    Some(AudioHandle::Volume) => {
                        let text = format!("{}", volume);
                        let off = a3 as usize;
                        let bytes = text.as_bytes();
                        let src = bytes.get(off..).unwrap_or(&[]);
                        let n = src.len().min(a2);
                        let r = copy_to_user(a1, &src[..n]).map(|_| n);
                        reply(fd, &req, r, 0);
                    }
                    Some(AudioHandle::Stream) => reply(fd, &req, Err(ERR_EBADF), 0),
                    None => reply(fd, &req, Err(ERR_EBADF), 0),
                }
            }
            OP_WRITE => {
                match handles.get(&a0) {
                    Some(AudioHandle::Stream) => {
                        if a1 == 0 || a2 == 0 {
                            reply(fd, &req, Err(ERR_EINVAL), 0);
                            continue;
                        }
                        let src = unsafe { core::slice::from_raw_parts(a1 as *const u8, a2) };
                        let mut done = 0usize;
                        let mut err = false;
                        while done < a2 {
                            let chunk = (a2 - done).min(8184);
                            let rc = with_core(d.bus, d.dev, d.func, || unsafe {
                                virtio_core::snd_dev::virtio_snd_pcm_write_inst(0, d.stream_id, src.as_ptr().add(done), chunk)
                            });
                            if rc <= 0 {
                                err = true;
                                break;
                            }
                            done += rc as usize;
                        }
                        if done > 0 {
                            total_bytes += done as u64;
                            if total_bytes <= 32768 || (total_bytes & 0x7fff) < 4096 {
                                eprintln!("evcore-redox: audio write {} bytes (total={} rc={})", done, total_bytes, if err { -5 } else { 0 });
                            }
                        }
                        let r = if done > 0 { Ok(done) } else if err { Err(ERR_EIO) } else { Ok(0) };
                        reply(fd, &req, r, 0);
                    }
                    Some(AudioHandle::Volume) => {
                        let data = if a1 != 0 && a2 > 0 {
                            unsafe { core::slice::from_raw_parts(a1 as *const u8, a2) }
                        } else { &[] };
                        if let Ok(text) = core::str::from_utf8(data) {
                            if let Ok(v) = text.trim().parse::<i32>() {
                                if (0..=100).contains(&v) {
                                    volume = v;
                                    reply(fd, &req, Ok(a2), 0);
                                    continue;
                                }
                            }
                        }
                        reply(fd, &req, Err(ERR_EINVAL), 0);
                    }
                    None => reply(fd, &req, Err(ERR_EBADF), 0),
                }
            }
            OP_FSIZE => match handles.get(&a0) {
                Some(AudioHandle::Stream) => reply(fd, &req, Err(ERR_ESPIPE), 0),
                Some(AudioHandle::Volume) => reply(fd, &req, Ok(format!("{}", volume).len()), 0),
                None => reply(fd, &req, Err(ERR_EBADF), 0),
            },
            OP_FSTAT => {
                let r = match handles.get(&a0) {
                    Some(AudioHandle::Stream) => fill_stat(a1, a2 as u64, MODE_FILE | 0o666, 0, 0),
                    Some(AudioHandle::Volume) => fill_stat(a1, a2 as u64, MODE_FILE | 0o666, format!("{}", volume).len() as u64, 0),
                    None => Err(ERR_EBADF),
                };
                reply(fd, &req, r, 0);
            }
            OP_FSTATVFS => {
                if a1 == 0 || a2 < core::mem::size_of::<RStatVfs>() {
                    reply(fd, &req, Err(ERR_EINVAL), 0);
                } else {
                    let v = RStatVfs { f_bsize: 4096, f_blocks: 0, f_bfree: 0, f_bavail: 0 };
                    unsafe { core::ptr::write(a1 as *mut RStatVfs, v) };
                    reply(fd, &req, Ok(0), 0);
                }
            }
            OP_FPATH => {
                let suffix = match handles.get(&a0) {
                    Some(AudioHandle::Stream) => "",
                    Some(AudioHandle::Volume) => "volume",
                    None => { reply(fd, &req, Err(ERR_EBADF), 0); continue; }
                };
                let full = format!("audio:{}", suffix);
                let bytes = full.as_bytes();
                let n = bytes.len().min(a2);
                let r = copy_to_user(a1, &bytes[..n]).map(|_| n);
                reply(fd, &req, r, 0);
            }
            OP_FCNTL => reply(fd, &req, Ok(0), 0),
            OP_FEVENT => reply(fd, &req, Ok(0), 0),
            OP_FSYNC => {
                let r = with_core(d.bus, d.dev, d.func, || unsafe {
                    virtio_core::snd_dev::virtio_snd_pcm_start_inst(0, d.stream_id, 0)
                });
                let r2 = with_core(d.bus, d.dev, d.func, || unsafe {
                    virtio_core::snd_dev::virtio_snd_pcm_start_inst(0, d.stream_id, 1)
                });
                reply(fd, &req, if r == 0 && r2 == 0 { Ok(0) } else { Err(ERR_EIO) }, 0);
            }
            OP_FTRUNCATE => reply(fd, &req, Ok(0), 0),
            OP_FUTIMENS => reply(fd, &req, Ok(0), 0),
            OP_DUP => reply(fd, &req, Err(ERR_EINVAL), 0),
            OP_CANCEL => {}
            _ => reply(fd, &req, Err(ERR_ENOSYS), 0),
        }
    }
}

fn start_snd_scheme(snd: Option<SndDev>) {
    if let Some(d) = snd {
        let fd = open_scheme("audio", false);
        if fd >= 0 {
            eprintln!("evcore-redox: registered native /scheme/audio");
            std::thread::spawn(move || {
                acquire_ioport_rights();
                serve_audio(fd, d);
            });
        } else {
            eprintln!("evcore-redox: failed to register audio scheme (errno {})",
                std::io::Error::last_os_error());
        }
    }
}

fn start_schemes(blk: Option<BlkCfg>, net: Option<NetCfg>) {
    if let Some(b) = blk {
        let fd = open_scheme("disk.evio-blk", false);
        if fd >= 0 {
            eprintln!("evcore-redox: registered /scheme/disk.evio-blk cap={}", b.cap);
            std::thread::spawn(move || {
                acquire_ioport_rights();
                let d = BlkDev { bus: b.dev.bus, dev: b.dev.dev, func: b.dev.func, inst: b.inst, cap: b.cap };
                serve_blk(fd, d);
            });
        } else {
            eprintln!("evcore-redox: failed to register disk scheme (errno {})",
                std::io::Error::last_os_error());
        }
    }
    if let Some(n) = net {
        let fd = open_scheme("network.evio-net", true);
        if fd >= 0 {
            eprintln!("evcore-redox: registered /scheme/network.evio-net mac={:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}",
                n.mac[0], n.mac[1], n.mac[2], n.mac[3], n.mac[4], n.mac[5]);
            std::thread::spawn(move || {
                acquire_ioport_rights();
                let d = NetDev { bus: n.dev.bus, dev: n.dev.dev, func: n.dev.func, inst: n.inst, mac: n.mac };
                serve_net(fd, d);
            });
        } else {
            eprintln!("evcore-redox: failed to register network scheme (errno {})",
                std::io::Error::last_os_error());
        }
    }
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let only = args.get(1).map(|s| s.as_str());
    eprintln!("evcore-redox: main args={:?}", args);
    acquire_ioport_rights();
    if only == Some("selftest") {
        let filter = args.get(2).map(|s| s.as_str());
        let devs = scan_pci();
        eprintln!("evcore-redox: selftest devs={:?}", devs.iter().map(|d| d.device_id).collect::<Vec<_>>());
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
            let rs = run_selftests(&dev, c, &hal, &bars, filter);
            if rs.is_empty() && filter.is_some() {
                eprintln!("evcore-redox: no matching selftest for device {:04x}", dev.device_id);
            }
            for r in rs {
                eprintln!("evcore-redox: {}_TEST {}", r.name, if r.pass { "PASS" } else { "FAIL" });
                if !r.pass { all_pass = false; }
            }
            unsafe { drop(Box::from_raw(ctx_ptr)); }
        }
        std::process::exit(if all_pass { 0 } else { 1 });
    }
    let devs = scan_pci();
    let mut rpc_evio = false;
    let dev = match devs.iter().copied().find(|d| d.device_id == 0x1043) {
        Some(d) => d,
        None => match devs.iter().copied().find(|d| d.device_id == 0x106a) {
            Some(d) => { rpc_evio = true; d }
            None => {
                /* No EVRP transport present: still register native devices (virtio-rng
                 * feeds the system rand scheme) so the driver is useful on its own. */
                eprintln!("evcore-redox: no RPC transport; registering native devices only");
                let _ = register_native_rng(&devs);
                let mut inputs = register_native_inputs(&devs);
                let mut balloon = register_native_balloon(&devs);
                let snd = register_native_snd(&devs);
                start_snd_scheme(snd);
                let (blk_cfg, net_cfg) = init_extra_devices(&devs, &hal_for_native());
                start_schemes(blk_cfg, net_cfg);
                let prod_fd = open_input_producer(!inputs.is_empty());
                let mut tick = 0u32;
                loop {
                    for ip in inputs.iter_mut() { ip.poll_one(); }
                    tick += 1;
                    if tick % 50 == 0 {
                        if let Some(ref mut b) = balloon {
                            b.poll();
                        }
                    }
                    std::thread::sleep(std::time::Duration::from_millis(2));
                }
            }
        }
    };
    let ctx = Box::new(HalCtx { bus: dev.bus, dev: dev.dev, func: dev.func });
    let ctx_ptr = Box::into_raw(ctx);
    let c = unsafe { &*ctx_ptr };
    let hal = make_hal(ctx_ptr);
    let mut bars = BarMap::default();
    if !map_bars(c, &dev, &mut bars) { eprintln!("evcore-redox: BAR map failed"); std::process::exit(1); }
    let cmd = unsafe { cfg_read32(dev.bus, dev.dev, dev.func, 0x04) } & 0xffff;
    unsafe { cfg_write32(dev.bus, dev.dev, dev.func, 0x04, (cmd | 0x6) & !(0x400 | 0x700)) };
    let mut port = -1;
    if rpc_evio {
        let rc = unsafe { virtio_core::evio_channel_dev::evio_channel_init_pci(&hal, &bars) };
        if rc != 0 { eprintln!("evcore-redox: evio_channel_init_pci rc={}", rc); std::process::exit(1); }
        let rc = unsafe { virtio_core::evio_channel_dev::evio_channel_connect(1) };
        if rc != 0 { eprintln!("evcore-redox: evio_channel_connect rc={}", rc); std::process::exit(1); }
        let mut state = -1;
        for _ in 0..2000 {
            unsafe { virtio_core::evio_channel_dev::evio_channel_poll() };
            state = unsafe { virtio_core::evio_channel_dev::evio_channel_state() };
            if state == 2 { break; }
            std::thread::sleep(std::time::Duration::from_millis(1));
        }
        if state != 2 { eprintln!("evcore-redox: evio-channel connect failed state={}", state); std::process::exit(1); }
    } else {
        let rc = unsafe { virtio_core::serial_dev::virtio_serial_init_pci(&hal, &bars) };
        if rc != 0 { eprintln!("evcore-redox: serial init rc={}", rc); std::process::exit(1); }
        for _ in 0..2000 {
            unsafe { virtio_core::serial_dev::virtio_serial_poll() };
            port = unsafe { virtio_core::serial_dev::virtio_serial_port() };
            if port > 0 { break; }
            std::thread::sleep(std::time::Duration::from_millis(1));
        }
        if port <= 0 { eprintln!("evcore-redox: no serial port"); std::process::exit(1); }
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
        set_display: None,
        gpu_fps: None,
        display_add: None,
        display_remove: None,
        snd_params: None,
        input_rate: None,
    };
    *EVRP_OPS.lock().unwrap() = Some(OpsBox(table));
    unsafe {
        let ops = &EVRP_OPS.lock().unwrap().as_ref().unwrap().0 as *const FileOpsTable;
        serial_rpc::virtio_rpc_init(ops, b"redox\0".as_ptr(), b"fileos-redox-1\0".as_ptr());
    }
    if rpc_evio {
        eprintln!("evcore-redox: EVRP server running on evio-channel");
    } else {
        eprintln!("evcore-redox: EVRP server running on port {}", port);
    }
    let _ = register_native_rng(&devs);
    let mut inputs = register_native_inputs(&devs);
    let mut balloon = register_native_balloon(&devs);
    let snd = register_native_snd(&devs);
    start_snd_scheme(snd);
    let (blk_cfg, net_cfg) = init_extra_devices(&devs, &hal);
    start_schemes(blk_cfg, net_cfg);
    let prod_fd = open_input_producer(!inputs.is_empty());
    let mut balloon_tick = 0u32;
    loop {
        for ip in inputs.iter_mut() { ip.poll_one(); }
        {
            let _g = CORE_LOCK.lock().unwrap_or_else(|e| e.into_inner());
            CUR_PCI.with(|c| c.set(0));
            unsafe {
                if rpc_evio {
                    let _ = virtio_core::evio_channel_dev::evio_channel_poll();
                    let _ = virtio_core::evio_channel_rpc::virtio_rpc_poll_evio();
                } else {
                    virtio_core::serial_dev::virtio_serial_poll();
                    let _ = serial_rpc::virtio_rpc_poll();
                }
            }
        }
        balloon_tick += 1;
        if balloon_tick % 50 == 0 {
            if let Some(ref mut b) = balloon {
                b.poll();
            }
        }
        if let Some(mode) = SHUTDOWN_MODE.lock().unwrap().take() {
            let target = match mode { 1 => "halt", 2 => "reboot", _ => "powerdown" };
            let _ = std::fs::write("/scheme/system/shutdown", target);
        }
        std::thread::sleep(std::time::Duration::from_millis(1));
    }
}
