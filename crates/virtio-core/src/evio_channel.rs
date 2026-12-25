//! evio-channel wire protocol (private easy-virtio device, device type 42 / PCI `1af4:106a`).
//!
//! This is our own host<->guest channel, replacing virtio-vsock's role for evcore/EVRP. It is
//! **not** virtio-vsock: frame format, opcodes and semantics are defined in
//! `docs/evio-devices.md` (easy-hypervisor repo).
//!
//! Frame (little-endian, 32 bytes header + payload):
//! ```text
//! magic u32 | version u16 | op u16 | rsvd u16 | channel u32 | flags u32 |
//! len u32 | seq u32 | credit u32 | pad u16
//! ```

pub const EVIO_MAGIC: u32 = 0x4556_494f; // "EVIO"
pub const EVIO_VERSION: u16 = 1;
pub const HDR_LEN: usize = 32;
pub const MAX_FRAME: usize = 64 * 1024;
pub const MAX_CHANNELS: u32 = 16;
pub const DEFAULT_CREDIT: u32 = 256 * 1024;

pub const OP_CONNECT: u16 = 1;
pub const OP_CONNECT_ACK: u16 = 2;
pub const OP_DATA: u16 = 3;
pub const OP_CREDIT_UPDATE: u16 = 4;
pub const OP_SHUTDOWN: u16 = 5;
pub const OP_RESET: u16 = 6;
pub const OP_PING: u16 = 7;
pub const OP_PONG: u16 = 8;

/// Device type used for PCI id `0x1040 + 42 = 0x106a`.
pub const DEVICE_TYPE: u32 = 42;
/// Device type used for PCI id `0x1040 + 43 = 0x106b` (evio-shmem).
pub const SHMEM_DEVICE_TYPE: u32 = 43;

#[derive(Clone, Copy, Default, Debug, PartialEq, Eq)]
pub struct Header {
    pub magic: u32,
    pub version: u16,
    pub op: u16,
    pub rsvd: u16,
    pub channel: u32,
    pub flags: u32,
    pub len: u32,
    pub seq: u32,
    pub credit: u32,
}

impl Header {
    pub fn new(op: u16, channel: u32, len: u32, seq: u32, credit: u32) -> Self {
        Header {
            magic: EVIO_MAGIC,
            version: EVIO_VERSION,
            op,
            rsvd: 0,
            channel,
            flags: 0,
            len,
            seq,
            credit,
        }
    }

    pub fn encode(&self) -> [u8; HDR_LEN] {
        let mut b = [0u8; HDR_LEN];
        b[0..4].copy_from_slice(&self.magic.to_le_bytes());
        b[4..6].copy_from_slice(&self.version.to_le_bytes());
        b[6..8].copy_from_slice(&self.op.to_le_bytes());
        b[8..10].copy_from_slice(&self.rsvd.to_le_bytes());
        b[10..14].copy_from_slice(&self.channel.to_le_bytes());
        b[14..18].copy_from_slice(&self.flags.to_le_bytes());
        b[18..22].copy_from_slice(&self.len.to_le_bytes());
        b[22..26].copy_from_slice(&self.seq.to_le_bytes());
        b[26..30].copy_from_slice(&self.credit.to_le_bytes());
        b
    }

    pub fn decode(b: &[u8]) -> Option<Self> {
        if b.len() < HDR_LEN {
            return None;
        }
        let u32_at = |o: usize| u32::from_le_bytes([b[o], b[o + 1], b[o + 2], b[o + 3]]);
        let u16_at = |o: usize| u16::from_le_bytes([b[o], b[o + 1]]);
        let h = Header {
            magic: u32_at(0),
            version: u16_at(4),
            op: u16_at(6),
            rsvd: u16_at(8),
            channel: u32_at(10),
            flags: u32_at(14),
            len: u32_at(18),
            seq: u32_at(22),
            credit: u32_at(26),
        };
        if h.magic != EVIO_MAGIC || h.version != EVIO_VERSION {
            return None;
        }
        Some(h)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn header_roundtrip_is_32_bytes() {
        let h = Header::new(OP_DATA, 7, 0x1234, 99, DEFAULT_CREDIT);
        let b = h.encode();
        assert_eq!(b.len(), HDR_LEN);
        assert_eq!(Header::decode(&b), Some(h));
        let mut bad = b;
        bad[0] ^= 1;
        assert_eq!(Header::decode(&bad), None);
        assert_eq!(Header::decode(&b[..31]), None);
    }

    #[test]
    fn shmem_message_layout_is_24_bytes() {
        let m = crate::evio_shmem::ShmemMsg {
            op: crate::evio_shmem::OP_NOTIFY,
            flags: 0,
            offset: 0x1000,
            len: 0x2000,
        };
        let b = m.encode();
        assert_eq!(b.len(), crate::evio_shmem::MSG_LEN);
        assert_eq!(crate::evio_shmem::ShmemMsg::decode(&b), Some(m));
    }
}
