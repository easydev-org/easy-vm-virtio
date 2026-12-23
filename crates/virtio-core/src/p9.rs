//! 9P2000.L wire protocol helpers for virtio-9p (device id 9).
//!
//! Reference: 9P2000.L protocol (plan9port / Linux `net/9p`). Every message is a little-endian
//! frame: `u32 size`, `u8 type`, `u16 tag`, followed by type-specific fields. Strings are
//! `u16 len` + bytes.

/// Frame header size (size, type, tag).
pub const HDR_LEN: usize = 7;
/// Maximum frame size we send/receive.
pub const MAX_MSG: usize = 4096;

pub mod msg {
    pub const RLERROR: u8 = 107;
    pub const TVERSION: u8 = 100;
    pub const RVERSION: u8 = 101;
    pub const TAUTH: u8 = 102;
    pub const RAUTH: u8 = 103;
    pub const TATTACH: u8 = 104;
    pub const RATTACH: u8 = 105;
    pub const TERROR: u8 = 106;
    pub const TFLUSH: u8 = 108;
    pub const RFLUSH: u8 = 109;
    pub const TWALK: u8 = 110;
    pub const RWALK: u8 = 111;
    pub const TOPEN: u8 = 112;
    pub const ROPEN: u8 = 113;
    pub const TCREATE: u8 = 114;
    pub const RCREATE: u8 = 115;
    pub const TREAD: u8 = 116;
    pub const RREAD: u8 = 117;
    pub const TWRITE: u8 = 118;
    pub const RWRITE: u8 = 119;
    pub const TCLUNK: u8 = 120;
    pub const RCLUNK: u8 = 121;
    pub const TREMOVE: u8 = 122;
    pub const RREMOVE: u8 = 123;
    pub const TSTAT: u8 = 124;
    pub const RSTAT: u8 = 125;
    pub const TWSTAT: u8 = 126;
    pub const RWSTAT: u8 = 127;

    // 9P2000.L extensions
    pub const TLOPEN: u8 = 12;
    pub const RLOPEN: u8 = 13;
    pub const TGETATTR: u8 = 24;
    pub const RGETATTR: u8 = 25;
    pub const TREADDIR: u8 = 40;
    pub const RREADDIR: u8 = 41;
    pub const TFSYNC: u8 = 50;
    pub const RFSYNC: u8 = 51;
    pub const TMKDIR: u8 = 72;
    pub const RMKDIR: u8 = 73;
    pub const TUNLINKAT: u8 = 76;
    pub const RUNLINKAT: u8 = 77;
    pub const TSTATFS: u8 = 8;
    pub const RSTATFS: u8 = 9;
}

/// 9P QID (13 bytes).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Qid {
    pub ty: u8,
    pub version: u32,
    pub path: u64,
}

impl Qid {
    pub fn decode(b: &[u8]) -> Option<Self> {
        if b.len() < 13 {
            return None;
        }
        Some(Self {
            ty: b[0],
            version: u32::from_le_bytes([b[1], b[2], b[3], b[4]]),
            path: u64::from_le_bytes([b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12]]),
        })
    }
    pub fn encode(&self, out: &mut [u8]) -> usize {
        out[0] = self.ty;
        out[1..5].copy_from_slice(&self.version.to_le_bytes());
        out[5..13].copy_from_slice(&self.path.to_le_bytes());
        13
    }
}

/// Decoded stat (`Rgetattr` body after the qid).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Attr {
    pub mode: u32,
    pub uid: u32,
    pub gid: u32,
    pub nlink: u64,
    pub rdev: u64,
    pub size: u64,
    pub blksize: u64,
    pub blocks: u64,
    pub atime_sec: u64,
    pub atime_nsec: u64,
    pub mtime_sec: u64,
    pub mtime_nsec: u64,
    pub ctime_sec: u64,
    pub ctime_nsec: u64,
    pub generation: u64,
    pub data_version: u64,
}

/// Little-endian builder over a caller buffer.
pub struct Writer<'a> {
    pub buf: &'a mut [u8],
    pub pos: usize,
}

