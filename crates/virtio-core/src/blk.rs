//! virtio-blk (device id 2) wire protocol.
//!
//! Reference: virtio spec 5.2. The device has one virtqueue (0) carrying request chains of the
//! form:
//!
//! ```text
//! [ struct virtio_blk_req (16 bytes, device-readable) ]
//! [ data (0..N bytes, direction per req.type) ]
//! [ status (1 byte, device-writable) ]
//! ```
//!
//! Device configuration space (read-only):
//! - offset 0: `u64 capacity` (in 512-byte sectors)
//! - offset 8: `u32 size_max` (VIRTIO_BLK_F_SIZE_MAX)
//! - offset 12: `u32 seg_max` (VIRTIO_BLK_F_SEG_MAX)
//! - offset 16: `struct virtio_blk_geometry` (VIRTIO_BLK_F_GEOMETRY, 4x u16)
//! - offset 24: `u32 blk_size` (VIRTIO_BLK_F_BLK_SIZE)
//! - offset 32: `struct virtio_blk_topology` (VIRTIO_BLK_F_TOPOLOGY, 8 bytes)
//! - offset 40: `u8 writeback` (VIRTIO_BLK_F_CONFIG_WCE)
//! - offset 44: `u32 num_queues` (VIRTIO_BLK_F_MQ)

/// Size of `struct virtio_blk_req` header.
pub const REQ_HDR_LEN: usize = 16;

/// Request type codes (`virtio_blk_req.type`).
pub mod req_type {
    pub const IN: u32 = 0;
    pub const OUT: u32 = 1;
    pub const FLUSH: u32 = 4;
    pub const GET_ID: u32 = 8;
    pub const DISCARD: u32 = 11;
    pub const WRITE_ZEROES: u32 = 13;
}

/// Status byte values (`virtio_blk_req.status`).
pub mod status {
    pub const OK: u8 = 0;
    pub const IOERR: u8 = 1;
    pub const UNSUPP: u8 = 2;
}

/// Feature bits for virtio-blk.
pub mod feat {
    pub const BARRIER: u64 = 1 << 0;
    pub const SIZE_MAX: u64 = 1 << 1;
    pub const SEG_MAX: u64 = 1 << 2;
    pub const GEOMETRY: u64 = 1 << 4;
    pub const RO: u64 = 1 << 5;
    pub const BLK_SIZE: u64 = 1 << 6;
    pub const SCSI: u64 = 1 << 7;
    pub const FLUSH: u64 = 1 << 9;
    pub const TOPOLOGY: u64 = 1 << 10;
    pub const CONFIG_WCE: u64 = 1 << 11;
    pub const MQ: u64 = 1 << 12;
    pub const DISCARD: u64 = 1 << 13;
    pub const WRITE_ZEROES: u64 = 1 << 14;
}

/// A `struct virtio_blk_req` header (little-endian on the wire).
#[repr(C)]
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Request {
    pub req_type: u32,
    pub reserved: u32,
    pub sector: u64,
}

impl Request {
    pub fn new(req_type: u32, sector: u64) -> Self {
        Self { req_type, reserved: 0, sector }
    }

    pub fn encode(&self) -> [u8; REQ_HDR_LEN] {
        let mut b = [0u8; REQ_HDR_LEN];
        b[0..4].copy_from_slice(&self.req_type.to_le_bytes());
        b[4..8].copy_from_slice(&self.reserved.to_le_bytes());
        b[8..16].copy_from_slice(&self.sector.to_le_bytes());
        b
    }

    pub fn decode(b: &[u8]) -> Option<Self> {
        if b.len() < REQ_HDR_LEN {
            return None;
        }
        Some(Self {
            req_type: u32::from_le_bytes(b[0..4].try_into().ok()?),
            reserved: u32::from_le_bytes(b[4..8].try_into().ok()?),
            sector: u64::from_le_bytes(b[8..16].try_into().ok()?),
        })
    }
}

/// Device geometry (`struct virtio_blk_geometry`, 8 bytes).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Geometry {
    pub cylinders: u16,
    pub heads: u8,
    pub sectors: u8,
}

impl Geometry {
    pub fn decode(b: &[u8]) -> Option<Self> {
        if b.len() < 4 {
            return None;
        }
        Some(Self { cylinders: u16::from_le_bytes([b[0], b[1]]), heads: b[2], sectors: b[3] })
    }
}

/// Device topology (`struct virtio_blk_topology`, 8 bytes).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Topology {
    pub physical_block_exp: u8,
    pub alignment_offset: u8,
    pub min_io_size: u16,
    pub opt_io_size: u32,
}

impl Topology {
    pub fn decode(b: &[u8]) -> Option<Self> {
        if b.len() < 8 {
            return None;
        }
        Some(Self {
            physical_block_exp: b[0],
            alignment_offset: b[1],
            min_io_size: u16::from_le_bytes([b[2], b[3]]),
            opt_io_size: u32::from_le_bytes([b[4], b[5], b[6], b[7]]),
        })
    }
}

/// Parsed device configuration read from the transport.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Config {
    /// Capacity in 512-byte sectors.
    pub capacity: u64,
    pub size_max: u32,
    pub seg_max: u32,
    pub geometry: Geometry,
    pub blk_size: u32,
    pub topology: Topology,
    pub writeback: u8,
    pub num_queues: u32,
}

impl Config {
    /// Capacity in bytes.
    pub fn capacity_bytes(&self) -> u64 {
        self.capacity.saturating_mul(512)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn request_roundtrip() {
        let r = Request::new(req_type::OUT, 0x1234_5678_9abc_def0);
        let enc = r.encode();
        assert_eq!(Request::decode(&enc), Some(r));
        assert_eq!(Request::decode(&enc[..8]), None);
    }

    #[test]
    fn config_helpers() {
        let c = Config { capacity: 2048, blk_size: 512, ..Config::default() };
        assert_eq!(c.capacity_bytes(), 2048 * 512);
        let g = Geometry::decode(&[0x34, 0x12, 0x10, 0x3f]).unwrap();
        assert_eq!((g.cylinders, g.heads, g.sectors), (0x1234, 0x10, 0x3f));
        let t = Topology::decode(&[2, 3, 4, 0, 5, 0, 0, 0]).unwrap();
        assert_eq!((t.physical_block_exp, t.alignment_offset, t.min_io_size, t.opt_io_size), (2, 3, 4, 5));
    }
}
