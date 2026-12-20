//! virtio-serial / virtio-console (device id 3) wire protocol.
//!
//! This module only defines the control messages and helpers to build/parse them; the actual
//! virtqueue I/O is done by the shim or by the higher-level transport wrapper.

/// Control message size (`struct virtio_console_control`).
pub const CTRL_MSG_LEN: usize = 8;

/// Control event IDs (virtio spec 5.3.6.2).
pub mod event {
    pub const DEVICE_READY: u16 = 0;
    pub const DEVICE_ADD: u16 = 1;
    pub const DEVICE_REMOVE: u16 = 2;
    pub const PORT_READY: u16 = 3;
    pub const CONSOLE_PORT: u16 = 4;
    pub const RESIZE: u16 = 5;
    pub const PORT_OPEN: u16 = 6;
    pub const PORT_NAME: u16 = 7;
}

/// Device-specific feature bits for virtio-console/serial.
pub mod console_features {
    pub const SIZE: u64 = 1 << 0;
    pub const MULTIPORT: u64 = 1 << 1;
    pub const EMERG_WRITE: u64 = 1 << 2;
}

/// A parsed control message.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct CtrlMsg {
    pub id: u32,
    pub event: u16,
    pub value: u16,
}

impl CtrlMsg {
    pub fn encode(&self) -> [u8; CTRL_MSG_LEN] {
        let mut b = [0u8; CTRL_MSG_LEN];
        b[0..4].copy_from_slice(&self.id.to_le_bytes());
        b[4..6].copy_from_slice(&self.event.to_le_bytes());
        b[6..8].copy_from_slice(&self.value.to_le_bytes());
        b
    }

    pub fn decode(b: &[u8]) -> Option<Self> {
        if b.len() < CTRL_MSG_LEN {
            return None;
        }
        Some(Self {
            id: u32::from_le_bytes([b[0], b[1], b[2], b[3]]),
            event: u16::from_le_bytes([b[4], b[5]]),
            value: u16::from_le_bytes([b[6], b[7]]),
        })
    }
}

/// Queue indices used by virtio-serial (spec 5.3.2):
/// - 0: receiveq(port0), 1: transmitq(port0)
/// - 2: control receiveq, 3: control transmitq
/// - 4 + 2*(port-1): receiveq(portN), 5 + 2*(port-1): transmitq(portN)
pub const CONTROL_RXQ: u16 = 2;
pub const CONTROL_TXQ: u16 = 3;

pub fn port_rxq(port: u32) -> u16 {
    if port == 0 { 0 } else { 2 * port as u16 + 2 }
}

pub fn port_txq(port: u32) -> u16 {
    if port == 0 { 1 } else { 2 * port as u16 + 3 }
}

/// Device configuration layout (virtio-serial, section 5.3.4):
/// - offset 0: `u32 cols`
/// - offset 4: `u32 rows`
/// - offset 8: `u32 max_nr_ports`
/// - offset 12: `u32 emerg_wr`
pub mod config {
    pub const COLS: usize = 0;
    pub const ROWS: usize = 4;
    pub const MAX_NR_PORTS: usize = 8;
    pub const EMERG_WR: usize = 12;
}

/// Port 0 is the console port; named ports start at 1.
pub const CONSOLE_PORT_ID: u32 = 0;
pub const FIRST_NAMED_PORT: u32 = 1;
