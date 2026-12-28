//! evio-shmem wire protocol (private easy-virtio device, device type 43 / PCI `1af4:106b`).
//!
//! The device exposes a shared-memory window (base/size in config space) and a doorbell queue.
//! Guest submits 24-byte `ShmemMsg` descriptors on queue 0; the host records/acts on them. The
//! data layout inside the window is defined by the upper-layer protocol.

pub const MSG_LEN: usize = 24;

pub const OP_NOTIFY: u32 = 1;
pub const OP_ACK: u32 = 2;
pub const OP_SYNC: u32 = 3;

#[derive(Clone, Copy, Default, Debug, PartialEq, Eq)]
pub struct ShmemMsg {
    pub op: u32,
    pub flags: u32,
    pub offset: u64,
    pub len: u64,
}

impl ShmemMsg {
    pub fn encode(&self) -> [u8; MSG_LEN] {
        let mut b = [0u8; MSG_LEN];
        b[0..4].copy_from_slice(&self.op.to_le_bytes());
        b[4..8].copy_from_slice(&self.flags.to_le_bytes());
        b[8..16].copy_from_slice(&self.offset.to_le_bytes());
        b[16..24].copy_from_slice(&self.len.to_le_bytes());
        b
    }

    pub fn decode(b: &[u8]) -> Option<Self> {
        if b.len() < MSG_LEN {
            return None;
        }
        let u32_at = |o: usize| u32::from_le_bytes([b[o], b[o + 1], b[o + 2], b[o + 3]]);
        let u64_at = |o: usize| {
            u64::from_le_bytes([b[o], b[o + 1], b[o + 2], b[o + 3], b[o + 4], b[o + 5], b[o + 6], b[o + 7]])
        };
        Some(ShmemMsg {
            op: u32_at(0),
            flags: u32_at(4),
            offset: u64_at(8),
            len: u64_at(16),
        })
    }
}

// ---- Upper-layer window protocol (evio-shmem v1, frozen 2026-12-27) ------------------------
//
// The shared window starts with a 128-byte header, followed by two descriptor rings (guest->host
// and host->guest) and a data area. All multi-byte fields are little-endian. The protocol is
// independent of the transport: the same bytes are read/written by the host (easy-hypervisor)
// and the guest shim (virtio-core / evio_shmem_abi.h).

pub const WIN_MAGIC: u32 = 0x314D_5345; // "ESM1" little-endian
pub const WIN_VERSION: u32 = 1;
pub const HDR_LEN: usize = 128;
pub const DESC_LEN: usize = 64;

/// Header flags.
pub const WIN_F_HOST_READY: u32 = 1 << 0;
pub const WIN_F_GUEST_READY: u32 = 1 << 1;
pub const WIN_F_FILE_BACKED: u32 = 1 << 2;

/// Descriptor flags.
pub const DESC_F_HOST_OWNED: u32 = 1 << 0;
pub const DESC_F_DONE: u32 = 1 << 1;
pub const DESC_F_READONLY: u32 = 1 << 2;
pub const DESC_F_ZEROCOPY: u32 = 1 << 3;

/// Descriptor payload kinds.
pub const KIND_CONTROL: u32 = 0;
pub const KIND_FILE: u32 = 1;
pub const KIND_GPU_FB: u32 = 2;
pub const KIND_EVRP: u32 = 3;
pub const KIND_NET: u32 = 4;

/// Protocol status codes (negative errno values).
pub const E_OK: i32 = 0;
pub const E_INVAL: i32 = -22;
pub const E_NOSYS: i32 = -38;
pub const E_IO: i32 = -5;
pub const E_NOMEM: i32 = -12;
pub const E_BUSY: i32 = -16;
pub const E_NOSPC: i32 = -28;
pub const E_NOENT: i32 = -2;

/// Fixed-size window header at offset 0.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct WindowHeader {
    pub magic: u32,
    pub version: u32,
    pub flags: u32,
    pub hdr_size: u32,
    pub window_size: u64,
    pub data_off: u64,
    pub data_len: u64,
    pub g2h_ring_off: u64,
    pub h2g_ring_off: u64,
    pub ring_entries: u32,
    pub desc_size: u32,
    pub g2h_head: u32,
    pub g2h_tail: u32,
    pub h2g_head: u32,
    pub h2g_tail: u32,
    pub g2h_credit: u32,
    pub h2g_credit: u32,
    pub max_chunk: u32,
    pub generation: u32,
    pub reserved: [u8; 32],
}

