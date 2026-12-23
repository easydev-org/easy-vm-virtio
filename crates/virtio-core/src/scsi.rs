//! virtio-scsi (device id 8) wire protocol.
//!
//! Reference: virtio spec 5.6. The device has one request queue (0) and one control queue (2).
//! Each command is a chain: `[virtio_scsi_cmd_req (readable)][data (optional)][cmd_resp
//! (writable)][sense (writable, optional)]`. We use a fixed-size combined in/out buffer for the
//! response (`struct virtio_scsi_cmd_resp` + sense area).

/// Default CDB size.
pub const CDB_SIZE: usize = 32;
/// Default sense size.
pub const SENSE_SIZE: usize = 96;

/// `struct virtio_scsi_cmd_req` length (8 + 8 + 1 + 1 + 1 + 32 = 51, packed).
pub const REQ_LEN: usize = 8 + 8 + 3 + CDB_SIZE;
/// `struct virtio_scsi_cmd_resp` fixed part (4+4+2+1+1 = 12) followed by sense.
pub const RESP_FIXED_LEN: usize = 12;
/// Response buffer size we allocate: fixed resp + sense.
pub const RESP_LEN: usize = RESP_FIXED_LEN + SENSE_SIZE;
/// Request length for the default 32-byte CDB.
pub const REQ_LEN_DEFAULT: usize = 8 + 8 + 3 + 32;
/// Response length for the default 96-byte sense area.
pub const RESP_LEN_DEFAULT: usize = RESP_FIXED_LEN + 96;

/// Feature bits.
pub mod feat {
    pub const INOUT: u64 = 1 << 0;
    pub const HOTPLUG: u64 = 1 << 1;
    pub const CHANGE: u64 = 1 << 2;
    pub const T10_PI: u64 = 1 << 3;
}

/// Device config space (`struct virtio_scsi_config`, 36 bytes).
pub mod cfg {
    pub const NUM_QUEUES: usize = 0;
    pub const SEG_MAX: usize = 4;
    pub const MAX_SECTORS: usize = 8;
    pub const CMD_PER_LUN: usize = 12;
    pub const EVENT_INFO_SIZE: usize = 16;
    pub const SENSE_SIZE: usize = 20;
    pub const CDB_SIZE: usize = 24;
    pub const MAX_CHANNEL: usize = 28;
    pub const MAX_TARGET: usize = 30;
    pub const MAX_LUN: usize = 32;
}

/// Response codes.
pub mod response {
    pub const OK: u8 = 0;
    pub const OVERRUN: u8 = 1;
    pub const ABORTED: u8 = 2;
    pub const BAD_TARGET: u8 = 3;
    pub const RESET: u8 = 4;
    pub const BUSY: u8 = 5;
    pub const TRANSPORT_FAILURE: u8 = 6;
    pub const TARGET_FAILURE: u8 = 7;
    pub const NEXUS_FAILURE: u8 = 8;
    pub const FAILURE: u8 = 9;
    pub const FUNCTION_SUCCEEDED: u8 = 10;
    pub const FUNCTION_REJECTED: u8 = 11;
    pub const INCORRECT_LUN: u8 = 12;
}

/// SCSI status codes.
pub mod scsi_status {
    pub const GOOD: u8 = 0x00;
    pub const CHECK_CONDITION: u8 = 0x02;
}

/// SCSI opcodes.
pub mod op {
    pub const TEST_UNIT_READY: u8 = 0x00;
    pub const REQUEST_SENSE: u8 = 0x03;
    pub const INQUIRY: u8 = 0x12;
    pub const READ_CAPACITY_10: u8 = 0x25;
    pub const READ_10: u8 = 0x28;
    pub const WRITE_10: u8 = 0x2a;
    pub const SYNCHRONIZE_CACHE_10: u8 = 0x35;
    pub const SERVICE_ACTION_IN_16: u8 = 0x9e;
}

/// Request header (`struct virtio_scsi_cmd_req`).
#[repr(C)]
#[derive(Clone, Copy)]
pub struct CmdReq {
    pub lun: [u8; 8],
    pub tag: u64,
    pub task_attr: u8,
    pub prio: u8,
    pub crn: u8,
    pub cdb: [u8; CDB_SIZE],
}

