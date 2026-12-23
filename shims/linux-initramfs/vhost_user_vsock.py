#!/usr/bin/env python3
"""Minimal vhost-user vsock backend for QEMU `vhost-user-vsock-pci-non-transitional`.

Listens on a UNIX socket (given as argv[1]) and serves the vhost-user protocol:
GET/SET_FEATURES, GET/SET_PROTOCOL_FEATURES, GET_CONFIG (guest_cid), SET_OWNER,
SET_MEM_TABLE, SET_VRING_{NUM,ADDR,BASE,KICK,CALL,ENABLE}, GET_VRING_BASE.

It implements a tiny vsock peer: a guest STREAM REQUEST is answered with a STREAM
RESPONSE, guest RW payload is echoed back as an RW packet, and CREDIT_REQUEST is
answered with a CREDIT_UPDATE. This is enough to exercise the guest virtio-vsock
driver end to end.
"""
import mmap, os, socket, struct, sys, threading, select

VHOST_USER_VERSION = 1
VHOST_USER_REPLY_MASK = 1 << 2
VHOST_USER_NEED_REPLY_MASK = 1 << 3

REQ = {
    "GET_FEATURES": 1, "SET_FEATURES": 2, "SET_OWNER": 3, "RESET_OWNER": 4,
    "SET_MEM_TABLE": 5, "SET_VRING_NUM": 8, "SET_VRING_ADDR": 9,
    "SET_VRING_BASE": 10, "GET_VRING_BASE": 11, "SET_VRING_KICK": 12,
    "SET_VRING_CALL": 13, "SET_VRING_ERR": 14, "GET_PROTOCOL_FEATURES": 15,
    "SET_PROTOCOL_FEATURES": 16, "GET_QUEUE_NUM": 17, "SET_VRING_ENABLE": 18,
    "GET_CONFIG": 24, "SET_CONFIG": 25, "GET_MAX_MEM_SLOTS": 36,
    "SET_STATUS": 39, "GET_STATUS": 40,
}
NAME = {v: k for k, v in REQ.items()}

PROTOCOL_F_MQ = 1 << 0
PROTOCOL_F_REPLY_ACK = 1 << 3
PROTOCOL_F_CONFIG = 1 << 9
PROTOCOL_F_STATUS = 1 << 16

VHOST_USER_F_PROTOCOL_FEATURES = 1 << 30
VIRTIO_F_VERSION_1 = 1 << 32
VIRTIO_RING_F_INDIRECT_DESC = 1 << 28
VIRTIO_RING_F_EVENT_IDX = 1 << 29
VIRTIO_F_IN_ORDER = 1 << 35
VIRTIO_F_NOTIFICATION_DATA = 1 << 38

GUEST_CID = 3


class Region:
    def __init__(self, gpa, size, uaddr, mmap_off, fd):
        self.gpa = gpa
        self.size = size
        self.uaddr = uaddr
        self.mmap_off = mmap_off
        self.fd = fd
        self.mm = mmap.mmap(fd, size, offset=mmap_off, access=mmap.ACCESS_WRITE)

    def read(self, gpa, n):
        off = gpa - self.gpa
        if off < 0 or off + n > self.size:
            return None
        return self.mm[off:off + n]

    def write(self, gpa, data):
        off = gpa - self.gpa
        if off < 0 or off + len(data) > self.size:
            return False
        self.mm[off:off + len(data)] = data
        return True


