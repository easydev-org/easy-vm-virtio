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
