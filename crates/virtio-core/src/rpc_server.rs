//! Private RPC server: dispatches decoded [`crate::rpc`] frames to OS-provided file operations.
//!
//! The wire protocol is defined in [`crate::rpc`]. This module owns the framing/state machine and
//! the per-operation request/response encoding; the per-OS shim only supplies a small
//! [`FileOps`] table (read/write/stat/list). The server never allocates: all buffers are provided
//! by the caller.

use crate::rpc::{self, Decoder, Encoder, Frame};

/// Result of a stat call.
#[derive(Clone, Copy, Debug, Default)]
pub struct Stat {
    pub size: u64,
    pub mode: u32,
}

/// OS file operations used by the RPC server. Paths are raw bytes (not NUL-terminated).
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
}

/// Maximum frame size accepted from the host.
pub const MAX_FRAME: usize = 64 * 1024;
/// Maximum response size produced by the server (including the frame header).
pub const MAX_RESPONSE: usize = 64 * 1024;

/// Stateful RPC server over a byte stream.
pub struct RpcServer<'a> {
    ops: &'a dyn FileOps,
    os_name: &'a str,
    version: &'a str,
    /// Partial incoming frame accumulator.
    rx: [u8; MAX_FRAME],
    rx_len: usize,
    /// Queued response frames (ring).
    resp: [[u8; MAX_RESPONSE]; RESP_SLOTS],
    resp_lens: [usize; RESP_SLOTS],
    resp_head: usize,
    resp_len: usize,
}

impl<'a> RpcServer<'a> {
    pub fn new(ops: &'a dyn FileOps, os_name: &'a str, version: &'a str) -> Self {
        Self {
            ops,
            os_name,
            version,
            rx: [0u8; MAX_FRAME],
            rx_len: 0,
            resp: [[0u8; MAX_RESPONSE]; RESP_SLOTS],
            resp_lens: [0; RESP_SLOTS],
            resp_head: 0,
            resp_len: 0,
        }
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
        // Decode the frame at the front of `rx`; dispatch writes the response into `pending`.
        if let Some((frame, _n)) = rpc::decode(&self.rx[..self.rx_len]) {
            let mut out = [0u8; MAX_RESPONSE];
            let len = self.handle(frame, &mut out);
            if len > 0 {
                self.queue_response(&out[..len]);
            }
        }
    }

    fn handle(&self, frame: Frame<'_>, out: &mut [u8]) -> usize {
        let mut payload = [0u8; MAX_RESPONSE];
        let plen = self.dispatch_payload(frame, &mut payload);
        let plen = match plen {
            Some(n) => n,
            None => return 0,
        };
        let resp = Frame { kind: frame.kind, seq: frame.seq, payload: &payload[..plen] };
        resp.encode(out).unwrap_or(0)
    }

    /// Returns `Some(payload_len)` or `None` to drop the frame.
    fn dispatch_payload(&self, frame: Frame<'_>, payload: &mut [u8]) -> Option<usize> {
        let mut d = Decoder::new(frame.payload);
        let mut e = Encoder::new(payload);
        match frame.kind {
            rpc::kind::PING => Some(0),
            rpc::kind::INFO => {
                e.string(self.os_name)?;
                e.string(self.version)?;
                Some(e.len())
            }
            rpc::kind::FS_READ => {
                let path = d.blob()?;
                let offset = d.u64()?;
                let len = d.u32()? as usize;
                let mut data = [0u8; 32768];
                let n = core::cmp::min(len, data.len());
                let rc = self.ops.read_file(path, offset, &mut data[..n]);
                if rc < 0 {
                    e.i32(rc)?;
                    e.blob(&[])?;
                } else {
                    e.i32(0)?;
                    e.blob(&data[..rc as usize])?;
                }
                Some(e.len())
            }
            rpc::kind::FS_WRITE => {
                let path = d.blob()?;
                let offset = d.u64()?;
                let data = d.blob()?;
                let rc = self.ops.write_file(path, offset, data);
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
                match self.ops.stat_file(path) {
                    Ok(st) => {
                        e.i32(0)?;
                        e.u64(st.size)?;
                        e.u32(st.mode)?;
                    }
                    Err(rc) => {
                        e.i32(rc)?;
                        e.u64(0)?;
                        e.u32(0)?;
                    }
                }
                Some(e.len())
            }
            rpc::kind::FS_LIST => {
                let path = d.blob()?;
                let mut buf = [0u8; 32768];
                let rc = self.ops.list_dir(path, &mut buf);
                if rc < 0 {
                    e.i32(rc)?;
                    e.blob(&[])?;
                } else {
                    e.i32(0)?;
                    e.blob(&buf[..rc as usize])?;
                }
                Some(e.len())
            }
            rpc::kind::SHUTDOWN => {
                let _mode = d.u8();
                e.i32(0)?;
                Some(e.len())
            }
            _ => None,
        }
    }

    // Responses are stored in a small ring so `feed` can return without allocating.
    fn queue_response(&mut self, data: &[u8]) {
        let slot = self.resp_head + self.resp_len;
        if self.resp_len < RESP_SLOTS {
            let n = core::cmp::min(data.len(), MAX_RESPONSE);
            self.resp[slot % RESP_SLOTS][..n].copy_from_slice(&data[..n]);
            self.resp_lens[slot % RESP_SLOTS] = n;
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
}

const RESP_SLOTS: usize = 8;
