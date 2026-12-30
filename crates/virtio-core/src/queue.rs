//! Split virtqueue (virtio 1.0+).
//!
//! The ring lives in a single DMA buffer supplied by the caller (allocated through [`Hal`]).
//! The queue never allocates; the free list is threaded through the `next` field of free
//! descriptors.

use crate::hal::{DmaBuf, Hal};
use core::sync::atomic::{fence, Ordering};

pub const DESC_F_NEXT: u16 = 1;
pub const DESC_F_WRITE: u16 = 2;
pub const DESC_F_INDIRECT: u16 = 4;

/// One entry of an indirect descriptor table (`struct virtq_desc`).
#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct IndirectDesc {
    pub addr: u64,
    pub len: u32,
    pub flags: u16,
    pub next: u16,
}

/// Write `entries` as a little-endian virtio descriptor table into `table`
/// (returns false when the buffer is too small).
pub fn write_indirect_table(table: &DmaBuf, entries: &[IndirectDesc]) -> bool {
    if table.virt.is_null() || entries.is_empty() || entries.len() > 128 || table.len < entries.len() * 16 {
        return false;
    }
    for (i, e) in entries.iter().enumerate() {
        let b = unsafe { table.virt.add(i * 16) };
        unsafe {
            core::ptr::copy_nonoverlapping(e.addr.to_le_bytes().as_ptr(), b, 8);
            core::ptr::copy_nonoverlapping(e.len.to_le_bytes().as_ptr(), b.add(8), 4);
            core::ptr::copy_nonoverlapping(e.flags.to_le_bytes().as_ptr(), b.add(12), 2);
            core::ptr::copy_nonoverlapping(e.next.to_le_bytes().as_ptr(), b.add(14), 2);
        }
    }
    true
}

/// Maximum queue size supported by this implementation.
pub const MAX_QUEUE_SIZE: usize = 1024;

#[repr(C)]
#[derive(Clone, Copy, Default)]
struct Desc {
    addr: u64,
    len: u32,
    flags: u16,
    next: u16,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
struct UsedElem {
    id: u32,
    len: u32,
}

/// Byte offsets of the three rings inside the queue buffer.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Layout {
    pub desc_off: usize,
    pub avail_off: usize,
    pub used_off: usize,
    pub size: u16,
    pub event_idx: bool,
}

impl Layout {
    pub fn new(size: u16, event_idx: bool) -> Option<Self> {
        if size == 0 || size > MAX_QUEUE_SIZE as u16 || !size.is_power_of_two() {
            return None;
        }
        let n = size as usize;
        let desc_off = 0;
        let avail_off = align_up(n * 16, 2);
        // avail: flags(2) + idx(2) + ring(2*n) + used_event(2 if event_idx)
        let avail_len = 4 + 2 * n + if event_idx { 2 } else { 0 };
        let used_off = align_up(avail_off + avail_len, 4);
        Some(Self { desc_off, avail_off, used_off, size, event_idx })
    }

    pub fn used_len(&self) -> usize {
        // used: flags(2) + idx(2) + ring(8*n) + avail_event(2 if event_idx)
        4 + 8 * self.size as usize + if self.event_idx { 2 } else { 0 }
    }

    pub fn total_len(&self) -> usize {
        self.used_off + self.used_len()
    }
}

fn align_up(v: usize, a: usize) -> usize {
    (v + a - 1) & !(a - 1)
}

/// A split virtqueue.
pub struct SplitQueue {
    pub layout: Layout,
    mem: DmaBuf,
    free_head: u16,
    num_free: u16,
    last_used_idx: u16,
    avail_idx: u16,
}

impl SplitQueue {
    /// Initialise a queue over `mem` (size must be at least `layout.total_len()`).
    ///
    /// # Safety
    /// `mem` must be a DMA buffer exclusively owned by this queue.
    pub unsafe fn new(mem: DmaBuf, layout: Layout) -> Option<Self> {
        if mem.len < layout.total_len() {
            return None;
        }
        let n = layout.size as usize;
        let base = mem.virt;
        core::ptr::write_bytes(base, 0, layout.total_len());
        for i in 0..n {
            let d = desc_ptr(base, &layout, i);
            (*d).next = if i + 1 < n { (i + 1) as u16 } else { u16::MAX };
        }
        Some(Self {
            layout,
            mem,
            free_head: 0,
            num_free: layout.size,
            last_used_idx: 0,
            avail_idx: 0,
        })
    }

    pub fn buffer(&self) -> &DmaBuf {
        &self.mem
    }

    pub fn size(&self) -> u16 {
        self.layout.size
    }

    pub fn free_count(&self) -> u16 {
        self.num_free
    }

