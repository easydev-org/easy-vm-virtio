#!/usr/bin/env python3
import os, socket, struct, subprocess, threading, time, pathlib

MAGIC=b"EVRP"
PING,INFO,FS_READ,FS_WRITE,FS_STAT,FS_LIST,SHUTDOWN,FS_DELETE,EXEC,EXEC_STATUS,JOB,KILL,AUTH=1,2,3,4,5,6,7,8,9,10,11,12,13

def enc_frame(kind,seq,payload=b""):
    return MAGIC+bytes([1,kind])+struct.pack("<II",seq,len(payload))+payload
def enc_blob(b): return struct.pack("<I",len(b))+b
def dec_blob(d,off):
    n=struct.unpack_from("<I",d,off)[0]; return d[off+4:off+4+n],off+4+n

class Conn:
    def __init__(self,s):
        self.s=s; self.buf=b""; self.seq=0
    def recv_frame(self,timeout=30):
        end=time.time()+timeout
        while True:
            if len(self.buf)>=14:
                assert self.buf[:4]==MAGIC, repr(self.buf[:32])
                kind=self.buf[5]; seq,ln=struct.unpack_from("<II",self.buf,6)
                if len(self.buf)>=14+ln:
                    p=self.buf[14:14+ln]; self.buf=self.buf[14+ln:]
                    return kind,seq,p
            if time.time()>end: raise TimeoutError("frame")
            self.s.settimeout(max(0.05,end-time.time()))
            try: d=self.s.recv(65536)
            except socket.timeout: continue
            if not d: raise EOFError
            self.buf+=d
    def call(self,kind,payload=b""):
        self.seq+=1
        self.s.sendall(enc_frame(kind,self.seq,payload))
        rk,rs,rp=self.recv_frame()
        assert rk==kind and rs==self.seq,(rk,rs,self.seq)
        return rp

def enc_exec(shell="",argv=(),cwd="",env=(),timeout=0):
    b=enc_blob(shell.encode())
    b+=struct.pack("<I",len(argv))
    for a in argv: b+=enc_blob(a.encode())
    b+=enc_blob(cwd.encode())
    b+=struct.pack("<I",len(env))
    for e in env: b+=enc_blob(e.encode())
    b+=struct.pack("<I",timeout)
    return b

def main():
    work=pathlib.Path("/root/evio/evrp_evio"); work.mkdir(parents=True,exist_ok=True)
    cfg=work/"evio.toml"
    cfg.write_text(f'''machine = "q35"
memory_mib = 512
vcpus = 1
disk = "/root/evio/disk.raw"
kernel = "/root/evio/linux-microvm-bzImage"
initrd = "/root/evio/evio_initrd.cpio.gz"
cmdline = "console=ttyS0 rdinit=/init panic=-1 rpc=1 rpc_evio=1 initcall_blacklist=virtio_mmio_init,virtio_pci_init"
work_dir = "{work}/w"
serial_log = "{work}/serial.log"
[storage]
controller = "ahci"
[acpi]
tables = true
[virtio]
# the evio driver negotiates EVIO_MANAGED so a non-zero reserved volume id stays
# authoritative after VOLUME_REMOVE (see easy-hypervisor virtio_pci_blk_proto.rs)
evio_offer = true
[virtio.evio-channel]
enabled = true
listen = "tcp:127.0.0.1:19124"
''')
    srv=socket.socket(); srv.setsockopt(socket.SOL_SOCKET,socket.SO_REUSEADDR,1)
    srv.bind(("127.0.0.1",19124)); srv.listen(1); srv.settimeout(30)
    proc=subprocess.Popen(["/root/evio/ehyp_evio","run","--config",str(cfg)],
                          stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
    ok=False
    try:
        conn,_=srv.accept(); c=Conn(conn)
        assert c.call(PING)==b""
        print("PING ok",flush=True)
        rp=c.call(INFO)
        osn,off=dec_blob(rp,0); ver,off=dec_blob(rp,off); arch,off=dec_blob(rp,off)
        priv=rp[off]; off+=1
        nops=struct.unpack_from("<I",rp,off)[0]; off+=4
        ops=[]
        for _ in range(nops):
            o,off=dec_blob(rp,off); ops.append(o.decode())
        print("INFO:",osn,ver,arch,priv,sorted(ops),flush=True)
        assert osn==b"linux" and "exec" in ops
        rp=c.call(FS_WRITE,enc_blob(b"/evio_evrp.txt")+struct.pack("<Q",0)+enc_blob(b"hello evio evrp"))
        rc,w=struct.unpack_from("<iI",rp,0)
        assert rc==0 and w==15,(rc,w)
        rp=c.call(FS_READ,enc_blob(b"/evio_evrp.txt")+struct.pack("<QI",0,64))
        rc=struct.unpack_from("<i",rp,0)[0]
        data,off=dec_blob(rp,4)
        print("FS_READ:",rc,data,flush=True)
        assert rc==0 and data==b"hello evio evrp"
        rp=c.call(FS_STAT,enc_blob(b"/evio_evrp.txt"))
        rc,size,mode=struct.unpack_from("<iQI",rp,0)
        print("FS_STAT:",rc,size,mode,flush=True)
        assert rc==0 and size==15
        rp=c.call(FS_LIST,enc_blob(b"/"))
        rc=struct.unpack_from("<i",rp,0)[0]
        blob,_=dec_blob(rp,4)
        n=struct.unpack_from("<I",blob,0)[0]; off=4; names=[]
        for _ in range(n):
            nm,off=dec_blob(blob,off); names.append(nm.decode())
        print("FS_LIST:",rc,names[:8],flush=True)
        assert rc==0 and "evio_evrp.txt" in names
        rp=c.call(FS_DELETE,enc_blob(b"/evio_evrp.txt")+b"\x00")
        print("FS_DELETE rc=",struct.unpack_from("<i",rp,0)[0],flush=True)
        assert struct.unpack_from("<i",rp,0)[0]==0
        rp=c.call(SHUTDOWN,b"\x00")
        print("SHUTDOWN rc=",struct.unpack_from("<i",rp,0)[0],flush=True)
        conn.close()
        end=time.time()+15
        while time.time()<end and proc.poll() is None: time.sleep(0.2)
        log=work/"serial.log"
        powered=log.exists() and "reboot: Power down" in log.read_text(errors="replace")
        print("guest powered down:",powered,"ehyp exited:",proc.poll(),flush=True)
        ok=powered or proc.poll() is not None
    finally:
        if proc.poll() is None: proc.kill()
        srv.close()
        log=work/"serial.log"
        if log.exists():
            lines=log.read_text(errors="replace").splitlines()
            print("--- serial tail ---")
            for l in lines[-8:]: print(l[:200])
    print("EVRP_EVIO_TEST","PASS" if ok else "FAIL",flush=True)
    return 0 if ok else 1

if __name__=="__main__":
    raise SystemExit(main())
