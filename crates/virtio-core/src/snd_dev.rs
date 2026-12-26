//! virtio-snd device driver with a C ABI for shims.
//!
//! Brings up a virtio-snd device (PCI modern or MMIO), sets up controlq (0) and txq (2), reads
//! the stream/jack/control counts from config space, queries PCM stream info, configures a
//! stream (SET_PARAMS/PREPARE/START/STOP) and plays a silence buffer through txq.

use crate::features::*;
use crate::hal::{DmaBuf, Hal};
use crate::pci::{BarMap, VirtioPci};
use crate::queue::{SplitQueue, DESC_F_NEXT, DESC_F_WRITE};
use crate::serial_dev::HalPtr;
use crate::snd::{cfg, code, pcm_fmt, pcm_rate, CmdBuf, PcmInfo, PCM_INFO_SIZE, VQ_CONTROL, VQ_TX};
use crate::transport::DevTransport;
use core::sync::atomic::{AtomicBool, Ordering};

/// Where the virtio-snd device lives.
#[derive(Clone, Copy)]
pub enum SndTransportCfg {
    Mmio { base: usize },
    Pci { bars: BarMap },
}

const Q_SIZE: u16 = 16;
const RESP_BUF_LEN: usize = 512;
const TX_BUF_LEN: usize = 8192;

struct SndState {
    hal: HalPtr,
    cfg: SndTransportCfg,
    ctrlq: Option<SplitQueue>,
    txq: Option<SplitQueue>,
    negotiated: u64,
    cmd_buf: Option<DmaBuf>,
    resp_buf: Option<DmaBuf>,
    tx_buf: Option<DmaBuf>,
    tx_status: Option<DmaBuf>,
    jacks: u32,
    streams: u32,
    chmaps: u32,
    controls: u32,
}

static mut SND: Option<SndState> = None;
static IN_USE: AtomicBool = AtomicBool::new(false);

fn transport<'a>(hal: &'a HalPtr, cfg: &SndTransportCfg) -> Option<DevTransport<'a>> {
    match *cfg {
        SndTransportCfg::Mmio { base } => {
            Some(DevTransport::Mmio(unsafe { crate::mmio::Mmio::probe(hal, base) }?))
        }
        SndTransportCfg::Pci { bars } => {
            Some(DevTransport::Pci(unsafe { VirtioPci::probe(hal, bars) }?))
        }
    }
}

fn rd32(t: &DevTransport<'_>, off: usize) -> u32 {
    let mut b = [0u8; 4];
    for (i, s) in b.iter_mut().enumerate() {
        *s = t.config_read8(off + i).unwrap_or(0);
    }
    u32::from_le_bytes(b)
}

impl SndState {
    fn init(&mut self) -> bool {
        let wanted = VERSION_1 | RING_INDIRECT_DESC | RING_EVENT_IDX | EVIO_ALL;
        let negotiated = {
            let t = match transport(&self.hal, &self.cfg) {
                Some(t) => t,
                None => return false,
            };
            if t.device_id() != crate::device_id::SND {
                return false;
            }
            match t.init(wanted) {
                Some(f) => f,
                None => return false,
            }
        };
        self.negotiated = negotiated;
        let event_idx = negotiated & RING_EVENT_IDX != 0;
        if let Some(t) = transport(&self.hal, &self.cfg) {
            self.jacks = rd32(&t, cfg::JACKS);
            self.streams = rd32(&t, cfg::STREAMS);
            self.chmaps = rd32(&t, cfg::CHMAPS);
            self.controls = rd32(&t, cfg::CONTROLS);
        }
        let (ctrlq, txq) = {
            let t = match transport(&self.hal, &self.cfg) {
                Some(t) => t,
                None => return false,
            };
            let (c, _) = match t.setup_queue(VQ_CONTROL, Q_SIZE, event_idx, &self.hal) {
                Some(v) => v,
                None => return false,
            };
            let (x, _) = match t.setup_queue(VQ_TX, Q_SIZE, event_idx, &self.hal) {
                Some(v) => v,
                None => return false,
            };
            (c, x)
        };
        self.ctrlq = Some(ctrlq);
        self.txq = Some(txq);
        let (Some(cb), Some(rb), Some(tb), Some(ts)) = (
            unsafe { self.hal.dma_alloc(64, 64) },
            unsafe { self.hal.dma_alloc(RESP_BUF_LEN, 64) },
            unsafe { self.hal.dma_alloc(TX_BUF_LEN, 4096) },
            unsafe { self.hal.dma_alloc(16, 64) },
        ) else {
            return false;
        };
        self.cmd_buf = Some(cb);
        self.resp_buf = Some(rb);
        self.tx_buf = Some(tb);
        self.tx_status = Some(ts);
        if let Some(t) = transport(&self.hal, &self.cfg) {
            t.driver_ok();
        }
        true
    }

