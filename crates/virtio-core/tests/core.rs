//! Host-side unit tests for the portable core using a mock HAL (no VM needed).

use virtio_core::hal::{DmaBuf, Hal};
use virtio_core::mmio::{Mmio, MAGIC};
use virtio_core::queue::{Layout, SplitQueue, DESC_F_WRITE};
use virtio_core::rpc::{self, Decoder, Encoder, Frame};
use virtio_core::serial::{self, CtrlMsg, event};
use virtio_core::status;
use virtio_core::evio_channel::{self, Header};
use std::cell::RefCell;

const MMIO_BASE: usize = 0xfeb0_0000;
const MMIO_SIZE: usize = 0x200;

/// Mock HAL: a simulated virtio-mmio register window plus a simple DMA allocator.
struct MockHal {
    regs: RefCell<Vec<u8>>,
    dma: RefCell<Vec<Box<[u8]>>>,
    /// Simulated device features.
    device_features: u64,
}

impl MockHal {
    fn new(device_features: u64) -> Self {
        let mut regs = vec![0u8; MMIO_SIZE];
        // magic, version=2, device id=3 (console), vendor=0
        regs[0x000..0x004].copy_from_slice(&MAGIC.to_le_bytes());
        regs[0x004..0x008].copy_from_slice(&2u32.to_le_bytes());
        regs[0x008..0x00c].copy_from_slice(&3u32.to_le_bytes());
        regs[0x00c..0x010].copy_from_slice(&0x554d4551u32.to_le_bytes());
        // QueueNumMax at 0x034 = 1024
        regs[0x034..0x038].copy_from_slice(&1024u32.to_le_bytes());
        Self {
            regs: RefCell::new(regs),
            dma: RefCell::new(Vec::new()),
            device_features,
        }
    }

    fn read_reg(&self, addr: usize) -> u32 {
        let off = addr - MMIO_BASE;
        let r = self.regs.borrow();
        if off == 0x010 {
            let sel = u32::from_le_bytes([r[0x14], r[0x15], r[0x16], r[0x17]]);
            return if sel == 0 {
                self.device_features as u32
            } else {
                (self.device_features >> 32) as u32
            };
        }
        u32::from_le_bytes([r[off], r[off + 1], r[off + 2], r[off + 3]])
    }

    fn write_reg(&self, addr: usize, v: u32) {
        let off = addr - MMIO_BASE;
        let mut r = self.regs.borrow_mut();
        // DeviceFeatures: selected by DeviceFeaturesSel (0x014)
        if off == 0x010 {
            let sel = u32::from_le_bytes([r[0x14], r[0x15], r[0x16], r[0x17]]);
            let v = if sel == 0 {
                self.device_features as u32
            } else {
                (self.device_features >> 32) as u32
            };
            r[off..off + 4].copy_from_slice(&v.to_le_bytes());
            return;
        }
        // DriverFeatures: accept anything; record FEATURES_OK into status.
        r[off..off + 4].copy_from_slice(&v.to_le_bytes());
        if off == 0x070 && (v & status::FEATURES_OK as u32) != 0 {
            let mut st = r[0x70];
            st |= status::FEATURES_OK;
            r[0x70] = st;
        }
    }
}

