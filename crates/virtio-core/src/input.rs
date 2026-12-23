//! virtio-input (device id 18) wire protocol.
//!
//! Reference: virtio spec 5.8. The device has one virtqueue (0, eventq) that the device fills
//! with `struct virtio_input_event` records. Device configuration space is a small
//! request/response window: the driver writes a selector byte (`select`, optionally followed by
//! `subsel`) at offset 0 and then reads the 128-byte response starting at offset 8.

/// Size of `struct virtio_input_event`.
pub const EVENT_LEN: usize = 8;

/// Config space offsets (`struct virtio_input_config`).
pub mod cfg {
    pub const SELECT: usize = 0;
    pub const SUBSEL: usize = 1;
    pub const SIZE: usize = 2;
    pub const DATA: usize = 8;
    pub const DATA_LEN: usize = 128;
}

/// `select` values.
pub mod select {
    pub const UNSET: u8 = 0x00;
    pub const ID_NAME: u8 = 0x01;
    pub const ID_SERIAL: u8 = 0x02;
    pub const ID_DEVIDS: u8 = 0x03;
    pub const PROP_BITS: u8 = 0x10;
    pub const EV_BITS: u8 = 0x11;
    pub const ABS_INFO: u8 = 0x12;
}

/// Linux input event types (`EV_*`).
pub mod ev_type {
    pub const SYN: u16 = 0x00;
    pub const KEY: u16 = 0x01;
    pub const REL: u16 = 0x02;
    pub const ABS: u16 = 0x03;
}

/// `struct virtio_input_event` (little-endian on the wire).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Event {
    pub ty: u16,
    pub code: u16,
    pub value: u32,
}

impl Event {
    pub fn decode(b: &[u8]) -> Option<Self> {
        if b.len() < EVENT_LEN {
            return None;
        }
        Some(Self {
            ty: u16::from_le_bytes([b[0], b[1]]),
            code: u16::from_le_bytes([b[2], b[3]]),
            value: u32::from_le_bytes([b[4], b[5], b[6], b[7]]),
        })
    }

    pub fn encode(&self) -> [u8; EVENT_LEN] {
        let mut b = [0u8; EVENT_LEN];
        b[0..2].copy_from_slice(&self.ty.to_le_bytes());
        b[2..4].copy_from_slice(&self.code.to_le_bytes());
        b[4..8].copy_from_slice(&self.value.to_le_bytes());
        b
    }
}

/// `struct virtio_input_devids`.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct DevIds {
    pub bustype: u16,
    pub vendor: u16,
    pub product: u16,
    pub version: u16,
}

impl DevIds {
    pub fn decode(b: &[u8]) -> Option<Self> {
        if b.len() < 8 {
            return None;
        }
        Some(Self {
            bustype: u16::from_le_bytes([b[0], b[1]]),
            vendor: u16::from_le_bytes([b[2], b[3]]),
            product: u16::from_le_bytes([b[4], b[5]]),
            version: u16::from_le_bytes([b[6], b[7]]),
        })
    }
}

/// Test a bit in an `EV_BITS` bitmap.
pub fn bitmap_bit(bitmap: &[u8], bit: usize) -> bool {
    bitmap.get(bit / 8).map(|b| b & (1 << (bit % 8)) != 0).unwrap_or(false)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn event_roundtrip() {
        let e = Event { ty: ev_type::KEY, code: 30, value: 1 };
        assert_eq!(Event::decode(&e.encode()), Some(e));
    }

    #[test]
    fn bitmap_bit_works() {
        let mut b = [0u8; 4];
        b[0] = 0x02;
        assert!(bitmap_bit(&b, 1));
        assert!(!bitmap_bit(&b, 0));
    }
}