    /// Allocate a single descriptor. Returns `None` when the ring is full.
    pub fn alloc_desc(&mut self) -> Option<u16> {
        if self.free_head == u16::MAX {
            return None;
        }
        let head = self.free_head;
        let base = self.mem.virt;
        unsafe {
            let d = desc_ptr(base, &self.layout, head as usize);
            self.free_head = (*d).next;
            (*d).next = u16::MAX;
        }
        self.num_free -= 1;
        Some(head)
    }

    /// Allocate one descriptor that points at an indirect descriptor table
    /// (virtio 1.0 2.6.6: `VIRTQ_DESC_F_INDIRECT`, len = table entries * 16).
    /// Returns the head descriptor.
    pub fn set_indirect(&mut self, table_dma: u64, entries: usize) -> Option<u16> {
        if entries == 0 || entries > 128 {
            return None;
        }
        let head = self.alloc_desc()?;
        self.set_desc(head, table_dma, (entries * 16) as u32, DESC_F_INDIRECT, u16::MAX);
        Some(head)
    }

    /// Fill descriptor `idx`.
    pub fn set_desc(&mut self, idx: u16, addr: u64, len: u32, flags: u16, next: u16) {
        let base = self.mem.virt;
        unsafe {
            let d = desc_ptr(base, &self.layout, idx as usize);
            (*d).addr = addr;
            (*d).len = len;
            (*d).flags = flags;
            (*d).next = next;
        }
    }

    /// Return a descriptor chain (head .. next) to the free list.
    pub fn free_chain(&mut self, head: u16) {
        let base = self.mem.virt;
        let mut cur = head;
        while cur != u16::MAX {
            unsafe {
                let d = desc_ptr(base, &self.layout, cur as usize);
                let next = (*d).next;
                (*d).next = self.free_head;
                self.free_head = cur;
                self.num_free += 1;
                cur = next;
            }
        }
    }

    /// Publish a descriptor chain to the avail ring. The caller is responsible for the
    /// transport notification after this returns.
    ///
    /// # Safety
    /// The descriptors must not be modified after this call until returned in the used ring.
    pub unsafe fn publish(&mut self, hal: &dyn Hal, head: u16) {
        let base = self.mem.virt;
        let avail = base.add(self.layout.avail_off);
        let ring = avail.add(4) as *mut u16;
        let idx = self.avail_idx;
        core::ptr::write_volatile(ring.add((idx as usize) % (self.layout.size as usize)), head);
        self.avail_idx = idx.wrapping_add(1);
        fence(Ordering::SeqCst);
        core::ptr::write_volatile(avail.add(2) as *mut u16, self.avail_idx);
        fence(Ordering::SeqCst);
        hal.dma_sync_for_device(&self.mem);
    }

    /// Pop one used-ring entry. Returns `(descriptor_head, bytes_written)`.
    pub fn pop_used(&mut self, hal: &dyn Hal) -> Option<(u32, u32)> {
        let base = self.mem.virt;
        let used = unsafe { base.add(self.layout.used_off) };
        let idx = unsafe { core::ptr::read_volatile(used.add(2) as *const u16) };
        if idx == self.last_used_idx {
            return None;
        }
        unsafe { hal.dma_sync_for_cpu(&self.mem) };
        let slot = (self.last_used_idx as usize) % (self.layout.size as usize);
        let elem = unsafe { used.add(4).add(slot * 8) as *const UsedElem };
        let e = unsafe { core::ptr::read_volatile(elem) };
        self.last_used_idx = self.last_used_idx.wrapping_add(1);
        fence(Ordering::SeqCst);
        Some((e.id, e.len))
    }

    /// Tell the device whether to send us interrupts for this queue (EVENT_IDX only).
    pub fn set_avail_event(&mut self, hal: &dyn Hal, enable: bool) {
        if !self.layout.event_idx {
            return;
        }
        let base = self.mem.virt;
        let used = unsafe { base.add(self.layout.used_off) };
        let slot = 4 + 8 * self.layout.size as usize;
        let v = if enable { self.last_used_idx.wrapping_add(1) } else { self.last_used_idx };
        unsafe {
            core::ptr::write_volatile(used.add(slot) as *mut u16, v);
        }
        unsafe { hal.dma_sync_for_device(&self.mem) };
    }

    pub fn avail_idx(&self) -> u16 {
        self.avail_idx
    }

    pub fn last_used_idx(&self) -> u16 {
        self.last_used_idx
    }
}

unsafe fn desc_ptr(base: *mut u8, layout: &Layout, i: usize) -> *mut Desc {
    base.add(layout.desc_off + i * 16) as *mut Desc
}