impl WindowHeader {
    /// Layout for a `window_size`-byte window with `ring_entries` descriptors per ring.
    /// Returns `None` if the window is too small for the requested rings.
    pub fn new_layout(window_size: u64, ring_entries: u32, max_chunk: u32, file_backed: bool) -> Option<Self> {
        let ring_bytes = (ring_entries as u64).checked_mul(DESC_LEN as u64)?;
        let data_off = (HDR_LEN as u64)
            .checked_add(ring_bytes.checked_mul(2)?)?
            .checked_add(63)?
            & !63u64;
        if ring_entries == 0 || data_off >= window_size {
            return None;
        }
        let data_len = window_size - data_off;
        let max_chunk = if max_chunk == 0 {
            core::cmp::min(data_len, 1 << 20) as u32
        } else {
            core::cmp::min(max_chunk as u64, data_len) as u32
        };
        Some(WindowHeader {
            magic: WIN_MAGIC,
            version: WIN_VERSION,
            flags: if file_backed { WIN_F_FILE_BACKED } else { 0 },
            hdr_size: HDR_LEN as u32,
            window_size,
            data_off,
            data_len,
            g2h_ring_off: HDR_LEN as u64,
            h2g_ring_off: HDR_LEN as u64 + ring_bytes,
            ring_entries,
            desc_size: DESC_LEN as u32,
            g2h_head: 0,
            g2h_tail: 0,
            h2g_head: 0,
            h2g_tail: 0,
            g2h_credit: data_len.min(u32::MAX as u64) as u32,
            h2g_credit: data_len.min(u32::MAX as u64) as u32,
            max_chunk,
            generation: 1,
            reserved: [0; 32],
        })
    }

    pub fn encode(&self) -> [u8; HDR_LEN] {
        let mut b = [0u8; HDR_LEN];
        b[0..4].copy_from_slice(&self.magic.to_le_bytes());
        b[4..8].copy_from_slice(&self.version.to_le_bytes());
        b[8..12].copy_from_slice(&self.flags.to_le_bytes());
        b[12..16].copy_from_slice(&self.hdr_size.to_le_bytes());
        b[16..24].copy_from_slice(&self.window_size.to_le_bytes());
        b[24..32].copy_from_slice(&self.data_off.to_le_bytes());
        b[32..40].copy_from_slice(&self.data_len.to_le_bytes());
        b[40..48].copy_from_slice(&self.g2h_ring_off.to_le_bytes());
        b[48..56].copy_from_slice(&self.h2g_ring_off.to_le_bytes());
        b[56..60].copy_from_slice(&self.ring_entries.to_le_bytes());
        b[60..64].copy_from_slice(&self.desc_size.to_le_bytes());
        b[64..68].copy_from_slice(&self.g2h_head.to_le_bytes());
        b[68..72].copy_from_slice(&self.g2h_tail.to_le_bytes());
        b[72..76].copy_from_slice(&self.h2g_head.to_le_bytes());
        b[76..80].copy_from_slice(&self.h2g_tail.to_le_bytes());
        b[80..84].copy_from_slice(&self.g2h_credit.to_le_bytes());
        b[84..88].copy_from_slice(&self.h2g_credit.to_le_bytes());
        b[88..92].copy_from_slice(&self.max_chunk.to_le_bytes());
        b[92..96].copy_from_slice(&self.generation.to_le_bytes());
        b[96..128].copy_from_slice(&self.reserved);
        b
    }

