//! Private RPC server: dispatches decoded [`crate::rpc`] frames to OS-provided operations.
//!
//! The wire protocol is defined in [`crate::rpc`]. This module owns the framing/state machine,
//! the per-operation request/response encoding **and the job table** (pid allocation, captured
//! stdout/stderr, running/exited state, timeout). The per-OS shim supplies only primitives:
//! file operations, a process spawn/poll/kill trio, power and a clock.
//!
//! The server never allocates: all buffers live inside [`RpcServer`], which kernel shims keep in
//! static memory (never on a kernel-thread stack).

use crate::rpc::{self, Decoder, Encoder, Frame};

/// Result of a stat call.
#[derive(Clone, Copy, Debug, Default)]
pub struct Stat {
    pub size: u64,
    pub mode: u32,
    pub mtime_unix: u64,
    pub is_dir: bool,
    pub symlink: bool,
}

/// Result of one non-blocking poll of a spawned process.
#[derive(Clone, Copy, Debug, Default)]
pub struct ProcPoll {
    pub out_len: usize,
    pub err_len: usize,
    pub exited: bool,
    pub code: i32,
    pub signal: i32,
}

/// Status of a running/finished job, as reported to the host.
#[derive(Clone, Copy, Debug, Default)]
pub struct JobStatus {
    pub exited: bool,
    pub code: i32,
    pub signal: i32,
    pub out_truncated: bool,
    pub err_truncated: bool,
    pub out_len: usize,
    pub err_len: usize,
}

/// Maximum number of argv / env entries accepted in one EXEC request.
pub const MAX_EXEC_ARGS: usize = 16;
/// Maximum number of environment entries accepted in one EXEC request.
pub const MAX_EXEC_ENV: usize = 16;
/// Maximum number of concurrent jobs tracked by the server.
pub const MAX_JOBS: usize = 8;
/// Per-job captured output cap (stdout and stderr each).
pub const JOB_OUT_CAP: usize = 32768;