    fn control(&mut self, cmd: &[u8], out: *mut u8, cap: usize) -> i32 {
        let (Some(cb), Some(rb)) = (self.cmd_buf, self.resp_buf) else { return -19 };
        let Some(q) = self.ctrlq.as_mut() else { return -19 };
        let Some(h_cmd) = q.alloc_desc() else { return -16 };
        let Some(h_resp) = q.alloc_desc() else { q.free_chain(h_cmd); return -16 };
        let dst = unsafe { core::slice::from_raw_parts_mut(cb.virt, 64) };
        let n = cmd.len().min(64);
        dst[..n].copy_from_slice(&cmd[..n]);
        unsafe {
            core::ptr::write_bytes(rb.virt, 0, RESP_BUF_LEN);
            self.hal.dma_sync_for_device(&cb);
            self.hal.dma_sync_for_device(&rb);
        }
        q.set_desc(h_cmd, cb.dma, n as u32, DESC_F_NEXT, h_resp);
        q.set_desc(h_resp, rb.dma, RESP_BUF_LEN as u32, DESC_F_WRITE, u16::MAX);
        unsafe { q.publish(&self.hal, h_cmd) };
        if let Some(t) = transport(&self.hal, &self.cfg) {
            t.notify(VQ_CONTROL);
        }
        let mut spins = 0u32;
        loop {
            if let Some((id, len)) = self.ctrlq.as_mut().and_then(|q| q.pop_used(&self.hal)) {
                if let Some(q) = self.ctrlq.as_mut() {
                    q.free_chain(id as u16);
                }
                unsafe { self.hal.dma_sync_for_cpu(&rb) };
                let rn = (len as usize).min(RESP_BUF_LEN);
                let data = unsafe { core::slice::from_raw_parts(rb.virt, rn) };
                if crate::snd::resp_code(data) != code::S_OK {
                    return -5;
                }
                if !out.is_null() && cap > 0 {
                    let c = rn.min(cap);
                    unsafe { core::ptr::copy_nonoverlapping(data.as_ptr(), out, c) };
                }
                return rn as i32;
            }
            spins += 1;
            if spins > 5_000_000 {
                return -5;
            }
            self.hal.delay_us(50);
        }
    }

    fn send(&mut self, c: &CmdBuf) -> i32 {
        let rc = self.control(c.as_slice(), core::ptr::null_mut(), 0);
        if rc < 0 { rc } else { 0 }
    }

    fn query_pcm_info(&mut self, stream_id: u32, out: &mut PcmInfo) -> i32 {
        let mut c = CmdBuf::new(code::R_PCM_INFO);
        c.u32(stream_id);
        c.u32(1);
        c.u32(PCM_INFO_SIZE as u32);
        let mut resp = [0u8; RESP_BUF_LEN];
        let n = self.control(c.as_slice(), resp.as_mut_ptr(), RESP_BUF_LEN);
        if n < (4 + PCM_INFO_SIZE) as i32 {
            return if n < 0 { n } else { -5 };
        }
        match PcmInfo::decode(&resp[4..]) {
            Some(info) => {
                *out = info;
                0
            }
            None => -5,
        }
    }

    fn pcm_simple(&mut self, stream_id: u32, cmd_code: u32) -> i32 {
        let mut c = CmdBuf::new(cmd_code);
        c.u32(stream_id);
        self.send(&c)
    }