impl CmdReq {
    pub fn new(tag: u64, cdb: &[u8]) -> Self {
        let mut req = Self {
            // Flat LUN addressing: lun[0] = 1 selects the single-level LUN format.
            lun: [1, 0, 0, 0, 0, 0, 0, 0],
            tag,
            task_attr: 0,
            prio: 0,
            crn: 0,
            cdb: [0u8; CDB_SIZE],
        };
        let n = cdb.len().min(CDB_SIZE);
        req.cdb[..n].copy_from_slice(&cdb[..n]);
        req
    }

    pub fn encode(&self) -> [u8; REQ_LEN] {
        let mut b = [0u8; REQ_LEN];
        b[0..8].copy_from_slice(&self.lun);
        b[8..16].copy_from_slice(&self.tag.to_le_bytes());
        b[16] = self.task_attr;
        b[17] = self.prio;
        b[18] = self.crn;
        b[19..19 + CDB_SIZE].copy_from_slice(&self.cdb);
        b
    }
}

/// Response header (`struct virtio_scsi_cmd_resp`).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct CmdResp {
    pub sense_len: u32,
    pub resid: u32,
    pub status_qualifier: u16,
    pub status: u8,
    pub response: u8,
}

impl CmdResp {
    pub fn decode(b: &[u8]) -> Option<Self> {
        if b.len() < RESP_FIXED_LEN {
            return None;
        }
        Some(Self {
            sense_len: u32::from_le_bytes([b[0], b[1], b[2], b[3]]),
            resid: u32::from_le_bytes([b[4], b[5], b[6], b[7]]),
            status_qualifier: u16::from_le_bytes([b[8], b[9]]),
            status: b[10],
            response: b[11],
        })
    }
}

/// Build a 10-byte READ(10)/WRITE(10) CDB.
pub fn cdb_rw10(write: bool, lba: u32, blocks: u16) -> [u8; 10] {
    let mut c = [0u8; 10];
    c[0] = if write { op::WRITE_10 } else { op::READ_10 };
    c[2..6].copy_from_slice(&lba.to_be_bytes());
    c[7..9].copy_from_slice(&blocks.to_be_bytes());
    c
}

/// Build a 6-byte INQUIRY CDB.
pub fn cdb_inquiry(alloc: u8) -> [u8; 6] {
    [op::INQUIRY, 0, 0, 0, alloc, 0]
}

/// Build a 10-byte READ CAPACITY(10) CDB.
pub fn cdb_read_capacity() -> [u8; 10] {
    let mut c = [0u8; 10];
    c[0] = op::READ_CAPACITY_10;
    c
}

/// Build a 6-byte REQUEST SENSE CDB.
pub fn cdb_request_sense(alloc: u8) -> [u8; 6] {
    [op::REQUEST_SENSE, 0, 0, 0, alloc, 0]
}

/// Build a 10-byte SYNCHRONIZE CACHE(10) CDB.
pub fn cdb_sync_cache() -> [u8; 10] {
    let mut c = [0u8; 10];
    c[0] = op::SYNCHRONIZE_CACHE_10;
    c
}

/// Parse a big-endian 32-bit value from a READ CAPACITY(10) response.
pub fn read_capacity_10(b: &[u8]) -> Option<(u32, u32)> {
    if b.len() < 8 {
        return None;
    }
    let last_lba = u32::from_be_bytes([b[0], b[1], b[2], b[3]]);
    let block_len = u32::from_be_bytes([b[4], b[5], b[6], b[7]]);
    Some((last_lba, block_len))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn req_roundtrip() {
        let r = CmdReq::new(0x1122334455667788, &cdb_rw10(false, 0x1234, 8));
        let b = r.encode();
        assert_eq!(&b[8..16], &0x1122334455667788u64.to_le_bytes());
        assert_eq!(b[19], op::READ_10);
        assert_eq!(&b[19 + 2..19 + 6], &0x1234u32.to_be_bytes());
        assert_eq!(&b[19 + 7..19 + 9], &8u16.to_be_bytes());
    }

    #[test]
    fn capacity_decode() {
        let mut b = [0u8; 8];
        b[0..4].copy_from_slice(&0x1000u32.to_be_bytes());
        b[4..8].copy_from_slice(&512u32.to_be_bytes());
        assert_eq!(read_capacity_10(&b), Some((0x1000, 512)));
    }
}