impl Hal for MockHal {
    unsafe fn mmio_read8(&self, a: usize) -> u8 {
        let off = a - MMIO_BASE;
        self.regs.borrow()[off]
    }
    unsafe fn mmio_write8(&self, a: usize, v: u8) {
        let off = a - MMIO_BASE;
        self.regs.borrow_mut()[off] = v;
    }
    unsafe fn mmio_read16(&self, a: usize) -> u16 {
        self.read_reg(a & !3) as u16
    }
    unsafe fn mmio_write16(&self, a: usize, v: u16) {
        self.write_reg(a & !3, v as u32)
    }
    unsafe fn mmio_read32(&self, a: usize) -> u32 {
        self.read_reg(a)
    }
    unsafe fn mmio_write32(&self, a: usize, v: u32) {
        self.write_reg(a, v)
    }
    unsafe fn pci_read_config(&self, _o: u16, _l: u8) -> u32 { 0 }
    unsafe fn pci_write_config(&self, _o: u16, _l: u8, _v: u32) {}
    unsafe fn dma_alloc(&self, len: usize, align: usize) -> Option<DmaBuf> {
        let size = (len + align - 1) & !(align - 1);
        let mut b = vec![0u8; size].into_boxed_slice();
        let ptr = b.as_mut_ptr();
        let dma = ptr as u64;
        self.dma.borrow_mut().push(b);
        Some(DmaBuf { virt: ptr, dma, len })
    }
    unsafe fn dma_free(&self, _b: DmaBuf) {}
    unsafe fn dma_sync_for_device(&self, _b: &DmaBuf) {}
    unsafe fn dma_sync_for_cpu(&self, _b: &DmaBuf) {}
    fn now_us(&self) -> u64 { 0 }
    fn delay_us(&self, _us: u32) {}
    fn page_size(&self) -> usize { 4096 }
    fn log(&self, _l: u8, _m: &str) {}
}

#[test]
fn layout_is_aligned_and_sized() {
    let l = Layout::new(16, true).unwrap();
    assert_eq!(l.desc_off, 0);
    assert_eq!(l.avail_off % 2, 0);
    assert_eq!(l.used_off % 4, 0);
    // desc 16*16=256, avail 4+32+2=38 -> used_off=296 (aligned 4), used 4+128+2=134
    assert_eq!(l.avail_off, 256);
    assert_eq!(l.used_off, 296);
    assert_eq!(l.total_len(), 430);
    assert!(Layout::new(0, false).is_none());
    assert!(Layout::new(3, false).is_none());
}

#[test]
fn split_queue_alloc_publish_pop() {
    let hal = MockHal::new(0);
    let layout = Layout::new(8, false).unwrap();
    let mem = unsafe { hal.dma_alloc(layout.total_len(), 4096) }.unwrap();
    let mut q = unsafe { SplitQueue::new(mem, layout) }.unwrap();
    assert_eq!(q.free_count(), 8);
    let head = q.alloc_desc().unwrap();
    assert_eq!(head, 0);
    assert_eq!(q.free_count(), 7);
    q.set_desc(head, 0x1000, 64, DESC_F_WRITE, u16::MAX);
    unsafe { q.publish(&hal, head) };
    assert_eq!(q.avail_idx(), 1);
    // Simulate the device writing a used element.
    let used = unsafe { mem.virt.add(layout.used_off) };
    unsafe {
        *(used.add(4) as *mut u32) = 0;
        *(used.add(8) as *mut u32) = 12;
        *(used.add(2) as *mut u16) = 1;
    }
    let (id, len) = q.pop_used(&hal).unwrap();
    assert_eq!((id, len), (0, 12));
    assert!(q.pop_used(&hal).is_none());
    q.free_chain(id as u16);
    assert_eq!(q.free_count(), 8);
}

#[test]
fn mmio_probe_init_and_queue_setup() {
    let hal = MockHal::new((1u64 << 32) | (1u64 << 29));
    let mmio = unsafe { Mmio::probe(&hal, MMIO_BASE) }.unwrap();
    assert_eq!(mmio.device_id, 3);
    assert_eq!(mmio.version, 2);
    let negotiated = mmio.init(virtio_core::mmio::WANTED).unwrap();
    assert_eq!(negotiated, (1u64 << 32) | (1u64 << 29));
    assert_eq!(mmio.status(), status::ACKNOWLEDGE | status::DRIVER | status::FEATURES_OK);
    let (q, layout) = mmio.setup_queue(2, 16, true, &hal).unwrap();
    assert_eq!(q.size(), 16);
    assert_eq!(layout.size, 16);
    mmio.driver_ok();
    assert_eq!(mmio.status() & status::DRIVER_OK, status::DRIVER_OK);
}

