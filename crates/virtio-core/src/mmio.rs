//! virtio-mmio (version 2 / modern) transport.
//!
//! Register layout from the virtio 1.0+ specification (section 4.2.2).

use crate::features::*;
use crate::hal::Hal;
use crate::queue::{Layout, SplitQueue};
use crate::status;

pub const MAGIC: u32 = 0x7472_6976; // "virt"
pub const VERSION_MODERN: u32 = 2;

const R_MAGIC: usize = 0x000;
const R_VERSION: usize = 0x004;
const R_DEVICE_ID: usize = 0x008;
const R_VENDOR_ID: usize = 0x00c;
const R_DEVICE_FEATURES: usize = 0x010;
const R_DEVICE_FEATURES_SEL: usize = 0x014;
const R_DRIVER_FEATURES: usize = 0x020;
const R_DRIVER_FEATURES_SEL: usize = 0x024;
const R_QUEUE_SEL: usize = 0x030;
const R_QUEUE_NUM_MAX: usize = 0x034;
const R_QUEUE_NUM: usize = 0x038;
const R_QUEUE_READY: usize = 0x044;
const R_QUEUE_NOTIFY: usize = 0x050;
const R_INTERRUPT_STATUS: usize = 0x060;
const R_INTERRUPT_ACK: usize = 0x064;
const R_STATUS: usize = 0x070;
const R_QUEUE_DESC_LOW: usize = 0x080;
const R_QUEUE_DESC_HIGH: usize = 0x084;
const R_QUEUE_DRIVER_LOW: usize = 0x090;
const R_QUEUE_DRIVER_HIGH: usize = 0x094;
const R_QUEUE_DEVICE_LOW: usize = 0x0a0;
const R_QUEUE_DEVICE_HIGH: usize = 0x0a4;
const R_CONFIG_GENERATION: usize = 0x0b0;
const R_CONFIG: usize = 0x100;

pub struct Mmio<'a> {
    hal: &'a dyn Hal,
    base: usize,
    pub device_id: u32,
    pub version: u32,
    pub vendor_id: u32,
}

impl<'a> Mmio<'a> {
    /// Probe a virtio-mmio slot at `base`. Returns `None` if the magic/version do not match or
    /// the slot is empty (device id 0).
    pub unsafe fn probe(hal: &'a dyn Hal, base: usize) -> Option<Self> {
        let magic = hal.mmio_read32(base + R_MAGIC);
        if magic != MAGIC {
            return None;
        }
        let version = hal.mmio_read32(base + R_VERSION);
        if version != VERSION_MODERN {
            return None;
        }
        let device_id = hal.mmio_read32(base + R_DEVICE_ID);
        if device_id == 0 {
            return None;
        }
        let vendor_id = hal.mmio_read32(base + R_VENDOR_ID);
        Some(Self { hal, base, device_id, version, vendor_id })
    }

    fn r32(&self, off: usize) -> u32 {
        unsafe { self.hal.mmio_read32(self.base + off) }
    }
    fn w32(&self, off: usize, v: u32) {
        unsafe { self.hal.mmio_write32(self.base + off, v) }
    }
    fn r16(&self, off: usize) -> u16 {
        unsafe { self.hal.mmio_read16(self.base + off) }
    }
    fn w16(&self, off: usize, v: u16) {
        unsafe { self.hal.mmio_write16(self.base + off, v) }
    }
    fn r8(&self, off: usize) -> u8 {
        unsafe { self.hal.mmio_read8(self.base + off) }
    }
    fn w8(&self, off: usize, v: u8) {
        unsafe { self.hal.mmio_write8(self.base + off, v) }
    }

    pub fn status(&self) -> u8 {
        self.r32(R_STATUS) as u8
    }

    pub fn set_status(&self, v: u8) {
        self.w32(R_STATUS, v as u32);
    }

    pub fn reset(&self) {
        self.set_status(0);
        while self.status() != 0 {
            self.hal.delay_us(10);
        }
    }

    pub fn device_features(&self) -> u64 {
        self.w32(R_DEVICE_FEATURES_SEL, 0);
        let lo = self.r32(R_DEVICE_FEATURES) as u64;
        self.w32(R_DEVICE_FEATURES_SEL, 1);
        let hi = self.r32(R_DEVICE_FEATURES) as u64;
        lo | (hi << 32)
    }

    pub fn write_driver_features(&self, f: u64) {
        self.w32(R_DRIVER_FEATURES_SEL, 0);
        self.w32(R_DRIVER_FEATURES, f as u32);
        self.w32(R_DRIVER_FEATURES_SEL, 1);
        self.w32(R_DRIVER_FEATURES, (f >> 32) as u32);
    }

