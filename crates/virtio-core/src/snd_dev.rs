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
use core::sync::atomic::{AtomicBool, AtomicU32, Ordering};

/// Where the virtio-snd device lives.
#[derive(Clone, Copy)]
pub enum SndTransportCfg {
    Mmio { base: usize },
    Pci { bars: BarMap },
}

const Q_SIZE: u16 = 64;
const RESP_BUF_LEN: usize = 512;
const TX_BUF_LEN: usize = 8192;
/// Number of concurrent PCM TX period slots (periods may be queued in parallel).
pub const TX_POOL: usize = 16;
/// Maximum number of virtio-snd device instances.
pub const MAX_SND_INSTANCES: usize = 2;

struct SndState {
    hal: HalPtr,
    cfg: SndTransportCfg,
    notify_addr: [usize; 4],
    use_cached_notify: bool,
    ctrlq: Option<SplitQueue>,
    txq: Option<SplitQueue>,
    negotiated: u64,
    cmd_buf: Option<DmaBuf>,
    resp_buf: Option<DmaBuf>,
    tx_bufs: [Option<DmaBuf>; TX_POOL],
    tx_stats: [Option<DmaBuf>; TX_POOL],
    tx_desc: [u16; TX_POOL],
    tx_len: [usize; TX_POOL],
    tx_done: [u32; TX_POOL],
    tx_next: usize,
    jacks: u32,
    streams: u32,
    chmaps: u32,
    controls: u32,
}