#[test]
fn mmio_probe_rejects_empty_slot() {
    let hal = MockHal::new(0);
    hal.regs.borrow_mut()[0x008..0x00c].copy_from_slice(&0u32.to_le_bytes());
    assert!(unsafe { Mmio::probe(&hal, MMIO_BASE) }.is_none());
}

#[test]
fn serial_ctrl_msg_roundtrip() {
    let m = CtrlMsg { id: 1, event: event::PORT_OPEN, value: 1 };
    let b = m.encode();
    assert_eq!(CtrlMsg::decode(&b), Some(m));
    assert_eq!(b.len(), serial::CTRL_MSG_LEN);
    assert!(CtrlMsg::decode(&b[..4]).is_none());
    assert_eq!(serial::CONTROL_RXQ, 2);
    assert_eq!(serial::CONTROL_TXQ, 3);
    assert_eq!(serial::port_rxq(0), 0);
    assert_eq!(serial::port_txq(0), 1);
    assert_eq!(serial::port_rxq(1), 4);
    assert_eq!(serial::port_txq(1), 5);
}

#[test]
fn evio_channel_header_roundtrip() {
    let h = Header::new(evio_channel::OP_DATA, 7, 128, 9, evio_channel::DEFAULT_CREDIT);
    let b = h.encode();
    assert_eq!(b.len(), evio_channel::HDR_LEN);
    assert_eq!(Header::decode(&b), Some(h));
    assert!(Header::decode(&b[..31]).is_none());
}

#[test]
fn evio_shmem_msg_roundtrip() {
    use virtio_core::evio_shmem::{ShmemMsg, MSG_LEN, OP_NOTIFY};
    let m = ShmemMsg { op: OP_NOTIFY, flags: 0, offset: 0x1000, len: 0x2000 };
    let b = m.encode();
    assert_eq!(b.len(), MSG_LEN);
    assert_eq!(ShmemMsg::decode(&b), Some(m));
}

#[test]
fn rpc_frame_roundtrip() {
    let mut payload = [0u8; 64];
    let mut enc = Encoder::new(&mut payload);
    enc.string("/etc/hostname").unwrap();
    enc.u64(0).unwrap();
    enc.u32(128).unwrap();
    let plen = enc.len();
    let frame = Frame { kind: rpc::kind::FS_READ, seq: 7, payload: &payload[..plen] };
    let mut out = [0u8; 128];
    let n = frame.encode(&mut out).unwrap();
    let (dec, consumed) = rpc::decode(&out[..n]).unwrap();
    assert_eq!(consumed, n);
    assert_eq!(dec.kind, rpc::kind::FS_READ);
    assert_eq!(dec.seq, 7);
    let mut d = Decoder::new(dec.payload);
    assert_eq!(d.string(), Some("/etc/hostname"));
    assert_eq!(d.u64(), Some(0));
    assert_eq!(d.u32(), Some(128));
    // Truncated input is rejected.
    assert!(rpc::decode(&out[..n - 1]).is_none());
    assert!(rpc::decode(&out[..4]).is_none());
}

#[test]
fn device_state_machine() {
    use virtio_core::device::{DeviceState, Transport};
    struct T(MockHal);
    impl Transport for T {
        fn status(&self) -> u8 { self.0.read_reg(MMIO_BASE + 0x70) as u8 }
        fn set_status(&self, v: u8) { self.0.write_reg(MMIO_BASE + 0x70, v as u32) }
        fn device_features(&self) -> u64 { self.0.device_features }
        fn write_driver_features(&self, _f: u64) {}
        fn reset(&self) { self.set_status(0) }
    }
    let t = T(MockHal::new(1u64 << 32));
    let mut st = DeviceState::init(&t, 1u64 << 32).unwrap();
    assert_eq!(st.negotiated, 1u64 << 32);
    assert!(!st.is_ready());
    st.driver_ok(&t);
    assert!(st.is_ready());
}

