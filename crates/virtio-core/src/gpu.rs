//! virtio-gpu (device id 16) 2D wire protocol.
//!
//! Reference: virtio spec 5.7. Only the 2D commands used for a simple linear software framebuffer
//! are defined here (no 3D / virgl): GET_DISPLAY_INFO, RESOURCE_CREATE_2D, RESOURCE_ATTACH_BACKING,
//! TRANSFER_TO_HOST_2D, SET_SCANOUT, RESOURCE_FLUSH, RESOURCE_UNREF.

/// `struct virtio_gpu_ctrl_hdr` length (24 bytes).
pub const HDR_LEN: usize = 24;
/// `struct virtio_gpu_rect` length.
pub const RECT_LEN: usize = 16;
/// Maximum scanouts.
pub const MAX_SCANOUTS: usize = 16;
/// `struct virtio_gpu_mem_entry` length.
pub const MEM_ENTRY_LEN: usize = 16;

/// Feature bits.
pub mod feat {
    pub const VIRGL: u64 = 1 << 0;
    pub const EDID: u64 = 1 << 1;
    pub const RESOURCE_UUID: u64 = 1 << 2;
    pub const RESOURCE_BLOB: u64 = 1 << 3;
}

/// Config space offsets (`struct virtio_gpu_config`).
pub mod cfg {
    pub const EVENTS_READ: usize = 0;
    pub const EVENTS_CLEAR: usize = 4;
    pub const NUM_SCANOUTS: usize = 8;
    pub const NUM_CAPSETS: usize = 12;
}

/// Command / response types.
pub mod cmd {
    pub const GET_DISPLAY_INFO: u32 = 0x0100;
    pub const RESOURCE_CREATE_2D: u32 = 0x0101;
    pub const RESOURCE_UNREF: u32 = 0x0102;
    pub const SET_SCANOUT: u32 = 0x0103;
    pub const RESOURCE_FLUSH: u32 = 0x0104;
    pub const TRANSFER_TO_HOST_2D: u32 = 0x0105;
    pub const RESOURCE_ATTACH_BACKING: u32 = 0x0106;
    pub const RESOURCE_DETACH_BACKING: u32 = 0x0107;

    pub const RESP_OK_NODATA: u32 = 0x1100;
    pub const RESP_OK_DISPLAY_INFO: u32 = 0x1101;
    pub const RESP_ERR_UNSPEC: u32 = 0x1200;
    pub const RESP_ERR_OUT_OF_MEMORY: u32 = 0x1201;
    pub const RESP_ERR_INVALID_SCANOUT_ID: u32 = 0x1202;
    pub const RESP_ERR_INVALID_RESOURCE_ID: u32 = 0x1203;
    pub const RESP_ERR_INVALID_PARAMETER: u32 = 0x1205;
}

/// Pixel formats (subset).
pub mod format {
    pub const B8G8R8A8_UNORM: u32 = 1;
    pub const B8G8R8X8_UNORM: u32 = 2;
    pub const A8R8G8B8_UNORM: u32 = 3;
    pub const X8R8G8B8_UNORM: u32 = 4;
    pub const R8G8B8A8_UNORM: u32 = 67;
    pub const X8B8G8R8_UNORM: u32 = 68;
}

/// A display mode reported by `GET_DISPLAY_INFO`.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct DisplayMode {
    pub x: u32,
    pub y: u32,
    pub width: u32,
    pub height: u32,
    pub enabled: u32,
}

/// Little-endian writer for command structs.
pub struct CmdBuf {
    pub buf: [u8; 128],
    pub pos: usize,
}

