/*
 * Phase-1 Linux shim: a tiny initramfs `init` that drives the virtio-serial device through
 * the portable Rust core (libvirtio_core.a) over virtio-mmio on a QEMU microvm.
 *
 * It is deliberately minimal: it only implements the Hal primitives the core needs
 * (MMIO via /dev/mem, DMA via anonymous pages + /proc/self/pagemap, time via clock_gettime)
 * and then uses the C ABI exported by the core:
 *
 *   virtio_serial_init / poll_control / poll / avail / read / write / port / shutdown
 *
 * The test protocol over the virtio-serial port is line based:
 *   guest -> host: "GUEST_READY\n"
 *   host  -> guest: "ping:<payload>\n"
 *   guest -> host:  "pong:<payload>\n"
 *   host  -> guest: "quit\n"
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* ---- C ABI exported by virtio-core ---- */
struct DmaBuf {
    uint8_t *virt;
    uint64_t dma;
    size_t len;
};

struct HalTable {
    void *ctx;
    uint8_t (*mmio_read8)(void *, size_t);
    void (*mmio_write8)(void *, size_t, uint8_t);
    uint16_t (*mmio_read16)(void *, size_t);
    void (*mmio_write16)(void *, size_t, uint16_t);
    uint32_t (*mmio_read32)(void *, size_t);
    void (*mmio_write32)(void *, size_t, uint32_t);
    uint32_t (*pci_read_config)(void *, uint16_t, uint8_t);
    void (*pci_write_config)(void *, uint16_t, uint8_t, uint32_t);
    int (*dma_alloc)(void *, size_t, size_t, struct DmaBuf *);
    void (*dma_free)(void *, const struct DmaBuf *);
    void (*dma_sync_for_device)(void *, const struct DmaBuf *);
    void (*dma_sync_for_cpu)(void *, const struct DmaBuf *);
    uint64_t (*now_us)(void *);
    void (*delay_us)(void *, uint32_t);
    size_t (*page_size)(void *);
    void (*log)(void *, uint8_t, const uint8_t *, size_t);
};

extern int32_t virtio_serial_init(const struct HalTable *hal, size_t base);
extern int32_t virtio_serial_poll_control(void);
extern void virtio_serial_poll(void);
extern int32_t virtio_serial_avail(void);
extern int32_t virtio_serial_read(uint8_t *buf, size_t len);
extern int32_t virtio_serial_write(const uint8_t *buf, size_t len);
extern int32_t virtio_serial_port(void);
extern void virtio_serial_shutdown(void);

/* ---- private RPC server C ABI (from virtio-core) ---- */
struct FileOpsTable {
    void *ctx;
    int32_t (*read_file)(void *, const uint8_t *, size_t, uint64_t, uint8_t *, size_t);
    int32_t (*write_file)(void *, const uint8_t *, size_t, uint64_t, const uint8_t *, size_t);
    int32_t (*stat_file)(void *, const uint8_t *, size_t, uint64_t *, uint32_t *);
    int32_t (*list_dir)(void *, const uint8_t *, size_t, uint8_t *, size_t);
};
extern int32_t virtio_rpc_init(const struct FileOpsTable *ops, const uint8_t *os_name, const uint8_t *version);
extern int32_t virtio_rpc_poll(void);

#include <dirent.h>
#include <sys/stat.h>