// ---- RPC server over an in-memory file table ----

struct MemFs {
    files: std::cell::RefCell<std::collections::BTreeMap<Vec<u8>, Vec<u8>>>,
}

impl MemFs {
    fn new() -> Self {
        let mut m = std::collections::BTreeMap::new();
        m.insert(b"/hello.txt".to_vec(), b"hello world\n".to_vec());
        Self { files: std::cell::RefCell::new(m) }
    }
}

impl virtio_core::rpc_server::FileOps for MemFs {
    fn read_file(&self, path: &[u8], offset: u64, buf: &mut [u8]) -> i32 {
        let files = self.files.borrow();
        let Some(data) = files.get(path) else { return -2 };
        let start = offset as usize;
        if start >= data.len() { return 0; }
        let n = std::cmp::min(buf.len(), data.len() - start);
        buf[..n].copy_from_slice(&data[start..start + n]);
        n as i32
    }
    fn write_file(&self, path: &[u8], offset: u64, data: &[u8]) -> i32 {
        let mut files = self.files.borrow_mut();
        let entry = files.entry(path.to_vec()).or_default();
        let start = offset as usize;
        if entry.len() < start + data.len() {
            entry.resize(start + data.len(), 0);
        }
        entry[start..start + data.len()].copy_from_slice(data);
        data.len() as i32
    }
    fn stat_file(&self, path: &[u8]) -> Result<virtio_core::rpc_server::Stat, i32> {
        let files = self.files.borrow();
        match files.get(path) {
            Some(d) => Ok(virtio_core::rpc_server::Stat { size: d.len() as u64, mode: 0o100644, ..Default::default() }),
            None => Err(-2),
        }
    }
    fn list_dir(&self, _path: &[u8], out: &mut [u8]) -> i32 {
        let files = self.files.borrow();
        let mut pos = 4usize;
        let mut count = 0u32;
        for k in files.keys() {
            if pos + 4 + k.len() > out.len() { break; }
            out[pos..pos + 4].copy_from_slice(&(k.len() as u32).to_le_bytes());
            pos += 4;
            out[pos..pos + k.len()].copy_from_slice(k);
            pos += k.len();
            count += 1;
        }
        out[0..4].copy_from_slice(&count.to_le_bytes());
        pos as i32
    }
}

fn build<F: FnOnce(&mut Encoder) -> Option<()>>(f: F) -> Vec<u8> {
    let mut buf = [0u8; 512];
    let n = {
        let mut enc = Encoder::new(&mut buf);
        f(&mut enc).unwrap();
        enc.len()
    };
    buf[..n].to_vec()
}

fn rpc_call(server: &mut virtio_core::rpc_server::RpcServer, kind: u8, seq: u32, payload: &[u8]) -> (u8, u32, Vec<u8>) {
    let mut frame = Vec::new();
    frame.extend_from_slice(&virtio_core::rpc::MAGIC);
    frame.push(virtio_core::rpc::VERSION);
    frame.push(kind);
    frame.extend_from_slice(&seq.to_le_bytes());
    frame.extend_from_slice(&(payload.len() as u32).to_le_bytes());
    frame.extend_from_slice(payload);
    assert_eq!(server.feed(&frame), frame.len());
    let mut out = vec![0u8; 65536];
    let n = server.next_response(&mut out);
    assert!(n > 0, "no response");
    let (f, consumed) = virtio_core::rpc::decode(&out[..n]).unwrap();
    assert_eq!(consumed, n);
    (f.kind, f.seq, f.payload.to_vec())
}

#[test]
fn rpc_server_dispatch() {
    // RpcServer holds ~800 KiB of static-style buffers; give the test thread a larger stack.
    std::thread::Builder::new()
        .stack_size(16 * 1024 * 1024)
        .spawn(rpc_server_dispatch_inner)
        .unwrap()
        .join()
        .unwrap();
}