    /// Play `bytes` of PCM data (already in guest memory) on `stream_id`.
    fn play(&mut self, stream_id: u32, data: *const u8, len: usize) -> i32 {
        if data.is_null() || len == 0 || len > TX_BUF_LEN - 4 {
            return -22;
        }
        let (Some(tb), Some(ts)) = (self.tx_buf, self.tx_status) else { return -19 };
        let Some(q) = self.txq.as_mut() else { return -19 };
        let Some(h_data) = q.alloc_desc() else { return -16 };
        let Some(h_stat) = q.alloc_desc() else { q.free_chain(h_data); return -16 };
        let dst = unsafe { core::slice::from_raw_parts_mut(tb.virt, TX_BUF_LEN) };
        dst[0..4].copy_from_slice(&stream_id.to_le_bytes());
        unsafe { core::ptr::copy_nonoverlapping(data, dst.as_mut_ptr().add(4), len) };
        unsafe {
            core::ptr::write_bytes(ts.virt, 0, 8);
            self.hal.dma_sync_for_device(&tb);
            self.hal.dma_sync_for_device(&ts);
        }
        q.set_desc(h_data, tb.dma, (len + 4) as u32, DESC_F_NEXT, h_stat);
        q.set_desc(h_stat, ts.dma, 8, DESC_F_WRITE, u16::MAX);
        unsafe { q.publish(&self.hal, h_data) };
        if let Some(t) = transport(&self.hal, &self.cfg) {
            t.notify(VQ_TX);
        }
        let mut spins = 0u32;
        loop {
            if let Some((id, _)) = self.txq.as_mut().and_then(|q| q.pop_used(&self.hal)) {
                if let Some(q) = self.txq.as_mut() {
                    q.free_chain(id as u16);
                }
                unsafe { self.hal.dma_sync_for_cpu(&ts) };
                let status = unsafe { core::ptr::read_volatile(ts.virt as *const u32) };
                if status != code::S_OK {
                    return -5;
                }
                return len as i32;
            }
            spins += 1;
            if spins > 5_000_000 {
                return -5;
            }
            self.hal.delay_us(50);
        }
    }
}

fn with_dev<R>(f: impl FnOnce(&mut SndState) -> R) -> Option<R> {
    unsafe {
        let ptr = core::ptr::addr_of_mut!(SND);
        (*ptr).as_mut().map(f)
    }
}

unsafe fn init_with(hal: *const crate::hal::HalTable, cfg: SndTransportCfg) -> i32 {
    if hal.is_null() || IN_USE.swap(true, Ordering::SeqCst) {
        return -1;
    }
    let mut st = SndState {
        hal: HalPtr(hal),
        cfg,
        ctrlq: None,
        txq: None,
        negotiated: 0,
        cmd_buf: None,
        resp_buf: None,
        tx_buf: None,
        tx_status: None,
        jacks: 0,
        streams: 0,
        chmaps: 0,
        controls: 0,
    };
    if !st.init() {
        IN_USE.store(false, Ordering::SeqCst);
        return -2;
    }
    SND = Some(st);
    0
}

/// C ABI: initialise a virtio-snd PCI modern device. Returns 0 on success.
#[no_mangle]
pub unsafe extern "C" fn virtio_snd_init_pci(
    hal: *const crate::hal::HalTable,
    bars: *const BarMap,
) -> i32 {
    if bars.is_null() {
        return -1;
    }
    init_with(hal, SndTransportCfg::Pci { bars: *bars })
}

/// C ABI: initialise a virtio-snd MMIO device at `base`.
#[no_mangle]
pub unsafe extern "C" fn virtio_snd_init(hal: *const crate::hal::HalTable, base: usize) -> i32 {
    init_with(hal, SndTransportCfg::Mmio { base })
}

#[no_mangle]
pub unsafe extern "C" fn virtio_snd_features() -> u64 {
    with_dev(|d| d.negotiated).unwrap_or(0)
}

/// C ABI: config-space counts (jacks/streams/chmaps/controls).
#[no_mangle]
pub unsafe extern "C" fn virtio_snd_counts(jacks: *mut u32, streams: *mut u32, chmaps: *mut u32, controls: *mut u32) -> i32 {
    with_dev(|d| {
        if !jacks.is_null() {
            *jacks = d.jacks;
        }
        if !streams.is_null() {
            *streams = d.streams;
        }
        if !chmaps.is_null() {
            *chmaps = d.chmaps;
        }
        if !controls.is_null() {
            *controls = d.controls;
        }
        0
    })
    .unwrap_or(-1)
}