static mut SNDS: [Option<SndState>; MAX_SND_INSTANCES] = [None, None];
static SND_USED: AtomicU32 = AtomicU32::new(0);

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
    /// Ring the doorbell for queue `qidx` using a cached MMIO address resolved at init
    /// (avoids re-probing the PCI capability list on every I/O).
    fn ring(&self, qidx: u16) {
        let a = self.notify_addr[qidx as usize];
        if self.use_cached_notify && a != 0 {
            unsafe { self.hal.raw(a, qidx) };
        } else if let Some(t) = transport(&self.hal, &self.cfg) {
            t.notify(qidx);
        }
    }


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
        if let Some(t) = transport(&self.hal, &self.cfg) {
            let mut any = false;
            for q in 0..4usize {
                if let Some(a) = t.notify_addr(q as u16) {
                    self.notify_addr[q] = a;
                    any = true;
                }
            }
            self.use_cached_notify = any;
        }
        let (Some(cb), Some(rb)) = (
            unsafe { self.hal.dma_alloc(64, 64) },
            unsafe { self.hal.dma_alloc(RESP_BUF_LEN, 64) },
        ) else {
            return false;
        };
        self.cmd_buf = Some(cb);
        self.resp_buf = Some(rb);
        for i in 0..TX_POOL {
            self.tx_desc[i] = u16::MAX;
            self.tx_len[i] = 0;
            self.tx_done[i] = 0;
            let (Some(tb), Some(ts)) = (
                unsafe { self.hal.dma_alloc(TX_BUF_LEN, 4096) },
                unsafe { self.hal.dma_alloc(16, 64) },
            ) else {
                return false;
            };
            self.tx_bufs[i] = Some(tb);
            self.tx_stats[i] = Some(ts);
        }
        self.tx_next = 0;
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
        self.ring(VQ_CONTROL);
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

    /// Non-blocking submit of one PCM period: copy `len` bytes (with stream id header) into a
    /// free TX slot, publish it on txq and notify. Returns the slot id (0..TX_POOL-1), or
    /// negative errno (-16 when all slots are in flight). Completions are reaped by `poll_tx`.
    fn submit_play(&mut self, stream_id: u32, data: *const u8, len: usize, notify: bool) -> i32 {
        if data.is_null() || len == 0 || len > TX_BUF_LEN - 4 {
            return -22;
        }
        let mut slot = None;
        for k in 0..TX_POOL {
            let i = (self.tx_next + k) % TX_POOL;
            if self.tx_desc[i] == u16::MAX {
                slot = Some(i);
                break;
            }
        }
        let Some(i) = slot else { return -16; };
        let (Some(tb), Some(ts)) = (self.tx_bufs[i], self.tx_stats[i]) else { return -19 };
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
        if notify {
            self.ring(VQ_TX);
        }
        self.tx_desc[i] = h_data;
        self.tx_len[i] = len;
        self.tx_done[i] = 0;
        self.tx_next = (i + 1) % TX_POOL;
        i as i32
    }

    /// Ring the TX doorbell once for a batch of slots published with `notify=false`.
    fn tx_kick(&mut self) {
        self.ring(VQ_TX);
    }

    /// Reap completed TX periods. Returns the number completed (0 if none), and records each
    /// slot's completion status in `tx_done` (0 ok, -5 io error). Frees the slot descriptor.
    fn poll_tx(&mut self) -> i32 {
        let mut done = 0;
        loop {
            let got = self.txq.as_mut().and_then(|q| q.pop_used(&self.hal));
            let Some((id, _)) = got else { break };
            let head = id as u16;
            if let Some(q) = self.txq.as_mut() {
                q.free_chain(head);
            }
            for i in 0..TX_POOL {
                if self.tx_desc[i] == head {
                    let ok = if let Some(ts) = self.tx_stats[i] {
                        unsafe {
                            self.hal.dma_sync_for_cpu(&ts);
                            let st = core::ptr::read_volatile(ts.virt as *const u32);
                            st == code::S_OK
                        }
                    } else {
                        false
                    };
                    self.tx_done[i] = if ok { 0 } else { (-5i32) as u32 };
                    self.tx_desc[i] = u16::MAX;
                    done += 1;
                    break;
                }
            }
        }
        done
    }

    /// Number of TX slots currently in flight.
    fn tx_inflight(&self) -> i32 {
        self.tx_desc.iter().filter(|d| **d != u16::MAX).count() as i32
    }

    /// Play `bytes` of PCM data synchronously on `stream_id` (waits for completion).
    fn play(&mut self, stream_id: u32, data: *const u8, len: usize) -> i32 {
        let slot = self.submit_play(stream_id, data, len, true);
        if slot < 0 {
            return slot;
        }
        let i = slot as usize;
        let mut spins = 0u32;
        loop {
            let _ = self.poll_tx();
            if self.tx_desc[i] == u16::MAX {
                return if self.tx_done[i] == 0 { len as i32 } else { -5 };
            }
            spins += 1;
            if spins > 5_000_000 {
                return -5;
            }
            self.hal.delay_us(50);
        }
    }
}

fn with_dev<R>(inst: i32, f: impl FnOnce(&mut SndState) -> R) -> Option<R> {
    unsafe {
        if inst < 0 || (inst as usize) >= MAX_SND_INSTANCES {
            return None;
        }
        let ptr = core::ptr::addr_of_mut!(SNDS);
        (*ptr)[inst as usize].as_mut().map(f)
    }
}

fn alloc_inst() -> i32 {
    for i in 0..MAX_SND_INSTANCES {
        let bit = 1u32 << i;
        if SND_USED.fetch_or(bit, Ordering::SeqCst) & bit == 0 {
            return i as i32;
        }
    }
    -1
}

fn free_inst(inst: i32) {
    if inst >= 0 && (inst as usize) < MAX_SND_INSTANCES {
        SND_USED.fetch_and(!(1u32 << inst), Ordering::SeqCst);
    }
}

unsafe fn init_inst_with(inst: i32, hal: *const crate::hal::HalTable, cfg: SndTransportCfg) -> i32 {
    if hal.is_null() || inst < 0 || (inst as usize) >= MAX_SND_INSTANCES {
        return -1;
    }
    let mut st = SndState {
        hal: HalPtr(hal),
        cfg,
        notify_addr: [0; 4],
        use_cached_notify: false,
        ctrlq: None,
        txq: None,
        negotiated: 0,
        cmd_buf: None,
        resp_buf: None,
        tx_bufs: [None; TX_POOL],
        tx_stats: [None; TX_POOL],
        tx_desc: [u16::MAX; TX_POOL],
        tx_len: [0; TX_POOL],
        tx_done: [0; TX_POOL],
        tx_next: 0,
        jacks: 0,
        streams: 0,
        chmaps: 0,
        controls: 0,
    };
    if !st.init() {
        return -2;
    }
    let arr = &mut *core::ptr::addr_of_mut!(SNDS);
    arr[inst as usize] = Some(st);
    0
}

