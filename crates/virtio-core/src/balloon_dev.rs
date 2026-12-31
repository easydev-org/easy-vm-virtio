//! virtio-balloon device driver with a C ABI for shims.
//!
//! Brings up a virtio-balloon device (PCI modern or MMIO), negotiates features, sets up the
//! inflateq (0) and deflateq (1), and lets the shim hand 4 KiB page frame numbers to the device
//! through `virtio_balloon_inflate()` / `virtio_balloon_deflate()`. The driver also maintains the
//! `actual` field in the device configuration space (offset 4), as required by the spec.
//!
//! All state lives in a static, so shims can call from a kernel thread with a small stack.
//! Polled only (no interrupts).

use crate::balloon::{feat, CONFIG_LEN, PAGE_SIZE};
use crate::features::*;
use crate::hal::{DmaBuf, Hal};
use crate::pci::{BarMap, VirtioPci};
use crate::queue::SplitQueue;
use crate::serial_dev::HalPtr;
use crate::transport::DevTransport;
use core::sync::atomic::{AtomicBool, Ordering};

/// Maximum number of PFNs sent in a single queue request.
pub const MAX_PFNS: usize = 256;

/// Where the virtio-balloon device lives.
#[derive(Clone, Copy)]
pub enum BalloonTransportCfg {
    Mmio { base: usize },
    Pci { bars: BarMap },
}

struct BalloonState {
    hal: HalPtr,
    cfg: BalloonTransportCfg,
    inflate: Option<SplitQueue>,
    deflate: Option<SplitQueue>,
    negotiated: u64,
    pfn_buf: Option<DmaBuf>,
    in_use: bool,
    actual: u32,
    num_pages: u32,
}

static mut BALLOON: Option<BalloonState> = None;
static LOCK: AtomicBool = AtomicBool::new(false);

fn transport<'a>(hal: &'a HalPtr, cfg: &BalloonTransportCfg) -> Option<DevTransport<'a>> {
    match *cfg {
        BalloonTransportCfg::Mmio { base } => {
            Some(DevTransport::Mmio(unsafe { crate::mmio::Mmio::probe(hal, base) }?))
        }
        BalloonTransportCfg::Pci { bars } => {
            Some(DevTransport::Pci(unsafe { VirtioPci::probe(hal, bars) }?))
        }
    }
}

impl BalloonState {
    fn init(&mut self) -> bool {
        let wanted = VERSION_1 | RING_INDIRECT_DESC | RING_EVENT_IDX | EVIO_ALL;
        let negotiated = {
            let t = match transport(&self.hal, &self.cfg) {
                Some(t) => t,
                None => return false,
            };
            if t.device_id() != crate::device_id::BALLOON {
                return false;
            }
            match t.init(wanted) {
                Some(f) => f,
                None => return false,
            }
        };
        self.negotiated = negotiated;
        let event_idx = negotiated & RING_EVENT_IDX != 0;
        let (qi, qd) = {
            let t = match transport(&self.hal, &self.cfg) {
                Some(t) => t,
                None => return false,
            };
            let qi = match t.setup_queue(0, 64, event_idx, &self.hal) {
                Some((q, _)) => q,
                None => return false,
            };
            let qd = match t.setup_queue(1, 64, event_idx, &self.hal) {
                Some((q, _)) => q,
                None => return false,
            };
            (qi, qd)
        };
        self.inflate = Some(qi);
        self.deflate = Some(qd);
        let Some(buf) = (unsafe { self.hal.dma_alloc(MAX_PFNS * 4, 16) }) else {
            return false;
        };
        self.pfn_buf = Some(buf);

        // Snapshot the config space before marking DRIVER_OK.
        if let Some(t) = transport(&self.hal, &self.cfg) {
            let n = t.config_read32(0).unwrap_or(0);
            let a = t.config_read32(4).unwrap_or(0);
            self.num_pages = n;
            self.actual = a;
            t.driver_ok();
        }
        true
    }

