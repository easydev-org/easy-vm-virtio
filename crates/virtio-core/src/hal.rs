//! Platform abstraction.
//!
//! Every per-OS shim implements [`Hal`] (directly or via the C ABI [`HalTable`]) and provides the
//! MMIO / DMA / time primitives the core needs. The core never allocates memory on its own and
//! never touches OS APIs.

use core::ffi::c_void;

/// A DMA-capable buffer. `virt` is the CPU-visible pointer, `dma` the device-visible address
/// (physical address or IOVA), `len` its size in bytes.
#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct DmaBuf {
    pub virt: *mut u8,
    pub dma: u64,
    pub len: usize,
}

unsafe impl Send for DmaBuf {}
unsafe impl Sync for DmaBuf {}

impl DmaBuf {
    pub fn as_slice(&self) -> &[u8] {
        unsafe { core::slice::from_raw_parts(self.virt, self.len) }
    }

    pub fn as_mut_slice(&mut self) -> &mut [u8] {
        unsafe { core::slice::from_raw_parts_mut(self.virt, self.len) }
    }
}

/// Platform primitives.
///
/// `mmio_*` take an absolute MMIO address (BAR base / MMIO region base already added by the
/// transport). The shim maps the region once and adds the offset.
pub trait Hal {
    unsafe fn mmio_read8(&self, addr: usize) -> u8;
    unsafe fn mmio_write8(&self, addr: usize, value: u8);
    unsafe fn mmio_read16(&self, addr: usize) -> u16;
    unsafe fn mmio_write16(&self, addr: usize, value: u16);
    unsafe fn mmio_read32(&self, addr: usize) -> u32;
    unsafe fn mmio_write32(&self, addr: usize, value: u32);

    /// Read/write the PCI configuration space of the device (virtio-pci transport).
    unsafe fn pci_read_config(&self, offset: u16, len: u8) -> u32;
    unsafe fn pci_write_config(&self, offset: u16, len: u8, value: u32);

    /// Allocate `len` bytes of DMA-capable, physically contiguous memory aligned to `align`.
    unsafe fn dma_alloc(&self, len: usize, align: usize) -> Option<DmaBuf>;
    unsafe fn dma_free(&self, buf: DmaBuf);
    /// Flush CPU writes to the buffer before handing it to the device (no-op on coherent DMA).
    unsafe fn dma_sync_for_device(&self, buf: &DmaBuf);
    /// Invalidate CPU caches after the device wrote the buffer (no-op on coherent DMA).
    unsafe fn dma_sync_for_cpu(&self, buf: &DmaBuf);

    /// Monotonic time in microseconds (used for timeouts only).
    fn now_us(&self) -> u64;
    /// Busy-wait for `us` microseconds.
    fn delay_us(&self, us: u32);

    fn page_size(&self) -> usize;
    /// Log a line (level 0=err, 1=warn, 2=info, 3=debug).
    fn log(&self, level: u8, msg: &str);
}

/// C ABI view of the HAL for shims written in C (BSD/Windows/Linux initramfs).
///
/// [`HalTableAdapter`] wraps a `HalTable` back into a [`Hal`], so the core is identical for Rust
/// and C shims.
#[repr(C)]
#[derive(Clone, Copy)]
pub struct HalTable {
    pub ctx: *mut c_void,
    pub mmio_read8: unsafe extern "C" fn(*mut c_void, usize) -> u8,
    pub mmio_write8: unsafe extern "C" fn(*mut c_void, usize, u8),
    pub mmio_read16: unsafe extern "C" fn(*mut c_void, usize) -> u16,
    pub mmio_write16: unsafe extern "C" fn(*mut c_void, usize, u16),
    pub mmio_read32: unsafe extern "C" fn(*mut c_void, usize) -> u32,
    pub mmio_write32: unsafe extern "C" fn(*mut c_void, usize, u32),
    pub pci_read_config: unsafe extern "C" fn(*mut c_void, u16, u8) -> u32,
    pub pci_write_config: unsafe extern "C" fn(*mut c_void, u16, u8, u32),
    pub dma_alloc: unsafe extern "C" fn(*mut c_void, usize, usize, *mut DmaBuf) -> bool,
    pub dma_free: unsafe extern "C" fn(*mut c_void, *const DmaBuf),
    pub dma_sync_for_device: unsafe extern "C" fn(*mut c_void, *const DmaBuf),
    pub dma_sync_for_cpu: unsafe extern "C" fn(*mut c_void, *const DmaBuf),
    pub now_us: extern "C" fn(*mut c_void) -> u64,
    pub delay_us: extern "C" fn(*mut c_void, u32),
    pub page_size: extern "C" fn(*mut c_void) -> usize,
    pub log: extern "C" fn(*mut c_void, u8, *const u8, usize),
}

/// Adapter that turns a C [`HalTable`] into a Rust [`Hal`].
pub struct HalTableAdapter(pub HalTable);

impl Hal for HalTableAdapter {
    unsafe fn mmio_read8(&self, a: usize) -> u8 { (self.0.mmio_read8)(self.0.ctx, a) }
    unsafe fn mmio_write8(&self, a: usize, v: u8) { (self.0.mmio_write8)(self.0.ctx, a, v) }
    unsafe fn mmio_read16(&self, a: usize) -> u16 { (self.0.mmio_read16)(self.0.ctx, a) }
    unsafe fn mmio_write16(&self, a: usize, v: u16) { (self.0.mmio_write16)(self.0.ctx, a, v) }
    unsafe fn mmio_read32(&self, a: usize) -> u32 { (self.0.mmio_read32)(self.0.ctx, a) }
    unsafe fn mmio_write32(&self, a: usize, v: u32) { (self.0.mmio_write32)(self.0.ctx, a, v) }
    unsafe fn pci_read_config(&self, o: u16, l: u8) -> u32 { (self.0.pci_read_config)(self.0.ctx, o, l) }
    unsafe fn pci_write_config(&self, o: u16, l: u8, v: u32) { (self.0.pci_write_config)(self.0.ctx, o, l, v) }
    unsafe fn dma_alloc(&self, len: usize, align: usize) -> Option<DmaBuf> {
        let mut b = DmaBuf { virt: core::ptr::null_mut(), dma: 0, len: 0 };
        if (self.0.dma_alloc)(self.0.ctx, len, align, &mut b) { Some(b) } else { None }
    }
    unsafe fn dma_free(&self, b: DmaBuf) { (self.0.dma_free)(self.0.ctx, &b) }
    unsafe fn dma_sync_for_device(&self, b: &DmaBuf) { (self.0.dma_sync_for_device)(self.0.ctx, b) }
    unsafe fn dma_sync_for_cpu(&self, b: &DmaBuf) { (self.0.dma_sync_for_cpu)(self.0.ctx, b) }
    fn now_us(&self) -> u64 { (self.0.now_us)(self.0.ctx) }
    fn delay_us(&self, us: u32) { (self.0.delay_us)(self.0.ctx, us) }
    fn page_size(&self) -> usize { (self.0.page_size)(self.0.ctx) }
    fn log(&self, level: u8, msg: &str) { (self.0.log)(self.0.ctx, level, msg.as_ptr(), msg.len()) }
}
