//! virtio-snd (device id 25) wire protocol.
//!
//! Reference: virtio spec 5.14. Four virtqueues: controlq (0), eventq (1), txq (2), rxq (3).
//! Control messages are a 4-byte header (`code`) plus a body; responses carry the same code
//! with status `VIRTIO_SND_S_*` in the header (`0x8000` = OK). PCM I/O requests on txq/rxq are
//! `[virtio_snd_pcm_xfer (u32 stream_id)][PCM data]` with a device-writable status
//! (`virtio_snd_pcm_status`, 8 bytes).

/// Control queue / event queue / tx / rx indices.
pub const VQ_CONTROL: u16 = 0;
pub const VQ_EVENT: u16 = 1;
pub const VQ_TX: u16 = 2;
pub const VQ_RX: u16 = 3;

/// Config space (`struct virtio_snd_config`, 16 bytes).
pub mod cfg {
    pub const JACKS: usize = 0;
    pub const STREAMS: usize = 4;
    pub const CHMAPS: usize = 8;
    pub const CONTROLS: usize = 12;
}

/// Request / response codes.
pub mod code {
    pub const R_JACK_INFO: u32 = 1;
    pub const R_JACK_REMAP: u32 = 2;
    pub const R_PCM_INFO: u32 = 0x0100;
    pub const R_PCM_SET_PARAMS: u32 = 0x0101;
    pub const R_PCM_PREPARE: u32 = 0x0102;
    pub const R_PCM_RELEASE: u32 = 0x0103;
    pub const R_PCM_START: u32 = 0x0104;
    pub const R_PCM_STOP: u32 = 0x0105;
    pub const R_CHMAP_INFO: u32 = 0x0200;
    pub const R_CTL_INFO: u32 = 0x0300;
    pub const R_CTL_ENUM_ITEMS: u32 = 0x0301;
    pub const R_CTL_READ: u32 = 0x0302;
    pub const R_CTL_WRITE: u32 = 0x0303;
    pub const R_CTL_TLV_READ: u32 = 0x0304;
    pub const R_CTL_TLV_WRITE: u32 = 0x0305;
    pub const R_CTL_TLV_COMMAND: u32 = 0x0306;

    pub const S_OK: u32 = 0x8000;
    pub const S_BAD_MSG: u32 = 0x8001;
    pub const S_NOT_SUPP: u32 = 0x8002;
    pub const S_IO_ERR: u32 = 0x8003;
}

/// PCM stream directions.
pub mod dir {
    pub const OUTPUT: u8 = 0;
    pub const INPUT: u8 = 1;
}

/// PCM sample formats.
pub mod pcm_fmt {
    pub const S16: u8 = 5;
    pub const U16: u8 = 6;
    pub const S32: u8 = 17;
}

/// PCM frame rates.
pub mod pcm_rate {
    pub const R44100: u8 = 6;
    pub const R48000: u8 = 7;
}

/// PCM stream features.
pub mod pcm_feat {
    pub const SHMEM_HOST: u32 = 1 << 0;
    pub const SHMEM_GUEST: u32 = 1 << 1;
    pub const MSG_POLLING: u32 = 1 << 2;
    pub const EVT_SHMEM_PERIODS: u32 = 1 << 3;
    pub const EVT_XRUNS: u32 = 1 << 4;
}

/// `struct virtio_snd_pcm_info` size (24 bytes: 4 hdr + 4 features + 8 formats + 8 rates -
/// actually hda_fn_nid(4) + features(4) + formats(8) + rates(8) + direction(1)+chmin(1)+chmax(1)+pad(5)
/// = 32 bytes).
pub const PCM_INFO_SIZE: usize = 32;

/// Decoded `struct virtio_snd_pcm_info`.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PcmInfo {
    pub hda_fn_nid: u32,
    pub features: u32,
    pub formats: u64,
    pub rates: u64,
    pub direction: u8,
    pub channels_min: u8,
    pub channels_max: u8,
}

impl PcmInfo {
    pub fn decode(b: &[u8]) -> Option<Self> {
        if b.len() < PCM_INFO_SIZE {
            return None;
        }
        Some(Self {
            hda_fn_nid: u32::from_le_bytes([b[0], b[1], b[2], b[3]]),
            features: u32::from_le_bytes([b[4], b[5], b[6], b[7]]),
            formats: u64::from_le_bytes([b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]]),
            rates: u64::from_le_bytes([b[16], b[17], b[18], b[19], b[20], b[21], b[22], b[23]]),
            direction: b[24],
            channels_min: b[25],
            channels_max: b[26],
        })
    }
}

/// Little-endian command buffer.
pub struct CmdBuf {
    pub buf: [u8; 64],
    pub pos: usize,
}

impl CmdBuf {
    pub fn new(code: u32) -> Self {
        let mut b = Self { buf: [0u8; 64], pos: 0 };
        b.u32(code);
        b
    }
    pub fn u8(&mut self, v: u8) {
        self.buf[self.pos] = v;
        self.pos += 1;
    }
    pub fn u16(&mut self, v: u16) {
        self.buf[self.pos..self.pos + 2].copy_from_slice(&v.to_le_bytes());
        self.pos += 2;
    }
    pub fn u32(&mut self, v: u32) {
        self.buf[self.pos..self.pos + 4].copy_from_slice(&v.to_le_bytes());
        self.pos += 4;
    }
    pub fn as_slice(&self) -> &[u8] {
        &self.buf[..self.pos]
    }
}

/// Decode the response header code.
pub fn resp_code(b: &[u8]) -> u32 {
    if b.len() < 4 {
        return 0;
    }
    u32::from_le_bytes([b[0], b[1], b[2], b[3]])
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn set_params_layout() {
        let mut c = CmdBuf::new(code::R_PCM_SET_PARAMS);
        c.u32(0); // stream_id
        c.u32(4096);
        c.u32(1024);
        c.u32(0);
        c.u8(2);
        c.u8(pcm_fmt::S16);
        c.u8(pcm_rate::R48000);
        c.u8(0);
        assert_eq!(c.as_slice().len(), 4 + 4 + 4 + 4 + 4 + 4);
    }

    #[test]
    fn pcm_info_decode() {
        let mut b = [0u8; PCM_INFO_SIZE];
        b[0..4].copy_from_slice(&3u32.to_le_bytes());
        b[4..8].copy_from_slice(&0u32.to_le_bytes());
        b[24] = dir::OUTPUT;
        b[25] = 1;
        b[26] = 2;
        let info = PcmInfo::decode(&b).unwrap();
        assert_eq!(info.hda_fn_nid, 3);
        assert_eq!(info.direction, dir::OUTPUT);
        assert_eq!(info.channels_max, 2);
    }
}