/// C ABI: query PCM stream `stream_id` info. Writes direction/features/formats/rates/channels.
/// Returns 0 on success.
#[no_mangle]
pub unsafe extern "C" fn virtio_snd_pcm_info(
    stream_id: u32,
    direction: *mut u8,
    features: *mut u32,
    formats: *mut u64,
    rates: *mut u64,
    chmin: *mut u8,
    chmax: *mut u8,
) -> i32 {
    with_dev(|d| {
        let mut info = PcmInfo::default();
        let rc = d.query_pcm_info(stream_id, &mut info);
        if rc != 0 {
            return rc;
        }
        if !direction.is_null() {
            *direction = info.direction;
        }
        if !features.is_null() {
            *features = info.features;
        }
        if !formats.is_null() {
            *formats = info.formats;
        }
        if !rates.is_null() {
            *rates = info.rates;
        }
        if !chmin.is_null() {
            *chmin = info.channels_min;
        }
        if !chmax.is_null() {
            *chmax = info.channels_max;
        }
        0
    })
    .unwrap_or(-1)
}

/// C ABI: configure PCM stream `stream_id` (SET_PARAMS + PREPARE). Returns 0 on success.
#[no_mangle]
pub unsafe extern "C" fn virtio_snd_pcm_setup(
    stream_id: u32,
    buffer_bytes: u32,
    period_bytes: u32,
    channels: u8,
    format: u8,
    rate: u8,
) -> i32 {
    with_dev(|d| {
        let mut c = CmdBuf::new(code::R_PCM_SET_PARAMS);
        c.u32(stream_id);
        c.u32(buffer_bytes);
        c.u32(period_bytes);
        c.u32(0); // features
        c.u8(channels);
        c.u8(format);
        c.u8(rate);
        c.u8(0);
        let rc = d.send(&c);
        if rc < 0 {
            return rc;
        }
        d.pcm_simple(stream_id, code::R_PCM_PREPARE)
    })
    .unwrap_or(-1)
}

/// C ABI: start or stop a prepared PCM stream. Returns 0 on success.
#[no_mangle]
pub unsafe extern "C" fn virtio_snd_pcm_start(stream_id: u32, start: u8) -> i32 {
    let code = if start != 0 { code::R_PCM_START } else { code::R_PCM_STOP };
    with_dev(|d| d.pcm_simple(stream_id, code)).unwrap_or(-1)
}

/// C ABI: release a PCM stream. Returns 0 on success.
#[no_mangle]
pub unsafe extern "C" fn virtio_snd_pcm_release(stream_id: u32) -> i32 {
    with_dev(|d| d.pcm_simple(stream_id, code::R_PCM_RELEASE)).unwrap_or(-1)
}

/// C ABI: write PCM data (one txq message) on `stream_id`; returns bytes accepted or <0.
#[no_mangle]
pub unsafe extern "C" fn virtio_snd_pcm_write(stream_id: u32, data: *const u8, len: usize) -> i32 {
    with_dev(|d| d.play(stream_id, data, len)).unwrap_or(-1)
}

/// C ABI: convenient 48 kHz stereo S16LE silence playback of `frames` frames. Returns 0 on success.
#[no_mangle]
pub unsafe extern "C" fn virtio_snd_play_silence(stream_id: u32, frames: u32) -> i32 {
    let bytes = (frames as usize) * 4; // 2 channels * 2 bytes
    let chunk = bytes.min(TX_BUF_LEN - 4);
    let mut buf = [0u8; 1024];
    let chunk = chunk.min(buf.len());
    let mut done = 0usize;
    while done < bytes {
        let n = (bytes - done).min(chunk);
        let rc = virtio_snd_pcm_write(stream_id, buf.as_ptr(), n);
        if rc < 0 {
            return rc;
        }
        done += n;
    }
    0
}

/// C ABI: tear down the device.
#[no_mangle]
pub unsafe extern "C" fn virtio_snd_shutdown() {
    if let Some(d) = SND.take() {
        if let Some(t) = transport(&d.hal, &d.cfg) {
            t.reset();
        }
        for q in [d.ctrlq, d.txq].into_iter().flatten() {
            d.hal.dma_free(*q.buffer());
        }
        for b in [d.cmd_buf, d.resp_buf, d.tx_buf, d.tx_status].into_iter().flatten() {
            d.hal.dma_free(b);
        }
    }
    IN_USE.store(false, Ordering::SeqCst);
}