    fn refresh_config(&mut self) {
        if let Some(t) = transport(&self.hal, &self.cfg) {
            self.num_pages = t.config_read32(0).unwrap_or(self.num_pages);
            self.actual = t.config_read32(4).unwrap_or(self.actual);
        }
    }

    /// Submit `pfns` to queue `qi` (0 inflate, 1 deflate) and wait for completion.
    fn submit(&mut self, qi: u16, pfns: &[u32]) -> i32 {
        if pfns.is_empty() || pfns.len() > MAX_PFNS {
            return -22; // EINVAL
        }
        if self.in_use {
            return -16; // EBUSY
        }
        let Some(b) = self.pfn_buf else { return -19 };
        let len = crate::balloon::encode_pfns(pfns, unsafe {
            core::slice::from_raw_parts_mut(b.virt, MAX_PFNS * 4)
        });
        if len == 0 {
            return -22;
        }
        let q = match qi {
            0 => self.inflate.as_mut(),
            1 => self.deflate.as_mut(),
            _ => None,
        };
        let Some(q) = q else { return -19 };
        let Some(head) = q.alloc_desc() else { return -16 };
        unsafe { self.hal.dma_sync_for_device(&b) };
        // Device-readable buffer with little-endian PFNs.
        q.set_desc(head, b.dma, len as u32, 0, u16::MAX);
        unsafe { q.publish(&self.hal, head) };
        if let Some(t) = transport(&self.hal, &self.cfg) {
            t.notify(qi);
        }
        self.in_use = true;

        let mut spins = 0u32;
        loop {
            let got = match qi {
                0 => self.inflate.as_mut().and_then(|q| q.pop_used(&self.hal)),
                _ => self.deflate.as_mut().and_then(|q| q.pop_used(&self.hal)),
            };
            if let Some((id, _len)) = got {
                match qi {
                    0 => {
                        if let Some(q) = self.inflate.as_mut() {
                            q.free_chain(id as u16);
                        }
                    }
                    _ => {
                        if let Some(q) = self.deflate.as_mut() {
                            q.free_chain(id as u16);
                        }
                    }
                }
                unsafe { self.hal.dma_sync_for_cpu(&b) };
                self.in_use = false;
                // Maintain the `actual` config field as required by the spec.
                if qi == 0 {
                    self.actual = self.actual.saturating_add(pfns.len() as u32);
                } else {
                    self.actual = self.actual.saturating_sub(pfns.len() as u32);
                }
                if let Some(t) = transport(&self.hal, &self.cfg) {
                    let _ = t.config_write32(4, self.actual);
                }
                return pfns.len() as i32;
            }
            spins += 1;
            if spins > 5_000_000 {
                self.in_use = false;
                return -5; // EIO
            }
            self.hal.delay_us(50);
        }
    }
}

fn with_dev<R>(f: impl FnOnce(&mut BalloonState) -> R) -> Option<R> {
    unsafe {
        let ptr = core::ptr::addr_of_mut!(BALLOON);
        (*ptr).as_mut().map(f)
    }
}

unsafe fn init_with(cfg: BalloonTransportCfg, hal: *const crate::hal::HalTable) -> i32 {
    if hal.is_null() || LOCK.swap(true, Ordering::SeqCst) {
        return -1;
    }
    let mut st = BalloonState {
        hal: HalPtr(hal),
        cfg,
        inflate: None,
        deflate: None,
        negotiated: 0,
        pfn_buf: None,
        in_use: false,
        actual: 0,
        num_pages: 0,
    };
    if !st.init() {
        LOCK.store(false, Ordering::SeqCst);
        return -2;
    }
    BALLOON = Some(st);
    0
}

/// C ABI: initialise a virtio-balloon PCI modern device. Returns 0 on success, negative on error.
#[no_mangle]
pub unsafe extern "C" fn virtio_balloon_init_pci(
    hal: *const crate::hal::HalTable,
    bars: *const BarMap,
) -> i32 {
    if bars.is_null() {
        return -1;
    }
    init_with(BalloonTransportCfg::Pci { bars: *bars }, hal)
}