/// Parsed EXEC request. Slices borrow the request frame payload.
pub struct ExecRequest<'a> {
    pub shell: &'a [u8],
    pub argv: [&'a [u8]; MAX_EXEC_ARGS],
    pub argc: usize,
    pub cwd: &'a [u8],
    pub env: [&'a [u8]; MAX_EXEC_ENV],
    pub envc: usize,
    pub timeout_sec: u32,
}

/// OS operations used by the RPC server. Paths are raw bytes (not NUL-terminated).
///
/// Every method returns a non-negative value on success or a negative errno-like value on error
/// (the value is passed through to the host as the `i32 status` field).
pub trait FileOps {
    fn read_file(&self, path: &[u8], offset: u64, buf: &mut [u8]) -> i32;
    fn write_file(&self, path: &[u8], offset: u64, data: &[u8]) -> i32;
    fn stat_file(&self, path: &[u8]) -> Result<Stat, i32>;
    /// Serialise directory entries into `out` as `u32 count` followed by `count` entries of
    /// `u32 len + name`. Returns the number of bytes written, or a negative error.
    fn list_dir(&self, path: &[u8], out: &mut [u8]) -> i32;

    /// Delete a file (or directory when `recursive`). Default: not implemented.
    fn delete_file(&self, _path: &[u8], _recursive: bool) -> i32 {
        -38 // ENOSYS
    }

    /// Spawn a command. Returns the OS pid or a negative error. The shim must keep whatever
    /// per-process resources (pipes, handles) are needed for `proc_poll`/`proc_kill`.
    fn proc_spawn(&self, _req: &ExecRequest<'_>) -> Result<u64, i32> {
        Err(-38)
    }

    /// Non-blocking poll: drain available output into `out`/`err` and report exit status.
    /// `out_len`/`err_len` are the number of bytes written into `out`/`err` by this call.
    fn proc_poll(&self, _pid: u64, _out: &mut [u8], _err: &mut [u8]) -> Result<ProcPoll, i32> {
        Err(-38)
    }

    /// Kill a process (best effort).
    fn proc_kill(&self, _pid: u64) -> i32 {
        -38
    }

    /// Power management: 0 = powerdown, 1 = halt, 2 = reboot.
    fn shutdown(&self, _mode: u8) -> i32 {
        -38
    }

    /// Host-driven display resize (physical width/height). Default: not implemented.
    fn set_display(&self, _width: u32, _height: u32) -> i32 {
        -38
    }

    /// evio extension: fixed GPU refresh rate in fps (0 = driver default). Default: not implemented.
    fn gpu_fps(&self, _fps: u32) -> i32 {
        -38
    }

    /// evio extension: hot-plug a virtual display on `scanout` with the given mode.
    fn display_add(&self, _scanout: u32, _width: u32, _height: u32) -> i32 {
        -38
    }

    /// evio extension: unplug the virtual display on `scanout`.
    fn display_remove(&self, _scanout: u32) -> i32 {
        -38
    }

    /// evio extension: set sound quality (rate_hz, bits per sample, channels).
    fn snd_params(&self, _rate_hz: u32, _bits: u32, _channels: u32) -> i32 {
        -38
    }

    /// evio extension: set the input report rate in reports/second (0 = default).
    fn input_rate(&self, _hz: u32) -> i32 {
        -38
    }

    /// Check the shared secret. Default: accept everything.
    fn auth(&self, _token: &[u8]) -> i32 {
        0
    }

    /// Architecture string reported by INFO.
    fn arch(&self) -> &str {
        "x86_64"
    }

    /// Whether the server runs privileged.
    fn privileged(&self) -> bool {
        true
    }

    /// Ops advertised by INFO.
    fn ops(&self) -> &'static [&'static str] {
        &[
            "ping", "info", "exec", "exec_status", "job", "kill", "file_get", "file_put",
            "file_stat", "file_list", "file_delete", "shutdown", "set_display",
            "gpu_fps", "display_add", "display_remove", "snd_params", "input_rate",
        ]
    }

    /// Monotonic time in microseconds (0 when unavailable; timeouts disabled).
    fn now_us(&self) -> u64 {
        0
    }

    /// Short sleep used while waiting for a job.
    fn delay_us(&self, _us: u32) {}
}

/// Maximum frame size accepted from the host.
pub const MAX_FRAME: usize = 64 * 1024;
/// Maximum response size produced by the server (including the frame header).
///
/// On macOS/PureDarwin the kext is linked into a fixed prelinked slot; the
/// five 64 KiB static RPC buffers would push the kext's BSS past
/// __PRELINK_INFO, so use 48 KiB there (still > MAX_DATA + header).
#[cfg(target_os = "macos")]
pub const MAX_RESPONSE: usize = 48 * 1024;
#[cfg(not(target_os = "macos"))]
pub const MAX_RESPONSE: usize = 64 * 1024;
/// Maximum data payload carried in one FS_READ / FS_LIST / EXEC output response.
pub const MAX_DATA: usize = 32768;

#[derive(Clone, Copy)]
struct Job {
    used: bool,
    pid: u64,
    started_us: u64,
    timeout_sec: u32,
    out_len: usize,
    err_len: usize,
    out_trunc: bool,
    err_trunc: bool,
    exited: bool,
    code: i32,
    signal: i32,
}

impl Job {
    const fn empty() -> Self {
        Self {
            used: false,
            pid: 0,
            started_us: 0,
            timeout_sec: 0,
            out_len: 0,
            err_len: 0,
            out_trunc: false,
            err_trunc: false,
            exited: false,
            code: 0,
            signal: 0,
        }
    }
}

