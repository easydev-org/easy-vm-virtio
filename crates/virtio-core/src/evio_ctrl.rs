//! evio control plane protocol (`evio_ctrl`), carried on an `evio-channel` stream.
//!
//! Frozen in easy-hypervisor `docs/evio-devices.md` ("evio 控制通道"). All messages are
//! little-endian, packed after a 4-byte magic (`"ECP1"`) and a 1-byte version + 1-byte opcode +
//! 2-byte reserved header:
//!
//! ```text
//! magic u32 | version u8 | op u8 | rsvd u16 | payload...
//! ```
//!
//! Each device category in the fixed 8+2 set owns one control channel:
//! channel 0 is the host control channel (HELLO/CAPS + STATS), channel 1 is the EVRP stream
//! (existing evio-channel RPC), channel 2..9 are blk/net/serial/rng/balloon/gpu/input/snd.
//! Control messages are only exchanged when the guest negotiated `EVIO_MANAGED`.

pub const CTRL_MAGIC: u32 = 0x3150_4345; // "ECP1" little-endian
pub const CTRL_VERSION: u8 = 1;
pub const CTRL_HDR_LEN: usize = 12;

/// Channel assignments on the evio-channel device.
pub const CH_EVRP: u32 = 1;
pub const CH_CTRL: u32 = 0;
pub const CH_BLK: u32 = 2;
pub const CH_NET: u32 = 3;
pub const CH_SERIAL: u32 = 4;
pub const CH_RNG: u32 = 5;
pub const CH_BALLOON: u32 = 6;
pub const CH_GPU: u32 = 7;
pub const CH_INPUT: u32 = 8;
pub const CH_SND: u32 = 9;

/// Control opcodes (host -> guest unless noted).
pub mod op {
    /// guest -> host: announce driver version and the capability bits it supports.
    pub const HELLO: u8 = 1;
    /// host -> guest: agree on capability set and instance id.
    pub const CAPS: u8 = 2;
    /// host -> guest: resize the display (width, height), guest replies DISPLAY_ACK.
    pub const DISPLAY_SET: u8 = 3;
    /// guest -> host: result of DISPLAY_SET (status, actual width, height).
    pub const DISPLAY_ACK: u8 = 4;
    /// host -> guest: add a block volume (volume id, capacity in sectors, read-only).
    pub const VOLUME_ADD: u8 = 5;
    /// host -> guest: remove a block volume.
    pub const VOLUME_REMOVE: u8 = 6;
    /// guest -> host: volume add/remove completed (volume id, status).
    pub const VOLUME_ACK: u8 = 7;
    /// host -> guest: add a network port (port id, MAC).
    pub const PORT_ADD: u8 = 8;
    /// host -> guest: remove a network port.
    pub const PORT_REMOVE: u8 = 9;
    /// guest -> host: port add/remove completed (port id, status).
    pub const PORT_ACK: u8 = 10;
    /// host -> guest: prepare for snapshot (quiesce, flush), guest replies SNAPSHOT_ACK.
    pub const SNAPSHOT_PREPARE: u8 = 11;
    /// guest -> host: snapshot prepare result (status).
    pub const SNAPSHOT_ACK: u8 = 12;
    /// host -> guest: resume after restore (re-arm queues), guest replies RESUME_ACK.
    pub const SNAPSHOT_RESUME: u8 = 13;
    /// guest -> host: resume result (status).
    pub const RESUME_ACK: u8 = 14;
    /// host -> guest: request statistics; guest replies STATS_REPLY.
    pub const STATS_REQ: u8 = 15;
    /// guest -> host: statistics counters.
    pub const STATS_REPLY: u8 = 16;
    /// host -> guest: link state change for a net port (port id, up).
    pub const LINK_STATE: u8 = 17;
    /// guest -> host: generic error for an unparsable/unsupported request.
    pub const ERROR: u8 = 18;
}

/// Capability bits announced in HELLO/CAPS.
pub mod cap {
    pub const DISPLAY: u32 = 1 << 0;
    pub const VOLUME_HOTPLUG: u32 = 1 << 1;
    pub const PORT_HOTPLUG: u32 = 1 << 2;
    pub const SNAPSHOT: u32 = 1 << 3;
    pub const STATS: u32 = 1 << 4;
    pub const SHMEM: u32 = 1 << 5;
    pub const HOST_EVENTS: u32 = 1 << 6;
    pub const ALL: u32 = DISPLAY
        | VOLUME_HOTPLUG
        | PORT_HOTPLUG
        | SNAPSHOT
        | STATS
        | SHMEM
        | HOST_EVENTS;
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct CtrlHeader {
    pub magic: u32,
    pub version: u8,
    pub op: u8,
    pub rsvd: u16,
    pub channel: u32,
}

impl CtrlHeader {
    pub fn new(op: u8, channel: u32) -> Self {
        CtrlHeader { magic: CTRL_MAGIC, version: CTRL_VERSION, op, rsvd: 0, channel }
    }

