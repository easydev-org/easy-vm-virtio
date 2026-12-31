//! C ABI bridge: run the private [`crate::rpc_server::RpcServer`] over the active virtio-serial
//! port. Shims call `virtio_rpc_poll()` in their event loop and provide an operations table via
//! C function pointers.
//!
//! The server (including the job table and output buffers) is over a MiB of static buffers. It
//! lives in `.bss` here and is initialised in place (`RpcServer::init_in_place`) so shims on
//! small kernel stacks never construct it on the stack.

use crate::rpc_server::{
    ExecRequest, FileOps, ProcPoll, RpcServer, Stat, MAX_DATA, MAX_EXEC_ARGS, MAX_EXEC_ENV, MAX_RESPONSE,
};
use crate::serial_dev;
use core::mem::MaybeUninit;

/// C ABI (ptr, len) string slice.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct EvrpStr {
    pub p: *const u8,
    pub len: usize,
}

/// C ABI operations table. The first four file callbacks are mandatory; the rest may be NULL
/// (operations then return -ENOSYS). Function pointers are stored as `Option` so NULL is safe.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct FileOpsTable {
    pub ctx: *mut core::ffi::c_void,
    /// Read up to `len` bytes at `offset`; returns bytes read or negative error.
    pub read_file: unsafe extern "C" fn(*mut core::ffi::c_void, *const u8, usize, u64, *mut u8, usize) -> i32,
    /// Write `len` bytes at `offset`; returns bytes written or negative error.
    pub write_file: unsafe extern "C" fn(*mut core::ffi::c_void, *const u8, usize, u64, *const u8, usize) -> i32,
    /// Stat: returns 0 on success and fills `size`/`mode`/`mtime`/`is_dir`/`symlink`.
    pub stat_file: unsafe extern "C" fn(
        *mut core::ffi::c_void,
        *const u8,
        usize,
        *mut u64,
        *mut u32,
        *mut u64,
        *mut u8,
        *mut u8,
    ) -> i32,
    /// List a directory: writes `u32 count` + entries (`u32 len` + name) into `out`; returns
    /// bytes written or negative error.
    pub list_dir: unsafe extern "C" fn(*mut core::ffi::c_void, *const u8, usize, *mut u8, usize) -> i32,
    /// Delete a file or directory (recursive when `recursive != 0`).
    pub delete_file: Option<unsafe extern "C" fn(*mut core::ffi::c_void, *const u8, usize, u8) -> i32>,
    /// Spawn a command; on success stores the OS pid and returns 0.
    pub proc_spawn: Option<
        unsafe extern "C" fn(
            *mut core::ffi::c_void,
            *const u8,
            usize,
            *const EvrpStr,
            usize,
            *const u8,
            usize,
            *const EvrpStr,
            usize,
            u32,
            *mut u64,
        ) -> i32,
    >,
    /// Non-blocking poll: writes available output into `out`/`err`, sets `outlen`/`errlen`,
    /// `exited`, `code`, `signal`. Returns 0 on success or a negative error (unknown pid).
    pub proc_poll: Option<
        unsafe extern "C" fn(
            *mut core::ffi::c_void,
            u64,
            *mut u8,
            usize,
            *mut usize,
            *mut u8,
            usize,
            *mut usize,
            *mut u8,
            *mut i32,
            *mut i32,
        ) -> i32,
    >,
    /// Kill a process.
    pub proc_kill: Option<unsafe extern "C" fn(*mut core::ffi::c_void, u64) -> i32>,
    /// Power management (0 powerdown, 1 halt, 2 reboot).
    pub shutdown: Option<unsafe extern "C" fn(*mut core::ffi::c_void, u8) -> i32>,
    /// Change the guest display resolution (host-driven; used on macOS IOFramebuffer).
    pub set_display: Option<unsafe extern "C" fn(*mut core::ffi::c_void, u32, u32) -> i32>,
    /// evio extension: fixed GPU refresh rate in fps (0 = default).
    pub gpu_fps: Option<unsafe extern "C" fn(*mut core::ffi::c_void, u32) -> i32>,
    /// evio extension: hot-plug a virtual display (scanout, width, height).
    pub display_add: Option<unsafe extern "C" fn(*mut core::ffi::c_void, u32, u32, u32) -> i32>,
    /// evio extension: unplug a virtual display (scanout).
    pub display_remove: Option<unsafe extern "C" fn(*mut core::ffi::c_void, u32) -> i32>,
    /// evio extension: sound quality (rate_hz, bits, channels).
    pub snd_params: Option<unsafe extern "C" fn(*mut core::ffi::c_void, u32, u32, u32) -> i32>,
    /// evio extension: input report rate in Hz.
    pub input_rate: Option<unsafe extern "C" fn(*mut core::ffi::c_void, u32) -> i32>,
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
        let mut mtime = 0u64;
        let mut is_dir = 0u8;
        let mut symlink = 0u8;
        let rc = unsafe {
            (self.0.stat_file)(
                self.0.ctx,
                path.as_ptr(),
                path.len(),
                &mut size,
                &mut mode,
                &mut mtime,
                &mut is_dir,
                &mut symlink,
            )
        };
        if rc < 0 {
            Err(rc)
        } else {
            Ok(Stat { size, mode, mtime_unix: mtime, is_dir: is_dir != 0, symlink: symlink != 0 })
        }
    }
    fn list_dir(&self, path: &[u8], out: &mut [u8]) -> i32 {
        unsafe { (self.0.list_dir)(self.0.ctx, path.as_ptr(), path.len(), out.as_mut_ptr(), out.len()) }
    }
    fn delete_file(&self, path: &[u8], recursive: bool) -> i32 {
        match self.0.delete_file {
            Some(f) => unsafe { f(self.0.ctx, path.as_ptr(), path.len(), recursive as u8) },
            None => -38,
        }
    }
    fn proc_spawn(&self, req: &ExecRequest<'_>) -> Result<u64, i32> {
        let Some(f) = self.0.proc_spawn else { return Err(-38) };
        let mut argv = [EvrpStr { p: core::ptr::null(), len: 0 }; MAX_EXEC_ARGS];
        for i in 0..req.argc {
            argv[i] = EvrpStr { p: req.argv[i].as_ptr(), len: req.argv[i].len() };
        }
        let mut env = [EvrpStr { p: core::ptr::null(), len: 0 }; MAX_EXEC_ENV];
        for i in 0..req.envc {
            env[i] = EvrpStr { p: req.env[i].as_ptr(), len: req.env[i].len() };
        }
        let mut pid = 0u64;
        let rc = unsafe {
            f(
                self.0.ctx,
                req.shell.as_ptr(),
                req.shell.len(),
                argv.as_ptr(),
                req.argc,
                req.cwd.as_ptr(),
                req.cwd.len(),
                env.as_ptr(),
                req.envc,
                req.timeout_sec,
                &mut pid,
            )
        };
        if rc < 0 {
            Err(rc)
        } else {
            Ok(pid)
        }
    }
    fn proc_poll(&self, pid: u64, out: &mut [u8], err: &mut [u8]) -> Result<ProcPoll, i32> {
        let Some(f) = self.0.proc_poll else { return Err(-38) };
        let mut outlen = 0usize;
        let mut errlen = 0usize;
        let mut exited = 0u8;
        let mut code = 0i32;
        let mut signal = 0i32;
        let outcap = core::cmp::min(out.len(), MAX_DATA);
        let errcap = core::cmp::min(err.len(), MAX_DATA);
        let rc = unsafe {
            f(
                self.0.ctx,
                pid,
                out.as_mut_ptr(),
                outcap,
                &mut outlen,
                err.as_mut_ptr(),
                errcap,
                &mut errlen,
                &mut exited,
                &mut code,
                &mut signal,
            )
        };
        if rc < 0 {
            Err(rc)
        } else {
            Ok(ProcPoll {
                out_len: core::cmp::min(outlen, outcap),
                err_len: core::cmp::min(errlen, errcap),
                exited: exited != 0,
                code,
                signal,
            })
        }
    }
    fn proc_kill(&self, pid: u64) -> i32 {
        match self.0.proc_kill {
            Some(f) => unsafe { f(self.0.ctx, pid) },
            None => -38,
        }
    }
    fn shutdown(&self, mode: u8) -> i32 {
        match self.0.shutdown {
            Some(f) => unsafe { f(self.0.ctx, mode) },
            None => -38,
        }
    }
    fn set_display(&self, width: u32, height: u32) -> i32 {
        match self.0.set_display {
            Some(f) => unsafe { f(self.0.ctx, width, height) },
            None => -38,
        }
    }
    fn gpu_fps(&self, fps: u32) -> i32 {
        match self.0.gpu_fps {
            Some(f) => unsafe { f(self.0.ctx, fps) },
            None => -38,
        }
    }
    fn display_add(&self, scanout: u32, width: u32, height: u32) -> i32 {
        match self.0.display_add {
            Some(f) => unsafe { f(self.0.ctx, scanout, width, height) },
            None => -38,
        }
    }
    fn display_remove(&self, scanout: u32) -> i32 {
        match self.0.display_remove {
            Some(f) => unsafe { f(self.0.ctx, scanout) },
            None => -38,
        }
    }
    fn snd_params(&self, rate_hz: u32, bits: u32, channels: u32) -> i32 {
        match self.0.snd_params {
            Some(f) => unsafe { f(self.0.ctx, rate_hz, bits, channels) },
            None => -38,
        }
    }
    fn input_rate(&self, hz: u32) -> i32 {
        match self.0.input_rate {
            Some(f) => unsafe { f(self.0.ctx, hz) },
            None => -38,
        }
    }
}

