//! virtio-vsock (device id 19) wire protocol.
//!
//! Reference: virtio spec 5.10. The device has three virtqueues:
//! - 0: receiveq (device -> driver)
//! - 1: transmitq (driver -> device)
//! - 2: eventq (device -> driver, transport events such as `TRANSPORT_RESET`)

/// Header size (`struct virtio_vsock_hdr`, 44 bytes).
pub const HDR_LEN: usize = 44;

/// virtio-vsock packet types.
pub mod pkt_type {
    pub const STREAM: u16 = 1;
    pub const STREAM_SHUTDOWN: u16 = 2;
    pub const STREAM_RESET: u16 = 3;
    pub const STREAM_CONNECT: u16 = 4;
    pub const STREAM_DISCONNECT: u16 = 5;
    pub const STREAM_CREDIT_UPDATE: u16 = 6;
    pub const STREAM_CREDIT_REQUEST: u16 = 7;
}

/// virtio-vsock operation flags in the header.
pub mod op {
    pub const INVALID: u16 = 0;
    pub const REQUEST: u16 = 1;
    pub const RESPONSE: u16 = 2;
    pub const RST: u16 = 3;
    pub const SHUTDOWN: u16 = 4;
    pub const RW: u16 = 5;
    pub const CREDIT_UPDATE: u16 = 6;
    pub const CREDIT_REQUEST: u16 = 7;
}

/// Special vsock ports.
pub const PORT_ANY: u32 = 0xffff_ffff;
pub const HOST_CID: u64 = 2;
pub const HYPERVISOR_CID: u64 = 0;

/// Well-known vsock transport event types (eventq payload).
pub mod transport_event {
    pub const TRANSPORT_RESET: u32 = 1;
}

/// A decoded virtio-vsock packet header.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Header {
    pub src_cid: u64,
    pub dst_cid: u64,
    pub src_port: u32,
    pub dst_port: u32,
    pub len: u32,
    pub pkt_type: u16,
    pub op: u16,
    pub flags: u32,
    pub buf_alloc: u32,
    pub fwd_cnt: u32,
}

impl Header {
    pub fn encode(&self) -> [u8; HDR_LEN] {
        let mut b = [0u8; HDR_LEN];
        b[0..8].copy_from_slice(&self.src_cid.to_le_bytes());
        b[8..16].copy_from_slice(&self.dst_cid.to_le_bytes());
        b[16..20].copy_from_slice(&self.src_port.to_le_bytes());
        b[20..24].copy_from_slice(&self.dst_port.to_le_bytes());
        b[24..28].copy_from_slice(&self.len.to_le_bytes());
        b[28..30].copy_from_slice(&self.pkt_type.to_le_bytes());
        b[30..32].copy_from_slice(&self.op.to_le_bytes());
        b[32..36].copy_from_slice(&self.flags.to_le_bytes());
        b[36..40].copy_from_slice(&self.buf_alloc.to_le_bytes());
        b[40..44].copy_from_slice(&self.fwd_cnt.to_le_bytes());
        b
    }

    pub fn decode(b: &[u8]) -> Option<Self> {
        if b.len() < HDR_LEN {
            return None;
        }
        Some(Self {
            src_cid: u64::from_le_bytes(b[0..8].try_into().ok()?),
            dst_cid: u64::from_le_bytes(b[8..16].try_into().ok()?),
            src_port: u32::from_le_bytes(b[16..20].try_into().ok()?),
            dst_port: u32::from_le_bytes(b[20..24].try_into().ok()?),
            len: u32::from_le_bytes(b[24..28].try_into().ok()?),
            pkt_type: u16::from_le_bytes(b[28..30].try_into().ok()?),
            op: u16::from_le_bytes(b[30..32].try_into().ok()?),
            flags: u32::from_le_bytes(b[32..36].try_into().ok()?),
            buf_alloc: u32::from_le_bytes(b[36..40].try_into().ok()?),
            fwd_cnt: u32::from_le_bytes(b[40..44].try_into().ok()?),
        })
    }
}

/// Virtio-vsock configuration layout (section 5.10.4):
/// - offset 0: `u64 guest_cid`
pub const CONFIG_GUEST_CID: usize = 0;

/// Queue indices.
pub const RXQ: u16 = 0;
pub const TXQ: u16 = 1;
pub const EVENTQ: u16 = 2;

/// Credit accounting for one connected stream endpoint.
///
/// `buf_alloc` is the total receive buffer advertised to the peer; `fwd_cnt` counts bytes already
/// delivered to the application. The peer may send `buf_alloc - fwd_cnt` bytes.
#[derive(Clone, Copy, Debug, Default)]
pub struct Credits {
    pub buf_alloc: u32,
    pub fwd_cnt: u32,
}

impl Credits {
    pub fn new(buf_alloc: u32) -> Self {
        Self { buf_alloc, fwd_cnt: 0 }
    }

