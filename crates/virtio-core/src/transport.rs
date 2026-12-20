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