fn rpc_server_dispatch_inner() {
    use virtio_core::rpc;
    use virtio_core::rpc_server::RpcServer;
    let fs = MemFs::new();
    let mut s = RpcServer::new(&fs, "testos", "1.0");

    // PING
    let (k, seq, p) = rpc_call(&mut s, rpc::kind::PING, 1, &[]);
    assert_eq!((k, seq), (rpc::kind::PING, 1));
    assert!(p.is_empty());

    // INFO
    let (k, _, p) = rpc_call(&mut s, rpc::kind::INFO, 2, &[]);
    assert_eq!(k, rpc::kind::INFO);
    let mut d = Decoder::new(&p);
    assert_eq!(d.string(), Some("testos"));
    assert_eq!(d.string(), Some("1.0"));

    // STAT existing and missing
    let req = build(|enc| { enc.string("/hello.txt").unwrap(); Some(()) });
    let (_, _, p) = rpc_call(&mut s, rpc::kind::FS_STAT, 3, &req);
    let mut d = Decoder::new(&p);
    assert_eq!(d.i32(), Some(0));
    assert_eq!(d.u64(), Some(12));
    assert_eq!(d.u32(), Some(0o100644));
    let req2 = build(|enc| { enc.string("/missing").unwrap(); Some(()) });
    let (_, _, p) = rpc_call(&mut s, rpc::kind::FS_STAT, 4, &req2);
    assert_eq!(Decoder::new(&p).i32(), Some(-2));

    // READ
    let req = build(|enc| { enc.string("/hello.txt").unwrap(); enc.u64(0).unwrap(); enc.u32(64).unwrap(); Some(()) });
    let (_, _, p) = rpc_call(&mut s, rpc::kind::FS_READ, 5, &req);
    let mut d = Decoder::new(&p);
    assert_eq!(d.i32(), Some(0));
    assert_eq!(d.blob(), Some(&b"hello world\n"[..]));

    // WRITE then READ back
    let req = build(|enc| { enc.string("/new.txt").unwrap(); enc.u64(0).unwrap(); enc.blob(b"abc").unwrap(); Some(()) });
    let (_, _, p) = rpc_call(&mut s, rpc::kind::FS_WRITE, 6, &req);
    let mut d = Decoder::new(&p);
    assert_eq!(d.i32(), Some(0));
    assert_eq!(d.u32(), Some(3));
    let req = build(|enc| { enc.string("/new.txt").unwrap(); enc.u64(0).unwrap(); enc.u32(16).unwrap(); Some(()) });
    let (_, _, p) = rpc_call(&mut s, rpc::kind::FS_READ, 7, &req);
    let mut d = Decoder::new(&p);
    assert_eq!(d.i32(), Some(0));
    assert_eq!(d.blob(), Some(&b"abc"[..]));

    // LIST
    let req = build(|enc| { enc.string("/").unwrap(); Some(()) });
    let (_, _, p) = rpc_call(&mut s, rpc::kind::FS_LIST, 8, &req);
    let mut d = Decoder::new(&p);
    assert_eq!(d.i32(), Some(0));
    let blob = d.blob().unwrap();
    let count = u32::from_le_bytes([blob[0], blob[1], blob[2], blob[3]]);
    assert_eq!(count, 2);

    // fragmented input: feed one frame byte by byte
    let mut frame = Vec::new();
    frame.extend_from_slice(&rpc::MAGIC);
    frame.push(rpc::VERSION);
    frame.push(rpc::kind::PING);
    frame.extend_from_slice(&99u32.to_le_bytes());
    frame.extend_from_slice(&0u32.to_le_bytes());
    for b in &frame {
        assert_eq!(s.feed(&[*b]), 1);
    }
    let mut out = vec![0u8; 1024];
    let n = s.next_response(&mut out);
    let (f, _) = rpc::decode(&out[..n]).unwrap();
    assert_eq!(f.seq, 99);
}

