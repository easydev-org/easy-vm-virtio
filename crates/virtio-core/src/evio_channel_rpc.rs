//! C ABI bridge: run the private [`crate::rpc_server::RpcServer`] over evio-channel.
//!
//! This is the EVRP transport on our private evio-channel device (replacing the serial carrier
//! as the primary transport). The RPC protocol and server are transport-neutral; only the byte
//! stream source/sink changes. `virtio_rpc_init()` / `virtio_rpc_set_token()` are shared with
//! the serial bridge (`serial_rpc.rs`) so shims keep one server instance.

use crate::evio_channel_dev;
use crate::rpc_server::MAX_RESPONSE;
use crate::serial_rpc;

static mut EVIO_RX: [u8; MAX_RESPONSE] = [0; MAX_RESPONSE];
static mut EVIO_TX: [u8; MAX_RESPONSE] = [0; MAX_RESPONSE];
static mut EVIO_PEND_LEN: usize = 0;
static mut EVIO_PEND_OFF: usize = 0;

/// C ABI: drain evio-channel, feed the shared EVRP RPC server, and write queued responses back.
/// Returns the number of response frames sent.
#[no_mangle]
pub unsafe extern "C" fn virtio_rpc_poll_evio() -> i32 {
    if !serial_rpc::rpc_server_ready() {
        return -1;
    }
    let rx = &mut *core::ptr::addr_of_mut!(EVIO_RX);
    let tx = &mut *core::ptr::addr_of_mut!(EVIO_TX);
    let mut sent = 0;
    loop {
        let n = evio_channel_dev::evio_channel_recv(rx.as_mut_ptr(), rx.len());
        if n <= 0 {
            break;
        }
        serial_rpc::rpc_feed(&rx[..n as usize]);
    }
    let pend_len = &mut *core::ptr::addr_of_mut!(EVIO_PEND_LEN);
    let pend_off = &mut *core::ptr::addr_of_mut!(EVIO_PEND_OFF);
    loop {
        if *pend_len == 0 {
            let n = serial_rpc::rpc_next_response(tx);
            if n == 0 {
                break;
            }
            *pend_len = n;
            *pend_off = 0;
        }
        // evio-channel DATA payload max is TX_BUF_LEN - HDR_LEN = 4064 bytes; split responses.
        let chunk = core::cmp::min(*pend_len - *pend_off, 4064);
        let w = evio_channel_dev::evio_channel_send(tx[*pend_off..].as_ptr(), chunk);
        if w > 0 {
            *pend_off += w as usize;
            if *pend_off >= *pend_len {
                *pend_len = 0;
                *pend_off = 0;
                sent += 1;
            }
            continue;
        }
        evio_channel_dev::evio_channel_poll();
        let w2 = evio_channel_dev::evio_channel_send(tx[*pend_off..].as_ptr(), chunk);
        if w2 > 0 {
            *pend_off += w2 as usize;
            if *pend_off >= *pend_len {
                *pend_len = 0;
                *pend_off = 0;
                sent += 1;
            }
            continue;
        }
        break;
    }
    sent
}