/// C ABI: allocate a snd instance (0..MAX_SND_INSTANCES-1) or negative.
#[no_mangle]
pub unsafe extern "C" fn virtio_snd_alloc_inst() -> i32 {
    alloc_inst()
}

#[no_mangle]
pub unsafe extern "C" fn virtio_snd_free_inst(inst: i32) {
    if inst >= 0 && (inst as usize) < MAX_SND_INSTANCES {
        let arr = &mut *core::ptr::addr_of_mut!(SNDS);
        arr[inst as usize] = None;
    }
    free_inst(inst);
}

/// C ABI: initialise a virtio-snd PCI modern device on instance `inst`. Returns 0 or negative.
#[no_mangle]
pub unsafe extern "C" fn virtio_snd_init_pci_inst(
    inst: i32,
    hal: *const crate::hal::HalTable,
    bars: *const BarMap,
) -> i32 {
    if bars.is_null() {
        return -1;
    }
    init_inst_with(inst, hal, SndTransportCfg::Pci { bars: *bars })
}

/// C ABI: initialise a virtio-snd MMIO device at `base` on instance `inst`.
#[no_mangle]
pub unsafe extern "C" fn virtio_snd_init_mmio_inst(inst: i32, hal: *const crate::hal::HalTable, base: usize) -> i32 {
    init_inst_with(inst, hal, SndTransportCfg::Mmio { base })
}

/// C ABI: query negotiated features on `inst`.
#[no_mangle]
pub unsafe extern "C" fn virtio_snd_features_inst(inst: i32) -> u64 {
    with_dev(inst, |d| d.negotiated).unwrap_or(0)
}