/// FileOps mock with a single process slot: spawn returns pid 42 (running), poll reports the
/// process as exited once `killed` is set, kill sets `killed` and returns 0.
struct ProcFs {
    killed: std::cell::Cell<bool>,
}
impl ProcFs {
    fn new() -> Self { Self { killed: std::cell::Cell::new(false) } }
}
impl virtio_core::rpc_server::FileOps for ProcFs {
    fn read_file(&self, _path: &[u8], _offset: u64, _buf: &mut [u8]) -> i32 { -2 }
    fn write_file(&self, _path: &[u8], _offset: u64, _data: &[u8]) -> i32 { -38 }
    fn stat_file(&self, _path: &[u8]) -> Result<virtio_core::rpc_server::Stat, i32> { Err(-2) }
    fn list_dir(&self, _path: &[u8], _out: &mut [u8]) -> i32 { -38 }
    fn proc_spawn(&self, _req: &virtio_core::rpc_server::ExecRequest<'_>) -> Result<u64, i32> {
        self.killed.set(false);
        Ok(42)
    }
    fn proc_poll(&self, _pid: u64, _out: &mut [u8], _err: &mut [u8]) -> Result<virtio_core::rpc_server::ProcPoll, i32> {
        Ok(virtio_core::rpc_server::ProcPoll {
            out_len: 0,
            err_len: 0,
            exited: self.killed.get(),
            code: if self.killed.get() { -1 } else { 0 },
            signal: if self.killed.get() { 9 } else { 0 },
        })
    }
    fn proc_kill(&self, _pid: u64) -> i32 {
        self.killed.set(true);
        0
    }
}

#[test]
fn rpc_kill_marks_job_exited() {
    std::thread::Builder::new()
        .stack_size(16 * 1024 * 1024)
        .spawn(|| {
            use virtio_core::rpc;
            use virtio_core::rpc_server::RpcServer;
            let fs = ProcFs::new();
            let mut s = RpcServer::new(&fs, "testos", "1.0");
            // EXEC -> pid 42
            let exec_req = build(|enc| {
                enc.string("sleep 30").unwrap();
                enc.u32(0).unwrap(); // argc
                enc.string("").unwrap(); // cwd
                enc.u32(0).unwrap(); // envc
                enc.u32(60).unwrap(); // timeout
                Some(())
            });
            let (_, _, p) = rpc_call(&mut s, rpc::kind::EXEC, 1, &exec_req);
            let mut d = Decoder::new(&p);
            assert_eq!(d.i32(), Some(0));
            assert_eq!(d.u64(), Some(42));
            // KILL -> rc 0
            let kill_req = build(|enc| { enc.u64(42).unwrap(); Some(()) });
            let (_, _, p) = rpc_call(&mut s, rpc::kind::KILL, 2, &kill_req);
            assert_eq!(Decoder::new(&p).i32(), Some(0));
            // JOB after KILL must still report the job as exited with a non-zero code
            let job_req = build(|enc| { enc.u64(42).unwrap(); enc.u8(1).unwrap(); Some(()) });
            let (_, _, p) = rpc_call(&mut s, rpc::kind::JOB, 3, &job_req);
            let mut d = Decoder::new(&p);
            assert_eq!(d.i32(), Some(0));
            assert_eq!(d.string(), Some("exited"));
            assert_ne!(d.i32(), Some(0));
        })
        .unwrap()
        .join()
        .unwrap();
}

#[test]
fn pci_device_type_mapping() {
    use virtio_core::pci::virtio_device_type;
    assert_eq!(virtio_device_type(0x1043), Some(3)); // modern virtio-serial
    assert_eq!(virtio_device_type(0x1042), Some(2)); // modern virtio-blk
    assert_eq!(virtio_device_type(0x1003), Some(3)); // transitional console
    assert_eq!(virtio_device_type(0x1001), Some(2)); // transitional block
    assert_eq!(virtio_device_type(0x1040), Some(0));
    assert_eq!(virtio_device_type(0x1234), None);
}

