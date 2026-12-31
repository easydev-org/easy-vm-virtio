//! Private "extra" host↔guest RPC protocol (not part of the virtio spec).
//!
//! This is the agent-replacement candidate: a compact binary frame protocol that can run over
//! any byte stream (virtio-serial port or virtio-vsock). The core only encodes/decodes frames
//! and payloads; the per-OS shim maps the operations onto its own kernel APIs.
//!
//! Wire format (all little-endian):
//!
//! ```text
//! +--------+---------+------+-----+---------+---------+
//! | magic  | version | kind | seq | len     | payload |
//! | "EVRP" | u8      | u8   | u32 | u32     | len B   |
//! +--------+---------+------+-----+---------+---------+
//! ```
//!
//! Payload encodings (length-prefixed fields: `u32 len` + bytes):
//! - `PING` request: empty; reply: empty.
//! - `INFO` request: empty; reply: `u32 len + os_name`, `u32 len + version`.
//! - `FS_READ` request: `u32 path_len + path`, `u64 offset`, `u32 len`;
//!   reply: `i32 status`, `u32 data_len + data`.
//! - `FS_WRITE` request: `u32 path_len + path`, `u64 offset`, `u32 data_len + data`;
//!   reply: `i32 status`, `u32 written`.
//! - `FS_STAT` request: `u32 path_len + path`; reply: `i32 status`, `u64 size`, `u32 mode`.
//! - `FS_LIST` request: `u32 path_len + path`; reply: `i32 status`, `u32 n`, `n * (u32 len + name)`.
//! - `SHUTDOWN` request: `u8 mode`; reply: `i32 status`.
//! - `FS_DELETE` request: `u32 path_len + path`, `u8 recursive`; reply: `i32 status`, `u8 removed`.
//! - `EXEC` request: `blob shell`, `u32 argc`, `argc * blob argv`, `blob cwd`,
//!   `u32 envc`, `envc * blob env`, `u32 timeout_sec`; reply: `i32 status`, `u64 pid`.
//! - `SET_DISPLAY` request: `u32 width`, `u32 height`; reply: `i32 status`.
//! - `EXEC_STATUS` request: `u64 pid`; reply: `i32 status`, `u8 exited`, `i32 exitcode`,
//!   `i32 signal`, `blob stdout`, `blob stderr`, `u8 out_truncated`, `u8 err_truncated`.
//! - `JOB` request: `u64 pid`, `u8 wait`; reply: `i32 status`, `blob state` ("running"|"exited"),
//!   `i32 code`, `blob stdout`, `blob stderr`, `u8 out_truncated`, `u8 err_truncated`.
//! - `KILL` request: `u64 pid`; reply: `i32 status`.
//! - `AUTH` request: `blob token`; reply: `i32 status`.
//! - `INFO` reply also appends `blob arch`, `u8 privileged`, `u32 nops`, `nops * blob op`.
//! - `FS_STAT` reply also appends `u64 mtime_unix`, `u8 is_dir`, `u8 symlink`.

pub const MAGIC: [u8; 4] = *b"EVRP";
pub const VERSION: u8 = 1;
pub const HEADER_LEN: usize = 4 + 1 + 1 + 4 + 4;

pub mod kind {
    pub const PING: u8 = 1;
    pub const INFO: u8 = 2;
    pub const FS_READ: u8 = 3;
    pub const FS_WRITE: u8 = 4;
    pub const FS_STAT: u8 = 5;
    pub const FS_LIST: u8 = 6;
    pub const SHUTDOWN: u8 = 7;
    pub const FS_DELETE: u8 = 8;
    pub const EXEC: u8 = 9;
    pub const EXEC_STATUS: u8 = 10;
    pub const JOB: u8 = 11;
    pub const KILL: u8 = 12;
    pub const AUTH: u8 = 13;
    pub const SET_DISPLAY: u8 = 14;
    /// evio extension: fixed GPU refresh rate (u32 fps; 0 = default/auto) -> i32 status.
    pub const GPU_FPS: u8 = 15;
    /// evio extension: hot-plug a virtual display (u32 scanout, u32 width, u32 height) -> i32.
    pub const DISPLAY_ADD: u8 = 16;
    /// evio extension: unplug a virtual display (u32 scanout) -> i32.
    pub const DISPLAY_REMOVE: u8 = 17;
    /// evio extension: sound quality (u32 rate_hz, u32 bits, u32 channels) -> i32.
    pub const SND_PARAMS: u8 = 18;
    /// evio extension: input report rate (u32 hz) -> i32.
    pub const INPUT_RATE: u8 = 19;
}

