//! virtio-pci modern (1.0+) transport.
//!
//! Parses the vendor-specific PCI capabilities (common / notify / ISR / device configuration),
//! drives the common configuration structure (device status, feature negotiation, queue setup)
//! and notifies the device. The shim must have mapped every BAR the capabilities refer to and
//! provide the BAR base addresses in [`BarMap`].

use crate::features::*;
use crate::hal::Hal;
use crate::queue::{Layout, SplitQueue};
use crate::status;

/// cfg_type values of the virtio PCI capabilities.
pub const CAP_COMMON: u8 = 1;
pub const CAP_NOTIFY: u8 = 2;
pub const CAP_ISR: u8 = 3;
pub const CAP_DEVICE: u8 = 4;
pub const CAP_PCI_CFG: u8 = 5;

const PCI_CAP_ID_VNDR: u8 = 0x09;
const PCI_STATUS_CAP_LIST: u16 = 0x0010;
const PCI_CAP_PTR: u16 = 0x34;

/// A located virtio PCI capability.
#[derive(Clone, Copy, Debug, Default)]
pub struct Cap {
    pub bar: u8,
    pub offset: u32,
    pub length: u32,
    /// Only meaningful for `CAP_NOTIFY`.
    pub notify_multiplier: u32,
}

/// Parsed virtio-pci capabilities.
#[derive(Clone, Copy, Debug, Default)]
pub struct Caps {
    pub common: Cap,
    pub notify: Cap,
    pub isr: Cap,
    pub device: Option<Cap>,
    pub pci_cfg: Option<Cap>,
}

/// Offsets inside the common configuration structure.
pub mod common {
    pub const DEVICE_FEATURE_SELECT: usize = 0x00;
    pub const DEVICE_FEATURE: usize = 0x04;
    pub const GUEST_FEATURE_SELECT: usize = 0x08;
    pub const GUEST_FEATURE: usize = 0x0c;
    pub const MSIX_CONFIG: usize = 0x10;
    pub const NUM_QUEUES: usize = 0x12;
    pub const DEVICE_STATUS: usize = 0x14;
    pub const CONFIG_GENERATION: usize = 0x15;
    pub const QUEUE_SELECT: usize = 0x16;
    pub const QUEUE_SIZE: usize = 0x18;
    pub const QUEUE_MSIX_VECTOR: usize = 0x1a;
    pub const QUEUE_ENABLE: usize = 0x1c;
    pub const QUEUE_NOTIFY_OFF: usize = 0x1e;
    pub const QUEUE_DESC: usize = 0x20;
    pub const QUEUE_DRIVER: usize = 0x28;
    pub const QUEUE_DEVICE: usize = 0x30;
    pub const QUEUE_NOTIFY_DATA: usize = 0x38;
    pub const QUEUE_RESET: usize = 0x3a;
}

/// Map of PCI BAR index -> MMIO base address (as mapped by the shim).
#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct BarMap {
    pub bases: [usize; 6],
}

impl BarMap {
    pub fn base(&self, bar: u8) -> Option<usize> {
        self.bases.get(bar as usize).copied()
    }
}

/// Locate the virtio capabilities by walking the PCI capability list.
///
/// # Safety
/// `hal` must refer to a valid PCI function and implement PCI config-space access.
pub unsafe fn parse_caps(hal: &dyn Hal) -> Option<Caps> {
    let status = (hal.pci_read_config(0x06, 2) & 0xffff) as u16;
    if status & PCI_STATUS_CAP_LIST == 0 {
        return None;
    }
    let mut ptr = (hal.pci_read_config(PCI_CAP_PTR, 1) & 0xff) as u8;
    let mut caps = Caps::default();
    let mut guard = 0;
    while ptr != 0 && guard < 64 {
        guard += 1;
        let id = (hal.pci_read_config(ptr as u16, 1) & 0xff) as u8;
        let next = (hal.pci_read_config(ptr as u16 + 1, 1) & 0xff) as u8;
        if id == PCI_CAP_ID_VNDR {
            let len = (hal.pci_read_config(ptr as u16 + 2, 1) & 0xff) as u8;
            let cfg_type = (hal.pci_read_config(ptr as u16 + 3, 1) & 0xff) as u8;
            let bar = (hal.pci_read_config(ptr as u16 + 4, 1) & 0xff) as u8;
            let offset = hal.pci_read_config(ptr as u16 + 8, 4);
            let length = hal.pci_read_config(ptr as u16 + 12, 4);
            let notify_multiplier = if cfg_type == CAP_NOTIFY && len >= 20 {
                hal.pci_read_config(ptr as u16 + 16, 4)
            } else {
                0
            };
            let cap = Cap { bar, offset, length, notify_multiplier };
            match cfg_type {
                CAP_COMMON => caps.common = cap,
                CAP_NOTIFY => caps.notify = cap,
                CAP_ISR => caps.isr = cap,
                CAP_DEVICE => caps.device = Some(cap),
                CAP_PCI_CFG => caps.pci_cfg = Some(cap),
                _ => {}
            }
        }
        ptr = next;
    }
    if caps.common.length == 0 || caps.notify.length == 0 {
        return None;
    }
    Some(caps)
}

