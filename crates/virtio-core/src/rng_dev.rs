//! virtio-rng device driver with a C ABI for shims.
//!
//! Brings up a virtio-rng device (PCI modern or MMIO), negotiates features, and provides a
//! synchronous (polled) `virtio_rng_read()` over queue 0 using a single device-writable
//! descriptor. All state lives in a static, so shims can call from a kernel thread with a small
//! stack.

use crate::features::*;
use crate::hal::{DmaBuf, Hal};
use crate::pci::{BarMap, VirtioPci};
use crate::queue::{SplitQueue, DESC_F_WRITE};
use crate::rng::MAX_REQUEST;
use crate::serial_dev::HalPtr;
use crate::transport::DevTransport;
use core::sync::atomic::{AtomicBool, Ordering};

/// Where the virtio-rng device lives.
#[derive(Clone, Copy)]
pub enum RngTransportCfg {
    Mmio { base: usize },
    Pci { bars: BarMap },
}

struct RngState {
    hal: HalPtr,
    cfg: RngTransportCfg,
    queue: Option<SplitQueue>,
    event_idx: bool,
    negotiated: u64,
    buf: Option<DmaBuf>,
    in_use: bool,
}

static mut RNG: Option<RngState> = None;
static IN_USE: AtomicBool = AtomicBool::new(false);

fn transport<'a>(hal: &'a HalPtr, cfg: &RngTransportCfg) -> Option<DevTransport<'a>> {
    match *cfg {
        RngTransportCfg::Mmio { base } => {
            Some(DevTransport::Mmio(unsafe { crate::mmio::Mmio::probe(hal, base) }?))
        }
        RngTransportCfg::Pci { bars } => {
            Some(DevTransport::Pci(unsafe { VirtioPci::probe(hal, bars) }?))
        }
    }
}

impl RngState {
    fn init(&mut self) -> bool {
        let wanted = VERSION_1 | RING_INDIRECT_DESC | RING_EVENT_IDX | EVIO_ALL;
        let negotiated = {
            let t = match transport(&self.hal, &self.cfg) {
                Some(t) => t,
                None => return false,
            };
            if t.device_id() != crate::device_id::RNG {
                return false;
            }
            match t.init(wanted) {
                Some(f) => f,
                None => return false,
            }
        };
        self.negotiated = negotiated;
        self.event_idx = negotiated & RING_EVENT_IDX != 0;
        let event_idx = self.event_idx;
        let (q, _) = {
            let t = match transport(&self.hal, &self.cfg) {
                Some(t) => t,
                None => return false,
            };
            match t.setup_queue(0, 64, event_idx, &self.hal) {
                Some(v) => v,
                None => return false,
            }
        };
        self.queue = Some(q);
        let Some(buf) = (unsafe { self.hal.dma_alloc(MAX_REQUEST, 16) }) else {
            return false;
        };
        self.buf = Some(buf);
        self.in_use = false;
        if let Some(t) = transport(&self.hal, &self.cfg) {
            t.driver_ok();
        }
        true
    }

    fn read(&mut self, out: &mut [u8]) -> i32 {
        if self.in_use {
            return -16; // EBUSY
        }
        let Some(b) = self.buf else { return -19 };
        let Some(q) = self.queue.as_mut() else { return -19 };
        let Some(head) = q.alloc_desc() else { return -16 };
        q.set_desc(head, b.dma, MAX_REQUEST as u32, DESC_F_WRITE, u16::MAX);
        unsafe { q.publish(&self.hal, head) };
        if let Some(t) = transport(&self.hal, &self.cfg) {
            t.notify(0);
        }
        self.in_use = true;

        let mut spins = 0u32;
        loop {
            if let Some((id, len)) = self.queue.as_mut().and_then(|q| q.pop_used(&self.hal)) {
                if let Some(q) = self.queue.as_mut() {
                    q.free_chain(id as u16);
                }
                unsafe { self.hal.dma_sync_for_cpu(&b) };
                self.in_use = false;
                let n = (len as usize).min(MAX_REQUEST).min(out.len());
                if n > 0 {
                    unsafe { core::ptr::copy_nonoverlapping(b.virt, out.as_mut_ptr(), n) };
                }
                return n as i32;
            }
            spins += 1;
            if spins > 5_000_000 {
                self.in_use = false;
                return -5; // EIO timeout
            }
            self.hal.delay_us(50);
        }
    }
}