    /// Read a byte of device-specific configuration space.
    pub fn config_read8(&self, off: usize) -> u8 {
        unsafe { self.hal.mmio_read8(self.base + R_CONFIG + off) }
    }

    pub fn config_read32(&self, off: usize) -> u32 {
        unsafe { self.hal.mmio_read32(self.base + R_CONFIG + off) }
    }

    pub fn config_write8(&self, off: usize, v: u8) {
        unsafe { self.hal.mmio_write8(self.base + R_CONFIG + off, v) }
    }

    pub fn config_write32(&self, off: usize, v: u32) {
        self.w32(R_CONFIG + off, v)
    }

    pub fn config_read16(&self, off: usize) -> u16 {
        unsafe { self.hal.mmio_read16(self.base + R_CONFIG + off) }
    }

    pub fn config_write16(&self, off: usize, v: u16) {
        unsafe { self.hal.mmio_write16(self.base + R_CONFIG + off, v) }
    }

    pub fn config_generation(&self) -> u32 {
        self.r32(R_CONFIG_GENERATION)
    }

    /// Standard init: reset, ACKNOWLEDGE, DRIVER, negotiate features, FEATURES_OK.
    /// Returns the negotiated features, or `None` if the device rejected them.
    pub fn init(&self, wanted: u64) -> Option<u64> {
        self.reset();
        self.set_status(status::ACKNOWLEDGE);
        self.set_status(status::ACKNOWLEDGE | status::DRIVER);
        let dev = self.device_features();
        let guest = dev & wanted;
        self.write_driver_features(guest);
        let st_before = self.status();
        self.set_status(status::ACKNOWLEDGE | status::DRIVER | status::FEATURES_OK);
        let st_after = self.status();
        if st_before != 3 || st_after & status::FEATURES_OK == 0 {
            self.hal.log(0, "features_ok fail");
            self.set_status(status::ACKNOWLEDGE | status::DRIVER | status::FEATURES_OK | status::FAILED);
            return None;
        }
        Some(guest)
    }

    pub fn driver_ok(&self) {
        self.set_status(self.status() | status::DRIVER_OK);
    }

    pub fn set_failed(&self) {
        self.set_status(self.status() | status::FAILED);
    }

    /// Initialise queue `index` over `mem` with the given `size` (clamped to `QueueNumMax`).
    /// Returns the queue and the negotiated size.
    pub fn setup_queue(
        &self,
        index: u16,
        size: u16,
        event_idx: bool,
        hal: &dyn Hal,
    ) -> Option<(SplitQueue, Layout)> {
        self.w32(R_QUEUE_SEL, index as u32);
        let max = self.r32(R_QUEUE_NUM_MAX);
        if max == 0 {
            return None;
        }
        let mut n = size;
        while n > max as u16 || n > crate::queue::MAX_QUEUE_SIZE as u16 {
            n >>= 1;
        }
        if n == 0 {
            return None;
        }
        // Must be a power of two and >= 1.
        let layout = Layout::new(n, event_idx)?;
        let mem = unsafe { hal.dma_alloc(layout.total_len(), 4096) }?;
        let q = unsafe { SplitQueue::new(mem, layout) }?;
        let base_dma = q.buffer().dma;
        self.w32(R_QUEUE_NUM, n as u32);
        self.w32(R_QUEUE_DESC_LOW, base_dma as u32);
        self.w32(R_QUEUE_DESC_HIGH, (base_dma >> 32) as u32);
        self.w32(R_QUEUE_DRIVER_LOW, (base_dma + layout.avail_off as u64) as u32);
        self.w32(R_QUEUE_DRIVER_HIGH, ((base_dma + layout.avail_off as u64) >> 32) as u32);
        self.w32(R_QUEUE_DEVICE_LOW, (base_dma + layout.used_off as u64) as u32);
        self.w32(R_QUEUE_DEVICE_HIGH, ((base_dma + layout.used_off as u64) >> 32) as u32);
        self.w32(R_QUEUE_READY, 1);
        Some((q, layout))
    }

    /// Notify the device that queue `index` has new buffers.
    pub fn notify(&self, index: u16) {
        self.w32(R_QUEUE_NOTIFY, index as u32);
    }

    /// Read and acknowledge the interrupt status. Returns the raw status bits.
    pub fn ack_interrupt(&self) -> u32 {
        let st = self.r32(R_INTERRUPT_STATUS);
        if st != 0 {
            self.w32(R_INTERRUPT_ACK, st);
        }
        st
    }
}

/// Features the core negotiates by default for a modern virtio-mmio device.
pub const WANTED: u64 = VERSION_1 | RING_INDIRECT_DESC | RING_EVENT_IDX;