    pub fn decode(b: &[u8]) -> Option<Self> {
        if b.len() < HDR_LEN {
            return None;
        }
        let u32_at = |o: usize| u32::from_le_bytes([b[o], b[o + 1], b[o + 2], b[o + 3]]);
        let u64_at = |o: usize| {
            u64::from_le_bytes([b[o], b[o + 1], b[o + 2], b[o + 3], b[o + 4], b[o + 5], b[o + 6], b[o + 7]])
        };
        let mut reserved = [0u8; 32];
        reserved.copy_from_slice(&b[96..128]);
        let h = WindowHeader {
            magic: u32_at(0),
            version: u32_at(4),
            flags: u32_at(8),
            hdr_size: u32_at(12),
            window_size: u64_at(16),
            data_off: u64_at(24),
            data_len: u64_at(32),
            g2h_ring_off: u64_at(40),
            h2g_ring_off: u64_at(48),
            ring_entries: u32_at(56),
            desc_size: u32_at(60),
            g2h_head: u32_at(64),
            g2h_tail: u32_at(68),
            h2g_head: u32_at(72),
            h2g_tail: u32_at(76),
            g2h_credit: u32_at(80),
            h2g_credit: u32_at(84),
            max_chunk: u32_at(88),
            generation: u32_at(92),
            reserved,
        };
        if h.magic != WIN_MAGIC || h.version != WIN_VERSION {
            return None;
        }
        Some(h)
    }

    /// Validate the geometry against the actual window size and ring bounds.
    pub fn validate(&self, window_size: u64) -> Result<(), i32> {
        if self.magic != WIN_MAGIC || self.version != WIN_VERSION {
            return Err(E_NOSYS);
        }
        if self.hdr_size as usize != HDR_LEN || self.desc_size as usize != DESC_LEN {
            return Err(E_INVAL);
        }
        if self.window_size != window_size || self.ring_entries == 0 {
            return Err(E_INVAL);
        }
        let ring_bytes = (self.ring_entries as u64).checked_mul(DESC_LEN as u64).ok_or(E_INVAL)?;
        let g2h_end = self.g2h_ring_off.checked_add(ring_bytes).ok_or(E_INVAL)?;
        let h2g_end = self.h2g_ring_off.checked_add(ring_bytes).ok_or(E_INVAL)?;
        if self.g2h_ring_off < HDR_LEN as u64
            || self.h2g_ring_off < g2h_end
            || h2g_end > self.data_off
            || self.data_off > self.window_size
            || self.data_off.checked_add(self.data_len) != Some(self.window_size)
        {
            return Err(E_INVAL);
        }
        Ok(())
    }

    /// True when the ring is full (one slot always kept free to distinguish full/empty).
    pub fn ring_full(head: u32, tail: u32, entries: u32) -> bool {
        head.wrapping_sub(tail) >= entries
    }
}

/// Fixed-size descriptor entry in either ring.
#[derive(Clone, Copy, Default, Debug, PartialEq, Eq)]
pub struct WindowDesc {
    /// Offset relative to `data_off` of the payload in the data area.
    pub off: u64,
    pub len: u32,
    pub flags: u32,
    pub seq: u32,
    pub kind: u32,
    pub status: i32,
    pub reserved: [u8; 32],
}

impl WindowDesc {
    pub fn new(off: u64, len: u32, kind: u32, seq: u32, flags: u32) -> Self {
        WindowDesc { off, len, flags, seq, kind, status: E_OK, reserved: [0; 32] }
    }

    pub fn encode(&self) -> [u8; DESC_LEN] {
        let mut b = [0u8; DESC_LEN];
        b[0..8].copy_from_slice(&self.off.to_le_bytes());
        b[8..12].copy_from_slice(&self.len.to_le_bytes());
        b[12..16].copy_from_slice(&self.flags.to_le_bytes());
        b[16..20].copy_from_slice(&self.seq.to_le_bytes());
        b[20..24].copy_from_slice(&self.kind.to_le_bytes());
        b[24..28].copy_from_slice(&self.status.to_le_bytes());
        b[32..64].copy_from_slice(&self.reserved);
        b
    }

    pub fn decode(b: &[u8]) -> Option<Self> {
        if b.len() < DESC_LEN {
            return None;
        }
        let u32_at = |o: usize| u32::from_le_bytes([b[o], b[o + 1], b[o + 2], b[o + 3]]);
        let u64_at = |o: usize| {
            u64::from_le_bytes([b[o], b[o + 1], b[o + 2], b[o + 3], b[o + 4], b[o + 5], b[o + 6], b[o + 7]])
        };
        let mut reserved = [0u8; 32];
        reserved.copy_from_slice(&b[32..64]);
        Some(WindowDesc {
            off: u64_at(0),
            len: u32_at(8),
            flags: u32_at(12),
            seq: u32_at(16),
            kind: u32_at(20),
            status: u32_at(24) as i32,
            reserved,
        })
    }

