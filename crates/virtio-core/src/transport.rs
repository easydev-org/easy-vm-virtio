//! Common transport helpers: queue allocation and notify plumbing shared by MMIO and PCI.

use crate::hal::{DmaBuf, Hal};
use crate::queue::{Layout, SplitQueue};
use crate::status;

/// A transport that can set up queues and notify the device.
pub trait QueueTransport {
    fn setup_queue(&self, index: u16, size: u16, event_idx: bool, hal: &dyn Hal) -> Option<(SplitQueue, Layout)>;
    fn notify(&self, queue_index: u16);
    fn status(&self) -> u8;
    fn set_status(&self, v: u8);
}

impl<'a> QueueTransport for crate::mmio::Mmio<'a> {
    fn setup_queue(&self, index: u16, size: u16, event_idx: bool, hal: &dyn Hal) -> Option<(SplitQueue, Layout)> {
        crate::mmio::Mmio::setup_queue(self, index, size, event_idx, hal)
    }
    fn notify(&self, queue_index: u16) {
        crate::mmio::Mmio::notify(self, queue_index)
    }
    fn status(&self) -> u8 {
        crate::mmio::Mmio::status(self)
    }
    fn set_status(&self, v: u8) {
        crate::mmio::Mmio::set_status(self, v)
    }
}

impl<'a> QueueTransport for crate::pci::VirtioPci<'a> {
    fn setup_queue(&self, index: u16, size: u16, event_idx: bool, hal: &dyn Hal) -> Option<(SplitQueue, Layout)> {
        crate::pci::VirtioPci::setup_queue(self, index, size, event_idx, hal)
    }
    fn notify(&self, queue_index: u16) {
        crate::pci::VirtioPci::notify(self, queue_index)
    }
    fn status(&self) -> u8 {
        crate::pci::VirtioPci::status(self)
    }
    fn set_status(&self, v: u8) {
        crate::pci::VirtioPci::set_status(self, v)
    }
}