    /// Free credit for the peer to send.
    pub fn available(&self) -> u32 {
        self.buf_alloc.saturating_sub(self.fwd_cnt)
    }

    /// Record `n` bytes consumed by the application.
    pub fn consume(&mut self, n: u32) {
        self.fwd_cnt = self.fwd_cnt.wrapping_add(n);
    }

    /// Apply the peer's `buf_alloc`/`fwd_cnt` from an incoming header.
    pub fn update_peer(&mut self, peer_buf_alloc: u32, peer_fwd_cnt: u32) -> (u32, u32) {
        let old = (self.buf_alloc, self.fwd_cnt);
        self.buf_alloc = peer_buf_alloc;
        self.fwd_cnt = peer_fwd_cnt;
        old
    }

    /// Whether a credit update should be sent (simple threshold policy).
    pub fn needs_update(&self, last_sent_fwd: u32) -> bool {
        self.fwd_cnt.wrapping_sub(last_sent_fwd) >= self.buf_alloc / 2
    }
}

/// State of a stream socket.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum State {
    Closed,
    Connecting,
    Connected,
    Shutdown,
    Reset,
}

/// A minimal stream socket state machine (per endpoint).
#[derive(Clone, Copy, Debug)]
pub struct Stream {
    pub local_cid: u64,
    pub local_port: u32,
    pub peer_cid: u64,
    pub peer_port: u32,
    pub state: State,
    pub credits: Credits,
    pub last_sent_fwd: u32,
    pub shutdown_sent: bool,
}

impl Stream {
    pub fn new(local_cid: u64, local_port: u32, buf_alloc: u32) -> Self {
        Self {
            local_cid,
            local_port,
            peer_cid: HYPERVISOR_CID,
            peer_port: 0,
            state: State::Closed,
            credits: Credits::new(buf_alloc),
            last_sent_fwd: 0,
            shutdown_sent: false,
        }
    }

    /// Start a connect request to `(peer_cid, peer_port)`.
    pub fn connect(&mut self, peer_cid: u64, peer_port: u32) -> Header {
        self.peer_cid = peer_cid;
        self.peer_port = peer_port;
        self.state = State::Connecting;
        self.header(pkt_type::STREAM, op::REQUEST, 0)
    }

    /// Handle an incoming header. Returns `true` when the stream became connected.
    pub fn on_header(&mut self, h: &Header) -> bool {
        match (h.pkt_type, h.op) {
            (pkt_type::STREAM, op::REQUEST) => {
                self.peer_cid = h.src_cid;
                self.peer_port = h.src_port;
                self.credits.update_peer(h.buf_alloc, h.fwd_cnt);
                self.state = State::Connected;
                true
            }
            (pkt_type::STREAM, op::RESPONSE) => {
                self.credits.update_peer(h.buf_alloc, h.fwd_cnt);
                self.state = State::Connected;
                true
            }
            (pkt_type::STREAM, op::RST) => {
                self.state = State::Reset;
                false
            }
            (pkt_type::STREAM, op::SHUTDOWN) => {
                self.state = State::Shutdown;
                false
            }
            (pkt_type::STREAM_CREDIT_UPDATE, _) | (pkt_type::STREAM, op::CREDIT_UPDATE) => {
                self.credits.update_peer(h.buf_alloc, h.fwd_cnt);
                false
            }
            _ => false,
        }
    }

    /// Build a header for an outgoing packet from this endpoint.
    pub fn header(&self, pkt_type: u16, op: u16, len: u32) -> Header {
        Header {
            src_cid: self.local_cid,
            dst_cid: self.peer_cid,
            src_port: self.local_port,
            dst_port: self.peer_port,
            len,
            pkt_type,
            op,
            flags: 0,
            buf_alloc: self.credits.buf_alloc,
            fwd_cnt: self.credits.fwd_cnt,
        }
    }

    /// Build a data (`RW`) header with `len` payload bytes.
    pub fn data_header(&self, len: u32) -> Header {
        self.header(pkt_type::STREAM, op::RW, len)
    }

    /// Build a credit-update header if one is due; updates `last_sent_fwd`.
    pub fn credit_update(&mut self) -> Option<Header> {
        if self.credits.needs_update(self.last_sent_fwd) {
            self.last_sent_fwd = self.credits.fwd_cnt;
            Some(self.header(pkt_type::STREAM_CREDIT_UPDATE, op::CREDIT_UPDATE, 0))
        } else {
            None
        }
    }

    /// Build a credit-request header.
    pub fn credit_request(&self) -> Header {
        self.header(pkt_type::STREAM_CREDIT_REQUEST, op::CREDIT_REQUEST, 0)
    }

    /// Build a shutdown header.
    pub fn shutdown(&mut self) -> Header {
        self.shutdown_sent = true;
        self.state = State::Shutdown;
        self.header(pkt_type::STREAM, op::SHUTDOWN, 0)
    }
}