    /// Validate the descriptor against a header: payload must be in the data area, length within
    /// `max_chunk`, and not overflow.
    pub fn validate(&self, hdr: &WindowHeader) -> Result<(), i32> {
        if self.len == 0 || self.len > hdr.max_chunk {
            return Err(E_INVAL);
        }
        let end = self.off.checked_add(self.len as u64).ok_or(E_INVAL)?;
        if end > hdr.data_len {
            return Err(E_NOSPC);
        }
        Ok(())
    }
}

/// Ring slot index for a monotonic head/tail counter.
pub fn ring_slot(idx: u32, entries: u32) -> u32 {
    idx % entries
}

#[cfg(test)]
mod window_proto_tests {
    use super::*;

    #[test]
    fn header_layout_roundtrip_and_validate() {
        let h = WindowHeader::new_layout(16 << 20, 256, 0, false).unwrap();
        assert_eq!(h.data_off, 128 + 256 * 64 * 2);
        assert_eq!(h.data_len, (16 << 20) - h.data_off);
        let enc = h.encode();
        assert_eq!(enc.len(), HDR_LEN);
        let dec = WindowHeader::decode(&enc).unwrap();
        assert_eq!(dec, h);
        assert_eq!(h.validate(16 << 20), Ok(()));
        // Wrong window size rejected.
        assert_eq!(h.validate(8 << 20), Err(E_INVAL));
        // Bad magic / version rejected.
        let mut bad = enc;
        bad[0] ^= 0xff;
        assert_eq!(WindowHeader::decode(&bad), None);
        let mut badv = enc;
        badv[4] = 9;
        assert_eq!(WindowHeader::decode(&badv), None);
        // Too small window rejected.
        assert!(WindowHeader::new_layout(128, 4, 0, false).is_none());
        assert!(WindowHeader::new_layout(1 << 20, 0, 0, false).is_none());
        // File-backed flag and max_chunk clamping.
        let f = WindowHeader::new_layout(1 << 20, 64, 1 << 30, true).unwrap();
        assert_eq!(f.flags & WIN_F_FILE_BACKED, WIN_F_FILE_BACKED);
        assert_eq!(f.max_chunk as u64, f.data_len);
    }

    #[test]
    fn descriptor_layout_and_bounds() {
        let h = WindowHeader::new_layout(1 << 20, 64, 4096, false).unwrap();
        let d = WindowDesc::new(0x100, 0x800, KIND_FILE, 7, DESC_F_HOST_OWNED);
        let enc = d.encode();
        assert_eq!(enc.len(), DESC_LEN);
        let dec = WindowDesc::decode(&enc).unwrap();
        assert_eq!(dec, d);
        assert_eq!(d.validate(&h), Ok(()));
        // Zero/oversized length, overflow and out-of-data rejected.
        assert_eq!(WindowDesc::new(0, 0, KIND_FILE, 0, 0).validate(&h), Err(E_INVAL));
        assert_eq!(WindowDesc::new(0, 4097, KIND_FILE, 0, 0).validate(&h), Err(E_INVAL));
        assert_eq!(WindowDesc::new(u64::MAX, 8, KIND_FILE, 0, 0).validate(&h), Err(E_INVAL));
        assert_eq!(WindowDesc::new(h.data_len - 4, 8, KIND_FILE, 0, 0).validate(&h), Err(E_NOSPC));
        assert_eq!(WindowDesc::decode(&enc[..10]), None);
    }

    #[test]
    fn ring_geometry_and_wraparound() {
        let h = WindowHeader::new_layout(64 << 10, 8, 0, false).unwrap();
        assert_eq!(ring_slot(0, 8), 0);
        assert_eq!(ring_slot(7, 8), 7);
        assert_eq!(ring_slot(8, 8), 0);
        assert!(WindowHeader::ring_full(8, 0, 8));
        assert!(!WindowHeader::ring_full(7, 0, 8));
        // Wrapping counters still detect full: head=4, tail=0xfffffffc -> 4 - (-4) = 8.
        assert!(WindowHeader::ring_full(4, u32::MAX - 3, 8));
        assert!(!WindowHeader::ring_full(3, u32::MAX - 3, 8));
        // header geometry checks reject overlapping rings.
        let mut bad = h;
        bad.h2g_ring_off = bad.g2h_ring_off;
        assert_eq!(bad.validate(64 << 10), Err(E_INVAL));
    }
}