static mut OPS: Option<FileOpsTable> = None;
static mut OPS_STATIC: Option<TableOps> = None;
static mut SERVER_MEM: MaybeUninit<RpcServer<'static>> = MaybeUninit::uninit();
static mut SERVER_READY: bool = false;
static mut TOKEN: [u8; 256] = [0; 256];
static mut TOKEN_LEN: usize = 0;
static mut RX: [u8; MAX_RESPONSE] = [0; MAX_RESPONSE];
static mut TX: [u8; MAX_RESPONSE] = [0; MAX_RESPONSE];
static mut PEND: [u8; MAX_RESPONSE] = [0; MAX_RESPONSE];
static mut PEND_LEN: usize = 0;
static mut PEND_OFF: usize = 0;

/// C ABI: set the shared secret required by AUTH (NUL-terminated; empty disables auth).
#[no_mangle]
pub unsafe extern "C" fn virtio_rpc_set_token(token: *const u8) {
    if token.is_null() {
        TOKEN_LEN = 0;
        return;
    }
    let mut n = 0usize;
    while *token.add(n) != 0 && n < 255 {
        n += 1;
    }
    core::ptr::copy_nonoverlapping(token, core::ptr::addr_of_mut!(TOKEN) as *mut u8, n);
    TOKEN_LEN = n;
}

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
    let tok_bytes = core::slice::from_raw_parts(core::ptr::addr_of!(TOKEN) as *const u8, TOKEN_LEN);
    let tok = core::str::from_utf8(tok_bytes).unwrap_or("");
    let dst = core::ptr::addr_of_mut!(SERVER_MEM) as *mut RpcServer<'static>;
    RpcServer::init_in_place(dst, adapter, os, ver, tok);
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