impl CmdBuf {
    pub fn new(ty: u32) -> Self {
        let mut b = Self { buf: [0u8; 128], pos: 0 };
        b.u32(ty);
        b.u32(0); // flags
        b.u64(0); // fence_id
        b.u32(0); // ctx_id
        b.u8(0); // ring_idx
        b.u8(0);
        b.u8(0);
        b.u8(0);
        b
    }
    pub fn u8(&mut self, v: u8) {
        self.buf[self.pos] = v;
        self.pos += 1;
    }
    pub fn u32(&mut self, v: u32) {
        self.buf[self.pos..self.pos + 4].copy_from_slice(&v.to_le_bytes());
        self.pos += 4;
    }
    pub fn u64(&mut self, v: u64) {
        self.buf[self.pos..self.pos + 8].copy_from_slice(&v.to_le_bytes());
        self.pos += 8;
    }
    pub fn rect(&mut self, x: u32, y: u32, w: u32, h: u32) {
        self.u32(x);
        self.u32(y);
        self.u32(w);
        self.u32(h);
    }
    pub fn as_slice(&self) -> &[u8] {
        &self.buf[..self.pos]
    }
}

/// Decode `GET_DISPLAY_INFO` response into up to `MAX_SCANOUTS` modes; returns count.
pub fn decode_display_info(resp: &[u8], out: &mut [DisplayMode; MAX_SCANOUTS]) -> usize {
    if resp.len() < HDR_LEN {
        return 0;
    }
    let ty = u32::from_le_bytes([resp[0], resp[1], resp[2], resp[3]]);
    if ty != cmd::RESP_OK_DISPLAY_INFO {
        return 0;
    }
    let mut off = HDR_LEN;
    let mut n = 0;
    for slot in out.iter_mut() {
        if off + 24 > resp.len() || n >= MAX_SCANOUTS {
            break;
        }
        let x = u32::from_le_bytes([resp[off], resp[off + 1], resp[off + 2], resp[off + 3]]);
        let y = u32::from_le_bytes([resp[off + 4], resp[off + 5], resp[off + 6], resp[off + 7]]);
        let w = u32::from_le_bytes([resp[off + 8], resp[off + 9], resp[off + 10], resp[off + 11]]);
        let h = u32::from_le_bytes([resp[off + 12], resp[off + 13], resp[off + 14], resp[off + 15]]);
        let enabled = u32::from_le_bytes([resp[off + 16], resp[off + 17], resp[off + 18], resp[off + 19]]);
        *slot = DisplayMode { x, y, width: w, height: h, enabled };
        off += 24;
        n += 1;
    }
    n
}

/// Parse the response type from a control response header.
pub fn resp_type(resp: &[u8]) -> u32 {
    if resp.len() < 4 {
        return 0;
    }
    u32::from_le_bytes([resp[0], resp[1], resp[2], resp[3]])
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn create_2d_layout() {
        let mut c = CmdBuf::new(cmd::RESOURCE_CREATE_2D);
        c.u32(1); // resource id
        c.u32(format::B8G8R8A8_UNORM);
        c.u32(64);
        c.u32(32);
        assert_eq!(c.as_slice().len(), HDR_LEN + 16);
        assert_eq!(&c.as_slice()[0..4], &cmd::RESOURCE_CREATE_2D.to_le_bytes());
    }

    #[test]
    fn display_info_decode() {
        let mut r = [0u8; HDR_LEN + 24];
        r[0..4].copy_from_slice(&cmd::RESP_OK_DISPLAY_INFO.to_le_bytes());
        r[HDR_LEN + 8..HDR_LEN + 12].copy_from_slice(&640u32.to_le_bytes());
        r[HDR_LEN + 12..HDR_LEN + 16].copy_from_slice(&480u32.to_le_bytes());
        r[HDR_LEN + 16..HDR_LEN + 20].copy_from_slice(&1u32.to_le_bytes());
        let mut modes = [DisplayMode::default(); MAX_SCANOUTS];
        let n = decode_display_info(&r, &mut modes);
        assert_eq!(n, 1);
        assert_eq!(modes[0].width, 640);
        assert_eq!(modes[0].height, 480);
        assert_eq!(modes[0].enabled, 1);
    }
}
