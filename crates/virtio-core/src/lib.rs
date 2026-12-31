//! Portable `no_std` virtio core.
//!
//! This crate contains everything that is independent of the operating system:
//!
//! - [`hal`] — the platform abstraction a per-OS shim must implement.
//! - [`queue`] — the split virtqueue.
//! - [`mmio`] — the virtio-mmio modern transport (microvm).
//! - [`pci`] — the virtio-pci modern transport.
//! - [`device`] — generic device state machine / feature negotiation.
//! - [`evio_channel`] — private easy-virtio channel wire protocol.
//! - [`serial`] — virtio-serial/console wire protocol.
//! - [`blk`] — virtio-blk wire protocol and [`blk_dev`] device driver.
//! - [`rpc`] — a private (non-virtio-spec) host↔guest command protocol that can replace a
//!   userspace agent daemon.
#![cfg_attr(not(feature = "std"), no_std)]
#![allow(clippy::missing_safety_doc)]

#[cfg(all(not(test), feature = "freestanding"))]
#[no_mangle]
pub extern "C" fn rust_eh_personality() {}

#[cfg(all(not(test), feature = "freestanding", not(feature = "std")))]
#[panic_handler]
fn panic(_info: &core::panic::PanicInfo) -> ! {
    loop {}
}

pub mod bench;
pub mod device;
pub mod dma_pool;
pub mod hal;
pub mod mmio;
pub mod net;
pub mod net_dev;
pub mod pci;
pub mod queue;
pub mod rpc;
pub mod rpc_server;
pub mod serial_rpc;
pub mod evio_channel_rpc;
pub mod transport;
pub mod serial;
pub mod serial_dev;
pub mod balloon;
pub mod balloon_dev;
pub mod blk;
pub mod blk_dev;
pub mod rng;
pub mod rng_dev;
pub mod input;
pub mod input_dev;
pub mod evio_channel;
pub mod evio_ctrl;
pub mod evio_channel_dev;
pub mod evio_shmem;
pub mod evio_shmem_dev;
pub mod gpu;
pub mod gpu_dev;
pub mod snd;
pub mod snd_dev;

/// Virtio device type IDs (virtio spec).
pub mod device_id {
    pub const NET: u32 = 1;
    pub const BLOCK: u32 = 2;
    pub const CONSOLE: u32 = 3;
    pub const RNG: u32 = 4;
    pub const BALLOON: u32 = 5;
    pub const GPU: u32 = 16;
    pub const INPUT: u32 = 18;
    pub const SND: u32 = 25;
    pub const SERIAL: u32 = 3;
    /// Private easy-virtio channel device (PCI 1af4:106a).
    pub const EVIO_CHANNEL: u32 = 42;
    /// Private easy-virtio shared-memory device (PCI 1af4:106b).
    pub const EVIO_SHMEM: u32 = 43;
}

/// Common virtio feature bits.
pub mod features {
    pub const NOTIFY_ON_EMPTY: u64 = 1 << 24;
    pub const ANY_LAYOUT: u64 = 1 << 27;
    pub const RING_INDIRECT_DESC: u64 = 1 << 28;
    pub const RING_EVENT_IDX: u64 = 1 << 29;
    pub const VERSION_1: u64 = 1 << 32;
    pub const ACCESS_PLATFORM: u64 = 1 << 33;
    pub const RING_PACKED: u64 = 1 << 34;
    pub const IN_ORDER: u64 = 1 << 35;
    pub const ORDER_PLATFORM: u64 = 1 << 36;
    pub const SR_IOV: u64 = 1 << 37;
    pub const NOTIFICATION_DATA: u64 = 1 << 38;
    // ---- evio dual-mode extension bits (offered only when the host enables [virtio] evio_offer) ----
    // Above Linux's VIRTIO_TRANSPORT_F_END (42), so native OS virtio drivers ignore them and the
    // device stays a standard virtio device. The evio driver requests these bits; the host then
    // unlocks evio-only behaviour (managed mode, shmem data plane, host events).
    pub const EVIO_MANAGED: u64 = 1 << 52;
    pub const EVIO_SHMEM: u64 = 1 << 53;
    pub const EVIO_HOST_EVENTS: u64 = 1 << 54;
    /// Mask of every evio extension bit this core understands.
    pub const EVIO_ALL: u64 = EVIO_MANAGED | EVIO_SHMEM | EVIO_HOST_EVENTS;
}

/// Virtio device status bits.
pub mod status {
    pub const ACKNOWLEDGE: u8 = 1;
    pub const DRIVER: u8 = 2;
    pub const DRIVER_OK: u8 = 4;
    pub const FEATURES_OK: u8 = 8;
    pub const DEVICE_NEEDS_RESET: u8 = 64;
    pub const FAILED: u8 = 128;
}

/// PCI vendor ID of virtio devices.
pub const PCI_VENDOR_VIRTIO: u16 = 0x1af4;