/// Shutdown modes (same values as the hypervisor agent protocol).
pub mod shutdown_mode {
    pub const POWERDOWN: u8 = 0;
    pub const HALT: u8 = 1;
    pub const REBOOT: u8 = 2;
}

/// A decoded frame borrowing its payload.
#[derive(Clone, Copy, Debug)]
pub struct Frame<'a> {
    pub kind: u8,
    pub seq: u32,
    pub payload: &'a [u8],
}

impl<'a> Frame<'a> {
    pub fn encode(&self, out: &mut [u8]) -> Option<usize> {
        let need = HEADER_LEN + self.payload.len();
        if out.len() < need {
            return None;
        }
        out[0..4].copy_from_slice(&MAGIC);
        out[4] = VERSION;
        out[5] = self.kind;
        out[6..10].copy_from_slice(&self.seq.to_le_bytes());
        out[10..14].copy_from_slice(&(self.payload.len() as u32).to_le_bytes());
        out[HEADER_LEN..need].copy_from_slice(self.payload);
        Some(need)
    }
}

/// Decode one frame from `input`. Returns `(frame, bytes_consumed)` or `None` if incomplete/invalid.
pub fn decode(input: &[u8]) -> Option<(Frame<'_>, usize)> {
    if input.len() < HEADER_LEN || input[0..4] != MAGIC || input[4] != VERSION {
        return None;
    }
    let kind = input[5];
    let seq = u32::from_le_bytes([input[6], input[7], input[8], input[9]]);
    let len = u32::from_le_bytes([input[10], input[11], input[12], input[13]]) as usize;
    let total = HEADER_LEN.checked_add(len)?;
    if input.len() < total {
        return None;
    }
    Some((Frame { kind, seq, payload: &input[HEADER_LEN..total] }, total))
}

/// Small cursor-based encoder for payload fields.
pub struct Encoder<'a> {
    buf: &'a mut [u8],
    pos: usize,
}

impl<'a> Encoder<'a> {
    pub fn new(buf: &'a mut [u8]) -> Self {
        Self { buf, pos: 0 }
    }
    pub fn len(&self) -> usize {
        self.pos
    }
    pub fn is_empty(&self) -> bool {
        self.pos == 0
    }
    pub fn u8(&mut self, v: u8) -> Option<()> {
        self.bytes(&[v])
    }
    pub fn u32(&mut self, v: u32) -> Option<()> {
        self.bytes(&v.to_le_bytes())
    }
    pub fn i32(&mut self, v: i32) -> Option<()> {
        self.bytes(&v.to_le_bytes())
    }
    pub fn u64(&mut self, v: u64) -> Option<()> {
        self.bytes(&v.to_le_bytes())
    }
    pub fn bytes(&mut self, b: &[u8]) -> Option<()> {
        let end = self.pos.checked_add(b.len())?;
        if end > self.buf.len() {
            return None;
        }
        self.buf[self.pos..end].copy_from_slice(b);
        self.pos = end;
        Some(())
    }
    pub fn blob(&mut self, b: &[u8]) -> Option<()> {
        self.u32(b.len() as u32)?;
        self.bytes(b)
    }
    pub fn string(&mut self, s: &str) -> Option<()> {
        self.blob(s.as_bytes())
    }
}

/// Small cursor-based decoder for payload fields.
pub struct Decoder<'a> {
    buf: &'a [u8],
    pos: usize,
}

impl<'a> Decoder<'a> {
    pub fn new(buf: &'a [u8]) -> Self {
        Self { buf, pos: 0 }
    }
    pub fn remaining(&self) -> usize {
        self.buf.len() - self.pos
    }
    pub fn u8(&mut self) -> Option<u8> {
        let b = self.bytes(1)?;
        Some(b[0])
    }
    pub fn u32(&mut self) -> Option<u32> {
        let b = self.bytes(4)?;
        Some(u32::from_le_bytes([b[0], b[1], b[2], b[3]]))
    }
    pub fn i32(&mut self) -> Option<i32> {
        let b = self.bytes(4)?;
        Some(i32::from_le_bytes([b[0], b[1], b[2], b[3]]))
    }
    pub fn u64(&mut self) -> Option<u64> {
        let b = self.bytes(8)?;
        Some(u64::from_le_bytes([b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]]))
    }
    pub fn bytes(&mut self, n: usize) -> Option<&'a [u8]> {
        let end = self.pos.checked_add(n)?;
        if end > self.buf.len() {
            return None;
        }
        let s = &self.buf[self.pos..end];
        self.pos = end;
        Some(s)
    }
    pub fn blob(&mut self) -> Option<&'a [u8]> {
        let n = self.u32()? as usize;
        self.bytes(n)
    }
    pub fn string(&mut self) -> Option<&'a str> {
        core::str::from_utf8(self.blob()?).ok()
    }
}
