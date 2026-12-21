//! virtio-balloon (device id 5) wire protocol.
//!
//! Reference: virtio spec 5.5. The device exposes:
//! - config space: `u32 num_pages` (offset 0, target number of 4 KiB pages the guest should
//!   give back to the host) and `u32 actual` (offset 4, pages currently ballooned).
//! - virtqueue 0 (inflateq): device-readable buffers containing an array of little-endian
//!   32-bit physical frame numbers (PFNs) of 4 KiB pages to hand back to the host.
//! - virtqueue 1 (deflateq): same format, pages to take back.
//! - optional statsq (2), free-page-hintq (3), page-poisonq (4).

/// Size of a balloon page in bytes (PFN shift = 12).
pub const PAGE_SIZE: u32 = 4096;

/// Size of `struct virtio_balloon_config` (num_pages + actual).
pub const CONFIG_LEN: usize = 8;

/// Device-specific feature bits (they live below bit 32, in the "low" half).
pub mod feat {
    /// Driver can give hints about free pages (queue 3).
    pub const FREE_PAGE_HINT: u64 = 1 << 3;
    /// Driver supports reporting memory statistics (queue 2).
    pub const STATS_VQ: u64 = 1 << 5;
    /// Device reports the `poison_val` config field (queue 4).
    pub const PAGE_POISON: u64 = 1 << 6;
    /// Device supports `VIRTIO_BALLOON_F_REPORTING`.
    pub const REPORTING: u64 = 1 << 7;
}

/// Pack an array of 4 KiB page frame numbers into little-endian bytes.
pub fn encode_pfns(pfns: &[u32], out: &mut [u8]) -> usize {
    let mut off = 0;
    for &pfn in pfns {
        if off + 4 > out.len() {
            break;
        }
        out[off..off + 4].copy_from_slice(&pfn.to_le_bytes());
        off += 4;
    }
    off
}

/// Decode the 8-byte config space into `(num_pages, actual)`.
pub fn decode_config(bytes: &[u8]) -> (u32, u32) {
    let n = u32::from_le_bytes([bytes[0], bytes[1], bytes[2], bytes[3]]);
    let a = u32::from_le_bytes([bytes[4], bytes[5], bytes[6], bytes[7]]);
    (n, a)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn pfn_encoding_is_little_endian() {
        let mut b = [0u8; 12];
        let n = encode_pfns(&[0x0102_0304, 0x1112_1314], &mut b);
        assert_eq!(n, 8);
        assert_eq!(&b[0..4], &[4, 3, 2, 1]);
        assert_eq!(&b[4..8], &[0x14, 0x13, 0x12, 0x11]);
    }

    #[test]
    fn config_decodes() {
        let mut b = [0u8; 8];
        b[0..4].copy_from_slice(&77u32.to_le_bytes());
        b[4..8].copy_from_slice(&5u32.to_le_bytes());
        assert_eq!(decode_config(&b), (77, 5));
    }
}