static int path_from(const uint8_t *p, size_t n, char *out, size_t cap) {
    if (n == 0 || n + 1 > cap) return -1;
    memcpy(out, p, n);
    out[n] = 0;
    return 0;
}
static int32_t ops_read_file(void *c, const uint8_t *path, size_t plen, uint64_t off, uint8_t *buf, size_t len) {
    (void)c;
    char p[512];
    if (path_from(path, plen, p, sizeof(p)) < 0) return -22;
    int fd = open(p, O_RDONLY);
    if (fd < 0) return -2;
    ssize_t n = pread(fd, buf, len, (off_t)off);
    close(fd);
    return n < 0 ? -5 : (int32_t)n;
}
static int32_t ops_write_file(void *c, const uint8_t *path, size_t plen, uint64_t off, const uint8_t *data, size_t len) {
    (void)c;
    char p[512];
    if (path_from(path, plen, p, sizeof(p)) < 0) return -22;
    int fd = open(p, O_WRONLY | O_CREAT, 0644);
    if (fd < 0) return -2;
    ssize_t n = pwrite(fd, data, len, (off_t)off);
    close(fd);
    return n < 0 ? -5 : (int32_t)n;
}
static int32_t ops_stat_file(void *c, const uint8_t *path, size_t plen, uint64_t *size, uint32_t *mode) {
    (void)c;
    char p[512];
    if (path_from(path, plen, p, sizeof(p)) < 0) return -22;
    struct stat st;
    if (stat(p, &st) < 0) return -2;
    *size = (uint64_t)st.st_size;
    *mode = (uint32_t)st.st_mode;
    return 0;
}
static int32_t ops_list_dir(void *c, const uint8_t *path, size_t plen, uint8_t *out, size_t cap) {
    (void)c;
    char p[512];
    if (path_from(path, plen, p, sizeof(p)) < 0) return -22;
    DIR *d = opendir(p);
    if (!d) return -2;
    size_t pos = 4;
    uint32_t count = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        size_t nl = strlen(e->d_name);
        if (pos + 4 + nl > cap) break;
        uint32_t l = (uint32_t)nl;
        memcpy(out + pos, &l, 4);
        pos += 4;
        memcpy(out + pos, e->d_name, nl);
        pos += nl;
        count++;
    }
    closedir(d);
    memcpy(out, &count, 4);
    return (int32_t)pos;
}
static struct FileOpsTable RPC_OPS = { 0, ops_read_file, ops_write_file, ops_stat_file, ops_list_dir };

/* ---- Hal implementation ---- */
static int mem_fd = -1;
static void console_write(const char *s);

/* Map the page containing `addr` and return the virtual pointer; MMIO accesses are within one
 * 4 KiB page per BAR/slot in this test. */
static uint8_t *map_page(size_t addr) {
    size_t base = addr & ~(size_t)0xfff;
    void *p = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED, mem_fd, (off_t)base);
    if (p == MAP_FAILED) return NULL;
    return (uint8_t *)p + (addr - base);
}
/* Direct volatile access to the mapped slot base (the whole 4K page stays mapped). */

static uint8_t *slot_ptr(size_t a) {
    static size_t slot_base = 0;
    static uint8_t *slot_map = NULL;
    size_t base = a & ~(size_t)0xfff;
    if (base != slot_base) {
        if (slot_map) munmap(slot_map, 0x1000);
        slot_map = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED, mem_fd, (off_t)base);
        if (slot_map == MAP_FAILED) { slot_map = NULL; slot_base = 0; return NULL; }
        slot_base = base;
    }
    return slot_map + (a - base);
}
static uint8_t h_mmio_read8(void *c, size_t a) { (void)c; uint8_t *p = slot_ptr(a); return p ? *p : 0; }
static void h_mmio_write8(void *c, size_t a, uint8_t v) { (void)c; uint8_t *p = slot_ptr(a); if (p) *p = v; }
static uint16_t h_mmio_read16(void *c, size_t a) { (void)c; uint8_t *p = slot_ptr(a); return p ? *(volatile uint16_t *)p : 0; }
static void h_mmio_write16(void *c, size_t a, uint16_t v) { (void)c; uint8_t *p = slot_ptr(a); if (p) *(volatile uint16_t *)p = v; }
static uint32_t h_mmio_read32(void *c, size_t a) { (void)c; uint8_t *p = slot_ptr(a); return p ? *(volatile uint32_t *)p : 0; }
static void h_mmio_write32(void *c, size_t a, uint32_t v) { (void)c; uint8_t *p = slot_ptr(a); if (p) *(volatile uint32_t *)p = v; }
static uint32_t h_pci_read_config(void *c, uint16_t o, uint8_t l) { (void)c; (void)o; (void)l; return 0; }
static void h_pci_write_config(void *c, uint16_t o, uint8_t l, uint32_t v) { (void)c; (void)o; (void)l; (void)v; }

