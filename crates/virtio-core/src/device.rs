//! Generic virtio device state and feature negotiation.
//!
//! This module is transport-agnostic: it drives a [`crate::mmio::Mmio`] or [`crate::pci::VirtioPci`]
//! through the standard initialisation sequence and exposes the negotiated feature bits.


use crate::status;

/// Minimal transport interface used by [`DeviceState`].
pub trait Transport {
    fn status(&self) -> u8;
    fn set_status(&self, v: u8);
    fn device_features(&self) -> u64;
    fn write_driver_features(&self, f: u64);
    fn reset(&self);
}

impl<'a> Transport for crate::mmio::Mmio<'a> {
    fn status(&self) -> u8 {
        crate::mmio::Mmio::status(self)
    }
    fn set_status(&self, v: u8) {
        crate::mmio::Mmio::set_status(self, v)
    }
    fn device_features(&self) -> u64 {
        crate::mmio::Mmio::device_features(self)
    }
    fn write_driver_features(&self, f: u64) {
        crate::mmio::Mmio::write_driver_features(self, f)
    }
    fn reset(&self) {
        crate::mmio::Mmio::reset(self)
    }
}

/// The generic device state machine.
#[derive(Clone, Copy, Debug, Default)]
pub struct DeviceState {
    pub negotiated: u64,
    pub status: u8,
}

impl DeviceState {
    /// Run the standard init sequence on `t`, requesting `wanted` features.
    pub fn init(t: &dyn Transport, wanted: u64) -> Option<Self> {
        t.reset();
        t.set_status(status::ACKNOWLEDGE);
        t.set_status(status::ACKNOWLEDGE | status::DRIVER);
        let dev = t.device_features();
        let negotiated = dev & wanted;
        t.write_driver_features(negotiated);
        t.set_status(status::ACKNOWLEDGE | status::DRIVER | status::FEATURES_OK);
        if t.status() & status::FEATURES_OK == 0 {
            t.set_status(
                status::ACKNOWLEDGE | status::DRIVER | status::FEATURES_OK | status::FAILED,
            );
            return None;
        }
        Some(Self { negotiated, status: status::ACKNOWLEDGE | status::DRIVER | status::FEATURES_OK })
    }

    /// Mark the device ready (DRIVER_OK).
    pub fn driver_ok(&mut self, t: &dyn Transport) {
        self.status |= status::DRIVER_OK;
        t.set_status(self.status);
    }

    pub fn is_ready(&self) -> bool {
        self.status & status::DRIVER_OK != 0
    }

    pub fn needs_reset(&self) -> bool {
        self.status & status::DEVICE_NEEDS_RESET != 0
    }
}