impl<'a> Writer<'a> {
    pub fn new(buf: &'a mut [u8]) -> Self {
        Self { buf, pos: 0 }
    }
    pub fn u8(&mut self, v: u8) {
        if self.pos < self.buf.len() {
            self.buf[self.pos] = v;
            self.pos += 1;
        }
    }
    pub fn u16(&mut self, v: u16) {
        self.bytes(&v.to_le_bytes());
    }
    pub fn u32(&mut self, v: u32) {
        self.bytes(&v.to_le_bytes());
    }
    pub fn u64(&mut self, v: u64) {
        self.bytes(&v.to_le_bytes());
    }
    pub fn bytes(&mut self, b: &[u8]) {
        if self.pos + b.len() <= self.buf.len() {
            self.buf[self.pos..self.pos + b.len()].copy_from_slice(b);
            self.pos += b.len();
        } else {
            self.pos = self.buf.len();
        }
    }
    pub fn str(&mut self, s: &str) {
        let b = s.as_bytes();
        self.u16(b.len() as u16);
        self.bytes(b);
    }
}

/// Little-endian reader over a received frame.
pub struct Reader<'a> {
    pub buf: &'a [u8],
    pub pos: usize,
}

impl<'a> Reader<'a> {
    pub fn new(buf: &'a [u8]) -> Self {
        Self { buf, pos: 0 }
    }
    pub fn u8(&mut self) -> Option<u8> {
        let v = *self.buf.get(self.pos)?;
        self.pos += 1;
        Some(v)
    }
    pub fn u16(&mut self) -> Option<u16> {
        let b = self.take(2)?;
        Some(u16::from_le_bytes([b[0], b[1]]))
    }
    pub fn u32(&mut self) -> Option<u32> {
        let b = self.take(4)?;
        Some(u32::from_le_bytes([b[0], b[1], b[2], b[3]]))
    }
    pub fn u64(&mut self) -> Option<u64> {
        let b = self.take(8)?;
        Some(u64::from_le_bytes([b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7]]))
    }
    pub fn take(&mut self, n: usize) -> Option<&'a [u8]> {
        let end = self.pos.checked_add(n)?;
        let s = self.buf.get(self.pos..end)?;
        self.pos = end;
        Some(s)
    }
    pub fn str(&mut self) -> Option<&'a str> {
        let n = self.u16()? as usize;
        let b = self.take(n)?;
        core::str::from_utf8(b).ok()
    }
    pub fn qid(&mut self) -> Option<Qid> {
        let b = self.take(13)?;
        Qid::decode(b)
    }
    pub fn attr(&mut self) -> Option<Attr> {
        let _valid = self.u64()?;
        let qid = self.qid()?;
        let _ = qid;
        Some(Attr {
            mode: self.u32()?,
            uid: self.u32()?,
            gid: self.u32()?,
            nlink: self.u64()?,
            rdev: self.u64()?,
            size: self.u64()?,
            blksize: self.u64()?,
            blocks: self.u64()?,
            atime_sec: self.u64()?,
            atime_nsec: self.u64()?,
            mtime_sec: self.u64()?,
            mtime_nsec: self.u64()?,
            ctime_sec: self.u64()?,
            ctime_nsec: self.u64()?,
            generation: self.u64()?,
            data_version: self.u64()?,
        })
    }
}

/// Error from a 9P response (`Rlerror` carries a Linux errno).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct P9Error(pub u32);

pub type P9Result<T> = Result<T, P9Error>;

/// Decode an `Rlerror` frame body (after the 7-byte header) into its errno.
pub fn decode_rlerror(body: &[u8]) -> Option<u32> {
    let mut r = Reader::new(body);
    r.u32()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn writer_reader_roundtrip() {
        let mut buf = [0u8; 64];
        {
            let mut w = Writer::new(&mut buf);
            w.u8(msg::TVERSION);
            w.u16(1);
            w.u32(0xffff_ffff);
            w.str("9P2000.L");
        }
        let mut r = Reader::new(&buf);
        assert_eq!(r.u8(), Some(msg::TVERSION));
        assert_eq!(r.u16(), Some(1));
        assert_eq!(r.u32(), Some(0xffff_ffff));
        assert_eq!(r.str(), Some("9P2000.L"));
    }

    #[test]
    fn qid_roundtrip() {
        let q = Qid { ty: 0x80, version: 7, path: 0x1122_3344_5566_7788 };
        let mut b = [0u8; 13];
        assert_eq!(q.encode(&mut b), 13);
        assert_eq!(Qid::decode(&b), Some(q));
    }
}