    pub fn encode(&self) -> [u8; CTRL_HDR_LEN] {
        let mut b = [0u8; CTRL_HDR_LEN];
        b[0..4].copy_from_slice(&self.magic.to_le_bytes());
        b[4] = self.version;
        b[5] = self.op;
        b[6..8].copy_from_slice(&self.rsvd.to_le_bytes());
        b[8..12].copy_from_slice(&self.channel.to_le_bytes());
        b
    }

    pub fn decode(b: &[u8]) -> Option<Self> {
        if b.len() < CTRL_HDR_LEN {
            return None;
        }
        let h = CtrlHeader {
            magic: u32::from_le_bytes([b[0], b[1], b[2], b[3]]),
            version: b[4],
            op: b[5],
            rsvd: u16::from_le_bytes([b[6], b[7]]),
            channel: u32::from_le_bytes([b[8], b[9], b[10], b[11]]),
        };
        if h.magic != CTRL_MAGIC || h.version != CTRL_VERSION {
            return None;
        }
        Some(h)
    }
}

/// A decoded control payload. Fixed-layout messages are represented directly.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum CtrlMsg {
    Hello { version: u32, caps: u32 },
    Caps { caps: u32, instance: u32 },
    DisplaySet { width: u32, height: u32 },
    DisplayAck { status: i32, width: u32, height: u32 },
    VolumeAdd { volume: u32, sectors: u64, read_only: bool },
    VolumeRemove { volume: u32 },
    VolumeAck { volume: u32, status: i32 },
    PortAdd { port: u32, mac: [u8; 6] },
    PortRemove { port: u32 },
    PortAck { port: u32, status: i32 },
    SnapshotPrepare,
    SnapshotAck { status: i32 },
    SnapshotResume,
    ResumeAck { status: i32 },
    StatsReq,
    StatsReply { rx_bytes: u64, tx_bytes: u64, requests: u64 },
    LinkState { port: u32, up: bool },
    Error { code: i32 },
}

/// Wire length of the fixed-layout payload (not including header + channel).
pub fn payload_len(op: u8) -> usize {
    use op::*;
    match op {
        HELLO => 8,
        CAPS => 8,
        DISPLAY_SET => 8,
        DISPLAY_ACK => 12,
        VOLUME_ADD => 16,
        VOLUME_REMOVE => 4,
        VOLUME_ACK => 8,
        PORT_ADD => 12,
        PORT_REMOVE => 4,
        PORT_ACK => 8,
        SNAPSHOT_PREPARE => 0,
        SNAPSHOT_ACK => 4,
        SNAPSHOT_RESUME => 0,
        RESUME_ACK => 4,
        STATS_REQ => 0,
        STATS_REPLY => 24,
        LINK_STATE => 8,
        ERROR => 4,
        _ => 0,
    }
}

impl CtrlMsg {
    pub fn opcode(&self) -> u8 {
        use op::*;
        match self {
            CtrlMsg::Hello { .. } => HELLO,
            CtrlMsg::Caps { .. } => CAPS,
            CtrlMsg::DisplaySet { .. } => DISPLAY_SET,
            CtrlMsg::DisplayAck { .. } => DISPLAY_ACK,
            CtrlMsg::VolumeAdd { .. } => VOLUME_ADD,
            CtrlMsg::VolumeRemove { .. } => VOLUME_REMOVE,
            CtrlMsg::VolumeAck { .. } => VOLUME_ACK,
            CtrlMsg::PortAdd { .. } => PORT_ADD,
            CtrlMsg::PortRemove { .. } => PORT_REMOVE,
            CtrlMsg::PortAck { .. } => PORT_ACK,
            CtrlMsg::SnapshotPrepare => SNAPSHOT_PREPARE,
            CtrlMsg::SnapshotAck { .. } => SNAPSHOT_ACK,
            CtrlMsg::SnapshotResume => SNAPSHOT_RESUME,
            CtrlMsg::ResumeAck { .. } => RESUME_ACK,
            CtrlMsg::StatsReq => STATS_REQ,
            CtrlMsg::StatsReply { .. } => STATS_REPLY,
            CtrlMsg::LinkState { .. } => LINK_STATE,
            CtrlMsg::Error { .. } => ERROR,
        }
    }