/// C ABI: initialise a virtio-balloon MMIO device at `base`. Returns 0 on success.
#[no_mangle]
pub unsafe extern "C" fn virtio_balloon_init(
    hal: *const crate::hal::HalTable,
    base: usize,
) -> i32 {
    init_with(BalloonTransportCfg::Mmio { base }, hal)
}

/// C ABI: negotiated feature bits (low 64).
#[no_mangle]
pub unsafe extern "C" fn virtio_balloon_features() -> u64 {
    with_dev(|d| d.negotiated).unwrap_or(0)
}

/// C ABI: device config `num_pages` (target number of 4 KiB pages to balloon).
#[no_mangle]
pub unsafe extern "C" fn virtio_balloon_num_pages() -> u32 {
    with_dev(|d| d.num_pages).unwrap_or(0)
}

/// C ABI: device config `actual` (pages currently ballooned as tracked by the driver).
#[no_mangle]
pub unsafe extern "C" fn virtio_balloon_actual() -> u32 {
    with_dev(|d| d.actual).unwrap_or(0)
}

/// C ABI: read the config space again and return `actual` from the device.
#[no_mangle]
pub unsafe extern "C" fn virtio_balloon_config_actual() -> u32 {
    with_dev(|d| {
        d.refresh_config();
        let t = transport(&d.hal, &d.cfg);
        t.and_then(|t| t.config_read32(4)).unwrap_or(d.actual)
    })
    .unwrap_or(0)
}

/// C ABI: inflate (give back to the host) `count` 4 KiB pages described by PFNs.
/// Returns the number submitted, or a negative errno.
#[no_mangle]
pub unsafe extern "C" fn virtio_balloon_inflate(pfns: *const u32, count: usize) -> i32 {
    if pfns.is_null() || count == 0 {
        return -1;
    }
    let slice = core::slice::from_raw_parts(pfns, count);
    let mut done = 0usize;
    while done < slice.len() {
        let n = (slice.len() - done).min(MAX_PFNS);
        let rc = with_dev(|d| d.submit(0, &slice[done..done + n])).unwrap_or(-1);
        if rc < 0 {
            return if done > 0 { done as i32 } else { rc };
        }
        done += rc as usize;
    }
    done as i32
}

/// C ABI: deflate (take back from the host) `count` 4 KiB pages described by PFNs.
#[no_mangle]
pub unsafe extern "C" fn virtio_balloon_deflate(pfns: *const u32, count: usize) -> i32 {
    if pfns.is_null() || count == 0 {
        return -1;
    }
    let slice = core::slice::from_raw_parts(pfns, count);
    let mut done = 0usize;
    while done < slice.len() {
        let n = (slice.len() - done).min(MAX_PFNS);
        let rc = with_dev(|d| d.submit(1, &slice[done..done + n])).unwrap_or(-1);
        if rc < 0 {
            return if done > 0 { done as i32 } else { rc };
        }
        done += rc as usize;
    }
    done as i32
}

/// C ABI: tear down the device.
#[no_mangle]
pub unsafe extern "C" fn virtio_balloon_shutdown() {
    if let Some(d) = BALLOON.take() {
        if let Some(t) = transport(&d.hal, &d.cfg) {
            t.reset();
        }
        for q in [d.inflate, d.deflate].into_iter().flatten() {
            d.hal.dma_free(*q.buffer());
        }
        if let Some(b) = d.pfn_buf {
            d.hal.dma_free(b);
        }
    }
    LOCK.store(false, Ordering::SeqCst);
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn constants() {
        assert_eq!(PAGE_SIZE, 4096);
        assert_eq!(CONFIG_LEN, 8);
        assert_eq!(feat::PAGE_POISON, 1 << 6);
        assert!(MAX_PFNS >= 1);
    }
}