/// Map a virtio-pci PCI device ID (transitional legacy or modern non-transitional) to the
/// virtio device type ID.
pub fn virtio_device_type(pci_device_id: u32) -> Option<u32> {
    match pci_device_id {
        // Modern non-transitional: 0x1040 + virtio device type.
        0x1040..=0x107f => Some(pci_device_id - 0x1040),
        // Transitional / legacy IDs.
        0x1000 => Some(crate::device_id::NET),
        0x1001 => Some(crate::device_id::BLOCK),
        0x1002 => Some(crate::device_id::BALLOON),
        0x1003 => Some(crate::device_id::CONSOLE),
        0x1005 => Some(crate::device_id::RNG),
        _ => None,
    }
}

/// A virtio-pci function driven over a [`Hal`].
pub struct VirtioPci<'a> {
    hal: &'a dyn Hal,
    pub caps: Caps,
    pub bars: BarMap,
    /// Raw PCI device ID from configuration space.
    pub device_id: u32,
    pub vendor_id: u16,
}

impl<'a> VirtioPci<'a> {
    /// Probe a virtio PCI device. Returns `None` when the device is not virtio-pci modern.
    pub unsafe fn probe(hal: &'a dyn Hal, bars: BarMap) -> Option<Self> {
        let vendor_id = (hal.pci_read_config(0x00, 2) & 0xffff) as u16;
        if vendor_id != crate::PCI_VENDOR_VIRTIO {
            return None;
        }
        let device_id = hal.pci_read_config(0x02, 2) & 0xffff;
        let caps = parse_caps(hal)?;
        if bars.base(caps.common.bar).is_none() || bars.base(caps.notify.bar).is_none() {
            return None;
        }
        Some(Self { hal, caps, bars, device_id, vendor_id })
    }

    /// Virtio device type (e.g. 3 for console/serial), independent of transitional/modern ID.
    pub fn virtio_device_id(&self) -> u32 {
        virtio_device_type(self.device_id).unwrap_or(0)
    }

    fn common_base(&self) -> usize {
        self.bars.base(self.caps.common.bar).unwrap() + self.caps.common.offset as usize
    }
    fn notify_base(&self) -> usize {
        self.bars.base(self.caps.notify.bar).unwrap() + self.caps.notify.offset as usize
    }
    fn isr_base(&self) -> Option<usize> {
        Some(self.bars.base(self.caps.isr.bar)? + self.caps.isr.offset as usize)
    }

    fn common_read8(&self, off: usize) -> u8 {
        unsafe { self.hal.mmio_read8(self.common_base() + off) }
    }
    fn common_write8(&self, off: usize, v: u8) {
        unsafe { self.hal.mmio_write8(self.common_base() + off, v) }
    }
    fn common_read16(&self, off: usize) -> u16 {
        unsafe { self.hal.mmio_read16(self.common_base() + off) }
    }
    fn common_write16(&self, off: usize, v: u16) {
        unsafe { self.hal.mmio_write16(self.common_base() + off, v) }
    }
    fn common_read32(&self, off: usize) -> u32 {
        unsafe { self.hal.mmio_read32(self.common_base() + off) }
    }
    fn common_write32(&self, off: usize, v: u32) {
        unsafe { self.hal.mmio_write32(self.common_base() + off, v) }
    }
    fn common_write64(&self, off: usize, v: u64) {
        self.common_write32(off, v as u32);
        self.common_write32(off + 4, (v >> 32) as u32);
    }