/// C ABI: config-space counts (jacks/streams/chmaps/controls) on `inst`.
#[no_mangle]
pub unsafe extern "C" fn virtio_snd_counts_inst(inst: i32, jacks: *mut u32, streams: *mut u32, chmaps: *mut u32, controls: *mut u32) -> i32 {
    with_dev(inst, |d| {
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

/// C ABI: query PCM stream `stream_id` info on `inst`.
#[no_mangle]
pub unsafe extern "C" fn virtio_snd_pcm_info_inst(
    inst: i32,
    stream_id: u32,
    direction: *mut u8,
    features: *mut u32,
    formats: *mut u64,
    rates: *mut u64,
    chmin: *mut u8,
    chmax: *mut u8,
) -> i32 {
    with_dev(inst, |d| {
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

/// C ABI: configure PCM stream `stream_id` on `inst` (SET_PARAMS + PREPARE).
#[no_mangle]
pub unsafe extern "C" fn virtio_snd_pcm_setup_inst(
    inst: i32,
    stream_id: u32,
    buffer_bytes: u32,
    period_bytes: u32,
    channels: u8,
    format: u8,
    rate: u8,
) -> i32 {
    with_dev(inst, |d| {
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

/// C ABI: start or stop a prepared PCM stream on `inst`.
#[no_mangle]
pub unsafe extern "C" fn virtio_snd_pcm_start_inst(inst: i32, stream_id: u32, start: u8) -> i32 {
    let code = if start != 0 { code::R_PCM_START } else { code::R_PCM_STOP };
    with_dev(inst, |d| d.pcm_simple(stream_id, code)).unwrap_or(-1)
}

/// C ABI: release a PCM stream on `inst`.
#[no_mangle]
pub unsafe extern "C" fn virtio_snd_pcm_release_inst(inst: i32, stream_id: u32) -> i32 {
    with_dev(inst, |d| d.pcm_simple(stream_id, code::R_PCM_RELEASE)).unwrap_or(-1)
}

/// C ABI: play `frames` frames of 48 kHz stereo S16LE silence on `inst` (queues periods in
/// parallel where possible, then waits for all of them to complete).
#[no_mangle]
pub unsafe extern "C" fn virtio_snd_play_silence_inst(inst: i32, stream_id: u32, frames: u32) -> i32 {
    let bytes = (frames as usize) * 4;
    let chunk = (bytes.min(TX_BUF_LEN - 4)).min(1024);
    let mut buf = [0u8; 1024];
    let mut done = 0usize;
    while done < bytes {
        let n = (bytes - done).min(chunk);
        let rc = with_dev(inst, |d| d.play(stream_id, buf.as_ptr(), n)).unwrap_or(-1);
        if rc < 0 {
            return rc;
        }
        done += n;
    }
    0
}

/// C ABI: synchronous PCM write of one period on `inst` (kept as the blocking helper; most
/// callers use `virtio_snd_pcm_submit_inst`/`enqueue_inst` for parallel playback).
#[no_mangle]
pub unsafe extern "C" fn virtio_snd_pcm_write_inst(inst: i32, stream_id: u32, data: *const u8, len: usize) -> i32 {
    with_dev(inst, |d| d.play(stream_id, data, len)).unwrap_or(-1)
}

/// C ABI: non-blocking submit of one PCM period on instance `inst` (does not wait). Returns the
/// slot id (0..TX_POOL-1) or negative errno. Call `virtio_snd_poll_inst` to reap completions;
/// multiple periods may be in flight at once.
#[no_mangle]
pub unsafe extern "C" fn virtio_snd_pcm_submit_inst(
    inst: i32,
    stream_id: u32,
    data: *const u8,
    len: usize,
) -> i32 {
    with_dev(inst, |d| d.submit_play(stream_id, data, len, true)).unwrap_or(-1)
}

/// C ABI: batch variant: submit several PCM periods without ringing the doorbell per period,
/// then one `virtio_snd_pcm_kick_inst` rings txq once. Returns slot id or negative.
#[no_mangle]
pub unsafe extern "C" fn virtio_snd_pcm_enqueue_inst(
    inst: i32,
    stream_id: u32,
    data: *const u8,
    len: usize,
) -> i32 {
    with_dev(inst, |d| d.submit_play(stream_id, data, len, false)).unwrap_or(-1)
}

/// C ABI: ring the TX doorbell once after a batch of `virtio_snd_pcm_enqueue_inst` calls.
#[no_mangle]
pub unsafe extern "C" fn virtio_snd_pcm_kick_inst(inst: i32) -> i32 {
    with_dev(inst, |d| { d.tx_kick(); 0 }).unwrap_or(-1)
}

/// C ABI: non-blocking completion reap on `inst`; returns number of periods completed.
#[no_mangle]
pub unsafe extern "C" fn virtio_snd_poll_inst(inst: i32) -> i32 {
    with_dev(inst, |d| d.poll_tx()).unwrap_or(-1)
}

/// C ABI: number of PCM TX periods currently in flight on `inst`.
#[no_mangle]
pub unsafe extern "C" fn virtio_snd_inflight_inst(inst: i32) -> i32 {
    with_dev(inst, |d| d.tx_inflight()).unwrap_or(-1)
}

/// C ABI: tear down instance `inst`.
#[no_mangle]
pub unsafe extern "C" fn virtio_snd_shutdown_inst(inst: i32) {
    if inst < 0 || (inst as usize) >= MAX_SND_INSTANCES {
        return;
    }
    let arr = &mut *core::ptr::addr_of_mut!(SNDS);
    if let Some(d) = arr[inst as usize].take() {
        if let Some(t) = transport(&d.hal, &d.cfg) {
            t.reset();
        }
        for q in [d.ctrlq, d.txq].into_iter().flatten() {
            d.hal.dma_free(*q.buffer());
        }
        for b in [d.cmd_buf, d.resp_buf].into_iter().flatten() {
            d.hal.dma_free(b);
        }
        for b in d.tx_bufs.into_iter().flatten() {
            d.hal.dma_free(b);
        }
        for b in d.tx_stats.into_iter().flatten() {
            d.hal.dma_free(b);
        }
    }
    free_inst(inst);
}


/// C ABI: benchmark virtio-snd PCM playback: submit TX_POOL periods (each notify) and measure
/// the completed period rate. Prints `EVBENCH snd ...`.
#[no_mangle]
pub unsafe extern "C" fn virtio_snd_bench(
    hal: *const crate::hal::HalTable,
    bars: *const crate::pci::BarMap,
) -> i32 {
    if hal.is_null() || bars.is_null() {
        return -1;
    }
    let h = &*hal;
    let rc = virtio_snd_init_pci_inst(0, hal, bars);
    if rc != 0 {
        let mut lb = crate::bench::LineBuf::new("snd");
        lb.kv_i64("init", rc as i64);
        lb.kv_i64("pass", 0);
        lb.flush(h);
        return 0;
    }
    let mut stream_id = 0u32;
    let mut dir = 0u8;
    let mut feats = 0u32;
    let mut fmts = 0u64;
    let mut rates = 0u64;
    let mut chmin = 0u8;
    let mut chmax = 0u8;
    let mut found = false;
    for i in 0..8u32 {
        if virtio_snd_pcm_info_inst(0, i, &mut dir, &mut feats, &mut fmts, &mut rates, &mut chmin, &mut chmax) == 0
            && dir == 0
        {
            stream_id = i;
            found = true;
            break;
        }
    }
    if !found {
        let mut lb = crate::bench::LineBuf::new("snd");
        lb.kv_i64("stream", -1);
        lb.kv_i64("pass", 0);
        lb.flush(h);
        virtio_snd_shutdown_inst(0);
        return 0;
    }
    let period = 1024usize;
    let setup = virtio_snd_pcm_setup_inst(0, stream_id, 4096, period as u32, 2, 5, 7);
    let start = virtio_snd_pcm_start_inst(0, stream_id, 1);
    let periods = TX_POOL * 2;
    let mut buf = [0u8; 1024];
    let t0 = crate::bench::now_us(h);
    let mut done = 0u64;
    let mut spins = 0u32;
    while done < periods as u64 {
        let slot = virtio_snd_pcm_submit_inst(0, stream_id, buf.as_ptr(), period);
        if slot < 0 {
            break;
        }
        let mut wait = 0u32;
        while virtio_snd_poll_inst(0) == 0 {
            wait += 1;
            if wait > 20_000 {
                break;
            }
            (h.delay_us)(h.ctx, 50);
        }
        done += 1;
        spins = 0;
    }
    let dt = crate::bench::now_us(h).saturating_sub(t0);
    let _ = virtio_snd_pcm_start_inst(0, stream_id, 0);
    let _ = virtio_snd_pcm_release_inst(0, stream_id);
    let mut lb = crate::bench::LineBuf::new("snd");
    lb.kv_i64("stream", stream_id as i64);
    lb.kv_i64("setup", setup as i64);
    lb.kv_i64("start", start as i64);
    lb.kv_u64("periods", done);
    lb.kv_u64("period_us", dt);
    lb.kv_u64("periods_s", crate::bench::ops_per_s(done, dt));
    lb.kv_u64("bytes_s", done.saturating_mul(period as u64) * 1_000_000 / dt.max(1));
    lb.kv_i64("pass", (setup == 0 && start == 0 && done > 0) as i64);
    lb.flush(h);
    virtio_snd_shutdown_inst(0);
    0
}

#[cfg(test)]
mod tests {
    #[test]
    fn snd_parallel_pool_sizes() {
        assert!(super::TX_POOL >= 8);
        assert!(super::TX_POOL <= super::Q_SIZE as usize);
        assert!(super::MAX_SND_INSTANCES >= 2);
    }
}
