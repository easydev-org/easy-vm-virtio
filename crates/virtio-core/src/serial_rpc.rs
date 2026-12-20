//! C ABI bridge: run the private [`crate::rpc_server::RpcServer`] over the active virtio-serial
//! port. Shims call `virtio_rpc_poll()` in their event loop and provide a [`FileOps`] table via
//! C function pointers.
//!
//! The server is ~740 KiB of static buffers. It lives in `.bss` here and is initialised in place
//! (`RpcServer::init_in_place`) so shims on small kernel stacks never construct it on the stack.

use crate::rpc_server::{FileOps, RpcServer, Stat, MAX_RESPONSE};
use crate::serial_dev;
use core::mem::MaybeUninit;

/// C ABI file operations table.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct FileOpsTable {
    pub ctx: *mut core::ffi::c_void,
    /// Read up to `len` bytes at `offset`; returns bytes read or negative error.
    pub read_file: unsafe extern "C" fn(*mut core::ffi::c_void, *const u8, usize, u64, *mut u8, usize) -> i32,
    /// Write `len` bytes at `offset`; returns bytes written or negative error.
    pub write_file: unsafe extern "C" fn(*mut core::ffi::c_void, *const u8, usize, u64, *const u8, usize) -> i32,
    /// Stat: returns 0 on success and fills `size`/`mode`, or negative error.
    pub stat_file: unsafe extern "C" fn(*mut core::ffi::c_void, *const u8, usize, *mut u64, *mut u32) -> i32,
    /// List a directory: writes `u32 count` + entries (`u32 len` + name) into `out`; returns
    /// bytes written or negative error.
    pub list_dir: unsafe extern "C" fn(*mut core::ffi::c_void, *const u8, usize, *mut u8, usize) -> i32,
}

struct TableOps(&'static FileOpsTable);

impl FileOps for TableOps {
    fn read_file(&self, path: &[u8], offset: u64, buf: &mut [u8]) -> i32 {
        unsafe {
            (self.0.read_file)(self.0.ctx, path.as_ptr(), path.len(), offset, buf.as_mut_ptr(), buf.len())
        }
    }
    fn write_file(&self, path: &[u8], offset: u64, data: &[u8]) -> i32 {
        unsafe {
            (self.0.write_file)(self.0.ctx, path.as_ptr(), path.len(), offset, data.as_ptr(), data.len())
        }
    }
    fn stat_file(&self, path: &[u8]) -> Result<Stat, i32> {
        let mut size = 0u64;
        let mut mode = 0u32;
        let rc = unsafe {
            (self.0.stat_file)(self.0.ctx, path.as_ptr(), path.len(), &mut size, &mut mode)
        };
        if rc < 0 {
            Err(rc)
        } else {
            Ok(Stat { size, mode })
        }
    }
    fn list_dir(&self, path: &[u8], out: &mut [u8]) -> i32 {
        unsafe { (self.0.list_dir)(self.0.ctx, path.as_ptr(), path.len(), out.as_mut_ptr(), out.len()) }
    }
}

static mut OPS: Option<FileOpsTable> = None;
static mut OPS_STATIC: Option<TableOps> = None;
static mut SERVER_MEM: MaybeUninit<RpcServer<'static>> = MaybeUninit::uninit();
static mut SERVER_READY: bool = false;
static mut RX: [u8; MAX_RESPONSE] = [0; MAX_RESPONSE];
static mut TX: [u8; MAX_RESPONSE] = [0; MAX_RESPONSE];

/// C ABI: initialise the RPC server. `os_name` and `version` are NUL-terminated strings.
#[no_mangle]
pub unsafe extern "C" fn virtio_rpc_init(ops: *const FileOpsTable, os_name: *const u8, version: *const u8) -> i32 {
    if ops.is_null() || os_name.is_null() || version.is_null() {
        return -1;
    }
    OPS = Some(*ops);
    let table: &'static FileOpsTable = (*core::ptr::addr_of!(OPS)).as_ref().unwrap();
    OPS_STATIC = Some(TableOps(table));
    let adapter: &'static TableOps = (*core::ptr::addr_of!(OPS_STATIC)).as_ref().unwrap();
    let os = cstr(os_name);
    let ver = cstr(version);
    let dst = core::ptr::addr_of_mut!(SERVER_MEM) as *mut RpcServer<'static>;
    RpcServer::init_in_place(dst, adapter, os, ver);
    SERVER_READY = true;
    0
}

unsafe fn cstr(p: *const u8) -> &'static str {
    let mut n = 0usize;
    while *p.add(n) != 0 && n < 256 {
        n += 1;
    }
    let b = core::slice::from_raw_parts(p, n);
    core::str::from_utf8(b).unwrap_or("unknown")
}

/// C ABI: drain the virtio-serial port, feed the RPC server, and write queued responses back.
/// Returns the number of response frames sent.
#[no_mangle]
pub unsafe extern "C" fn virtio_rpc_poll() -> i32 {
    // This path is entered from the per-OS shim's event loop. On small kernel stacks the caller
    // must provide enough stack (the Rust core keeps its large buffers in .bss, not on the stack).
    if !SERVER_READY {
        return -1;
    }
    let server = &mut *((core::ptr::addr_of_mut!(SERVER_MEM)) as *mut RpcServer<'static>);
    let rx = &mut *core::ptr::addr_of_mut!(RX);
    let tx = &mut *core::ptr::addr_of_mut!(TX);
    let mut sent = 0;
    loop {
        let n = serial_dev::virtio_serial_read(rx.as_mut_ptr(), rx.len());
        if n <= 0 {
            break;
        }
        server.feed(&rx[..n as usize]);
    }
    loop {
        let n = server.next_response(tx);
        if n == 0 {
            break;
        }
        let mut off = 0usize;
        while off < n {
            let w = serial_dev::virtio_serial_write(tx[off..].as_ptr(), n - off);
            if w > 0 {
                off += w as usize;
                continue;
            }
            // Transmit buffer is still in flight: poll until the device has consumed it.
            serial_dev::virtio_serial_poll();
            let mut spins = 0u32;
            while spins < 50_000 {
                let w2 = serial_dev::virtio_serial_write(tx[off..].as_ptr(), n - off);
                if w2 > 0 {
                    off += w2 as usize;
                    break;
                }
                serial_dev::virtio_serial_poll();
                spins += 1;
            }
            if spins >= 50_000 {
                break;
            }
        }
        sent += 1;
    }
    sent
}