    pub fn status(&self) -> u8 {
        self.common_read8(common::DEVICE_STATUS)
    }

    pub fn set_status(&self, v: u8) {
        self.common_write8(common::DEVICE_STATUS, v);
    }

    pub fn reset(&self) {
        self.set_status(0);
    }

    /// Read the 64-bit device feature set.
    pub fn device_features(&self) -> u64 {
        self.common_write32(common::DEVICE_FEATURE_SELECT, 0);
        let lo = self.common_read32(common::DEVICE_FEATURE) as u64;
        self.common_write32(common::DEVICE_FEATURE_SELECT, 1);
        let hi = self.common_read32(common::DEVICE_FEATURE) as u64;
        lo | (hi << 32)
    }

    pub fn write_guest_features(&self, f: u64) {
        self.common_write32(common::GUEST_FEATURE_SELECT, 0);
        self.common_write32(common::GUEST_FEATURE, f as u32);
        self.common_write32(common::GUEST_FEATURE_SELECT, 1);
        self.common_write32(common::GUEST_FEATURE, (f >> 32) as u32);
    }

    pub fn num_queues(&self) -> u16 {
        self.common_read16(common::NUM_QUEUES)
    }

    pub fn select_queue(&self, idx: u16) {
        self.common_write16(common::QUEUE_SELECT, idx);
    }

    pub fn queue_size(&self) -> u16 {
        self.common_read16(common::QUEUE_SIZE)
    }

    pub fn set_queue_size(&self, size: u16) {
        self.common_write16(common::QUEUE_SIZE, size);
    }

    /// Program the MSI-X vector for the currently selected queue (virtio-pci modern
    /// common cfg 0x1a). Must be called after `select_queue` and before `enable_queue`;
    /// devices interpret NO_VECTOR (0xffff) as "do not raise an interrupt for this
    /// queue", so without this write no completion IRQ is ever injected.
    pub fn set_queue_msix_vector(&self, vector: u16) {
        self.common_write16(common::QUEUE_MSIX_VECTOR, vector);
    }

    pub fn enable_queue(&self, enable: bool) {
        self.common_write16(common::QUEUE_ENABLE, if enable { 1 } else { 0 });
    }

    pub fn queue_notify_off(&self) -> u16 {
        self.common_read16(common::QUEUE_NOTIFY_OFF)
    }

    pub fn set_queue_desc(&self, addr: u64) {
        self.common_write64(common::QUEUE_DESC, addr);
    }

    pub fn set_queue_driver(&self, addr: u64) {
        self.common_write64(common::QUEUE_DRIVER, addr);
    }

    pub fn set_queue_device(&self, addr: u64) {
        self.common_write64(common::QUEUE_DEVICE, addr);
    }

    /// Read and clear the ISR status (returns 0 when there was no interrupt).
    pub fn read_isr(&self) -> u8 {
        match self.isr_base() {
            Some(b) => unsafe { self.hal.mmio_read8(b) },
            None => 0,
        }
    }

    /// Resolve the MMIO address the driver writes a 16-bit notify value to for queue
    /// `queue_index` (selects the queue to read QUEUE_NOTIFY_OFF, then caches the result in
    /// callers that do not want to re-probe caps per I/O). Returns None for MMIO devices.
    pub fn notify_addr(&self, queue_index: u16) -> Option<usize> {
        self.select_queue(queue_index);
        let off = self.queue_notify_off() as usize;
        Some(self.notify_base() + off * self.caps.notify.notify_multiplier as usize)
    }

    /// Notify the device that queue `queue_index` has new buffers.
    pub fn notify(&self, queue_index: u16) {
        // QUEUE_NOTIFY_OFF belongs to the selected queue: select it first.
        self.select_queue(queue_index);
        let off = self.queue_notify_off() as usize;
        let addr = self.notify_base() + off * self.caps.notify.notify_multiplier as usize;
        unsafe { self.hal.mmio_write16(addr, queue_index) };
    }