/// Stateful RPC server over a byte stream.
pub struct RpcServer<'a> {
    ops: &'a dyn FileOps,
    os_name: &'a str,
    version: &'a str,
    /// Shared secret required in AUTH (empty = no auth required).
    token: &'a str,
    authed: bool,
    jobs: [Job; MAX_JOBS],
    job_out: [[u8; JOB_OUT_CAP]; MAX_JOBS],
    job_err: [[u8; JOB_OUT_CAP]; MAX_JOBS],
    /// Partial incoming frame accumulator.
    rx: [u8; MAX_FRAME],
    rx_len: usize,
    /// Queued response frames (ring).
    resp: [[u8; MAX_RESPONSE]; RESP_SLOTS],
    resp_lens: [usize; RESP_SLOTS],
    resp_head: usize,
    resp_len: usize,
    /// Scratch buffers (in the struct so kernel-thread stacks stay small).
    scratch_out: [u8; MAX_RESPONSE],
    scratch_payload: [u8; MAX_RESPONSE],
    scratch_data: [u8; MAX_DATA],
    scratch_err: [u8; MAX_DATA],
}

impl<'a> RpcServer<'a> {
    pub fn new(ops: &'a dyn FileOps, os_name: &'a str, version: &'a str) -> Self {
        Self {
            ops,
            os_name,
            version,
            token: "",
            authed: true,
            jobs: [Job::empty(); MAX_JOBS],
            job_out: [[0u8; JOB_OUT_CAP]; MAX_JOBS],
            job_err: [[0u8; JOB_OUT_CAP]; MAX_JOBS],
            rx: [0u8; MAX_FRAME],
            rx_len: 0,
            resp: [[0u8; MAX_RESPONSE]; RESP_SLOTS],
            resp_lens: [0; RESP_SLOTS],
            resp_head: 0,
            resp_len: 0,
            scratch_out: [0u8; MAX_RESPONSE],
            scratch_payload: [0u8; MAX_RESPONSE],
            scratch_data: [0u8; MAX_DATA],
            scratch_err: [0u8; MAX_DATA],
        }
    }