class Backend:
    def __init__(self, path):
        self.path = path
        self.sock = None
        self.regions = []
        self.features = 0
        self.protocol_features = 0
        self.vrings = {}  # index -> dict(num, addr, base, kick_fd, call_fd, enabled)
        self.pending_fds = []
        self.mu = threading.Lock()
        self.stop = False

    def find_region(self, gpa, n):
        for r in self.regions:
            if r.gpa <= gpa and gpa + n <= r.gpa + r.size:
                return r
        return None

    def find_uaddr(self, uaddr, n):
        for r in self.regions:
            if r.uaddr <= uaddr and uaddr + n <= r.uaddr + r.size:
                return r
        return None

    def send_reply(self, sock, req, payload=b"", flags=VHOST_USER_VERSION | VHOST_USER_REPLY_MASK):
        hdr = struct.pack("<III", req, flags, len(payload))
        sock.sendall(hdr + payload)

    def get_config_payload(self):
        region = struct.pack("<Q", GUEST_CID) + b"\0" * (256 - 8)
        return region

    def handle_msg(self, sock, req, flags, payload, fds):
        name = NAME.get(req, "?%d" % req)
        print("MSG", name, "flags", hex(flags), "size", len(payload), "fds", len(fds), flush=True)
        reply = None
        if req == REQ["GET_FEATURES"]:
            reply = struct.pack("<Q", self.features)
        elif req == REQ["GET_PROTOCOL_FEATURES"]:
            reply = struct.pack("<Q", self.protocol_features)
        elif req == REQ["SET_PROTOCOL_FEATURES"]:
            self.protocol_features = struct.unpack_from("<Q", payload, 0)[0]
        elif req == REQ["GET_CONFIG"]:
            off, size, fl = struct.unpack_from("<III", payload, 0)
            region = self.get_config_payload()
            region = region[off:off + size]
            region = region.ljust(size, b"\0")
            reply = struct.pack("<III", off, size, 0) + region
        elif req == REQ["SET_MEM_TABLE"]:
            nregions, _pad = struct.unpack_from("<II", payload, 0)
            self.regions = []
            for i in range(nregions):
                gpa, size, uaddr, moff = struct.unpack_from("<QQQQ", payload, 8 + i * 32)
                if i < len(fds):
                    self.regions.append(Region(gpa, size, uaddr, moff, fds[i]))
            print("SET_MEM_TABLE nregions", nregions, "regions", [(hex(r.gpa), hex(r.size)) for r in self.regions], flush=True)
        elif req == REQ["SET_VRING_NUM"]:
            idx, num = struct.unpack_from("<II", payload, 0)
            self.vrings.setdefault(idx, {})["num"] = num
        elif req == REQ["SET_VRING_ADDR"]:
            idx, flags2, desc, used, avail, log = struct.unpack_from("<IIQQQQ", payload, 0)
            vr = self.vrings.setdefault(idx, {})
            vr["desc"] = desc
            vr["used"] = used
            vr["avail"] = avail
            vr["last_avail"] = 0
        elif req == REQ["SET_VRING_BASE"]:
            idx, base = struct.unpack_from("<II", payload, 0)
            self.vrings.setdefault(idx, {})["last_avail"] = base
        elif req == REQ["GET_VRING_BASE"]:
            idx, _ = struct.unpack_from("<II", payload, 0)
            vr = self.vrings.get(idx, {})
            reply = struct.pack("<II", idx, vr.get("last_avail", 0))
        elif req == REQ["SET_VRING_KICK"]:
            idx, _ = struct.unpack_from("<II", payload, 0)
            if fds:
                self.vrings.setdefault(idx, {})["kick_fd"] = fds[0]
        elif req == REQ["SET_VRING_CALL"]:
            idx, _ = struct.unpack_from("<II", payload, 0)
            if fds:
                self.vrings.setdefault(idx, {})["call_fd"] = fds[0]
        elif req == REQ["SET_VRING_ENABLE"]:
            idx, en = struct.unpack_from("<II", payload, 0)
            self.vrings.setdefault(idx, {})["enabled"] = bool(en)
        elif req == REQ["GET_QUEUE_NUM"]:
            reply = struct.pack("<Q", 1)
        elif req == REQ["GET_MAX_MEM_SLOTS"]:
            reply = struct.pack("<Q", 512)
        elif req == REQ["SET_OWNER"]:
            pass
        elif req == REQ["GET_STATUS"]:
            reply = struct.pack("<Q", 0)
        elif req in (REQ["SET_FEATURES"], REQ["SET_STATUS"], REQ["SET_VRING_ERR"], REQ["SET_CONFIG"]):
            pass
        # reply when needed
        if flags & VHOST_USER_NEED_REPLY_MASK:
            self.send_reply(sock, req, reply or b"")
        elif reply is not None:
            self.send_reply(sock, req, reply)

    def recv_fds(self, sock, want, timeout=1.0):
        fds = []
        old = sock.gettimeout()
        sock.settimeout(timeout)
        try:
            while len(fds) < want:
                data, ancdata, flags, addr = sock.recvmsg(1, socket.CMSG_SPACE(4 * 8))
                if not data:
                    break
                for cmsg_level, cmsg_type, cmsg_data in ancdata:
                    if cmsg_level == socket.SOL_SOCKET and cmsg_type == socket.SCM_RIGHTS:
                        arr = struct.unpack("i" * (len(cmsg_data) // 4), cmsg_data)
                        fds.extend(arr)
        except Exception:
            pass
        finally:
            sock.settimeout(old)
        return fds

    def ring_read(self, gpa, n):
        r = self.find_region(gpa, n)
        return r.read(gpa, n) if r else None

    def ring_write(self, gpa, data):
        r = self.find_region(gpa, len(data))
        return r.write(gpa, data) if r else False

    def uread(self, uaddr, n):
        r = self.find_uaddr(uaddr, n)
        if not r:
            return None
        off = uaddr - r.uaddr
        return r.mm[off:off + n]

    def uwrite(self, uaddr, data):
        r = self.find_uaddr(uaddr, len(data))
        if not r:
            return False
        off = uaddr - r.uaddr
        r.mm[off:off + len(data)] = data
        return True

    def handle_tx(self, vr, used_idx_ref):
        """Process transmitq (index 1): read descriptor chains, echo vsock packets to rxq."""
        desc_addr = vr.get("desc")
        avail_addr = vr.get("avail")
        used_addr = vr.get("used")
        num = vr.get("num", 0)
        if not desc_addr or not avail_addr or not used_addr or num == 0:
            return
        avail = self.uread(avail_addr, 4 + 2 * num + 2)
        if avail is None:
            return
        avail_idx = struct.unpack_from("<H", avail, 2)[0]
        if not getattr(self, "_txdbg3", 0):
            self._txdbg3 = 1
            print("TX avail_idx", avail_idx, "last", vr.get("last_avail", 0), flush=True)
        last = vr.get("last_avail", 0)
        while last != avail_idx:
            slot = last % num
            head = struct.unpack_from("<H", avail, 4 + 2 * slot)[0]
            # collect chain
            chunks = []
            idx = head
            guard = 0
            while guard < 64:
                guard += 1
                d = self.uread(desc_addr + idx * 16, 16)
                if d is None:
                    break
                addr, length, flags, nxt = struct.unpack("<QIHH", d)
                if flags & 4:  # indirect
                    continue
                buf = self.ring_read(addr, length)
                if buf is None:
                    break
                chunks.append(buf)
                if not (flags & 1):
                    break
                idx = nxt
            last = (last + 1) & 0xffff
            vr["last_avail"] = last
            data = b"".join(chunks)
            print("TX chain bytes", len(data), "head", head, flush=True)
            if len(data) >= 44:
                src_cid, dst_cid, src_port, dst_port, plen, ptype, op, flags, buf_alloc, fwd_cnt = \
                    struct.unpack_from("<QQIIIHHIII", data, 0)
                payload = data[44:44 + plen]
                self.on_vsock_tx(vr, src_cid, dst_cid, src_port, dst_port, ptype, op, buf_alloc, fwd_cnt, payload)
            # add used entry (id=head, len=0)
            used_idx = struct.unpack_from("<H", self.uread(used_addr, 4), 2)[0]
            entry = struct.pack("<II", head, 0)
            self.uwrite(used_addr + 4 + (used_idx % num) * 8, entry)
            used_idx = (used_idx + 1) & 0xffff
            self.uwrite(used_addr + 2, struct.pack("<H", used_idx))
            call_fd = vr.get("call_fd")
            if call_fd is not None:
                try:
                    os.write(call_fd, b"\x01\x00\x00\x00\x00\x00\x00\x00")
                except OSError:
                    pass
            break

    def on_vsock_tx(self, tx_vr, src_cid, dst_cid, src_port, dst_port, ptype, op, buf_alloc, fwd_cnt, payload):
        # find rxq (index 0) and send a response packet
        rx_vr = self.vrings.get(0)
        if not rx_vr:
            return
        if op == 1:  # STREAM REQUEST -> RESPONSE
            hdr = struct.pack("<QQIIIHHIII", GUEST_CID, src_cid, dst_port, src_port, 0,
                              1, 2, 0, 65536, 0)
            self.send_rx(rx_vr, hdr + b"")
        elif op == 5:  # RW -> echo back
            resp = payload
            hdr = struct.pack("<QQIIIHHIII", GUEST_CID, src_cid, dst_port, src_port,
                              len(resp), 1, 5, 0, 65536, 0)
            self.send_rx(rx_vr, hdr + resp)
        elif op == 7:  # CREDIT_REQUEST -> CREDIT_UPDATE
            hdr = struct.pack("<QQIIIHHIII", GUEST_CID, src_cid, dst_port, src_port, 0,
                              1, 6, 0, 65536, 0)
            self.send_rx(rx_vr, hdr)

    def send_rx(self, rx_vr, packet):
        num = rx_vr.get("num", 0)
        desc_addr = rx_vr["desc"]
        avail_addr = rx_vr["avail"]
        used_addr = rx_vr["used"]
        if not desc_addr or num == 0:
            return
        avail = self.uread(avail_addr, 4 + 2 * num + 2)
        if avail is None:
            return
        avail_idx = struct.unpack_from("<H", avail, 2)[0]
        if not getattr(self, "_txdbg3", 0):
            self._txdbg3 = 1
            print("TX avail_idx", avail_idx, "last", vr.get("last_avail", 0), flush=True)
        last = rx_vr.get("last_avail", 0)
        if last == avail_idx:
            return
        slot = last % num
        head = struct.unpack_from("<H", avail, 4 + 2 * slot)[0]
        # walk chain, collect writable buffers
        idx = head
        written = 0
        rem = packet
        guard = 0
        while guard < 64:
            guard += 1
            d = self.uread(desc_addr + idx * 16, 16)
            if d is None:
                break
            addr, length, flags, nxt = struct.unpack("<QIHH", d)
            if flags & 2:  # write
                n = min(length, len(rem))
                if n > 0:
                    self.ring_write(addr, rem[:n])
                    rem = rem[n:]
                    written += n
            if not (flags & 1):
                break
            idx = nxt
        rx_vr["last_avail"] = (last + 1) & 0xffff
        used_idx = struct.unpack_from("<H", self.uread(used_addr, 4), 2)[0]
        self.uwrite(used_addr + 4 + (used_idx % num) * 8, struct.pack("<II", head, written))
        used_idx = (used_idx + 1) & 0xffff
        self.uwrite(used_addr + 2, struct.pack("<H", used_idx))
        call_fd = rx_vr.get("call_fd")
        if call_fd is not None:
            try:
                os.write(call_fd, b"\x01\x00\x00\x00\x00\x00\x00\x00")
            except OSError:
                pass

    def poll_loop(self):
        import time
        while not self.stop:
            fds = []
            idxs = []
            for i, vr in list(self.vrings.items()):
                k = vr.get("kick_fd")
                if k is not None:
                    fds.append(k)
                    idxs.append(i)
            if fds:
                try:
                    r, _, _ = select.select(fds, [], [], 0.01)
                except (OSError, ValueError):
                    r = []
                for fd in r:
                    try:
                        os.read(fd, 8)
                    except OSError:
                        pass
                    i = idxs[fds.index(fd)]
                    vr = self.vrings.get(i)
                    if vr is not None and i == 1:
                        self.handle_tx(vr, None)
            # KVM ioeventfd mode means QEMU never sends a kick fd; poll the tx ring anyway.
            tx = self.vrings.get(1)
            if tx is not None:
                try:
                    self.handle_tx(tx, None)
                except Exception as e:
                    print("TXERR", repr(e), flush=True)
            time.sleep(0.005)

    def run(self):
        try:
            os.unlink(self.path)
        except FileNotFoundError:
            pass
        srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        srv.bind(self.path)
        srv.listen(1)
        print("vhost-user-vsock backend listening on", self.path, flush=True)
        conn, _ = srv.accept()
        print("QEMU connected", flush=True)
        self.features = (VHOST_USER_F_PROTOCOL_FEATURES | VIRTIO_F_VERSION_1 |
                         VIRTIO_RING_F_INDIRECT_DESC | VIRTIO_RING_F_EVENT_IDX |
                         VIRTIO_F_IN_ORDER | VIRTIO_F_NOTIFICATION_DATA)
        self.protocol_features = PROTOCOL_F_MQ | PROTOCOL_F_REPLY_ACK | PROTOCOL_F_CONFIG | PROTOCOL_F_STATUS
        t = threading.Thread(target=self.poll_loop, daemon=True)
        t.start()
        conn.settimeout(1.0)
        buf = b""
        fds = []
        while not self.stop:
            try:
                data, ancdata, flags, addr = conn.recvmsg(4096, socket.CMSG_SPACE(4 * 8))
            except socket.timeout:
                continue
            except OSError:
                break
            if not data:
                break
            for cmsg_level, cmsg_type, cmsg_data in ancdata:
                if cmsg_level == socket.SOL_SOCKET and cmsg_type == socket.SCM_RIGHTS:
                    self.pending_fds.extend(struct.unpack("i" * (len(cmsg_data) // 4), cmsg_data))
            buf += data
            while len(buf) >= 12:
                req, fl, sz = struct.unpack_from("<III", buf, 0)
                if len(buf) < 12 + sz:
                    break
                payload = buf[12:12 + sz]
                buf = buf[12 + sz:]
                need = 0
                if req in (REQ["SET_VRING_KICK"], REQ["SET_VRING_CALL"], REQ["SET_VRING_ERR"]):
                    need = 1
                elif req == REQ["SET_MEM_TABLE"]:
                    need = struct.unpack_from("<I", payload, 0)[0]
                use = self.pending_fds[:need]
                self.pending_fds = self.pending_fds[need:]
                self.handle_msg(conn, req, fl, payload, use)
        print("backend exiting", flush=True)


if __name__ == "__main__":
    Backend(sys.argv[1]).run()