/// Shared DMA region (evio-shmem window): allocations prefer the registered
/// window, come back as the same address after free, fall back to the platform
/// allocator once exhausted, and never touch the platform while room remains.
#[test]
fn dma_shared_region_preferred_reused_and_fallback() {
    use virtio_core::dma_pool::{self, register_shared_region, unregister_shared_region, shared_region_active, alloc};
    use virtio_core::hal::HalTable;
    use std::sync::atomic::{AtomicUsize, Ordering};

    static mut SH: [u8; 128 << 10] = [0; 128 << 10];
    static NEXT: AtomicUsize = AtomicUsize::new(0);
    static PLAT_FORM_FALLBACKS: AtomicUsize = AtomicUsize::new(0);

    unsafe extern "C" fn p_alloc(_c: *mut core::ffi::c_void, len: usize, align: usize, out: *mut DmaBuf) -> bool {
        let a = if align < 64 { 64 } else { align };
        let base = [0u8; 1].as_ptr() as usize; // dummy, replaced below
        let _ = base;
        static mut P: [u8; 1 << 20] = [0; 1 << 20];
        let pb = std::ptr::addr_of_mut!(P) as usize;
        let cur = NEXT.load(Ordering::Relaxed);
        let at = (pb + cur + a - 1) & !(a - 1);
        if at - pb + len > (1 << 20) { return false; }
        NEXT.store((at - pb) + len, Ordering::Relaxed);
        PLAT_FORM_FALLBACKS.fetch_add(1, Ordering::Relaxed);
        *out = DmaBuf { virt: at as *mut u8, dma: at as u64, len };
        true
    }
    unsafe extern "C" fn p_free(_c: *mut core::ffi::c_void, _b: *const DmaBuf) {}
    unsafe extern "C" fn mm8(_c: *mut core::ffi::c_void, _a: usize) -> u8 { 0 }
    unsafe extern "C" fn mw8(_c: *mut core::ffi::c_void, _a: usize, _v: u8) {}
    unsafe extern "C" fn mr16(_c: *mut core::ffi::c_void, _a: usize) -> u16 { 0 }
    unsafe extern "C" fn mw16(_c: *mut core::ffi::c_void, _a: usize, _v: u16) {}
    unsafe extern "C" fn mr32(_c: *mut core::ffi::c_void, _a: usize) -> u32 { 0 }
    unsafe extern "C" fn mw32(_c: *mut core::ffi::c_void, _a: usize, _v: u32) {}
    unsafe extern "C" fn pc(_c: *mut core::ffi::c_void, _o: u16, _l: u8) -> u32 { 0 }
    unsafe extern "C" fn pw(_c: *mut core::ffi::c_void, _o: u16, _l: u8, _v: u32) {}
    extern "C" fn now(_c: *mut core::ffi::c_void) -> u64 { 0 }
    extern "C" fn delay(_c: *mut core::ffi::c_void, _u: u32) {}
    extern "C" fn ps(_c: *mut core::ffi::c_void) -> usize { 4096 }
    extern "C" fn lg(_c: *mut core::ffi::c_void, _l: u8, _m: *const u8, _n: usize) {}

    let hal = HalTable {
        ctx: std::ptr::null_mut(),
        mmio_read8: mm8, mmio_write8: mw8, mmio_read16: mr16, mmio_write16: mw16,
        mmio_read32: mr32, mmio_write32: mw32, pci_read_config: pc, pci_write_config: pw,
        dma_alloc: p_alloc, dma_free: p_free,
        dma_sync_for_device: p_free, dma_sync_for_cpu: p_free,
        now_us: now, delay_us: delay, page_size: ps, log: lg,
    };
    unsafe {
        dma_pool::reset();
        let sbase = std::ptr::addr_of_mut!(SH) as *mut u8;
        let sdma = 0x4000_0000u64;
        assert_eq!(register_shared_region(sbase, sdma, 80 << 10), 0);
        assert!(shared_region_active());
        let first = ((sbase as usize + 4095) & !4095) as *mut u8;
        let a = alloc(&hal, 4096, 4096).unwrap();
        assert_eq!(a.virt, first);
        assert_eq!(a.dma, sdma + (first as usize - sbase as usize) as u64);
        assert_eq!(PLAT_FORM_FALLBACKS.load(Ordering::Relaxed), 0);
        let b = alloc(&hal, 60 * 1024, 4096).unwrap();
        assert_eq!(b.virt, first.add(4096));
        assert_eq!(b.dma, sdma + (first as usize - sbase as usize) as u64 + 4096);
        dma_pool::free(&hal, a);
        let c = alloc(&hal, 4096, 4096).unwrap();
        assert_eq!(c.virt, a.virt);
        assert_eq!(PLAT_FORM_FALLBACKS.load(Ordering::Relaxed), 0);
        // Shared region full (4K+64K used): the next allocation falls back to
        // the platform allocator instead of failing.
        let before = PLAT_FORM_FALLBACKS.load(Ordering::Relaxed);
        let d = alloc(&hal, 20 * 1024, 4096).unwrap();
        // The shared region is full: this one came from the platform allocator.
        assert!(PLAT_FORM_FALLBACKS.load(Ordering::Relaxed) > before);
        dma_pool::free(&hal, b);
        dma_pool::free(&hal, c);
        dma_pool::free(&hal, d);
        unregister_shared_region();
        assert!(!shared_region_active());
        dma_pool::reset();
    }
}