// ---- Guest-side window operations over a mapped window slice ------------------------------

fn rd_u32(b: &[u8], o: usize) -> u32 {
    u32::from_le_bytes([b[o], b[o + 1], b[o + 2], b[o + 3]])
}
fn wr_u32(b: &mut [u8], o: usize, v: u32) {
    b[o..o + 4].copy_from_slice(&v.to_le_bytes());
}

/// Initialise (or attach to) the frozen v1 window header in `buf`. If a valid header with the
/// same geometry is already present (file-backed window opened by a second VM), it is kept and
/// only `GUEST_READY` is set. Returns the resulting header.
pub fn window_init(buf: &mut [u8], ring_entries: u32, max_chunk: u32, file_backed: bool) -> Result<WindowHeader, i32> {
    if buf.len() < HDR_LEN {
        return Err(E_INVAL);
    }
    if let Some(mut h) = WindowHeader::decode(buf) {
        if h.validate(buf.len() as u64).is_ok() {
            h.flags |= WIN_F_GUEST_READY;
            buf[..HDR_LEN].copy_from_slice(&h.encode());
            return Ok(h);
        }
    }
    let Some(mut h) = WindowHeader::new_layout(buf.len() as u64, ring_entries, max_chunk, file_backed) else {
        return Err(E_INVAL);
    };
    h.flags |= WIN_F_GUEST_READY;
    buf[..HDR_LEN].copy_from_slice(&h.encode());
    Ok(h)
}

/// Read and validate the window header from `buf`.
pub fn window_header(buf: &[u8]) -> Option<WindowHeader> {
    let h = WindowHeader::decode(buf)?;
    h.validate(buf.len() as u64).ok()?;
    Some(h)
}

/// Guest publishes one descriptor into the g2h ring (payload already written at `data_off+off`).
pub fn window_produce_g2h(buf: &mut [u8], off: u64, len: u32, kind: u32, flags: u32) -> Result<u32, i32> {
    let mut h = window_header(buf).ok_or(E_INVAL)?;
    let d = WindowDesc::new(off, len, kind, h.g2h_head, flags | DESC_F_HOST_OWNED);
    d.validate(&h)?;
    if WindowHeader::ring_full(h.g2h_head, h.g2h_tail, h.ring_entries) {
        return Err(E_BUSY);
    }
    if len > h.g2h_credit {
        return Err(E_NOSPC);
    }
    let slot = ring_slot(h.g2h_head, h.ring_entries);
    let roff = (h.g2h_ring_off + slot as u64 * DESC_LEN as u64) as usize;
    if roff + DESC_LEN > buf.len() {
        return Err(E_INVAL);
    }
    buf[roff..roff + DESC_LEN].copy_from_slice(&d.encode());
    h.g2h_head = h.g2h_head.wrapping_add(1);
    h.g2h_credit -= len;
    buf[..HDR_LEN].copy_from_slice(&h.encode());
    Ok(d.seq)
}

/// Guest consumes up to `max` host->guest descriptors. Each entry is returned (and marked DONE
/// in place); the h2g tail advances and credit is restored.
pub fn window_consume_h2g(buf: &mut [u8], max: usize, out: &mut [WindowDesc]) -> usize {
    let Some(mut h) = window_header(buf) else { return 0 };
    let mut n = 0usize;
    while h.h2g_tail != h.h2g_head && n < max && n < out.len() {
        let slot = ring_slot(h.h2g_tail, h.ring_entries);
        let roff = (h.h2g_ring_off + slot as u64 * DESC_LEN as u64) as usize;
        if roff + DESC_LEN > buf.len() {
            break;
        }
        let Some(mut d) = WindowDesc::decode(&buf[roff..roff + DESC_LEN]) else { break };
        if d.validate(&h).is_err() {
            d.status = E_INVAL;
        } else {
            d.status = E_OK;
            d.flags |= DESC_F_DONE;
        }
        buf[roff..roff + DESC_LEN].copy_from_slice(&d.encode());
        h.h2g_tail = h.h2g_tail.wrapping_add(1);
        h.h2g_credit = h
            .h2g_credit
            .saturating_add(d.len)
            .min(h.data_len.min(u32::MAX as u64) as u32);
        out[n] = d;
        n += 1;
    }
    if n > 0 {
        buf[..HDR_LEN].copy_from_slice(&h.encode());
    }
    n
}