static int h_dma_alloc(void *c, size_t len, size_t align, struct DmaBuf *out) {
    (void)c;
    if (align < 4096) align = 4096;
    size_t total = len + align;
    void *p = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_LOCKED, -1, 0);
    if (p == MAP_FAILED) return 0;
    memset(p, 0, total);
    uintptr_t aligned = ((uintptr_t)p + align - 1) & ~(align - 1);
    /* Translate the aligned virtual address to a guest physical address via pagemap. */
    int pm = open("/proc/self/pagemap", O_RDONLY);
    if (pm < 0) return 0;
    uint64_t entry = 0;
    off_t off = (off_t)((aligned / 4096) * 8);
    ssize_t n = pread(pm, &entry, 8, off);
    close(pm);
    if (n != 8 || !(entry & (1ULL << 63))) return 0;
    uint64_t pfn = entry & ((1ULL << 55) - 1);
    out->virt = (uint8_t *)aligned;
    out->dma = pfn * 4096 + (aligned & 0xfff);
    out->len = len;
    return 1;
}
static void h_dma_free(void *c, const struct DmaBuf *b) { (void)c; if (b && b->virt) munmap((void *)((uintptr_t)b->virt & ~(uintptr_t)0xfff), 0x1000); }
static void h_dma_sync_for_device(void *c, const struct DmaBuf *b) { (void)c; (void)b; }
static void h_dma_sync_for_cpu(void *c, const struct DmaBuf *b) { (void)c; (void)b; }
static uint64_t h_now_us(void *c) { (void)c; struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000000ULL + ts.tv_nsec / 1000; }
static void h_delay_us(void *c, uint32_t us) { (void)c; struct timespec ts = { us / 1000000, (long)(us % 1000000) * 1000 }; nanosleep(&ts, NULL); }
static size_t h_page_size(void *c) { (void)c; return 4096; }
static void h_log(void *c, uint8_t level, const uint8_t *msg, size_t len) {
    (void)c;
    (void)level;
    (void)msg;
    (void)len;
}

static struct HalTable HAL;

static void console_write(const char *s) {
    int fd = open("/dev/console", O_WRONLY);
    if (fd >= 0) { write(fd, s, strlen(s)); close(fd); }
}

/* Find the virtio-mmio slot with the given device id (QEMU microvm: slots at 0xfeb00000 + i*0x200). */
static size_t find_mmio(uint32_t want_id) {
    for (unsigned i = 0; i < 32; i++) {
        size_t base = 0xfeb00000UL + (size_t)i * 0x200;
        uint8_t *p = map_page(base);
        if (!p) continue;
        uint32_t magic = *(volatile uint32_t *)p;
        if (magic != 0x74726976) continue;
        uint32_t version = *(volatile uint32_t *)(p + 4);
        uint32_t devid = *(volatile uint32_t *)(p + 8);
        if (version == 2 && devid == want_id) return base;
    }
    return 0;
}

static char *fmt_u64(char *p, unsigned long long v) {
    char tmp[24];
    int n = 0;
    if (v == 0) { *p++ = '0'; return p; }
    while (v > 0) { tmp[n++] = (char)('0' + (v % 10)); v /= 10; }
    while (n > 0) *p++ = tmp[--n];
    return p;
}
static char *fmt_hex(char *p, unsigned long long v) {
    char tmp[20];
    int n = 0;
    if (v == 0) { *p++ = '0'; return p; }
    while (v > 0) { int d = (int)(v & 0xf); tmp[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10); v >>= 4; }
    while (n > 0) *p++ = tmp[--n];
    return p;
}
static char *app(char *p, const char *s) { while (*s) *p++ = *s++; return p; }

static char rx_buf[8192];
static size_t rx_len = 0;

static int pump(int timeout_ms) {
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (;;) {
        virtio_serial_poll();
        int avail = virtio_serial_avail();
        if (avail > 0) {
            int n = virtio_serial_read((uint8_t *)rx_buf + rx_len, sizeof(rx_buf) - rx_len - 1);
            if (n > 0) rx_len += (size_t)n;
        }
        for (size_t i = 0; i < rx_len; i++) {
            if (rx_buf[i] == '\n') return (int)i;
        }
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long elapsed = (now.tv_sec - start.tv_sec) * 1000 + (now.tv_nsec - start.tv_nsec) / 1000000;
        if (elapsed >= timeout_ms) return -1;
        usleep(2000);
    }
}

