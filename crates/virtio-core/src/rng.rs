//! virtio-rng (device id 4) wire protocol.
//!
//! Reference: virtio spec 5.4. The device has a single virtqueue (0). Each request is one
//! device-writable buffer; the device fills it with random bytes and returns it in the used ring.

/// Maximum bytes requested in a single descriptor.
pub const MAX_REQUEST: usize = 64;

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn request_limit_is_sane() {
        assert!(MAX_REQUEST >= 16 && MAX_REQUEST <= 4096);
    }
}
