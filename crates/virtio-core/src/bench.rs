//! Tiny benchmark harness shared by every device driver.
//!
//! A benchmark prints exactly one line through the platform HAL log:
//!
//! ```text
//! EVBENCH <device> <key>=<value> [<key>=<value> ...]
//! ```
//!
//! The host-side benchmark runner greps the serial/console log for `EVBENCH` lines, so the
//! format is identical on every OS. Timing always comes from `HalTable::now_us` (microseconds).

use crate::hal::HalTable;

/// Fixed-capacity line builder (no allocator needed in kernel context).
pub struct LineBuf {
    buf: [u8; 320],
    len: usize,
}

impl LineBuf {
    pub fn new(dev: &str) -> Self {
        let mut b = LineBuf { buf: [0; 320], len: 0 };
        b.push_str("EVBENCH ");
        b.push_str(dev);
        b
    }

    pub fn push_str(&mut self, s: &str) {
        let bytes = s.as_bytes();
        let n = bytes.len().min(self.buf.len() - self.len);
        self.buf[self.len..self.len + n].copy_from_slice(&bytes[..n]);
        self.len += n;
    }

    pub fn push_u64(&mut self, mut v: u64) {
        let mut tmp = [0u8; 20];
        let mut n = 0usize;
        if v == 0 {
            self.push_str("0");
            return;
        }
        while v > 0 && n < tmp.len() {
            tmp[n] = b'0' + (v % 10) as u8;
            v /= 10;
            n += 1;
        }
        while n > 0 {
            n -= 1;
            let ch = tmp[n];
            if self.len < self.buf.len() {
                self.buf[self.len] = ch;
                self.len += 1;
            }
        }
    }

    pub fn kv_u64(&mut self, key: &str, v: u64) {
        self.push_str(" ");
        self.push_str(key);
        self.push_str("=");
        self.push_u64(v);
    }

    pub fn kv_i64(&mut self, key: &str, v: i64) {
        self.push_str(" ");
        self.push_str(key);
        self.push_str("=");
        if v < 0 {
            self.push_str("-");
            self.push_u64((-v) as u64);
        } else {
            self.push_u64(v as u64);
        }
    }

    pub fn kv_str(&mut self, key: &str, v: &str) {
        self.push_str(" ");
        self.push_str(key);
        self.push_str("=");
        self.push_str(v);
    }

    pub fn flush(&mut self, hal: &HalTable) {
        unsafe {
            (hal.log)(hal.ctx, 2, self.buf.as_ptr(), self.len);
        }
    }
}

/// Current time in microseconds from the HAL.
pub fn now_us(hal: &HalTable) -> u64 {
    (hal.now_us)(hal.ctx)
}

/// Convert a byte count over `dt_us` microseconds into MiB/s (integer).
pub fn mib_per_s(bytes: u64, dt_us: u64) -> u64 {
    if dt_us == 0 {
        return 0;
    }
    bytes.saturating_mul(1_000_000) / dt_us / (1024 * 1024)
}

/// Convert an operation count over `dt_us` microseconds into ops/s (integer).
pub fn ops_per_s(ops: u64, dt_us: u64) -> u64 {
    if dt_us == 0 {
        return 0;
    }
    ops.saturating_mul(1_000_000) / dt_us
}