/// Transport-agnostic view used by device drivers (virtio-serial, ...).
///
/// Holds either a virtio-mmio slot or a virtio-pci modern function. Both transports expose the
/// same operations the device drivers need.
pub enum DevTransport<'a> {
    Mmio(crate::mmio::Mmio<'a>),
    Pci(crate::pci::VirtioPci<'a>),
}

impl<'a> DevTransport<'a> {
    pub fn device_id(&self) -> u32 {
        match self {
            DevTransport::Mmio(m) => m.device_id,
            DevTransport::Pci(p) => p.virtio_device_id(),
        }
    }

    pub fn status(&self) -> u8 {
        match self {
            DevTransport::Mmio(m) => m.status(),
            DevTransport::Pci(p) => p.status(),
        }
    }

    pub fn set_status(&self, v: u8) {
        match self {
            DevTransport::Mmio(m) => m.set_status(v),
            DevTransport::Pci(p) => p.set_status(v),
        }
    }

    pub fn reset(&self) {
        match self {
            DevTransport::Mmio(m) => m.reset(),
            DevTransport::Pci(p) => p.reset(),
        }
    }

    pub fn device_features(&self) -> u64 {
        match self {
            DevTransport::Mmio(m) => m.device_features(),
            DevTransport::Pci(p) => p.device_features(),
        }
    }

    /// Standard init: reset, ACKNOWLEDGE, DRIVER, negotiate features, FEATURES_OK.
    pub fn init(&self, wanted: u64) -> Option<u64> {
        match self {
            DevTransport::Mmio(m) => m.init(wanted),
            DevTransport::Pci(p) => p.init(wanted),
        }
    }

    pub fn driver_ok(&self) {
        match self {
            DevTransport::Mmio(m) => m.driver_ok(),
            DevTransport::Pci(p) => p.driver_ok(),
        }
    }

    pub fn setup_queue(
        &self,
        index: u16,
        size: u16,
        event_idx: bool,
        hal: &dyn Hal,
    ) -> Option<(SplitQueue, Layout)> {
        match self {
            DevTransport::Mmio(m) => m.setup_queue(index, size, event_idx, hal),
            DevTransport::Pci(p) => p.setup_queue(index, size, event_idx, hal),
        }
    }

    pub fn notify(&self, queue_index: u16) {
        match self {
            DevTransport::Mmio(m) => m.notify(queue_index),
            DevTransport::Pci(p) => p.notify(queue_index),
        }
    }

    /// Resolve the MMIO notify address for `queue_index` (modern PCI only). Callers cache it
    /// at init so the per-I/O hot path does not re-probe the PCI capability list.
    pub fn notify_addr(&self, queue_index: u16) -> Option<usize> {
        match self {
            DevTransport::Mmio(_) => None,
            DevTransport::Pci(p) => p.notify_addr(queue_index),
        }
    }

    /// Read a byte from the device-specific configuration space.
    pub fn config_read8(&self, off: usize) -> Option<u8> {
        match self {
            DevTransport::Mmio(m) => Some(m.config_read8(off)),
            DevTransport::Pci(p) => p.device_config_read8(off),
        }
    }

    /// Write a byte to the device-specific configuration space.
    pub fn config_write8(&self, off: usize, v: u8) -> bool {
        match self {
            DevTransport::Mmio(m) => {
                m.config_write8(off, v);
                true
            }
            DevTransport::Pci(p) => p.device_config_write8(off, v),
        }
    }

    /// Read a 16-bit word from the device-specific configuration space.
    pub fn config_read16(&self, off: usize) -> Option<u16> {
        match self {
            DevTransport::Mmio(m) => Some(m.config_read16(off)),
            DevTransport::Pci(p) => p.device_config_read16(off),
        }
    }

    /// Write a 16-bit word to the device-specific configuration space.
    pub fn config_write16(&self, off: usize, v: u16) -> bool {
        match self {
            DevTransport::Mmio(m) => {
                m.config_write16(off, v);
                true
            }
            DevTransport::Pci(p) => p.device_config_write16(off, v),
        }
    }

    /// Read a 32-bit word from the device-specific configuration space.
    pub fn config_read32(&self, off: usize) -> Option<u32> {
        match self {
            DevTransport::Mmio(m) => Some(m.config_read32(off)),
            DevTransport::Pci(p) => p.device_config_read32(off),
        }
    }

    /// Write a 32-bit word to the device-specific configuration space.
    pub fn config_write32(&self, off: usize, v: u32) -> bool {
        match self {
            DevTransport::Mmio(m) => {
                m.config_write32(off, v);
                true
            }
            DevTransport::Pci(p) => p.device_config_write32(off, v),
        }
    }

    /// Read and acknowledge the interrupt status.
    pub fn ack_interrupt(&self) -> u32 {
        match self {
            DevTransport::Mmio(m) => m.ack_interrupt(),
            DevTransport::Pci(p) => p.read_isr() as u32,
        }
    }
}

/// Mark the device ready (DRIVER_OK).
pub fn driver_ok(t: &dyn QueueTransport) {
    t.set_status(t.status() | status::DRIVER_OK);
}

/// Send a single descriptor chain: publish it and notify `queue_index`.
pub fn submit(q: &mut SplitQueue, t: &dyn QueueTransport, hal: &dyn Hal, head: u16, queue_index: u16) {
    unsafe { q.publish(hal, head) };
    t.notify(queue_index);
}

/// A single DMA buffer plus its descriptor list.
pub struct IoBuf {
    pub buf: DmaBuf,
}

impl IoBuf {
    pub unsafe fn alloc(hal: &dyn Hal, len: usize) -> Option<Self> {
        Some(Self { buf: hal.dma_alloc(len, 4096)? })
    }

    pub unsafe fn free(self, hal: &dyn Hal) {
        hal.dma_free(self.buf);
    }
}