    /// Initialise a server in place at `dst` without constructing it on the stack.
    ///
    /// `RpcServer` is large (over a MiB of buffers), which does not fit on a kernel-thread stack
    /// (FreeBSD default kernel stacks are 16 KiB). Kernel shims store the server in static or DMA
    /// memory and call this from their init path.
    ///
    /// # Safety
    /// `dst` must point to writable, suitably aligned memory for one `RpcServer<'static>` and must
    /// not be used as a server until this returns. `ops`, `os_name`, `version` and `token` must
    /// outlive it.
    pub unsafe fn init_in_place(
        dst: *mut RpcServer<'static>,
        ops: &'static dyn FileOps,
        os_name: &'static str,
        version: &'static str,
        token: &'static str,
    ) {
        core::ptr::write_bytes(dst as *mut u8, 0, core::mem::size_of::<RpcServer<'static>>());
        core::ptr::addr_of_mut!((*dst).ops).write(ops);
        core::ptr::addr_of_mut!((*dst).os_name).write(os_name);
        core::ptr::addr_of_mut!((*dst).version).write(version);
        core::ptr::addr_of_mut!((*dst).token).write(token);
        core::ptr::addr_of_mut!((*dst).authed).write(token.is_empty());
    }

    /// Feed bytes received from the host. Returns the number of bytes consumed from `data`.
    ///
    /// Complete frames are dispatched immediately; their responses are queued internally and can
    /// be retrieved with [`RpcServer::next_response`].
    pub fn feed(&mut self, data: &[u8]) -> usize {
        let mut consumed = 0;
        while consumed < data.len() {
            let space = MAX_FRAME - self.rx_len;
            if space == 0 {
                // Oversized/garbage input: drop the buffer.
                self.rx_len = 0;
            }
            let take = core::cmp::min(space, data.len() - consumed);
            self.rx[self.rx_len..self.rx_len + take].copy_from_slice(&data[consumed..consumed + take]);
            self.rx_len += take;
            consumed += take;
            loop {
                match rpc::decode(&self.rx[..self.rx_len]) {
                    Some((_frame, n)) => {
                        // Dispatch and drop the consumed bytes (shift the remainder down).
                        self.dispatch_and_queue();
                        self.rx.copy_within(n..self.rx_len, 0);
                        self.rx_len -= n;
                    }
                    None => break,
                }
            }
        }
        consumed
    }

    fn dispatch_and_queue(&mut self) {
        let frame = match rpc::decode(&self.rx[..self.rx_len]) {
            Some((frame, _n)) => frame,
            None => return,
        };
        let kind = frame.kind;
        let seq = frame.seq;
        let plen = {
            let RpcServer {
                ops,
                os_name,
                version,
                token,
                authed,
                jobs,
                job_out,
                job_err,
                scratch_payload,
                scratch_data,
                scratch_err,
                ..
            } = self;
            dispatch_inner(
                *ops,
                os_name,
                version,
                token,
                authed,
                jobs,
                job_out,
                job_err,
                frame,
                scratch_payload,
                scratch_data,
                scratch_err,
            )
        };
        let len = match plen {
            Some(plen) => {
                let resp = Frame { kind, seq, payload: &self.scratch_payload[..plen] };
                resp.encode(&mut self.scratch_out).unwrap_or(0)
            }
            None => 0,
        };
        if len == 0 {
            return;
        }
        if self.resp_len < RESP_SLOTS {
            let slot = (self.resp_head + self.resp_len) % RESP_SLOTS;
            let n = core::cmp::min(len, MAX_RESPONSE);
            self.resp[slot][..n].copy_from_slice(&self.scratch_out[..n]);
            self.resp_lens[slot] = n;
            self.resp_len += 1;
        }
    }

    /// Pop the next response frame into `out`. Returns the number of bytes, or 0 if none is
    /// pending.
    pub fn next_response(&mut self, out: &mut [u8]) -> usize {
        if self.resp_len == 0 {
            return 0;
        }
        let slot = self.resp_head % RESP_SLOTS;
        let n = core::cmp::min(self.resp_lens[slot], out.len());
        out[..n].copy_from_slice(&self.resp[slot][..n]);
        self.resp_head += 1;
        self.resp_len -= 1;
        n
    }

    fn find_job(&self, pid: u64) -> Option<usize> {
        self.jobs.iter().position(|j| j.used && j.pid == pid)
    }

}

/// Poll a job slot, appending any new output and updating its exit state.
/// When `wait` is true, blocks (with the shim's delay primitive) until the job exits or its
/// timeout expires. Returns true when the job has exited.
fn poll_job(
    ops: &dyn FileOps,
    jobs: &mut [Job; MAX_JOBS],
    job_out: &mut [[u8; JOB_OUT_CAP]; MAX_JOBS],
    job_err: &mut [[u8; JOB_OUT_CAP]; MAX_JOBS],
    out_buf: &mut [u8; MAX_DATA],
    err_buf: &mut [u8; MAX_DATA],
    idx: usize,
    wait: bool,
) -> bool {
    let pid = jobs[idx].pid;
    loop {
        // Use the server's scratch buffers rather than stack arrays: kernel-thread stacks
        // are small (16 KiB on DragonFly) and this path may block in wait/exec primitives.
        match ops.proc_poll(pid, &mut out_buf[..], &mut err_buf[..]) {
            Ok(p) => {
                let on = core::cmp::min(p.out_len, out_buf.len());
                let j = &mut jobs[idx];
                let room = JOB_OUT_CAP - j.out_len;
                let take = core::cmp::min(on, room);
                if take > 0 {
                    job_out[idx][j.out_len..j.out_len + take].copy_from_slice(&out_buf[..take]);
                    j.out_len += take;
                }
                if on > take {
                    j.out_trunc = true;
                }
                let en = core::cmp::min(p.err_len, err_buf.len());
                let room = JOB_OUT_CAP - j.err_len;
                let take = core::cmp::min(en, room);
                if take > 0 {
                    job_err[idx][j.err_len..j.err_len + take].copy_from_slice(&err_buf[..take]);
                    j.err_len += take;
                }
                if en > take {
                    j.err_trunc = true;
                }
                if p.exited {
                    j.exited = true;
                    j.code = p.code;
                    j.signal = p.signal;
                    return true;
                }
                // Enforce the request timeout when a clock is available.
                if j.timeout_sec > 0 {
                    let now = ops.now_us();
                    if now != 0 && j.started_us != 0
                        && now.saturating_sub(j.started_us) > (j.timeout_sec as u64) * 1_000_000
                    {
                        let _ = ops.proc_kill(pid);
                        j.timeout_sec = 0;
                    }
                }
            }
            Err(_) => {
                let j = &mut jobs[idx];
                j.exited = true;
                j.code = -1;
                return true;
            }
        }
        if !wait {
            return false;
        }
        ops.delay_us(2000);
    }
}

fn job_status(jobs: &[Job; MAX_JOBS], idx: usize) -> JobStatus {
    let j = &jobs[idx];
    JobStatus {
        exited: j.exited,
        code: j.code,
        signal: j.signal,
        out_truncated: j.out_trunc,
        err_truncated: j.err_trunc,
        out_len: j.out_len,
        err_len: j.err_len,
    }
}

#[allow(clippy::too_many_arguments)]
fn dispatch_inner(
    ops: &dyn FileOps,
    os_name: &str,
    version: &str,
    token: &str,
    authed: &mut bool,
    jobs: &mut [Job; MAX_JOBS],
    job_out: &mut [[u8; JOB_OUT_CAP]; MAX_JOBS],
    job_err: &mut [[u8; JOB_OUT_CAP]; MAX_JOBS],
    frame: Frame<'_>,
    payload: &mut [u8; MAX_RESPONSE],
    data: &mut [u8; MAX_DATA],
    errdata: &mut [u8; MAX_DATA],
) -> Option<usize> {
    let mut d = Decoder::new(frame.payload);
    let mut e = Encoder::new(payload);

    if frame.kind == rpc::kind::AUTH {
        let t = d.blob().unwrap_or(b"");
        let ok = if token.is_empty() {
            true
        } else {
            t == token.as_bytes() && ops.auth(t) == 0
        };
        e.i32(if ok { 0 } else { -13 })?;
        if ok {
            *authed = true;
        }
        return Some(e.len());
    }
    if !*authed {
        e.i32(-13)?; // EACCES
        return Some(e.len());
    }

    match frame.kind {
        rpc::kind::PING => Some(0),
        rpc::kind::INFO => {
            e.string(os_name)?;
            e.string(version)?;
            e.string(ops.arch())?;
            e.u8(ops.privileged() as u8)?;
            let list = ops.ops();
            e.u32(list.len() as u32)?;
            for op in list {
                e.string(op)?;
            }
            Some(e.len())
        }
        rpc::kind::FS_READ => {
            let path = d.blob()?;
            let offset = d.u64()?;
            let len = d.u32()? as usize;
            let n = core::cmp::min(len, data.len());
            let rc = ops.read_file(path, offset, &mut data[..n]);
            if rc < 0 {
                e.i32(rc)?;
                e.blob(&[])?;
            } else {
                let got = core::cmp::min(rc as usize, data.len());
                e.i32(0)?;
                e.blob(&data[..got])?;
            }
            Some(e.len())
        }
        rpc::kind::FS_WRITE => {
            let path = d.blob()?;
            let offset = d.u64()?;
            let body = d.blob()?;
            let rc = ops.write_file(path, offset, body);
            if rc < 0 {
                e.i32(rc)?;
                e.u32(0)?;
            } else {
                e.i32(0)?;
                e.u32(rc as u32)?;
            }
            Some(e.len())
        }
        rpc::kind::FS_STAT => {
            let path = d.blob()?;
            match ops.stat_file(path) {
                Ok(st) => {
                    e.i32(0)?;
                    e.u64(st.size)?;
                    e.u32(st.mode)?;
                    e.u64(st.mtime_unix)?;
                    e.u8(st.is_dir as u8)?;
                    e.u8(st.symlink as u8)?;
                }
                Err(rc) => {
                    e.i32(rc)?;
                    e.u64(0)?;
                    e.u32(0)?;
                    e.u64(0)?;
                    e.u8(0)?;
                    e.u8(0)?;
                }
            }
            Some(e.len())
        }
        rpc::kind::FS_LIST => {
            let path = d.blob()?;
            let rc = ops.list_dir(path, data);
            if rc < 0 {
                e.i32(rc)?;
                e.blob(&[])?;
            } else {
                let got = core::cmp::min(rc as usize, data.len());
                e.i32(0)?;
                e.blob(&data[..got])?;
            }
            Some(e.len())
        }
        rpc::kind::FS_DELETE => {
            let path = d.blob()?;
            let recursive = d.u8().unwrap_or(0) != 0;
            let rc = ops.delete_file(path, recursive);
            if rc < 0 {
                e.i32(rc)?;
                e.u8(0)?;
            } else {
                e.i32(0)?;
                e.u8(1)?;
            }
            Some(e.len())
        }
        rpc::kind::SHUTDOWN => {
            let mode = d.u8().unwrap_or(0);
            let rc = ops.shutdown(mode);
            e.i32(rc)?;
            Some(e.len())
        }
        rpc::kind::SET_DISPLAY => {
            let width = d.u32().unwrap_or(0);
            let height = d.u32().unwrap_or(0);
            let rc = ops.set_display(width, height);
            e.i32(rc)?;
            Some(e.len())
        }
        rpc::kind::GPU_FPS => {
            let fps = d.u32().unwrap_or(0);
            let rc = ops.gpu_fps(fps);
            e.i32(rc)?;
            Some(e.len())
        }
        rpc::kind::DISPLAY_ADD => {
            let scanout = d.u32().unwrap_or(0);
            let width = d.u32().unwrap_or(0);
            let height = d.u32().unwrap_or(0);
            let rc = ops.display_add(scanout, width, height);
            e.i32(rc)?;
            Some(e.len())
        }
        rpc::kind::DISPLAY_REMOVE => {
            let scanout = d.u32().unwrap_or(0);
            let rc = ops.display_remove(scanout);
            e.i32(rc)?;
            Some(e.len())
        }
        rpc::kind::SND_PARAMS => {
            let rate = d.u32().unwrap_or(0);
            let bits = d.u32().unwrap_or(0);
            let channels = d.u32().unwrap_or(0);
            let rc = ops.snd_params(rate, bits, channels);
            e.i32(rc)?;
            Some(e.len())
        }
        rpc::kind::INPUT_RATE => {
            let hz = d.u32().unwrap_or(0);
            let rc = ops.input_rate(hz);
            e.i32(rc)?;
            Some(e.len())
        }
        rpc::kind::EXEC => {
            let req = parse_exec(&mut d)?;
            match ops.proc_spawn(&req) {
                Ok(pid) => {
                    let mut slot = None;
                    for i in 0..MAX_JOBS {
                        if !jobs[i].used {
                            slot = Some(i);
                            break;
                        }
                    }
                    if slot.is_none() {
                        for i in 0..MAX_JOBS {
                            if jobs[i].exited {
                                slot = Some(i);
                                break;
                            }
                        }
                    }
                    let Some(idx) = slot else {
                        let _ = ops.proc_kill(pid);
                        e.i32(-12)?;
                        e.u64(0)?;
                        return Some(e.len());
                    };
                    jobs[idx] = Job {
                        used: true,
                        pid,
                        started_us: ops.now_us(),
                        timeout_sec: req.timeout_sec,
                        out_len: 0,
                        err_len: 0,
                        out_trunc: false,
                        err_trunc: false,
                        exited: false,
                        code: 0,
                        signal: 0,
                    };
                    e.i32(0)?;
                    e.u64(pid)?;
                }
                Err(rc) => {
                    e.i32(rc)?;
                    e.u64(0)?;
                }
            }
            Some(e.len())
        }
        rpc::kind::EXEC_STATUS => {
            let pid = d.u64()?;
            let Some(idx) = jobs.iter().position(|j| j.used && j.pid == pid) else {
                encode_job_err(&mut e)?;
                return Some(e.len());
            };
            if !jobs[idx].exited {
                poll_job(ops, jobs, job_out, job_err, data, errdata, idx, false);
            }
            let st = job_status(jobs, idx);
            e.i32(0)?;
            e.u8(st.exited as u8)?;
            e.i32(st.code)?;
            e.i32(st.signal)?;
            e.blob(&job_out[idx][..st.out_len])?;
            e.blob(&job_err[idx][..st.err_len])?;
            e.u8(st.out_truncated as u8)?;
            e.u8(st.err_truncated as u8)?;
            // A finished job is consumed by EXEC_STATUS: release its slot so long-lived
            // appliances do not exhaust the small static job table.
            if st.exited {
                jobs[idx] = Job::empty();
            }
            Some(e.len())
        }
        rpc::kind::JOB => {
            let pid = d.u64()?;
            let wait = d.u8().unwrap_or(0) != 0;
            let Some(idx) = jobs.iter().position(|j| j.used && j.pid == pid) else {
                encode_job_err(&mut e)?;
                return Some(e.len());
            };
            if !jobs[idx].exited {
                poll_job(ops, jobs, job_out, job_err, data, errdata, idx, wait);
            }
            let st = job_status(jobs, idx);
            e.i32(0)?;
            e.string(if st.exited { "exited" } else { "running" })?;
            e.i32(st.code)?;
            e.blob(&job_out[idx][..st.out_len])?;
            e.blob(&job_err[idx][..st.err_len])?;
            e.u8(st.out_truncated as u8)?;
            e.u8(st.err_truncated as u8)?;
            // A finished job is consumed by JOB (the result has been encoded above):
            // release its slot so long-lived appliances do not exhaust the job table.
            if st.exited {
                jobs[idx] = Job::empty();
            }
            Some(e.len())
        }
        rpc::kind::KILL => {
            let pid = d.u64()?;
            let rc = ops.proc_kill(pid);
            // A host-side EXEC timeout sends KILL after abandoning the job. Mark the tracked job
            // as exited (code != 0, signal 9) instead of erasing it: a following JOB/EXEC_STATUS
            // must still report "exited" + non-zero code, and the slot is released when that
            // result is consumed. EXEC can also reuse an exited slot, so repeated timeouts do not
            // exhaust the static job table (the next EXEC would otherwise fail with -ENOMEM / -12).
            if let Some(idx) = jobs.iter().position(|j| j.used && j.pid == pid) {
                if rc == 0 {
                    jobs[idx].exited = true;
                    jobs[idx].code = -1;
                    jobs[idx].signal = 9; // SIGKILL
                }
            }
            e.i32(rc)?;
            Some(e.len())
        }
        _ => None,
    }
}

fn encode_job_err(e: &mut Encoder<'_>) -> Option<()> {
    e.i32(-3)?; // ESRCH
    e.string("")?;
    e.i32(0)?;
    e.blob(&[])?;
    e.blob(&[])?;
    e.u8(0)?;
    e.u8(0)?;
    Some(())
}

fn parse_exec<'a>(d: &mut Decoder<'a>) -> Option<ExecRequest<'a>> {
    let shell = d.blob()?;
    let argc = d.u32()? as usize;
    if argc > MAX_EXEC_ARGS {
        return None;
    }
    let mut argv: [&[u8]; MAX_EXEC_ARGS] = [&[]; MAX_EXEC_ARGS];
    for i in 0..argc {
        argv[i] = d.blob()?;
    }
    let cwd = d.blob()?;
    let envc = d.u32()? as usize;
    if envc > MAX_EXEC_ENV {
        return None;
    }
    let mut env: [&[u8]; MAX_EXEC_ENV] = [&[]; MAX_EXEC_ENV];
    for i in 0..envc {
        env[i] = d.blob()?;
    }
    let timeout_sec = d.u32()?;
    Some(ExecRequest { shell, argv, argc, cwd, env, envc, timeout_sec })
}

const RESP_SLOTS: usize = 8;