int main(void) {
    mkdir("/proc", 0755); mkdir("/sys", 0755); mkdir("/dev", 0755);
    mount("proc", "/proc", "proc", 0, 0);
    mount("sysfs", "/sys", "sysfs", 0, 0);
    mount("devtmpfs", "/dev", "devtmpfs", 0, 0);
    mem_fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (mem_fd < 0) { console_write("SHIM: cannot open /dev/mem\n"); goto done; }

    memset(&HAL, 0, sizeof(HAL));
    HAL.mmio_read8 = h_mmio_read8; HAL.mmio_write8 = h_mmio_write8;
    HAL.mmio_read16 = h_mmio_read16; HAL.mmio_write16 = h_mmio_write16;
    HAL.mmio_read32 = h_mmio_read32; HAL.mmio_write32 = h_mmio_write32;
    HAL.pci_read_config = h_pci_read_config; HAL.pci_write_config = h_pci_write_config;
    HAL.dma_alloc = h_dma_alloc; HAL.dma_free = h_dma_free;
    HAL.dma_sync_for_device = h_dma_sync_for_device; HAL.dma_sync_for_cpu = h_dma_sync_for_cpu;
    HAL.now_us = h_now_us; HAL.delay_us = h_delay_us; HAL.page_size = h_page_size; HAL.log = h_log;

    size_t base = find_mmio(3); /* virtio-console/serial */
    if (!base) { console_write("SHIM: no virtio-serial mmio slot\n"); goto done; }
    char line[128];
    {
        char *p = line;
        p = app(p, "SHIM: virtio-serial at 0x");
        p = fmt_hex(p, (unsigned long long)base);
        p = app(p, "\n");
        *p = 0;
        console_write(line);
    }

    int rc = virtio_serial_init(&HAL, base);
    {
        char *p = line;
        p = app(p, "SHIM: init rc=");
        p = fmt_u64(p, (unsigned long long)(rc < 0 ? 0 : rc));
        p = app(p, rc < 0 ? " (error)\n" : "\n");
        *p = 0;
        console_write(line);
    }
    if (rc != 0) goto done;

    /* Wait for the named port to be opened by the core. */
    int port = -1;
    for (int i = 0; i < 500; i++) {
        virtio_serial_poll();
        port = virtio_serial_port();
        if (port > 0) break;
        usleep(5000);
    }
    {
        char *p = line;
        p = app(p, "SHIM: port=");
        p = fmt_u64(p, (unsigned long long)(port < 0 ? 0 : port));
        p = app(p, port < 0 ? " (none)\n" : "\n");
        *p = 0;
        console_write(line);
    }
    if (port <= 0) goto done;

    /* RPC mode: create a fixture file, start the RPC server and loop. */
    {
        int rfd = open("/rpc_test.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (rfd >= 0) { const char *fixture = "hello rpc from guest\n"; write(rfd, fixture, strlen(fixture)); close(rfd); }
    }
    int rpc_mode = 0;
    {
        int cfd = open("/proc/cmdline", O_RDONLY);
        if (cfd >= 0) {
            char cb[512]; ssize_t cn = read(cfd, cb, sizeof(cb) - 1); close(cfd);
            if (cn > 0) { cb[cn] = 0; if (strstr(cb, "rpc=1")) rpc_mode = 1; }
        }
    }
    if (rpc_mode) {
        virtio_rpc_init(&RPC_OPS, (const uint8_t *)"linux", (const uint8_t *)"fileos-initramfs-1");
        console_write("SHIM: RPC mode\n");
        int loops = 0;
        while (loops++ < 200000) {
            virtio_serial_poll();
            int sent = virtio_rpc_poll();
            (void)sent;
            usleep(1000);
            /* Exit when the host closes the port (host sends "quit" is not part of RPC; use timeout). */
        }
        console_write("SHIM: RPC done\n");
        goto done;
    }

    const char *ready = "GUEST_READY\n";
    virtio_serial_write((const uint8_t *)ready, strlen(ready));
    console_write("SHIM: sent GUEST_READY\n");

    int loops = 0;
    while (loops++ < 2000) {
        int idx = pump(5000);
        if (idx < 0) { console_write("SHIM: timeout waiting for host\n"); break; }
        char cmd[8192];
        memcpy(cmd, rx_buf, (size_t)idx);
        cmd[idx] = 0;
        memmove(rx_buf, rx_buf + idx + 1, rx_len - (size_t)idx - 1);
        rx_len -= (size_t)idx + 1;
        if (strcmp(cmd, "quit") == 0) { console_write("SHIM: quit\n"); break; }
        if (strncmp(cmd, "ping:", 5) == 0) {
            char reply[8300];
            memset(reply, 0, sizeof(reply));
            char *rp = reply;
            rp = app(rp, "pong:");
            rp = app(rp, cmd + 5);
            rp = app(rp, "\n");
            *rp = 0;
            int n = (int)(rp - reply);
            int w = virtio_serial_write((const uint8_t *)reply, (size_t)n);
            {
                char *p = line;
                p = app(p, "SHIM: pong len=");
                p = fmt_u64(p, (unsigned long long)strlen(cmd + 5));
                p = app(p, " w=");
                p = fmt_u64(p, (unsigned long long)(w < 0 ? 0 : w));
                p = app(p, w < 0 ? " (error)\n" : "\n");
                *p = 0;
                console_write(line);
            }
        }
    }
done:
    console_write("SHIM: DONE\n");
    sync();
    reboot(0x4321fedc);
    return 0;
}