    /// Read a byte from the device-specific configuration space.
    pub fn device_config_read8(&self, off: usize) -> Option<u8> {
        let c = self.caps.device?;
        if (off as u32) >= c.length {
            return None;
        }
        let base = self.bars.base(c.bar)?;
        Some(unsafe { self.hal.mmio_read8(base + c.offset as usize + off) })
    }

    pub fn device_config_read32(&self, off: usize) -> Option<u32> {
        let c = self.caps.device?;
        if (off as u32) + 4 > c.length {
            return None;
        }
        let base = self.bars.base(c.bar)?;
        Some(unsafe { self.hal.mmio_read32(base + c.offset as usize + off) })
    }

    pub fn device_config_write32(&self, off: usize, v: u32) -> bool {
        let Some(c) = self.caps.device else { return false };
        if (off as u32) + 4 > c.length {
            return false;
        }
        let Some(base) = self.bars.base(c.bar) else { return false };
        unsafe { self.hal.mmio_write32(base + c.offset as usize + off, v) };
        true
    }

    pub fn device_config_read16(&self, off: usize) -> Option<u16> {
        let c = self.caps.device?;
        if (off as u32) + 2 > c.length {
            return None;
        }
        let base = self.bars.base(c.bar)?;
        Some(unsafe { self.hal.mmio_read16(base + c.offset as usize + off) })
    }

    pub fn device_config_write16(&self, off: usize, v: u16) -> bool {
        let Some(c) = self.caps.device else { return false };
        if (off as u32) + 2 > c.length {
            return false;
        }
        let Some(base) = self.bars.base(c.bar) else { return false };
        unsafe { self.hal.mmio_write16(base + c.offset as usize + off, v) };
        true
    }

    pub fn device_config_write8(&self, off: usize, v: u8) -> bool {
        let Some(c) = self.caps.device else { return false };
        if (off as u32) >= c.length {
            return false;
        }
        let Some(base) = self.bars.base(c.bar) else { return false };
        unsafe { self.hal.mmio_write8(base + c.offset as usize + off, v) };
        true
    }

    /// Standard modern init: reset, ACKNOWLEDGE, DRIVER, negotiate features, FEATURES_OK.
    pub fn init(&self, wanted: u64) -> Option<u64> {
        self.reset();
        self.set_status(status::ACKNOWLEDGE);
        self.set_status(status::ACKNOWLEDGE | status::DRIVER);
        let dev = self.device_features();
        let guest = dev & wanted;
        self.write_guest_features(guest);
        let st = status::ACKNOWLEDGE | status::DRIVER | status::FEATURES_OK;
        self.set_status(st);
        if self.status() & status::FEATURES_OK == 0 {
            self.set_status(st | status::FAILED);
            return None;
        }
        Some(guest)
    }

    pub fn driver_ok(&self) {
        self.set_status(self.status() | status::DRIVER_OK);
    }

    /// Initialise queue `index` over a freshly allocated DMA buffer.
    pub fn setup_queue(
        &self,
        index: u16,
        size: u16,
        event_idx: bool,
        hal: &dyn Hal,
    ) -> Option<(SplitQueue, Layout)> {
        self.select_queue(index);
        let max = self.queue_size();
        if max == 0 {
            return None;
        }
        let mut n = size;
        while n > max || n > crate::queue::MAX_QUEUE_SIZE as u16 {
            n >>= 1;
        }
        if n == 0 {
            return None;
        }
        let layout = Layout::new(n, event_idx)?;
        let mem = unsafe { hal.dma_alloc(layout.total_len(), 4096) }?;
        let q = unsafe { SplitQueue::new(mem, layout) }?;
        let base_dma = q.buffer().dma;
        self.set_queue_size(n);
        self.set_queue_desc(base_dma);
        self.set_queue_driver(base_dma + layout.avail_off as u64);
        self.set_queue_device(base_dma + layout.used_off as u64);
        // Use MSI-X vector 0 for this queue (the driver/shim allocates the vector and
        // enables MSI-X on the PCI function; leaving queue_msix_vector at NO_VECTOR made
        // the device suppress every completion interrupt).
        self.set_queue_msix_vector(1);
        self.enable_queue(true);
        Some((q, layout))
    }
}

/// Features that this core always wants when offered.
pub const CORE_WANTED_FEATURES: u64 = VERSION_1 | RING_INDIRECT_DESC | RING_EVENT_IDX;