fn with_dev<R>(f: impl FnOnce(&mut RngState) -> R) -> Option<R> {
    unsafe {
        let ptr = core::ptr::addr_of_mut!(RNG);
        (*ptr).as_mut().map(f)
    }
}

/// C ABI: initialise a virtio-rng PCI modern device. Returns 0 on success, negative on error.
#[no_mangle]
pub unsafe extern "C" fn virtio_rng_init_pci(hal: *const crate::hal::HalTable, bars: *const BarMap) -> i32 {
    if hal.is_null() || bars.is_null() || IN_USE.swap(true, Ordering::SeqCst) {
        return -1;
    }
    let mut st = RngState {
        hal: HalPtr(hal),
        cfg: RngTransportCfg::Pci { bars: *bars },
        queue: None,
        event_idx: false,
        negotiated: 0,
        buf: None,
        in_use: false,
    };
    if !st.init() {
        IN_USE.store(false, Ordering::SeqCst);
        return -2;
    }
    RNG = Some(st);
    0
}

/// C ABI: initialise a virtio-rng MMIO device at `base`. Returns 0 on success, negative on error.
#[no_mangle]
pub unsafe extern "C" fn virtio_rng_init(hal: *const crate::hal::HalTable, base: usize) -> i32 {
    if hal.is_null() || IN_USE.swap(true, Ordering::SeqCst) {
        return -1;
    }
    let mut st = RngState {
        hal: HalPtr(hal),
        cfg: RngTransportCfg::Mmio { base },
        queue: None,
        event_idx: false,
        negotiated: 0,
        buf: None,
        in_use: false,
    };
    if !st.init() {
        IN_USE.store(false, Ordering::SeqCst);
        return -2;
    }
    RNG = Some(st);
    0
}

/// C ABI: fill `buf[..len]` with random bytes. Returns bytes filled or negative.
#[no_mangle]
pub unsafe extern "C" fn virtio_rng_read(buf: *mut u8, len: usize) -> i32 {
    if buf.is_null() || len == 0 {
        return -1;
    }
    let out = core::slice::from_raw_parts_mut(buf, len);
    let mut done = 0usize;
    while done < len {
        let n = (len - done).min(MAX_REQUEST);
        let rc = with_dev(|d| d.read(&mut out[done..done + n])).unwrap_or(-1);
        if rc < 0 {
            return if done > 0 { done as i32 } else { rc };
        }
        if rc == 0 {
            break;
        }
        done += rc as usize;
    }
    done as i32
}

/// C ABI: negotiated feature bits (low 64).
#[no_mangle]
pub unsafe extern "C" fn virtio_rng_features() -> u64 {
    with_dev(|d| d.negotiated).unwrap_or(0)
}

/// C ABI: tear down the device.
#[no_mangle]
pub unsafe extern "C" fn virtio_rng_shutdown() {
    if let Some(d) = RNG.take() {
        if let Some(t) = transport(&d.hal, &d.cfg) {
            t.reset();
        }
        if let Some(q) = d.queue {
            d.hal.dma_free(*q.buffer());
        }
        if let Some(b) = d.buf {
            d.hal.dma_free(b);
        }
    }
    IN_USE.store(false, Ordering::SeqCst);
}

#[cfg(test)]
mod tests {
    #[test]
    fn rng_abi_links() {
        // Host unit tests only check the protocol helpers; the device needs QEMU.
        assert_eq!(super::MAX_REQUEST, 64);
    }
}