/// Internal: true once the shared RPC server is initialised.
pub(crate) unsafe fn rpc_server_ready() -> bool {
    SERVER_READY
}

/// Internal: feed bytes into the shared RPC server.
pub(crate) unsafe fn rpc_feed(data: &[u8]) {
    let server = &mut *((core::ptr::addr_of_mut!(SERVER_MEM)) as *mut RpcServer<'static>);
    server.feed(data);
}

/// Internal: pop the next response frame from the shared RPC server into `out`.
pub(crate) unsafe fn rpc_next_response(out: &mut [u8]) -> usize {
    let server = &mut *((core::ptr::addr_of_mut!(SERVER_MEM)) as *mut RpcServer<'static>);
    server.next_response(out)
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
    let pend = &mut *core::ptr::addr_of_mut!(PEND);
    let pend_len = &mut *core::ptr::addr_of_mut!(PEND_LEN);
    let pend_off = &mut *core::ptr::addr_of_mut!(PEND_OFF);
    loop {
        if *pend_len == 0 {
            let n = server.next_response(tx);
            if n == 0 {
                break;
            }
            pend[..n].copy_from_slice(&tx[..n]);
            *pend_len = n;
            *pend_off = 0;
        }
        // The port TX buffer is 4096 bytes: split larger responses across writes (the port
        // is a byte stream, so the host reassembles the EVRP frame).  A chunk that cannot be
        // queued because the previous descriptor is still in flight stays pending and is
        // retried by the next poll instead of being dropped.
        let chunk = core::cmp::min(*pend_len - *pend_off, 4096);
        let w = serial_dev::virtio_serial_write(pend[*pend_off..].as_ptr(), chunk);
        if w > 0 {
            *pend_off += w as usize;
            if *pend_off >= *pend_len {
                *pend_len = 0;
                *pend_off = 0;
                sent += 1;
            }
            continue;
        }
        serial_dev::virtio_serial_poll();
        let w2 = serial_dev::virtio_serial_write(pend[*pend_off..].as_ptr(), chunk);
        if w2 > 0 {
            *pend_off += w2 as usize;
            if *pend_off >= *pend_len {
                *pend_len = 0;
                *pend_off = 0;
                sent += 1;
            }
            continue;
        }
        // Device still owns the previous TX buffer: return and retry on the next poll.
        break;
    }
    sent
}