/// Generic SG / indirect descriptor support (Linux-style virtio-blk): an indirect
/// table can be written little-endian and submitted via a single VIRTQ_DESC_F_INDIRECT
/// head descriptor.
#[test]
fn split_queue_indirect_table_roundtrip() {
    use virtio_core::queue::{IndirectDesc, write_indirect_table};
    let hal = MockHal::new(0);
    let layout = Layout::new(16, false).unwrap();
    let mem = unsafe { hal.dma_alloc(layout.total_len(), 4096) }.unwrap();
    let mut q = unsafe { SplitQueue::new(mem, layout).unwrap() };
    let table = unsafe { hal.dma_alloc(3 * 16, 16) }.unwrap();
    let segs = [
        IndirectDesc { addr: 0x1000, len: 16, flags: virtio_core::queue::DESC_F_NEXT, next: 1 },
        IndirectDesc { addr: 0x2000, len: 4096, flags: virtio_core::queue::DESC_F_NEXT | virtio_core::queue::DESC_F_WRITE, next: 2 },
        IndirectDesc { addr: 0x3000, len: 1, flags: virtio_core::queue::DESC_F_WRITE, next: u16::MAX },
    ];
    assert!(write_indirect_table(&table, &segs));
    // Verify the wire layout (little-endian struct virtq_desc: addr u64, len u32, flags u16, next u16).
    let raw = unsafe { core::slice::from_raw_parts(table.virt, 3 * 16) };
    assert_eq!(u64::from_le_bytes(raw[0..8].try_into().unwrap()), 0x1000);
    assert_eq!(u32::from_le_bytes(raw[8..12].try_into().unwrap()), 16);
    assert_eq!(u16::from_le_bytes(raw[12..14].try_into().unwrap()), 1);
    assert_eq!(u16::from_le_bytes(raw[14..16].try_into().unwrap()), 1);
    // Submit as one indirect head descriptor: flags = VIRTQ_DESC_F_INDIRECT, len = 48.
    let head = q.set_indirect(table.dma, 3).unwrap();
    assert_eq!(q.free_count(), 15);
    q.free_chain(head);
    assert_eq!(q.free_count(), 16);
    // Too-small table buffer is rejected.
    assert!(!write_indirect_table(&table, &segs[..0]));
    let small = unsafe { hal.dma_alloc(8, 16) }.unwrap();
    assert!(!write_indirect_table(&small, &segs));
}