    /// Encode the payload into `out` (must be at least `payload_len` bytes); returns length.
    pub fn encode_payload(&self, out: &mut [u8]) -> usize {
        let need = payload_len(self.opcode());
        if out.len() < need {
            return 0;
        }
        let mut o = 0usize;
        macro_rules! put_u32 { ($v:expr) => { out[o..o + 4].copy_from_slice(&$v.to_le_bytes()); o += 4; } }
        macro_rules! put_u64 { ($v:expr) => { out[o..o + 8].copy_from_slice(&$v.to_le_bytes()); o += 8; } }
        macro_rules! put_i32 { ($v:expr) => { out[o..o + 4].copy_from_slice(&$v.to_le_bytes()); o += 4; } }
        match self {
            CtrlMsg::Hello { version, caps } => { put_u32!(*version); put_u32!(*caps); }
            CtrlMsg::Caps { caps, instance } => { put_u32!(*caps); put_u32!(*instance); }
            CtrlMsg::DisplaySet { width, height } => { put_u32!(*width); put_u32!(*height); }
            CtrlMsg::DisplayAck { status, width, height } => { put_i32!(*status); put_u32!(*width); put_u32!(*height); }
            CtrlMsg::VolumeAdd { volume, sectors, read_only } => {
                put_u32!(*volume); put_u64!(*sectors); out[o] = *read_only as u8; o += 4;
            }
            CtrlMsg::VolumeRemove { volume } => { put_u32!(*volume); }
            CtrlMsg::VolumeAck { volume, status } => { put_u32!(*volume); put_i32!(*status); }
            CtrlMsg::PortAdd { port, mac } => {
                put_u32!(*port); out[o..o + 6].copy_from_slice(&mac[..6]); o += 8;
            }
            CtrlMsg::PortRemove { port } => { put_u32!(*port); }
            CtrlMsg::PortAck { port, status } => { put_u32!(*port); put_i32!(*status); }
            CtrlMsg::SnapshotPrepare | CtrlMsg::SnapshotResume | CtrlMsg::StatsReq => {}
            CtrlMsg::SnapshotAck { status } | CtrlMsg::ResumeAck { status } => { put_i32!(*status); }
            CtrlMsg::StatsReply { rx_bytes, tx_bytes, requests } => {
                put_u64!(*rx_bytes); put_u64!(*tx_bytes); put_u64!(*requests);
            }
            CtrlMsg::LinkState { port, up } => {
                put_u32!(*port); put_u32!(*up as u32);
            }
            CtrlMsg::Error { code } => { put_i32!(*code); }
        }
        o
    }

    /// Decode a payload for `op` (header already validated).
    pub fn decode(op: u8, p: &[u8]) -> Option<CtrlMsg> {
        use op::*;
        let need = payload_len(op);
        if p.len() < need {
            return None;
        }
        let u32_at = |o: usize| u32::from_le_bytes([p[o], p[o + 1], p[o + 2], p[o + 3]]);
        let i32_at = |o: usize| i32::from_le_bytes([p[o], p[o + 1], p[o + 2], p[o + 3]]);
        let u64_at = |o: usize| {
            let mut b = [0u8; 8];
            b.copy_from_slice(&p[o..o + 8]);
            u64::from_le_bytes(b)
        };
        Some(match op {
            HELLO => CtrlMsg::Hello { version: u32_at(0), caps: u32_at(4) },
            CAPS => CtrlMsg::Caps { caps: u32_at(0), instance: u32_at(4) },
            DISPLAY_SET => CtrlMsg::DisplaySet { width: u32_at(0), height: u32_at(4) },
            DISPLAY_ACK => CtrlMsg::DisplayAck { status: i32_at(0), width: u32_at(4), height: u32_at(8) },
            VOLUME_ADD => CtrlMsg::VolumeAdd { volume: u32_at(0), sectors: u64_at(4), read_only: p[12] != 0 },
            VOLUME_REMOVE => CtrlMsg::VolumeRemove { volume: u32_at(0) },
            VOLUME_ACK => CtrlMsg::VolumeAck { volume: u32_at(0), status: i32_at(4) },
            PORT_ADD => {
                let mut mac = [0u8; 6];
                mac.copy_from_slice(&p[4..10]);
                CtrlMsg::PortAdd { port: u32_at(0), mac }
            }
            PORT_REMOVE => CtrlMsg::PortRemove { port: u32_at(0) },
            PORT_ACK => CtrlMsg::PortAck { port: u32_at(0), status: i32_at(4) },
            SNAPSHOT_PREPARE => CtrlMsg::SnapshotPrepare,
            SNAPSHOT_ACK => CtrlMsg::SnapshotAck { status: i32_at(0) },
            SNAPSHOT_RESUME => CtrlMsg::SnapshotResume,
            RESUME_ACK => CtrlMsg::ResumeAck { status: i32_at(0) },
            STATS_REQ => CtrlMsg::StatsReq,
            STATS_REPLY => CtrlMsg::StatsReply {
                rx_bytes: u64_at(0),
                tx_bytes: u64_at(8),
                requests: u64_at(16),
            },
            LINK_STATE => CtrlMsg::LinkState { port: u32_at(0), up: u32_at(4) != 0 },
            ERROR => CtrlMsg::Error { code: i32_at(0) },
            _ => return None,
        })
    }
}

