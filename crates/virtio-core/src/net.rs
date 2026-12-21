//! virtio-net (device id 1) wire protocol.
//!
//! Reference: virtio spec 5.1. With VIRTIO_F_VERSION_1 the packet header is always the
//! 12-byte `struct virtio_net_hdr`:
//!
//! ```text
//! u8  flags; u8 gso_type; u16 hdr_len; u16 gso_size; u16 csum_start; u16 csum_offset;
//! u16 num_buffers;
//! ```
//!
//! Queues: 0 = receiveq1 (device-writable frames), 1 = transmitq1 (device-readable frames),
//! 4 = controlq (optional). Device configuration space (little-endian):
//! - offset 0: `u8 mac[6]` (valid when [`feat::MAC`] is negotiated)
//! - offset 6: `u16 status` (when [`feat::STATUS`] is negotiated)
//! - offset 8: `u16 max_virtqueue_pairs` (when [`feat::MQ`] is negotiated)
//! - offset 10: `u16 mtu` (when [`feat::MTU`] is negotiated)

/// Length of `struct virtio_net_hdr` under VIRTIO_F_VERSION_1.
pub const HDR_LEN: usize = 12;

/// Device-specific feature bits (below bit 32).
pub mod feat {
    pub const CSUM: u64 = 1 << 0;
    pub const GUEST_CSUM: u64 = 1 << 1;
    pub const CTRL_GUEST_OFFLOADS: u64 = 1 << 2;
    pub const MTU: u64 = 1 << 3;
    pub const MAC: u64 = 1 << 5;
    pub const GSO: u64 = 1 << 6;
    pub const MRG_RXBUF: u64 = 1 << 15;
    pub const STATUS: u64 = 1 << 16;
    pub const CTRL_VQ: u64 = 1 << 17;
    pub const CTRL_RX: u64 = 1 << 18;
    pub const MQ: u64 = 1 << 22;
    /// Driver announces itself ready to receive (device-readable control q).
    pub const GUEST_ANNOUNCE: u64 = 1 << 21;
    /// Device reports link status in the `status` config field.
    pub const STATUS_LINK_UP: u16 = 1;
    /// Device reports announce status.
    pub const STATUS_ANNOUNCE: u16 = 2;
}

/// Device config-space offsets.
pub mod cfg {
    pub const MAC: usize = 0;
    pub const STATUS: usize = 6;
    pub const MAX_VQ_PAIRS: usize = 8;
    pub const MTU: usize = 10;
}

/// Ethernet header length (without VLAN tag).
pub const ETH_HDR_LEN: usize = 14;

/// Encode an Ethernet frame into `out`: zeroed 12-byte virtio-net header + frame bytes.
/// Returns the total length written, or 0 if it does not fit.
pub fn encode_frame(frame: &[u8], out: &mut [u8]) -> usize {
    let total = HDR_LEN + frame.len();
    if total > out.len() {
        return 0;
    }
    for b in &mut out[..HDR_LEN] {
        *b = 0;
    }
    out[HDR_LEN..total].copy_from_slice(frame);
    total
}

/// Extract the Ethernet frame from a received buffer (strips the virtio-net header).
pub fn decode_frame(buf: &[u8]) -> &[u8] {
    if buf.len() <= HDR_LEN {
        &[]
    } else {
        &buf[HDR_LEN..]
    }
}

/// Parse the 6-byte MAC address config field.
pub fn decode_mac(b: &[u8]) -> [u8; 6] {
    let mut m = [0u8; 6];
    for i in 0..6 {
        if i < b.len() {
            m[i] = b[i];
        }
    }
    m
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn frame_roundtrip() {
        let frame = [0xffu8; 60];
        let mut buf = [0xaa; 128];
        let n = encode_frame(&frame, &mut buf);
        assert_eq!(n, HDR_LEN + 60);
        assert_eq!(&buf[..HDR_LEN], &[0u8; HDR_LEN]);
        assert_eq!(decode_frame(&buf[..n]), &frame);
    }

    #[test]
    fn mac_decodes() {
        assert_eq!(decode_mac(&[0x52, 0x54, 0, 0x12, 0x34, 0x56]), [0x52, 0x54, 0, 0x12, 0x34, 0x56]);
    }
}