/// Update one direction's credit (clamped to data_len). `g2h = true` for the guest->host ring.
pub fn window_add_credit(buf: &mut [u8], g2h: bool, delta: u32) -> Result<(), i32> {
    let mut h = window_header(buf).ok_or(E_INVAL)?;
    let max = h.data_len.min(u32::MAX as u64) as u32;
    if g2h {
        h.g2h_credit = h.g2h_credit.saturating_add(delta).min(max);
    } else {
        h.h2g_credit = h.h2g_credit.saturating_add(delta).min(max);
    }
    buf[..HDR_LEN].copy_from_slice(&h.encode());
    Ok(())
}

#[cfg(test)]
mod window_ops_tests {
    use super::*;

    #[test]
    fn guest_init_and_produce_g2h() {
        let mut buf = vec![0u8; 64 << 10];
        let h = window_init(&mut buf, 64, 4096, false).unwrap();
        assert_eq!(h.magic, WIN_MAGIC);
        assert_eq!(h.flags & WIN_F_GUEST_READY, WIN_F_GUEST_READY);
        // Idempotent re-init preserves head and sets GUEST_READY.
        let h2 = window_init(&mut buf, 64, 4096, false).unwrap();
        assert_eq!(h2.g2h_head, 0);
        let seq = window_produce_g2h(&mut buf, 0x100, 0x200, KIND_FILE, 0).unwrap();
        assert_eq!(seq, 0);
        let h3 = window_header(&buf).unwrap();
        assert_eq!(h3.g2h_head, 1);
        assert_eq!(h3.g2h_credit, h2.g2h_credit - 0x200);
        // Invalid produce calls.
        assert_eq!(window_produce_g2h(&mut buf, 0, 0, KIND_FILE, 0), Err(E_INVAL));
        assert_eq!(window_produce_g2h(&mut buf, h3.data_len, 8, KIND_FILE, 0), Err(E_NOSPC));
        assert_eq!(window_produce_g2h(&mut buf, 0, 8192, KIND_FILE, 0), Err(E_INVAL));
        // Credit update clamps to data_len.
        window_add_credit(&mut buf, true, 0x200).unwrap();
        let h4 = window_header(&buf).unwrap();
        assert_eq!(h4.g2h_credit, h2.g2h_credit);
        window_add_credit(&mut buf, true, u32::MAX).unwrap();
        assert_eq!(window_header(&buf).unwrap().g2h_credit as u64, h2.data_len);
    }

    #[test]
    fn guest_consume_h2g() {
        let mut buf = vec![0u8; 64 << 10];
        let mut h = window_init(&mut buf, 64, 4096, false).unwrap();
        // Simulate the host posting two descriptors.
        for (i, off) in [0x100u64, 0x400].into_iter().enumerate() {
            let d = WindowDesc::new(off, 0x100, KIND_EVRP, i as u32, 0);
            let roff = (h.h2g_ring_off + i as u64 * DESC_LEN as u64) as usize;
            buf[roff..roff + DESC_LEN].copy_from_slice(&d.encode());
        }
        h.h2g_head = 2;
        h.h2g_credit -= 0x200;
        buf[..HDR_LEN].copy_from_slice(&h.encode());
        let mut out = [WindowDesc::default(); 4];
        let n = window_consume_h2g(&mut buf, 4, &mut out);
        assert_eq!(n, 2);
        assert_eq!(out[0].off, 0x100);
        assert_eq!(out[1].kind, KIND_EVRP);
        assert!(out[1].flags & DESC_F_DONE != 0);
        let h2 = window_header(&buf).unwrap();
        assert_eq!(h2.h2g_tail, 2);
        assert_eq!(h2.h2g_credit as u64, h2.data_len);
        // Ring empty now.
        assert_eq!(window_consume_h2g(&mut buf, 4, &mut out), 0);
        // Bad header (wrong size) is rejected by window_header.
        assert!(window_header(&buf[..64]).is_none());
    }
}