/// Maximum encoded control frame size (12-byte header + 24-byte payload).
pub const CTRL_MAX_FRAME: usize = CTRL_HDR_LEN + 24;

/// Encode a complete control frame into `out`; returns the number of bytes written (0 if too small).
pub fn encode_frame_into(out: &mut [u8], channel: u32, msg: &CtrlMsg) -> usize {
    let need = CTRL_HDR_LEN + payload_len(msg.opcode());
    if out.len() < need {
        return 0;
    }
    let h = CtrlHeader::new(msg.opcode(), channel);
    out[..CTRL_HDR_LEN].copy_from_slice(&h.encode());
    let n = msg.encode_payload(&mut out[CTRL_HDR_LEN..]);
    CTRL_HDR_LEN + n
}

/// Encode into a caller-provided fixed buffer (no heap).
pub fn encode_frame(channel: u32, msg: &CtrlMsg) -> ([u8; CTRL_MAX_FRAME], usize) {
    let mut buf = [0u8; CTRL_MAX_FRAME];
    let n = encode_frame_into(&mut buf, channel, msg);
    (buf, n)
}

/// Decode a complete control frame into `(channel, msg)`.
pub fn decode_frame(b: &[u8]) -> Option<(u32, CtrlMsg)> {
    let h = CtrlHeader::decode(b)?;
    let msg = CtrlMsg::decode(h.op, &b[CTRL_HDR_LEN..])?;
    Some((h.channel, msg))
}

/// ENOSYS (unsupported opcode / direction / capability on this shim).
pub const ENOSYS: i32 = -38;

/// C ABI callback: apply a host-requested display mode; returns 0 on success or negative errno.
pub type SetDisplayFn = unsafe extern "C" fn(u32, u32) -> i32;
/// C ABI callback: report the current display size (0 = unknown, caller falls back to requested).
pub type GetDisplayFn = unsafe extern "C" fn(*mut u32, *mut u32);
/// C ABI callback: hot-plug/remove a virtio-blk volume; returns 0 or negative errno.
pub type VolumeFn = unsafe extern "C" fn(volume: u32, sectors: u64, read_only: u8, add: u8) -> i32;
/// C ABI callback: hot-plug/remove a network port; returns 0 or negative errno.
pub type PortFn = unsafe extern "C" fn(port: u32, mac: *const u8, add: u8) -> i32;

/// Guest-side control-plane state (channel `CH_CTRL`).
#[derive(Clone, Copy)]
pub struct CtrlState {
    /// Capability bits agreed with the host (from CAPS).
    pub caps: u32,
    /// Host instance id (from CAPS).
    pub instance: u32,
    /// True once CAPS has been received for our HELLO.
    pub negotiated: bool,
    /// Opcode of the last control frame received from the host.
    pub last_op: u8,
    pub rx_bytes: u64,
    pub tx_bytes: u64,
    pub requests: u64,
}

impl CtrlState {
    pub const fn new() -> Self {
        CtrlState {
            caps: 0,
            instance: 0,
            negotiated: false,
            last_op: 0,
            rx_bytes: 0,
            tx_bytes: 0,
            requests: 0,
        }
    }
}

impl Default for CtrlState {
    fn default() -> Self {
        Self::new()
    }
}

/// Encode the guest's initial HELLO frame (channel 0) announcing `caps`.
pub fn hello_frame(caps: u32, out: &mut [u8]) -> usize {
    encode_frame_into(
        out,
        CH_CTRL,
        &CtrlMsg::Hello { version: CTRL_VERSION as u32, caps },
    )
}

fn encode_reply(out: &mut [u8], msg: &CtrlMsg, st: &mut CtrlState) -> usize {
    let n = encode_frame_into(out, CH_CTRL, msg);
    st.tx_bytes = st.tx_bytes.wrapping_add(n as u64);
    n
}

/// Handle one host->guest control frame received on channel 0. Encodes the reply (if any) into
/// `out` and returns its length (0 = no reply). Unknown opcodes or versions get `ERROR(-38)`;
/// known requests that this shim cannot service get the protocol-specific negative ACK.
pub fn handle_host_ctrl(
    payload: &[u8],
    st: &mut CtrlState,
    set_display: Option<SetDisplayFn>,
    get_display: Option<GetDisplayFn>,
    out: &mut [u8],
) -> usize {
    handle_host_ctrl_ext(payload, st, set_display, get_display, None, None, out)
}

/// Extended handler: adds the Phase G/H hotplug callbacks (`volume`, `port`). Passing `None`
/// preserves the earlier behaviour (VOLUME_*/PORT_* reply -ENOSYS).
pub fn handle_host_ctrl_ext(
    payload: &[u8],
    st: &mut CtrlState,
    set_display: Option<SetDisplayFn>,
    get_display: Option<GetDisplayFn>,
    volume_cb: Option<VolumeFn>,
    port_cb: Option<PortFn>,
    out: &mut [u8],
) -> usize {
    // A bad magic is not a control frame at all; a valid magic with a bad version must be answered
    // with ERROR(-38) so the host learns the guest does not speak that version.
    if payload.len() >= CTRL_HDR_LEN {
        let magic = u32::from_le_bytes([payload[0], payload[1], payload[2], payload[3]]);
        if magic == CTRL_MAGIC && payload[4] != CTRL_VERSION {
            st.last_op = payload[5];
            st.rx_bytes = st.rx_bytes.wrapping_add(payload.len() as u64);
            return encode_reply(out, &CtrlMsg::Error { code: ENOSYS }, st);
        }
    }
    let Some(hdr) = CtrlHeader::decode(payload) else {
        return 0;
    };
    st.last_op = hdr.op;
    st.rx_bytes = st.rx_bytes.wrapping_add(payload.len() as u64);
    let Some(msg) = CtrlMsg::decode(hdr.op, &payload[CTRL_HDR_LEN..]) else {
        return encode_reply(out, &CtrlMsg::Error { code: ENOSYS }, st);
    };
    use CtrlMsg::*;
    match msg {
        Caps { caps, instance } => {
            st.caps = caps;
            st.instance = instance;
            st.negotiated = true;
            0
        }
        DisplaySet { width, height } => {
            st.requests = st.requests.wrapping_add(1);
            let status = match set_display {
                Some(f) => unsafe { f(width, height) },
                None => ENOSYS,
            };
            let mut aw = 0u32;
            let mut ah = 0u32;
            if status >= 0 {
                if let Some(g) = get_display {
                    unsafe { g(&mut aw, &mut ah) };
                }
                if aw == 0 || ah == 0 {
                    aw = width;
                    ah = height;
                }
            }
            encode_reply(out, &DisplayAck { status, width: aw, height: ah }, st)
        }
        StatsReq => encode_reply(
            out,
            &StatsReply {
                rx_bytes: st.rx_bytes,
                tx_bytes: st.tx_bytes,
                requests: st.requests,
            },
            st,
        ),
        SnapshotPrepare => encode_reply(out, &SnapshotAck { status: 0 }, st),
        SnapshotResume => encode_reply(out, &ResumeAck { status: 0 }, st),
        VolumeAdd { volume, sectors, read_only } => {
            st.requests = st.requests.wrapping_add(1);
            let status = match volume_cb {
                Some(f) => unsafe { f(volume, sectors, read_only as u8, 1) },
                None => ENOSYS,
            };
            encode_reply(out, &VolumeAck { volume, status }, st)
        }
        VolumeRemove { volume } => {
            st.requests = st.requests.wrapping_add(1);
            let status = match volume_cb {
                Some(f) => unsafe { f(volume, 0, 0, 0) },
                None => ENOSYS,
            };
            encode_reply(out, &VolumeAck { volume, status }, st)
        }
        PortAdd { port, mac } => {
            st.requests = st.requests.wrapping_add(1);
            let status = match port_cb {
                Some(f) => unsafe { f(port, mac.as_ptr(), 1) },
                None => ENOSYS,
            };
            encode_reply(out, &PortAck { port, status }, st)
        }
        PortRemove { port } => {
            st.requests = st.requests.wrapping_add(1);
            let status = match port_cb {
                Some(f) => unsafe { f(port, core::ptr::null(), 0) },
                None => ENOSYS,
            };
            encode_reply(out, &PortAck { port, status }, st)
        }
        // Host-only notifications that need no reply.
        LinkState { .. } => 0,
        // A HELLO from the host is a direction error; acknowledgements from the host are ignored.
        Hello { .. } => encode_reply(out, &Error { code: ENOSYS }, st),
        DisplayAck { .. }
        | VolumeAck { .. }
        | PortAck { .. }
        | SnapshotAck { .. }
        | ResumeAck { .. }
        | StatsReply { .. }
        | Error { .. } => 0,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn roundtrip(ch: u32, m: CtrlMsg) {
        let (b, n) = encode_frame(ch, &m);
        let (c, d) = decode_frame(&b[..n]).expect("decode");
        assert_eq!(c, ch);
        assert_eq!(d, m);
    }

    #[test]
    fn all_messages_roundtrip() {
        roundtrip(CH_CTRL, CtrlMsg::Hello { version: 1, caps: cap::ALL });
        roundtrip(CH_CTRL, CtrlMsg::Caps { caps: cap::ALL, instance: 7 });
        roundtrip(CH_GPU, CtrlMsg::DisplaySet { width: 1920, height: 1080 });
        roundtrip(CH_GPU, CtrlMsg::DisplayAck { status: 0, width: 1920, height: 1080 });
        roundtrip(CH_BLK, CtrlMsg::VolumeAdd { volume: 2, sectors: 1 << 30, read_only: true });
        roundtrip(CH_BLK, CtrlMsg::VolumeRemove { volume: 2 });
        roundtrip(CH_BLK, CtrlMsg::VolumeAck { volume: 2, status: 0 });
        roundtrip(CH_NET, CtrlMsg::PortAdd { port: 1, mac: [0x52, 0x54, 0, 1, 2, 3] });
        roundtrip(CH_NET, CtrlMsg::PortRemove { port: 1 });
        roundtrip(CH_NET, CtrlMsg::PortAck { port: 1, status: -5 });
        roundtrip(CH_CTRL, CtrlMsg::SnapshotPrepare);
        roundtrip(CH_CTRL, CtrlMsg::SnapshotAck { status: 0 });
        roundtrip(CH_CTRL, CtrlMsg::SnapshotResume);
        roundtrip(CH_CTRL, CtrlMsg::ResumeAck { status: -1 });
        roundtrip(CH_CTRL, CtrlMsg::StatsReq);
        roundtrip(CH_CTRL, CtrlMsg::StatsReply { rx_bytes: 1, tx_bytes: 2, requests: 3 });
        roundtrip(CH_NET, CtrlMsg::LinkState { port: 1, up: true });
        roundtrip(CH_BLK, CtrlMsg::Error { code: -22 });
    }

    #[test]
    fn rejects_bad_header_and_short_payload() {
        let (bb, n) = encode_frame(CH_GPU, &CtrlMsg::DisplaySet { width: 800, height: 600 });
        let b = &bb[..n];
        assert!(decode_frame(&b[..7]).is_none());
        let mut bad = b.to_vec();
        bad[0] ^= 0xff;
        assert!(decode_frame(&bad).is_none());
        // truncate payload -> decode must fail for fixed-length ops
        assert!(decode_frame(&b[..b.len() - 1]).is_none());
        assert!(CtrlMsg::decode(op::VOLUME_ADD, &[0u8; 8]).is_none());
    }

    #[test]
    fn guest_ctrl_hello_and_caps() {
        let mut st = CtrlState::new();
        let mut out = [0u8; CTRL_MAX_FRAME];
        let n = hello_frame(cap::ALL, &mut out);
        let (ch, msg) = decode_frame(&out[..n]).expect("hello decodes");
        assert_eq!(ch, CH_CTRL);
        assert_eq!(msg, CtrlMsg::Hello { version: 1, caps: cap::ALL });
        assert!(!st.negotiated);

        let (cb, cn) = encode_frame(CH_CTRL, &CtrlMsg::Caps { caps: cap::DISPLAY | cap::STATS, instance: 9 });
        let r = handle_host_ctrl(&cb[..cn], &mut st, None, None, &mut out);
        assert_eq!(r, 0, "CAPS has no reply");
        assert!(st.negotiated);
        assert_eq!(st.caps, cap::DISPLAY | cap::STATS);
        assert_eq!(st.instance, 9);
        assert_eq!(st.last_op, op::CAPS);
    }

    use core::sync::atomic::{AtomicI32, AtomicU32, Ordering};
    static LAST_W: AtomicU32 = AtomicU32::new(0);
    static LAST_H: AtomicU32 = AtomicU32::new(0);
    static DISPLAY_STATUS: AtomicI32 = AtomicI32::new(0);
    static ACT_W: AtomicU32 = AtomicU32::new(0);
    static ACT_H: AtomicU32 = AtomicU32::new(0);
    unsafe extern "C" fn test_set_display(w: u32, h: u32) -> i32 {
        LAST_W.store(w, Ordering::SeqCst);
        LAST_H.store(h, Ordering::SeqCst);
        DISPLAY_STATUS.load(Ordering::SeqCst)
    }
    unsafe extern "C" fn test_get_display(w: *mut u32, h: *mut u32) {
        if !w.is_null() { *w = ACT_W.load(Ordering::SeqCst); }
        if !h.is_null() { *h = ACT_H.load(Ordering::SeqCst); }
    }

    #[test]
    fn guest_ctrl_display_set_calls_shim_and_acks() {
        let mut st = CtrlState::new();
        let mut out = [0u8; CTRL_MAX_FRAME];
        DISPLAY_STATUS.store(0, Ordering::SeqCst);
        ACT_W.store(1920, Ordering::SeqCst);
        ACT_H.store(1080, Ordering::SeqCst);
        let (db, dn) = encode_frame(CH_CTRL, &CtrlMsg::DisplaySet { width: 1920, height: 1080 });
        let r = handle_host_ctrl(&db[..dn], &mut st, Some(test_set_display), Some(test_get_display), &mut out);
        assert!(r > 0);
        assert_eq!((LAST_W.load(Ordering::SeqCst), LAST_H.load(Ordering::SeqCst)), (1920, 1080));
        let (ch, msg) = decode_frame(&out[..r]).unwrap();
        assert_eq!(ch, CH_CTRL);
        assert_eq!(msg, CtrlMsg::DisplayAck { status: 0, width: 1920, height: 1080 });
        assert_eq!(st.requests, 1);

        // Shim failure -> negative status, no size.
        DISPLAY_STATUS.store(-19, Ordering::SeqCst);
        ACT_W.store(0, Ordering::SeqCst);
        ACT_H.store(0, Ordering::SeqCst);
        let r = handle_host_ctrl(&db[..dn], &mut st, Some(test_set_display), Some(test_get_display), &mut out);
        let (_ch, msg) = decode_frame(&out[..r]).unwrap();
        assert_eq!(msg, CtrlMsg::DisplayAck { status: -19, width: 0, height: 0 });

        // No callback -> ENOSYS.
        DISPLAY_STATUS.store(0, Ordering::SeqCst);
        let r = handle_host_ctrl(&db[..dn], &mut st, None, None, &mut out);
        let (_ch, msg) = decode_frame(&out[..r]).unwrap();
        assert_eq!(msg, CtrlMsg::DisplayAck { status: ENOSYS, width: 0, height: 0 });

        // Get callback returning 0/0 falls back to the requested size.
        DISPLAY_STATUS.store(0, Ordering::SeqCst);
        ACT_W.store(0, Ordering::SeqCst);
        ACT_H.store(0, Ordering::SeqCst);
        let r = handle_host_ctrl(&db[..dn], &mut st, Some(test_set_display), Some(test_get_display), &mut out);
        let (_ch, msg) = decode_frame(&out[..r]).unwrap();
        assert_eq!(msg, CtrlMsg::DisplayAck { status: 0, width: 1920, height: 1080 });
    }

    #[test]
    fn guest_ctrl_unknown_opcode_gets_enosys_error() {
        let mut st = CtrlState::new();
        let mut out = [0u8; CTRL_MAX_FRAME];
        // Unknown opcode 0x7e with a valid ECP1 header.
        let mut frame = [0u8; CTRL_HDR_LEN + 4];
        frame[..CTRL_HDR_LEN].copy_from_slice(&CtrlHeader::new(0x7e, CH_CTRL).encode());
        let r = handle_host_ctrl(&frame, &mut st, None, None, &mut out);
        assert!(r > 0);
        let (ch, msg) = decode_frame(&out[..r]).unwrap();
        assert_eq!(ch, CH_CTRL);
        assert_eq!(msg, CtrlMsg::Error { code: ENOSYS });
        assert_eq!(st.last_op, 0x7e);

        // Bad version (valid magic) also gets ERROR(-38).
        let mut bad = [0u8; CTRL_HDR_LEN];
        bad[..CTRL_HDR_LEN].copy_from_slice(&CtrlHeader::new(op::CAPS, CH_CTRL).encode());
        bad[4] = 2;
        let r = handle_host_ctrl(&bad, &mut st, None, None, &mut out);
        let (_ch, msg) = decode_frame(&out[..r]).unwrap();
        assert_eq!(msg, CtrlMsg::Error { code: ENOSYS });

        // Bad magic is ignored entirely.
        bad[0] ^= 0xff;
        assert_eq!(handle_host_ctrl(&bad, &mut st, None, None, &mut out), 0);

        // Truncated payload for a known opcode gets ERROR(-38) too.
        let (cb, cn) = encode_frame(CH_CTRL, &CtrlMsg::DisplaySet { width: 800, height: 600 });
        let r = handle_host_ctrl(&cb[..cn - 1], &mut st, None, None, &mut out);
        let (_ch, msg) = decode_frame(&out[..r]).unwrap();
        assert_eq!(msg, CtrlMsg::Error { code: ENOSYS });
    }

    #[test]
    fn guest_ctrl_stats_snapshot_volume_port() {
        let mut st = CtrlState::new();
        let mut out = [0u8; CTRL_MAX_FRAME];
        // STATS_REQ -> STATS_REPLY
        let (sb, sn) = encode_frame(CH_CTRL, &CtrlMsg::StatsReq);
        let r = handle_host_ctrl(&sb[..sn], &mut st, None, None, &mut out);
        let (_ch, msg) = decode_frame(&out[..r]).unwrap();
        assert!(matches!(msg, CtrlMsg::StatsReply { requests: 0, .. }));
        // SNAPSHOT_PREPARE / RESUME
        let (pb, pn) = encode_frame(CH_CTRL, &CtrlMsg::SnapshotPrepare);
        let r = handle_host_ctrl(&pb[..pn], &mut st, None, None, &mut out);
        assert_eq!(decode_frame(&out[..r]).unwrap().1, CtrlMsg::SnapshotAck { status: 0 });
        let (rb, rn) = encode_frame(CH_CTRL, &CtrlMsg::SnapshotResume);
        let r = handle_host_ctrl(&rb[..rn], &mut st, None, None, &mut out);
        assert_eq!(decode_frame(&out[..r]).unwrap().1, CtrlMsg::ResumeAck { status: 0 });
        // VOLUME_ADD / REMOVE -> VolumeAck(-38)
        let (vb, vn) = encode_frame(CH_BLK, &CtrlMsg::VolumeAdd { volume: 3, sectors: 1024, read_only: false });
        let r = handle_host_ctrl(&vb[..vn], &mut st, None, None, &mut out);
        assert_eq!(decode_frame(&out[..r]).unwrap().1, CtrlMsg::VolumeAck { volume: 3, status: ENOSYS });
        // PORT_REMOVE -> PortAck(-38)
        let (qb, qn) = encode_frame(CH_NET, &CtrlMsg::PortRemove { port: 2 });
        let r = handle_host_ctrl(&qb[..qn], &mut st, None, None, &mut out);
        assert_eq!(decode_frame(&out[..r]).unwrap().1, CtrlMsg::PortAck { port: 2, status: ENOSYS });
        // LINK_STATE -> no reply
        let (lb, ln) = encode_frame(CH_NET, &CtrlMsg::LinkState { port: 1, up: true });
        assert_eq!(handle_host_ctrl(&lb[..ln], &mut st, None, None, &mut out), 0);
    }

    static LAST_VOL: AtomicU32 = AtomicU32::new(0);
    static LAST_SECTORS: core::sync::atomic::AtomicU64 = core::sync::atomic::AtomicU64::new(0);
    static LAST_ADD: AtomicU32 = AtomicU32::new(0);
    static LAST_PORT: AtomicU32 = AtomicU32::new(0);
    unsafe extern "C" fn test_volume(volume: u32, sectors: u64, _ro: u8, add: u8) -> i32 {
        LAST_VOL.store(volume, Ordering::SeqCst);
        LAST_SECTORS.store(sectors, Ordering::SeqCst);
        LAST_ADD.store(add as u32, Ordering::SeqCst);
        if volume == 99 { -22 } else { 0 }
    }
    unsafe extern "C" fn test_port(port: u32, _mac: *const u8, add: u8) -> i32 {
        LAST_PORT.store(port | ((add as u32) << 16), Ordering::SeqCst);
        0
    }

    #[test]
    fn guest_ctrl_volume_port_callbacks() {
        use core::sync::atomic::AtomicU64;
        let mut st = CtrlState::new();
        let mut out = [0u8; CTRL_MAX_FRAME];
        let (vb, vn) = encode_frame(CH_CTRL, &CtrlMsg::VolumeAdd { volume: 3, sectors: 4096, read_only: true });
        let r = handle_host_ctrl_ext(&vb[..vn], &mut st, None, None, Some(test_volume), Some(test_port), &mut out);
        assert_eq!(decode_frame(&out[..r]).unwrap().1, CtrlMsg::VolumeAck { volume: 3, status: 0 });
        assert_eq!(LAST_VOL.load(Ordering::SeqCst), 3);
        assert_eq!(LAST_SECTORS.load(Ordering::SeqCst), 4096);
        assert_eq!(LAST_ADD.load(Ordering::SeqCst), 1);

        let (rb, rn) = encode_frame(CH_CTRL, &CtrlMsg::VolumeRemove { volume: 99 });
        let r = handle_host_ctrl_ext(&rb[..rn], &mut st, None, None, Some(test_volume), Some(test_port), &mut out);
        assert_eq!(decode_frame(&out[..r]).unwrap().1, CtrlMsg::VolumeAck { volume: 99, status: -22 });
        assert_eq!(LAST_ADD.load(Ordering::SeqCst), 0);

        let mut mac = [0x52u8, 0x54, 0x00, 0x11, 0x22, 0x33];
        let (pb, pn) = encode_frame(CH_CTRL, &CtrlMsg::PortAdd { port: 5, mac });
        let r = handle_host_ctrl_ext(&pb[..pn], &mut st, None, None, Some(test_volume), Some(test_port), &mut out);
        assert_eq!(decode_frame(&out[..r]).unwrap().1, CtrlMsg::PortAck { port: 5, status: 0 });
        assert_eq!(LAST_PORT.load(Ordering::SeqCst), 5 | (1 << 16));
        mac[0] = 0;
        let (qb, qn) = encode_frame(CH_CTRL, &CtrlMsg::PortRemove { port: 5 });
        let r = handle_host_ctrl_ext(&qb[..qn], &mut st, None, None, Some(test_volume), Some(test_port), &mut out);
        assert_eq!(decode_frame(&out[..r]).unwrap().1, CtrlMsg::PortAck { port: 5, status: 0 });
        assert_eq!(LAST_PORT.load(Ordering::SeqCst), 5);
    }
}
