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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "evcore_abi.h"

static void console_write(const char *s);

/* ABI structs and externs come from evcore_abi.h. */

#include <dirent.h>
#include <sys/stat.h>

static int32_t ops_read_file(void *c, const uint8_t *path, size_t plen, uint64_t off, uint8_t *buf, size_t len) {
    (void)c;
    char p[512];
    if (ev_path(path, plen, p, sizeof(p)) < 0) return -22;
    int fd = open(p, O_RDONLY);
    if (fd < 0) return -2;
    ssize_t n = pread(fd, buf, len, (off_t)off);
    close(fd);
    return n < 0 ? -5 : (int32_t)n;
}
static int32_t ops_write_file(void *c, const uint8_t *path, size_t plen, uint64_t off, const uint8_t *data, size_t len) {
    (void)c;
    char p[512];
    if (ev_path(path, plen, p, sizeof(p)) < 0) return -22;
    int fd = open(p, O_WRONLY | O_CREAT, 0644);
    if (fd < 0) return -2;
    ssize_t n = pwrite(fd, data, len, (off_t)off);
    close(fd);
    return n < 0 ? -5 : (int32_t)n;
}
static int32_t ops_stat_file(void *c, const uint8_t *path, size_t plen, uint64_t *size, uint32_t *mode,
                             uint64_t *mtime, uint8_t *is_dir, uint8_t *symlink) {
    (void)c;
    char p[512];
    if (ev_path(path, plen, p, sizeof(p)) < 0) return -22;
    struct stat st;
    if (lstat(p, &st) < 0) return -2;
    *size = (uint64_t)st.st_size;
    *mode = (uint32_t)st.st_mode;
    *mtime = (uint64_t)st.st_mtime;
    *is_dir = S_ISDIR(st.st_mode) ? 1 : 0;
    *symlink = S_ISLNK(st.st_mode) ? 1 : 0;
    return 0;
}
static int32_t ops_list_dir(void *c, const uint8_t *path, size_t plen, uint8_t *out, size_t cap) {
    (void)c;
    char p[512];
    if (ev_path(path, plen, p, sizeof(p)) < 0) return -22;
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
#include <sys/wait.h>
#include <signal.h>
#include <sys/reboot.h>
#include <poll.h>

static int32_t ops_delete_file(void *c, const uint8_t *path, size_t plen, uint8_t recursive) {
    (void)c;
    char p[512];
    if (ev_path(path, plen, p, sizeof(p)) < 0) return -22;
    if (recursive) {
        /* simple recursive delete using opendir/readdir/unlink/rmdir */
        DIR *d = opendir(p);
        if (d) {
            struct dirent *e;
            while ((e = readdir(d)) != NULL) {
                if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
                char sub[1024];
                size_t a = strlen(p), b = strlen(e->d_name);
                if (a + 1 + b + 1 > sizeof(sub)) continue;
                memcpy(sub, p, a); sub[a] = '/'; memcpy(sub + a + 1, e->d_name, b + 1);
                ops_delete_file(c, (const uint8_t *)sub, a + 1 + b, 1);
            }
            closedir(d);
        }
        return rmdir(p) == 0 ? 0 : -5;
    }
    return unlink(p) == 0 ? 0 : -2;
}

/* ---- process execution primitives (no job table / no output buffering here) ---- */

#define EVRP_MAX_PROCS 16
struct evrp_proc {
    int used;
    uint64_t pid;
    int out_fd, err_fd;
    int reaped;
    int code, sig;
};
static struct evrp_proc procs[EVRP_MAX_PROCS];

static struct evrp_proc *proc_find(uint64_t pid) {
    for (int i = 0; i < EVRP_MAX_PROCS; i++)
        if (procs[i].used && procs[i].pid == pid) return &procs[i];
    return NULL;
}

static void proc_close_fds(struct evrp_proc *p) {
    if (p->out_fd >= 0) { close(p->out_fd); p->out_fd = -1; }
    if (p->err_fd >= 0) { close(p->err_fd); p->err_fd = -1; }
}

static int32_t ops_proc_spawn(void *c, const uint8_t *shell, size_t shell_len,
                              const struct EvrpStr *argv, size_t argc,
                              const uint8_t *cwd, size_t cwd_len,
                              const struct EvrpStr *env, size_t envc,
                              uint32_t timeout_sec, uint64_t *out_pid) {
    (void)c; (void)timeout_sec;
    int ofd[2], efd[2];
    if (pipe(ofd) < 0) return -12;
    if (pipe(efd) < 0) { close(ofd[0]); close(ofd[1]); return -12; }
    char cwd_s[512], shell_s[4096];
    char *argvs[32]; char *envs[32];
    if (cwd_len >= sizeof(cwd_s) || shell_len >= sizeof(shell_s)) {
        close(ofd[0]); close(ofd[1]); close(efd[0]); close(efd[1]); return -22;
    }
    memcpy(cwd_s, cwd, cwd_len); cwd_s[cwd_len] = 0;
    memcpy(shell_s, shell, shell_len); shell_s[shell_len] = 0;
    size_t n = 0;
    if (argc > 0) {
        for (size_t i = 0; i < argc && n < 31; i++) {
            argvs[n] = (char *)malloc(argv[i].len + 1);
            memcpy(argvs[n], argv[i].p, argv[i].len); argvs[n][argv[i].len] = 0; n++;
        }
        argvs[n] = NULL;
    } else {
        argvs[0] = "/bin/sh"; argvs[1] = "-c"; argvs[2] = shell_s; argvs[3] = NULL;
    }
    size_t ne = 0;
    for (size_t i = 0; i < envc && ne < 31; i++) {
        envs[ne] = (char *)malloc(env[i].len + 1);
        memcpy(envs[ne], env[i].p, env[i].len); envs[ne][env[i].len] = 0; ne++;
    }
    envs[ne] = NULL;
    pid_t pid = fork();
    if (pid < 0) {
        close(ofd[0]); close(ofd[1]); close(efd[0]); close(efd[1]); return -12;
    }
    if (pid == 0) {
        dup2(ofd[1], 1); dup2(efd[1], 2);
        close(ofd[0]); close(ofd[1]); close(efd[0]); close(efd[1]);
        if (cwd_s[0]) { if (chdir(cwd_s) != 0) _exit(126); }
        if (ne > 0) execve(argvs[0], argvs, envs);
        else execv(argvs[0], argvs);
        _exit(127);
    }
    close(ofd[1]); close(efd[1]);
    /* Non-blocking read ends: proc_poll must never block on a live child with no output. */
    fcntl(ofd[0], F_SETFL, fcntl(ofd[0], F_GETFL) | O_NONBLOCK);
    fcntl(efd[0], F_SETFL, fcntl(efd[0], F_GETFL) | O_NONBLOCK);
    for (int i = 0; i < EVRP_MAX_PROCS; i++) {
        if (!procs[i].used) {
            procs[i].used = 1; procs[i].pid = (uint64_t)pid;
            procs[i].out_fd = ofd[0]; procs[i].err_fd = efd[0];
            procs[i].reaped = 0; procs[i].code = 0; procs[i].sig = 0;
            *out_pid = (uint64_t)pid;
            return 0;
        }
    }
    close(ofd[0]); close(efd[0]);
    kill(pid, SIGKILL);
    return -12;
}

static int32_t ops_proc_poll(void *c, uint64_t pid,
                             uint8_t *out, size_t outcap, size_t *outlen,
                             uint8_t *err, size_t errcap, size_t *errlen,
                             uint8_t *exited, int32_t *code, int32_t *sig) {
    (void)c;
    struct evrp_proc *p = proc_find(pid);
    if (!p) return -3;
    ssize_t n = 0;
    size_t o = 0, e = 0;
    /* Drain any data the child already wrote BEFORE reaping: once the child has exited, its pipe
     * write ends are gone and a later read returns 0, losing buffered output. */
    if (p->out_fd >= 0) {
        n = read(p->out_fd, out, outcap);
        if (n > 0) o = (size_t)n;
    }
    if (p->err_fd >= 0) {
        n = read(p->err_fd, err, errcap);
        if (n > 0) e = (size_t)n;
    }
    if (!p->reaped) {
        int st = 0;
        pid_t r = waitpid((pid_t)pid, &st, WNOHANG);
        if (r == (pid_t)pid) {
            p->reaped = 1;
            if (WIFEXITED(st)) { p->code = WEXITSTATUS(st); p->sig = 0; }
            else if (WIFSIGNALED(st)) { p->code = -1; p->sig = WTERMSIG(st); }
        }
    }
    /* The child may have written between the reads above and the waitpid; drain again while the
     * pipe still has data, then close the fds once the process is gone. */
    if (p->reaped) {
        if (p->out_fd >= 0 && o < outcap) {
            n = read(p->out_fd, out + o, outcap - o);
            if (n > 0) o += (size_t)n;
        }
        if (p->err_fd >= 0 && e < errcap) {
            n = read(p->err_fd, err + e, errcap - e);
            if (n > 0) e += (size_t)n;
        }
        proc_close_fds(p);
    }
    *outlen = o; *errlen = e;
    *exited = (uint8_t)p->reaped;
    *code = p->code; *sig = p->sig;
    return 0;
}

static int32_t ops_proc_kill(void *c, uint64_t pid) {
    (void)c;
    struct evrp_proc *p = proc_find(pid);
    if (!p) return -3;
    return kill((pid_t)pid, SIGKILL) == 0 ? 0 : -3;
}

static volatile int rpc_shutdown_mode = -1;
static int32_t ops_shutdown(void *c, uint8_t mode) {
    (void)c;
    /* Reply must reach the host before the guest powers off: defer the reboot to the poll loop. */
    rpc_shutdown_mode = (int)mode;
    return 0;
}

static struct FileOpsTable RPC_OPS = {
    0, ops_read_file, ops_write_file, ops_stat_file, ops_list_dir,
    ops_delete_file, ops_proc_spawn, ops_proc_poll, ops_proc_kill, ops_shutdown, 0
};

/* ---- Hal implementation ---- */
static int mem_fd = -1;
/* PCI config access (q35 test): selected device path and config fd. */
static char pci_dir[256];
static int pci_cfg_fd = -1;
static size_t pci_bar_base[6];
static int pci_mode = 0;

static char *app(char *p, const char *s);
static int find_virtio_pci(uint16_t want_did) {
    DIR *d = opendir("/sys/bus/pci/devices");
    if (!d) return -1;
    struct dirent *e;
    int found = -1;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        char p[320];
        /* vendor */
        int n = 0;
        const char *pre = "/sys/bus/pci/devices/";
        for (const char *q = pre; *q; q++) p[n++] = *q;
        for (const char *q = e->d_name; *q && n < 240; q++) p[n++] = *q;
        const char *suf = "/vendor";
        for (const char *q = suf; *q; q++) p[n++] = *q;
        p[n] = 0;
        int f = open(p, O_RDONLY);
        if (f < 0) continue;
        char b[32] = {0};
        ssize_t r = read(f, b, sizeof(b) - 1);
        close(f);
        if (r > 0 && strstr(b, "0x1af4")) {
            if (want_did != 0) {
                int n2 = 0;
                char dp[320];
                const char *pre2 = "/sys/bus/pci/devices/";
                for (const char *q = pre2; *q; q++) dp[n2++] = *q;
                for (const char *q = e->d_name; *q && n2 < 240; q++) dp[n2++] = *q;
                const char *suf2 = "/device";
                for (const char *q = suf2; *q; q++) dp[n2++] = *q;
                dp[n2] = 0;
                int f2 = open(dp, O_RDONLY);
                if (f2 < 0) continue;
                char db[32] = {0};
                ssize_t r2 = read(f2, db, sizeof(db) - 1);
                close(f2);
                char want[16];
                int wn = 0;
                want[wn++] = '0'; want[wn++] = 'x';
                const char *hx = "0123456789abcdef";
                want[wn++] = hx[(want_did >> 12) & 0xf];
                want[wn++] = hx[(want_did >> 8) & 0xf];
                want[wn++] = hx[(want_did >> 4) & 0xf];
                want[wn++] = hx[want_did & 0xf];
                want[wn] = 0;
                if (r2 <= 0 || !strstr(db, want)) continue;
            }
            n = 0;
            for (const char *q = pre; *q; q++) p[n++] = *q;
            for (const char *q = e->d_name; *q && n < 240; q++) p[n++] = *q;
            p[n] = 0;
            strncpy(pci_dir, p, sizeof(pci_dir) - 1);
            pci_dir[sizeof(pci_dir) - 1] = 0;
            found = 0;
            break;
        }
    }
    closedir(d);
    return found;
}

static uint32_t h_pci_read_config(void *c, uint16_t o, uint8_t l);
static int pci_open(uint16_t want_did) {
    if (find_virtio_pci(want_did) < 0) return -1;
    char p[320];
    int n = 0;
    for (const char *q = pci_dir; *q; q++) p[n++] = *q;
    for (const char *q = "/config"; *q; q++) p[n++] = *q;
    p[n] = 0;
    pci_cfg_fd = open(p, O_RDWR);
    if (pci_cfg_fd < 0) return -1;
    /* Read BAR addresses straight from PCI config space (works without a bound driver). */
    for (int i = 0; i < 6; i++) pci_bar_base[i] = 0;
    for (int i = 0; i < 6; i++) {
        uint32_t bar = h_pci_read_config(0, (uint16_t)(0x10 + i * 4), 4);
        if (bar & 1) continue; /* I/O BAR */
        uint32_t type = (bar >> 1) & 3;
        size_t addr = (size_t)(bar & ~0xfu);
        if (type == 2 && i < 5) {
            uint32_t hi = h_pci_read_config(0, (uint16_t)(0x10 + (i + 1) * 4), 4);
            addr |= (size_t)hi << 32;
            pci_bar_base[i + 1] = addr;
            pci_bar_base[i] = addr;
            i++;
            continue;
        }
        pci_bar_base[i] = addr;
    }
    return 0;
}
/* Unbind the device from any in-kernel driver so the Rust core can drive it. */
static void pci_unbind(const char *bdf) {
    const char *drv = "/sys/bus/pci/drivers/virtio-pci/unbind";
    int f = open(drv, O_WRONLY);
    if (f >= 0) { write(f, bdf, strlen(bdf)); close(f); }
}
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
/* Linux user-space: MMIO must go through mmap (/dev/mem), not direct dereference. */
static uint8_t h_mmio_read8(void *c, size_t a) { (void)c; uint8_t *p = slot_ptr(a); return p ? *p : 0; }
static void h_mmio_write8(void *c, size_t a, uint8_t v) { (void)c; uint8_t *p = slot_ptr(a); if (p) *p = v; }
static uint16_t h_mmio_read16(void *c, size_t a) { (void)c; uint8_t *p = slot_ptr(a); return p ? *(volatile uint16_t *)p : 0; }
static void h_mmio_write16(void *c, size_t a, uint16_t v) { (void)c; uint8_t *p = slot_ptr(a); if (p) *(volatile uint16_t *)p = v; }
static uint32_t h_mmio_read32(void *c, size_t a) { (void)c; uint8_t *p = slot_ptr(a); return p ? *(volatile uint32_t *)p : 0; }
static void h_mmio_write32(void *c, size_t a, uint32_t v) { (void)c; uint8_t *p = slot_ptr(a); if (p) *(volatile uint32_t *)p = v; }

static uint32_t h_pci_read_config(void *c, uint16_t o, uint8_t l) {
    (void)c;
    uint8_t b[4] = {0};
    if (pci_cfg_fd < 0) return 0;
    if (pread(pci_cfg_fd, b, l, o) != l) return 0;
    uint32_t v = 0;
    for (int i = 0; i < l; i++) v |= (uint32_t)b[i] << (8 * i);
    return v;
}
static void h_pci_write_config(void *c, uint16_t o, uint8_t l, uint32_t v) {
    (void)c;
    uint8_t b[4];
    for (int i = 0; i < l; i++) b[i] = (uint8_t)(v >> (8 * i));
    if (pci_cfg_fd >= 0) (void)pwrite(pci_cfg_fd, b, l, o);
}

static int h_dma_alloc(void *c, size_t len, size_t align, struct DmaBuf *out) {
    (void)c;
    if (align < 4096) align = 4096;
    size_t mapsz = (len + 4095) & ~(size_t)4095;
    if (mapsz == 0) mapsz = 4096;
    size_t total = mapsz + align;
    /* The shared Rust dma_pool carves several buffers out of one 64 KiB chunk, so the
     * pages of a raw allocation MUST be physically contiguous. Anonymous mmap pages are
     * not guaranteed contiguous: allocate, fault every page, verify PFNs with pagemap,
     * and retry until we get a contiguous run. */
    for (int attempt = 0; attempt < 4096; attempt++) {
        void *p = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_LOCKED, -1, 0);
        if (p == MAP_FAILED) return 0;
        memset(p, 0, total);
        uintptr_t aligned = ((uintptr_t)p + align - 1) & ~(align - 1);
        size_t npages = (mapsz + 4095) / 4096;
        int pm = open("/proc/self/pagemap", O_RDONLY);
        if (pm < 0) { munmap(p, total); return 0; }
        int ok = 1;
        uint64_t first_pfn = 0;
        for (size_t i = 0; i < npages; i++) {
            uint64_t entry = 0;
            off_t off = (off_t)(((aligned / 4096) + i) * 8);
            if (pread(pm, &entry, 8, off) != 8 || !(entry & (1ULL << 63))) { ok = 0; break; }
            uint64_t pfn = entry & ((1ULL << 55) - 1);
            if (i == 0) first_pfn = pfn;
            else if (pfn != first_pfn + i) { ok = 0; break; }
        }
        close(pm);
        if (!ok) { munmap(p, total); continue; }
        out->virt = (uint8_t *)aligned;
        out->dma = first_pfn * 4096 + (aligned & 0xfff);
        out->len = len;
        return 1;
    }
    return 0;
}
static void h_dma_free(void *c, const struct DmaBuf *b) {
    (void)c;
    if (b && b->virt && b->len)
        munmap((void *)((uintptr_t)b->virt & ~(uintptr_t)0xfff), (b->len + 4095) & ~(size_t)4095);
}
static void h_dma_sync_for_device(void *c, const struct DmaBuf *b) { (void)c; (void)b; }
static void h_dma_sync_for_cpu(void *c, const struct DmaBuf *b) { (void)c; (void)b; }
static uint64_t h_now_us(void *c) { (void)c; struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (uint64_t)ts.tv_sec * 1000000ULL + ts.tv_nsec / 1000; }
static void h_delay_us(void *c, uint32_t us) { (void)c; struct timespec ts = { us / 1000000, (long)(us % 1000000) * 1000 }; nanosleep(&ts, NULL); }
static size_t h_page_size(void *c) { (void)c; return 4096; }
static void h_log(void *c, uint8_t level, const uint8_t *msg, size_t len) {
    (void)c; (void)level;
    char b[256];
    size_t n = 0;
    b[n++] = 'L'; b[n++] = (char)('0' + (level % 10)); b[n++] = ':'; b[n++] = ' ';
    size_t m = len < sizeof(b) - n - 2 ? len : sizeof(b) - n - 2;
    memcpy(b + n, msg, m); n += m;
    b[n++] = '\n';
    b[n] = 0;
    console_write(b);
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


static void console_write(const char *s);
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

static int cmdline_has(const char *cb, const char *key) {
    const char *p = cb;
    size_t klen = strlen(key);
    while ((p = strstr(p, key)) != NULL) {
        if (p == cb || p[-1] == ' ') return 1;
        p += klen;
    }
    return 0;
}
static volatile int g_vol_added = -1;
static volatile int g_vol_removed = -1;
static int32_t vol_cb(uint32_t volume, uint64_t sectors, uint8_t read_only, uint8_t add)
{
    (void)sectors; (void)read_only;
    if (add) g_vol_added = (int)volume; else g_vol_removed = (int)volume;
    return 0;
}
static volatile int g_port_added = -1;
static volatile int g_port_removed = -1;
static volatile unsigned g_port_mac0 = 0;
static int32_t port_cb(uint32_t port, const uint8_t *mac, uint8_t add)
{
    if (add) {
        g_port_added = (int)port;
        if (mac) g_port_mac0 = ((unsigned)mac[0] << 16) | ((unsigned)mac[1] << 8) | (unsigned)mac[2];
    } else {
        g_port_removed = (int)port;
    }
    return 0;
}

int main(void) {
    mkdir("/proc", 0755); mkdir("/sys", 0755); mkdir("/dev", 0755); mkdir("/tmp", 01777);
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

    {
        int cfd = open("/proc/cmdline", O_RDONLY);
        if (cfd >= 0) {
            char cb[512]; ssize_t cn = read(cfd, cb, sizeof(cb) - 1); close(cfd);
            if (cn > 0) { cb[cn] = 0; if (strstr(cb, "pci=1")) pci_mode = 1; }
        }
    }
    char line[128];
    {
        int rcfd = open("/proc/cmdline", O_RDONLY);
        if (rcfd >= 0) {
            char cb[512]; ssize_t cn = read(rcfd, cb, sizeof(cb) - 1); close(rcfd);
            if (cn > 0) {
                cb[cn] = 0;
                if (strstr(cb, "rng=1")) {
                    if (pci_open(0x1044) < 0) { console_write("SHIM: no virtio-rng pci device\n"); goto done; }
                    {
                        const char *b = strrchr(pci_dir, '/');
                        if (b) pci_unbind(b + 1);
                    }
                    {
                        uint32_t cmd = h_pci_read_config(0, 0x04, 2) & 0xffff;
                        h_pci_write_config(0, 0x04, 2, cmd | 0x0006);
                    }
                    struct BarMap brng;
                    for (int i = 0; i < 6; i++) brng.bases[i] = pci_bar_base[i];
                    struct EvRngTest t;
                    ev_rng_selftest(&HAL, &brng, &t);
                    if (t.init_rc != 0) {
                        char *p = line; p = app(p, "SHIM: rng init rc="); p = fmt_u64(p, (unsigned long long)(-t.init_rc)); p = app(p, "\n"); *p = 0;
                        console_write(line);
                        goto done;
                    }
                    {
                        char *p = line;
                        p = app(p, "SHIM: rng feats=0x"); p = fmt_hex(p, (unsigned long long)t.feats);
                        p = app(p, " n1="); p = fmt_u64(p, (unsigned long long)t.n1);
                        p = app(p, " n2="); p = fmt_u64(p, (unsigned long long)t.n2);
                        p = app(p, " data="); p = fmt_hex(p, (unsigned long long)t.data[0]);
                        p = app(p, "\n"); *p = 0;
                        console_write(line);
                    }
                    console_write(t.pass ? "SHIM: RNG_TEST PASS\n" : "SHIM: RNG_TEST FAIL\n");
                    goto done;
                }
            }
        }
    }
    {
        int blfd = open("/proc/cmdline", O_RDONLY);
        if (blfd >= 0) {
            char cb[512]; ssize_t cn = read(blfd, cb, sizeof(cb) - 1); close(blfd);
            if (cn > 0) {
                cb[cn] = 0;
                if (strstr(cb, "balloon=1")) {
                    if (pci_open(0x1045) < 0) { console_write("SHIM: no virtio-balloon pci device\n"); goto done; }
                    {
                        const char *b = strrchr(pci_dir, '/');
                        if (b) pci_unbind(b + 1);
                    }
                    {
                        uint32_t cmd = h_pci_read_config(0, 0x04, 2) & 0xffff;
                        h_pci_write_config(0, 0x04, 2, cmd | 0x0006);
                    }
                    struct BarMap bbal;
                    for (int i = 0; i < 6; i++) bbal.bases[i] = pci_bar_base[i];
                    struct EvBalloonTest t;
                    ev_balloon_selftest(&HAL, &bbal, &t);
                    if (t.init_rc != 0) {
                        char *p = line; p = app(p, "SHIM: balloon init rc="); p = fmt_u64(p, (unsigned long long)(-t.init_rc)); p = app(p, "\n"); *p = 0;
                        console_write(line);
                        goto done;
                    }
                    {
                        char *p = line;
                        p = app(p, "SHIM: balloon feats=0x"); p = fmt_hex(p, (unsigned long long)t.feats);
                        p = app(p, " num="); p = fmt_u64(p, (unsigned long long)t.num_pages);
                        p = app(p, " inf="); p = fmt_u64(p, (unsigned long long)(t.inf_rc < 0 ? (unsigned long long)(-t.inf_rc) | 0x80000000ULL : (unsigned long long)t.inf_rc));
                        p = app(p, " actual_inf="); p = fmt_u64(p, (unsigned long long)t.actual_after_inf);
                        p = app(p, " def="); p = fmt_u64(p, (unsigned long long)(t.def_rc < 0 ? (unsigned long long)(-t.def_rc) | 0x80000000ULL : (unsigned long long)t.def_rc));
                        p = app(p, " actual_def="); p = fmt_u64(p, (unsigned long long)t.actual_after_def);
                        p = app(p, "\n"); *p = 0;
                        console_write(line);
                    }
                    console_write(t.pass ? "SHIM: BALLOON_TEST PASS\n" : "SHIM: BALLOON_TEST FAIL\n");
                    goto done;
                }
            }
        }
    }
    {
        int netfd = open("/proc/cmdline", O_RDONLY);
        if (netfd >= 0) {
            char cb[512]; ssize_t cn = read(netfd, cb, sizeof(cb) - 1); close(netfd);
            if (cn > 0) {
                cb[cn] = 0;
                if (strstr(cb, "net=1")) {
                    if (pci_open(0x1041) < 0) { console_write("SHIM: no virtio-net pci device\n"); goto done; }
                    {
                        const char *b = strrchr(pci_dir, '/');
                        if (b) pci_unbind(b + 1);
                    }
                    {
                        uint32_t cmd = h_pci_read_config(0, 0x04, 2) & 0xffff;
                        h_pci_write_config(0, 0x04, 2, cmd | 0x0006);
                    }
                    struct BarMap bnet;
                    for (int i = 0; i < 6; i++) bnet.bases[i] = pci_bar_base[i];
                    struct EvioNetTest t;
                    ev_net_selftest(&HAL, &bnet, &t);
                    if (t.init_rc != 0) {
                        char *p = line; p = app(p, "SHIM: net init rc="); p = fmt_u64(p, (unsigned long long)(-t.init_rc)); p = app(p, "\n"); *p = 0;
                        console_write(line);
                        goto done;
                    }
                    {
                        char *p = line;
                        p = app(p, "SHIM: net feats=0x"); p = fmt_hex(p, (unsigned long long)t.feats);
                        p = app(p, " mac="); p = fmt_hex(p, (unsigned long long)t.mac[0]);
                        p = fmt_hex(p, (unsigned long long)t.mac[1]);
                        p = app(p, " link="); p = fmt_u64(p, (unsigned long long)t.link_up);
                        p = app(p, " tx="); p = fmt_u64(p, (unsigned long long)(t.tx_rc < 0 ? (unsigned long long)(-t.tx_rc) | 0x80000000ULL : (unsigned long long)t.tx_rc));
                        p = app(p, " rx="); p = fmt_u64(p, (unsigned long long)t.rx_rc);
                        p = app(p, "\n"); *p = 0;
                        console_write(line);
                    }
                    console_write(t.pass ? "SHIM: NET_TEST PASS\n" : "SHIM: NET_TEST FAIL\n");
                    goto done;
                }
            }
        }
    }
    {
        int bcfd = open("/proc/cmdline", O_RDONLY);
        if (bcfd >= 0) {
            char cb[512]; ssize_t cn = read(bcfd, cb, sizeof(cb) - 1); close(bcfd);
            if (cn > 0) {
                cb[cn] = 0;
                if (strstr(cb, "blk=1")) {
                    if (pci_open(0x1042) < 0) { console_write("SHIM: no virtio-blk pci device\n"); goto done; }
                    {
                        const char *b = strrchr(pci_dir, '/');
                        if (b) pci_unbind(b + 1);
                    }
                    struct BarMap bblk;
                    for (int i = 0; i < 6; i++) bblk.bases[i] = pci_bar_base[i];
                    int brc = virtio_blk_init_pci(&HAL, &bblk);
                    if (brc != 0) {
                        char *p = line; p = app(p, "SHIM: blk init rc="); p = fmt_u64(p, (unsigned long long)(-brc)); p = app(p, "\n"); *p = 0;
                        console_write(line);
                        goto done;
                    }
                    uint64_t cap = virtio_blk_capacity();
                    uint32_t bs = virtio_blk_block_size();
                    uint64_t feats = virtio_blk_features();
                    char *p = line;
                    p = app(p, "SHIM: blk cap="); p = fmt_u64(p, (unsigned long long)cap);
                    p = app(p, " blksize="); p = fmt_u64(p, (unsigned long long)bs);
                    p = app(p, " feats=0x"); p = fmt_hex(p, (unsigned long long)feats);
                    p = app(p, "\n"); *p = 0;
                    console_write(line);
                    static uint8_t sbuf[4096];
                    memset(sbuf, 0, sizeof(sbuf));
                    int32_t rn = virtio_blk_read(0, sbuf, 512);
                    {
                        char *q = line;
                        q = app(q, "SHIM: blk read0 rc="); q = fmt_u64(q, (unsigned long long)(rn < 0 ? (unsigned long long)(-rn) | 0x80000000ULL : (unsigned long long)rn));
                        q = app(q, " sig="); 
                        for (int i = 0; i < 8 && sbuf[i] >= 32 && sbuf[i] < 127; i++) *q++ = (char)sbuf[i];
                        q = app(q, "\n"); *q = 0;
                        console_write(line);
                    }
                    memset(sbuf, 0x5a, 512);
                    const char *msg = "BLK-WRITE-TEST-0123456789";
                    memcpy(sbuf, msg, strlen(msg));
                    int32_t wn = virtio_blk_write(8, sbuf, 512);
                    int32_t fl = virtio_blk_flush();
                    memset(sbuf, 0, sizeof(sbuf));
                    int32_t rn2 = virtio_blk_read(8, sbuf, 512);
                    {
                        char *q = line;
                        q = app(q, "SHIM: blk write rc="); q = fmt_u64(q, (unsigned long long)(wn < 0 ? (unsigned long long)(-wn) | 0x80000000ULL : (unsigned long long)wn));
                        q = app(q, " flush="); q = fmt_u64(q, (unsigned long long)(fl < 0 ? (unsigned long long)(-fl) | 0x80000000ULL : (unsigned long long)fl));
                        q = app(q, " readback rc="); q = fmt_u64(q, (unsigned long long)(rn2 < 0 ? (unsigned long long)(-rn2) | 0x80000000ULL : (unsigned long long)rn2));
                        q = app(q, " data=");
                        for (int i = 0; i < 24; i++) *q++ = (char)sbuf[i];
                        q = app(q, "\n"); *q = 0;
                        console_write(line);
                    }
                    if (rn2 == 512 && memcmp(sbuf, msg, strlen(msg)) == 0 && wn == 512 && fl == 0) {
                        console_write("SHIM: BLK_TEST PASS\n");
                    } else {
                        console_write("SHIM: BLK_TEST FAIL\n");
                    }
                    virtio_blk_shutdown();
                    goto done;
                }
            }
        }
    }
    {
        int cfd = open("/proc/cmdline", O_RDONLY);
        if (cfd >= 0) {
            char cb[512]; ssize_t cn = read(cfd, cb, sizeof(cb) - 1); close(cfd);
            if (cn > 0) {
                cb[cn] = 0;
                if (strstr(cb, "input=1")) {
                    if (pci_open(0x1052) < 0) { console_write("SHIM: no virtio-input pci device\n"); goto done; }
                    {
                        const char *b = strrchr(pci_dir, '/');
                        if (b) pci_unbind(b + 1);
                    }
                    {
                        uint32_t cmd = h_pci_read_config(0, 0x04, 2) & 0xffff;
                        h_pci_write_config(0, 0x04, 2, cmd | 0x0006);
                    }
                    struct BarMap bin;
                    for (int i = 0; i < 6; i++) bin.bases[i] = pci_bar_base[i];
                    struct EvInputTest t;
                    ev_input_selftest(&HAL, &bin, &t);
                    {
                        char *p = line;
                        p = app(p, "SHIM: input name="); p = app(p, t.name);
                        p = app(p, " has_key="); p = fmt_u64(p, (unsigned long long)t.has_key);
                        p = app(p, "\n"); *p = 0;
                        console_write(line);
                    }
                    console_write(t.pass ? "SHIM: INPUT_TEST PASS\n" : "SHIM: INPUT_TEST FAIL\n");
                    goto done;
                }
                if (strstr(cb, "gpu=1")) {
                    if (pci_open(0x1050) < 0) { console_write("SHIM: no virtio-gpu pci device\n"); goto done; }
                    {
                        const char *b = strrchr(pci_dir, '/');
                        if (b) pci_unbind(b + 1);
                    }
                    {
                        uint32_t cmd = h_pci_read_config(0, 0x04, 2) & 0xffff;
                        h_pci_write_config(0, 0x04, 2, cmd | 0x0006);
                    }
                    struct BarMap bg;
                    for (int i = 0; i < 6; i++) bg.bases[i] = pci_bar_base[i];
                    struct EvioGpuTest t;
                    ev_gpu_selftest(&HAL, &bg, &t);
                    {
                        char *p = line;
                        p = app(p, "SHIM: gpu disp="); p = fmt_u64(p, (unsigned long long)t.disp_w);
                        p = app(p, "x"); p = fmt_u64(p, (unsigned long long)t.disp_h);
                        p = app(p, " fb="); p = fmt_u64(p, (unsigned long long)t.width);
                        p = app(p, "x"); p = fmt_u64(p, (unsigned long long)t.height);
                        p = app(p, " flush="); p = fmt_u64(p, (unsigned long long)t.flush_rc);
                        p = app(p, "\n"); *p = 0;
                        console_write(line);
                    }
                    console_write(t.pass ? "SHIM: GPU_TEST PASS\n" : "SHIM: GPU_TEST FAIL\n");
                    goto done;
                }
                if (strstr(cb, "gpu_dirty=1")) {
                    /* Phase I: real framebuffer + dirty-band (16-row) flush via flush_rect. */
                    if (pci_open(0x1050) < 0) { console_write("SHIM: no virtio-gpu pci device\n"); goto done; }
                    {
                        const char *b = strrchr(pci_dir, '/');
                        if (b) pci_unbind(b + 1);
                    }
                    {
                        uint32_t cmd = h_pci_read_config(0, 0x04, 2) & 0xffff;
                        h_pci_write_config(0, 0x04, 2, cmd | 0x0006);
                    }
                    {
                        struct BarMap bg;
                        uint32_t x = 0, y = 0, w = 0, h = 0, bcount, b, dirty, dirty2, dirty3;
                        uint64_t *bhash;
                        uint8_t *bdirty;
                        uint8_t *fb;
                        for (int i = 0; i < 6; i++) bg.bases[i] = pci_bar_base[i];
                        if (virtio_gpu_init_pci(&HAL, &bg) != 0) { console_write("SHIM: gpu_dirty init fail\n"); goto done; }
                        { int32_t drc = virtio_gpu_display_info(&x, &y, &w, &h);
                          int32_t frc;
                          char l[160]; char *q = l;
                          q = app(q, "SHIM: gpu_dirty disp_rc="); q = fmt_u64(q, (unsigned long long)(drc < 0 ? 0 : drc));
                          q = app(q, " w="); q = fmt_u64(q, (unsigned long long)w);
                          q = app(q, " h="); q = fmt_u64(q, (unsigned long long)h);
                          q = app(q, "\n"); *q = 0; console_write(l);
                          /* The initramfs HAL needs physically contiguous anon pages, so
                           * keep the test framebuffer small (2 pages). */
                          w = 64; h = 32;
                          frc = virtio_gpu_framebuffer_init(w, h);
                          if (frc != 0) { console_write("SHIM: gpu_dirty fb fail\n"); goto done; }
                        }
                        w = virtio_gpu_width(); h = virtio_gpu_height();
                        fb = virtio_gpu_framebuffer();
                        bcount = (h + 15) / 16;
                        bhash = calloc(bcount, sizeof(uint64_t));
                        bdirty = calloc(bcount, 1);
                        /* Scan 1: freshly cleared framebuffer -> every band differs from hash 0. */
                        virtio_gpu_clear(0x10, 0x20, 0x30, 0xff);
                        dirty = 0;
                        for (b = 0; b < bcount; b++) {
                            uint32_t y0 = b * 16, y1 = y0 + 16;
                            uint64_t hh = 1469598103934665603ULL;
                            const uint8_t *q;
                            size_t n, i;
                            if (y1 > h) y1 = h;
                            q = fb + (size_t)y0 * virtio_gpu_stride();
                            n = (size_t)(y1 - y0) * virtio_gpu_stride();
                            for (i = 0; i + 8 <= n; i += 8) { uint64_t v; memcpy(&v, q + i, 8); hh = (hh ^ v) * 1099511628211ULL; }
                            for (; i < n; i++) hh = (hh ^ q[i]) * 1099511628211ULL;
                            if (hh != bhash[b]) { bhash[b] = hh; bdirty[b] = 1; dirty++; } else bdirty[b] = 0;
                        }
                        /* Coalesce + flush dirty bands. */
                        {
                            uint32_t flushes = 0;
                            int rc = 0;
                            for (b = 0; b < bcount; ) {
                                uint32_t b0, y0, y1;
                                if (!bdirty[b]) { b++; continue; }
                                b0 = b;
                                while (b < bcount && bdirty[b]) b++;
                                y0 = b0 * 16; y1 = b * 16; if (y1 > h) y1 = h;
                                rc = virtio_gpu_flush_rect(0, y0, w, y1 - y0);
                                flushes++;
                            }
                            dirty2 = 0;
                            for (b = 0; b < bcount; b++) {
                                uint32_t y0 = b * 16, y1 = y0 + 16;
                                uint64_t hh = 1469598103934665603ULL;
                                const uint8_t *q;
                                size_t n, i;
                                if (y1 > h) y1 = h;
                                q = fb + (size_t)y0 * virtio_gpu_stride();
                                n = (size_t)(y1 - y0) * virtio_gpu_stride();
                                for (i = 0; i + 8 <= n; i += 8) { uint64_t v; memcpy(&v, q + i, 8); hh = (hh ^ v) * 1099511628211ULL; }
                                for (; i < n; i++) hh = (hh ^ q[i]) * 1099511628211ULL;
                                if (hh != bhash[b]) { bhash[b] = hh; bdirty[b] = 1; dirty2++; } else bdirty[b] = 0;
                            }
                            /* Small update in band 2 only (rows 32..40). */
                            virtio_gpu_fill_rect(8, 8, 16, 8, 0xff, 0x00, 0x00, 0xff);
                            dirty3 = 0;
                            for (b = 0; b < bcount; b++) {
                                uint32_t y0 = b * 16, y1 = y0 + 16;
                                uint64_t hh = 1469598103934665603ULL;
                                const uint8_t *q;
                                size_t n, i;
                                if (y1 > h) y1 = h;
                                q = fb + (size_t)y0 * virtio_gpu_stride();
                                n = (size_t)(y1 - y0) * virtio_gpu_stride();
                                for (i = 0; i + 8 <= n; i += 8) { uint64_t v; memcpy(&v, q + i, 8); hh = (hh ^ v) * 1099511628211ULL; }
                                for (; i < n; i++) hh = (hh ^ q[i]) * 1099511628211ULL;
                                if (hh != bhash[b]) { bhash[b] = hh; bdirty[b] = 1; dirty3++; } else bdirty[b] = 0;
                            }
                            {
                                char *p = line;
                                p = app(p, "SHIM: gpu_dirty fb="); p = fmt_u64(p, (unsigned long long)w);
                                p = app(p, "x"); p = fmt_u64(p, (unsigned long long)h);
                                p = app(p, " bands="); p = fmt_u64(p, (unsigned long long)bcount);
                                p = app(p, " dirty1="); p = fmt_u64(p, (unsigned long long)dirty);
                                p = app(p, " flush_rc="); p = fmt_u64(p, (unsigned long long)(rc < 0 ? 0 : rc));
                                p = app(p, " flushes="); p = fmt_u64(p, (unsigned long long)flushes);
                                p = app(p, " dirty2="); p = fmt_u64(p, (unsigned long long)dirty2);
                                p = app(p, " dirty3="); p = fmt_u64(p, (unsigned long long)dirty3);
                                p = app(p, "\n"); *p = 0;
                                console_write(line);
                            }
                            console_write((dirty == bcount && rc == 0 && dirty2 == 0 && dirty3 == 1)
                                ? "SHIM: GPU_DIRTY PASS\n" : "SHIM: GPU_DIRTY FAIL\n");
                        }
                        virtio_gpu_shutdown();
                    }
                    goto done;
                }
                if (strstr(cb, "snd=1")) {
                    if (pci_open(0x1059) < 0) { console_write("SHIM: no virtio-snd pci device\n"); goto done; }
                    {
                        const char *b = strrchr(pci_dir, '/');
                        if (b) pci_unbind(b + 1);
                    }
                    {
                        uint32_t cmd = h_pci_read_config(0, 0x04, 2) & 0xffff;
                        h_pci_write_config(0, 0x04, 2, cmd | 0x0006);
                    }
                    struct BarMap bs;
                    for (int i = 0; i < 6; i++) bs.bases[i] = pci_bar_base[i];
                    struct EvSndTest t;
                    ev_snd_selftest(&HAL, &bs, &t);
                    {
                        char *p = line;
                        p = app(p, "SHIM: snd streams="); p = fmt_u64(p, (unsigned long long)t.streams);
                        p = app(p, " dir="); p = fmt_u64(p, (unsigned long long)t.direction);
                        p = app(p, " setup="); p = fmt_u64(p, (unsigned long long)(t.setup_rc < 0 ? (unsigned long long)(-t.setup_rc) | 0x80000000ULL : (unsigned long long)t.setup_rc));
                        p = app(p, " play="); p = fmt_u64(p, (unsigned long long)(t.play_rc < 0 ? (unsigned long long)(-t.play_rc) | 0x80000000ULL : (unsigned long long)t.play_rc));
                        p = app(p, "\n"); *p = 0;
                        console_write(line);
                    }
                    console_write(t.pass ? "SHIM: SND_TEST PASS\n" : "SHIM: SND_TEST FAIL\n");
                    goto done;
                }
                if (cmdline_has(cb, "evio=1")) {
                    if (pci_open(0x106a) < 0) { console_write("SHIM: no evio-channel pci device\n"); goto done; }
                    {
                        const char *b = strrchr(pci_dir, '/');
                        if (b) pci_unbind(b + 1);
                    }
                    {
                        uint32_t cmd = h_pci_read_config(0, 0x04, 2) & 0xffff;
                        h_pci_write_config(0, 0x04, 2, cmd | 0x0006);
                    }
                    struct BarMap bv;
                    for (int i = 0; i < 6; i++) bv.bases[i] = pci_bar_base[i];
                    struct EvEvioTest t;
                    ev_evio_selftest(&HAL, &bv, &t);
                    {
                        char *p = line;
                        p = app(p, "SHIM: evio-channel state="); p = fmt_u64(p, (unsigned long long)(t.state < 0 ? (unsigned long long)(-t.state) | 0x80000000ULL : (unsigned long long)t.state));
                        p = app(p, " send="); p = fmt_u64(p, (unsigned long long)t.send_rc);
                        p = app(p, " recv="); p = fmt_u64(p, (unsigned long long)t.recv_rc);
                        p = app(p, " data="); p = app(p, t.data);
                        p = app(p, "\n"); *p = 0;
                        console_write(line);
                    }
                    console_write(t.ch_pass ? "SHIM: EVIO_CHANNEL_TEST PASS\n" : "SHIM: EVIO_CHANNEL_TEST FAIL\n");
                    goto done;
                }
                if (cmdline_has(cb, "shmem_e2e=1")) {
                    if (pci_open(0x106b) < 0) { console_write("SHIM: no evio-shmem pci device\n"); goto done; }
                    {
                        const char *b = strrchr(pci_dir, '/');
                        if (b) pci_unbind(b + 1);
                    }
                    {
                        uint32_t cmd = h_pci_read_config(0, 0x04, 2) & 0xffff;
                        h_pci_write_config(0, 0x04, 2, cmd | 0x0006);
                    }
                    struct BarMap bshm;
                    for (int i = 0; i < 6; i++) bshm.bases[i] = pci_bar_base[i];
                    int src = evio_shmem_init_pci(&HAL, &bshm);
                    uint64_t sbase = evio_shmem_base();
                    uint64_t ssize = evio_shmem_size();
                    {
                        char *p = line;
                        p = app(p, "SHIM: shmem_e2e init="); p = fmt_u64(p, (unsigned long long)(src < 0 ? 0 : src));
                        p = app(p, " base="); p = fmt_hex(p, (unsigned long long)sbase);
                        p = app(p, " size="); p = fmt_u64(p, (unsigned long long)ssize);
                        p = app(p, "\n"); *p = 0;
                        console_write(line);
                    }
                    if (src == 0 && sbase != 0 && ssize >= 0x4000) {
                        uint8_t *win = (uint8_t *)mmap(NULL, (size_t)ssize, PROT_READ | PROT_WRITE,
                            MAP_SHARED, mem_fd, (off_t)sbase);
                        if (win == MAP_FAILED) {
                            console_write("SHIM: shmem_e2e mmap window failed\n");
                        } else {
                            /* frozen v1 window protocol: attach/init header, publish one g2h
                             * descriptor carrying the guest payload at data_off + 0x400. */
                            /* Reinforce the virtio drivers: use the mapped window as the
                             * core's preferred DMA region (no contigmalloc for queues/data). */
                            (void)evio_shmem_use_as_dma(win, (size_t)ssize);
                            int wrc = evio_shmem_win_init(win, (size_t)ssize, 256, 0, 0);
                            if (wrc == 0) {
                                const char *wp = "GUEST-SHMEM-E2E-WIN-0123456789";
                                uint64_t woff = 0x400;
                                memcpy(win + 128 + 256 * 64 * 2 + woff, wp, strlen(wp) + 1);
                                int pseq = evio_shmem_win_produce_g2h(win, (size_t)ssize, woff,
                                    (uint32_t)strlen(wp) + 1, 1 /*FILE*/, 0);
                                if (pseq >= 0)
                                    console_write("SHIM: shmem_win produce ok\n");
                                else
                                    console_write("SHIM: shmem_win produce FAIL\n");
                            } else {
                                console_write("SHIM: shmem_win init FAIL\n");
                            }
                            /* guest -> host: write a pattern at offset 0x1000 and ring the doorbell */
                            const char *gw = "GUEST-SHMEM-E2E-PAYLOAD-0123456789";
                            memcpy(win + 0x1000, gw, strlen(gw) + 1);
                            int nrc = evio_shmem_notify(0x1000, (uint64_t)strlen(gw) + 1);
                            {
                                /* Phase I: batch doorbell - 3 NOTIFY messages in one queue notify. */
                                uint32_t bops[3] = {1u, 1u, 1u};
                                uint64_t boff[3] = {0x1000u, 0x1100u, 0x1200u};
                                uint64_t blen[3] = {64u, 64u, 64u};
                                int brc = evio_shmem_notify_batch(bops, boff, blen, 3);
                                char lb[96]; char *qb = lb;
                                qb = app(qb, "SHIM: shmem_e2e batch_notify rc=");
                                qb = fmt_u64(qb, (unsigned long long)(brc < 0 ? 0 : brc));
                                qb = app(qb, "\n"); *qb = 0; console_write(lb);
                            }
                            if (memcmp(win + 0x1000, gw, strlen(gw)) != 0)
                                console_write("SHIM: shmem_e2e WARNING: readback mismatch\n");
                            else
                                console_write("SHIM: shmem_e2e readback ok\n");
                            {
                                char *p = line;
                                p = app(p, "SHIM: shmem_e2e wrote offset=0x1000 notify=");
                                p = fmt_u64(p, (unsigned long long)(nrc < 0 ? (unsigned long long)(-nrc) | 0x80000000ULL : (unsigned long long)nrc));
                                p = app(p, "\n"); *p = 0;
                                console_write(line);
                            }
                            /* host -> guest: wait for the host marker at offset 0x2000 in the shared page */
                            const char *want = "HOST-SHMEM-E2E-REPLY-9876543210";
                            int seen = 0;
                            for (int i = 0; i < 10000; i++) {
                                if (memcmp(win + 0x2000, want, strlen(want)) == 0) { seen = 1; break; }
                                usleep(1000);
                            }
                            if (seen) {
                                /* host->guest ring: host posts a descriptor at data_off + 0x800. */
                                int hseen = 0;
                                for (int i = 0; i < 20000; i++) {
                                    uint64_t hoff = 0; uint32_t hlen = 0, hkind = 0, hseq = 0; int32_t hst = 0;
                                    int cn = evio_shmem_win_consume_h2g(win, (size_t)ssize,
                                        &hoff, &hlen, &hkind, &hseq, &hst);
                                    if (cn == 1 && hst == 0 && hoff == 0x800 &&
                                        memcmp(win + 128 + 256 * 64 * 2 + hoff,
                                            "HOST-SHMEM-WIN-REPLY", 20) == 0) {
                                        hseen = 1; break;
                                    }
                                    usleep(1000);
                                }
                                console_write(hseen ? "SHIM: shmem_win consume h2g ok\n"
                                                     : "SHIM: shmem_win consume h2g FAIL\n");
                                int arc = evio_shmem_notify(0x2000, 0x40);
                                console_write("SHIM: shmem_e2e host reply seen (guest->host and host->guest both ok)\n");
                                console_write(arc == 0 && hseen ? "SHIM: SHMEM_E2E PASS\n" : "SHIM: SHMEM_E2E FAIL (ack notify)\n");
                            } else {
                                console_write("SHIM: SHMEM_E2E FAIL (no host reply in window)\n");
                            }
                            memset(win + 0x1000, 0, strlen(gw) + 1);
                            munmap(win, (size_t)ssize);
                        }
                    } else {
                        console_write("SHIM: SHMEM_E2E FAIL (init/mmap)\n");
                    }
                    evio_shmem_shutdown();
                    goto done;
                }
                if (cmdline_has(cb, "evioshm=1")) {
                    if (pci_open(0x106b) < 0) { console_write("SHIM: no evio-shmem pci device\n"); goto done; }
                    {
                        const char *b = strrchr(pci_dir, '/');
                        if (b) pci_unbind(b + 1);
                    }
                    {
                        uint32_t cmd = h_pci_read_config(0, 0x04, 2) & 0xffff;
                        h_pci_write_config(0, 0x04, 2, cmd | 0x0006);
                    }
                    struct BarMap bv;
                    for (int i = 0; i < 6; i++) bv.bases[i] = pci_bar_base[i];
                    struct EvEvioTest t;
                    ev_evio_selftest(&HAL, &bv, &t);
                    {
                        char *p = line;
                        p = app(p, "SHIM: evio-shmem base="); p = fmt_hex(p, (unsigned long long)t.shm_base);
                        p = app(p, " size="); p = fmt_u64(p, (unsigned long long)t.shm_size);
                        p = app(p, " notify="); p = fmt_u64(p, (unsigned long long)(t.shm_notify_rc < 0 ? (unsigned long long)(-t.shm_notify_rc) | 0x80000000ULL : (unsigned long long)t.shm_notify_rc));
                        p = app(p, "\n"); *p = 0;
                        console_write(line);
                    }
                    console_write(t.shm_pass ? "SHIM: EVIO_SHMEM_TEST PASS\n" : "SHIM: EVIO_SHMEM_TEST FAIL\n");
                    goto done;
                }
            }
        }
    }
    int rpc_evio = 0;
    {
        int cfd = open("/proc/cmdline", O_RDONLY);
        if (cfd >= 0) {
            char cb[512]; ssize_t cn = read(cfd, cb, sizeof(cb) - 1); close(cfd);
            if (cn > 0) { cb[cn] = 0; if (cmdline_has(cb, "rpc_evio=1")) rpc_evio = 1; }
        }
    }
    {
        int vfd = open("/proc/cmdline", O_RDONLY);
        if (vfd >= 0) {
            char cb[512]; ssize_t cn = read(vfd, cb, sizeof(cb) - 1); close(vfd);
            if (cn > 0 && cmdline_has(cb, "port_e2e=1")) {
                if (pci_open(0x106a) < 0) { console_write("SHIM: port_e2e no evio-channel\n"); goto done; }
                {
                    const char *b = strrchr(pci_dir, '/');
                    if (b) pci_unbind(b + 1);
                }
                {
                    uint32_t cmd = h_pci_read_config(0, 0x04, 2) & 0xffff;
                    h_pci_write_config(0, 0x04, 2, cmd | 0x0006);
                }
                struct BarMap bev;
                for (int i = 0; i < 6; i++) bev.bases[i] = pci_bar_base[i];
                if (evio_channel_init_pci(&HAL, &bev) != 0) { console_write("SHIM: port_e2e evio init fail\n"); goto done; }
                evio_channel_connect(1);
                for (int i = 0; i < 2000; i++) {
                    evio_channel_poll();
                    if (evio_channel_state() == 2) break;
                    usleep(1000);
                }
                if (evio_channel_state() != 2) { console_write("SHIM: port_e2e evio connect fail\n"); goto done; }
                evio_ctrl_set_hotplug(vol_cb, port_cb);
                {
                    int32_t crc = evio_ctrl_init(NULL, NULL);
                    char l[128]; char *q = l;
                    q = app(q, "SHIM: port_e2e ctrl init="); q = fmt_u64(q, (unsigned long long)(crc < 0 ? 0 : crc));
                    q = app(q, " neg="); q = fmt_u64(q, (unsigned long long)evio_ctrl_negotiated());
                    q = app(q, "\n"); *q = 0; console_write(l);
                }
                console_write("SHIM: port_e2e READY\n");
                {
                    int add_done = 0;
                    for (int i = 0; i < 30000; i++) {
                        evio_channel_poll();
                        if (!add_done && g_port_added > 0) {
                            char l[160]; char *q = l;
                            q = app(q, "SHIM: port_e2e added="); q = fmt_u64(q, (unsigned long long)g_port_added);
                            q = app(q, " mac0="); q = fmt_hex(q, (unsigned long long)g_port_mac0);
                            q = app(q, "\n"); *q = 0; console_write(l);
                            if (g_port_added == 1 && g_port_mac0 == 0x525400)
                                console_write("SHIM: PORT_E2E PASS\n");
                            else
                                console_write("SHIM: PORT_E2E FAIL (mac/port)\n");
                            add_done = 1;
                        }
                        if (add_done && g_port_removed == g_port_added) {
                            char l[128]; char *q = l;
                            q = app(q, "SHIM: port_e2e removed="); q = fmt_u64(q, (unsigned long long)g_port_removed);
                            q = app(q, "\n"); *q = 0; console_write(l);
                            console_write("SHIM: PORT_REMOVE_E2E PASS\n");
                            break;
                        }
                        usleep(1000);
                    }
                }
                evio_channel_shutdown();
                goto done;
            }
            if (cn > 0 && cmdline_has(cb, "vol_e2e=1")) {
                struct BarMap bblk;
                int binst;
                /* 1. virtio-blk controller (0x1042) */
                if (pci_open(0x1042) < 0) { console_write("SHIM: vol_e2e no blk\n"); goto done; }
                {
                    const char *b = strrchr(pci_dir, '/');
                    if (b) pci_unbind(b + 1);
                }
                {
                    uint32_t cmd = h_pci_read_config(0, 0x04, 2) & 0xffff;
                    h_pci_write_config(0, 0x04, 2, cmd | 0x0006);
                }
                for (int i = 0; i < 6; i++) bblk.bases[i] = pci_bar_base[i];
                binst = virtio_blk_alloc_inst();
                if (binst < 0 || virtio_blk_init_pci_inst(binst, &HAL, &bblk) != 0) {
                    console_write("SHIM: vol_e2e blk init fail\n"); goto done;
                }
                {
                    uint8_t buf[64]; memset(buf, 0, sizeof(buf));
                    int n = virtio_blk_read_vol_inst(binst, 0, 0, buf, 64);
                    char l[128]; char *q = l;
                    q = app(q, "SHIM: vol_e2e blk0 read="); q = fmt_u64(q, (unsigned long long)(n < 0 ? 0 : n));
                    q = app(q, "\n"); *q = 0; console_write(l);
                }
                /* 2. evio-channel (0x106a): channel 1 EVRP stream + channel 0 control plane */
                if (pci_open(0x106a) < 0) { console_write("SHIM: vol_e2e no evio-channel\n"); goto done; }
                {
                    const char *b = strrchr(pci_dir, '/');
                    if (b) pci_unbind(b + 1);
                }
                {
                    uint32_t cmd = h_pci_read_config(0, 0x04, 2) & 0xffff;
                    h_pci_write_config(0, 0x04, 2, cmd | 0x0006);
                }
                struct BarMap bev;
                for (int i = 0; i < 6; i++) bev.bases[i] = pci_bar_base[i];
                if (evio_channel_init_pci(&HAL, &bev) != 0) { console_write("SHIM: vol_e2e evio init fail\n"); goto done; }
                evio_channel_connect(1);
                for (int i = 0; i < 2000; i++) {
                    evio_channel_poll();
                    if (evio_channel_state() == 2) break;
                    usleep(1000);
                }
                if (evio_channel_state() != 2) { console_write("SHIM: vol_e2e evio connect fail\n"); goto done; }
                evio_ctrl_set_hotplug(vol_cb, NULL);
                {
                    int32_t crc = evio_ctrl_init(NULL, NULL);
                    char l[128]; char *q = l;
                    q = app(q, "SHIM: vol_e2e ctrl init="); q = fmt_u64(q, (unsigned long long)(crc < 0 ? 0 : crc));
                    q = app(q, " neg="); q = fmt_u64(q, (unsigned long long)evio_ctrl_negotiated());
                    q = app(q, "\n"); *q = 0; console_write(l);
                }
                console_write("SHIM: vol_e2e READY\n");
                {
                    int read_done = 0;
                    for (int i = 0; i < 30000; i++) {
                        evio_channel_poll();
                        if (!read_done && g_vol_added > 0) {
                            uint8_t buf[64]; memset(buf, 0, sizeof(buf));
                            int n = virtio_blk_read_vol_inst(binst, (uint32_t)g_vol_added, 0, buf, 64);
                            char l[160]; char *q = l;
                            q = app(q, "SHIM: vol_e2e volume="); q = fmt_u64(q, (unsigned long long)g_vol_added);
                            q = app(q, " read="); q = fmt_u64(q, (unsigned long long)(n < 0 ? 0 : n));
                            q = app(q, " data="); for (int k = 0; k < 26 && k < (n > 0 ? n : 0); k++) *q++ = (char)buf[k];
                            q = app(q, "\n"); *q = 0; console_write(l);
                            if (n >= 26 && memcmp(buf, "EVIO-VOLUME-EXTRA-PAYLOAD", 26) == 0)
                                console_write("SHIM: VOL_E2E PASS\n");
                            else
                                console_write("SHIM: VOL_E2E FAIL (data)\n");
                            read_done = 1;
                        }
                        if (read_done && g_vol_removed == g_vol_added) {
                            uint8_t buf[64]; memset(buf, 0, sizeof(buf));
                            int n = virtio_blk_read_vol_inst(binst, (uint32_t)g_vol_added, 0, buf, 64);
                            char l[128]; char *q = l;
                            q = app(q, "SHIM: vol_e2e removed="); q = fmt_u64(q, (unsigned long long)g_vol_removed);
                            q = app(q, " read_after_remove="); q = fmt_u64(q, (unsigned long long)(n < 0 ? 0 : n));
                            q = app(q, "\n"); *q = 0; console_write(l);
                            console_write(n < 0 ? "SHIM: VOL_REMOVE_E2E PASS\n" : "SHIM: VOL_REMOVE_E2E FAIL\n");
                            break;
                        }
                        usleep(1000);
                    }
                }
                evio_channel_shutdown();
                goto done;
            }
        }
    }
    if (rpc_evio) {
        if (pci_open(0x106a) < 0) { console_write("SHIM: no evio-channel pci device\n"); goto done; }
        {
            const char *b = strrchr(pci_dir, '/');
            if (b) pci_unbind(b + 1);
        }
        {
            uint32_t cmd = h_pci_read_config(0, 0x04, 2) & 0xffff;
            h_pci_write_config(0, 0x04, 2, cmd | 0x0006);
        }
        struct BarMap bev;
        for (int i = 0; i < 6; i++) bev.bases[i] = pci_bar_base[i];
        int erc = evio_channel_init_pci(&HAL, &bev);
        console_write(erc == 0 ? "SHIM: evio init ok\n" : "SHIM: evio init fail\n");
        if (erc != 0) goto done;
        int crc = evio_channel_connect(1);
        int estate = -1;
        for (int i = 0; i < 2000; i++) {
            evio_channel_poll();
            estate = evio_channel_state();
            if (estate == 2) break;
            usleep(1000);
        }
        console_write(crc == 0 && estate == 2 ? "SHIM: evio connected\n" : "SHIM: evio connect fail\n");
        if (estate != 2) goto done;
        {
            int cfd = open("/proc/cmdline", O_RDONLY);
            if (cfd >= 0) {
                char cb[512]; ssize_t cn = read(cfd, cb, sizeof(cb) - 1); close(cfd);
                if (cn > 0) {
                    cb[cn] = 0;
                    char *t = strstr(cb, "rpc_token=");
                    if (t) {
                        t += 10;
                        char tok[128]; int ti = 0;
                        while (*t && *t != ' ' && *t != '\n' && ti < 127) tok[ti++] = *t++;
                        tok[ti] = 0;
                        virtio_rpc_set_token((const uint8_t *)tok);
                    }
                }
            }
        }
        virtio_rpc_init(&RPC_OPS, (const uint8_t *)"linux", (const uint8_t *)"fileos-initramfs-1");
        {
            int32_t crc = evio_ctrl_init(NULL, NULL);
            char cb2[96];
            snprintf(cb2, sizeof(cb2), "SHIM: evio-ctrl init=%d neg=%d caps=%x\n",
                (int)crc, (int)evio_ctrl_negotiated(), (unsigned)evio_ctrl_caps());
            console_write(cb2);
        }
        console_write("SHIM: RPC(evio) mode\n");
        int loops = 0;
        while (loops++ < 200000) {
            (void)evio_channel_poll();
            (void)virtio_rpc_poll_evio();
            usleep(1000);
            if (rpc_shutdown_mode >= 0) {
                for (int i = 0; i < 200; i++) { evio_channel_poll(); usleep(1000); }
                console_write("SHIM: RPC shutdown\n");
                break;
            }
        }
        console_write("SHIM: RPC done\n");
        if (rpc_shutdown_mode >= 0) {
            sync();
            if (rpc_shutdown_mode == 2) reboot(RB_AUTOBOOT);
            else if (rpc_shutdown_mode == 1) reboot(RB_HALT_SYSTEM);
            else reboot(RB_POWER_OFF);
        }
        goto done;
    }
    size_t base = 0;
    int rc = -1;
    if (pci_mode) {
        if (pci_open(0x1043) < 0) { console_write("SHIM: no virtio pci device\n"); goto done; }
        struct BarMap bars;
        for (int i = 0; i < 6; i++) bars.bases[i] = pci_bar_base[i];
        rc = virtio_serial_init_pci(&HAL, &bars);
        console_write("SHIM: pci init\n");
        char line[128];
        char *lp = line;
        lp = app(lp, "SHIM: init rc=");
        lp = fmt_u64(lp, (unsigned long long)(rc < 0 ? 0 : rc));
        lp = app(lp, rc < 0 ? " (error)\n" : "\n");
        *lp = 0;
        console_write(line);
        goto after_init;
    }
    base = find_mmio(3); /* virtio-console/serial */
    if (!base) { console_write("SHIM: no virtio-serial mmio slot\n"); goto done; }
    {
        char *p = line;
        p = app(p, "SHIM: virtio-serial at 0x");
        p = fmt_hex(p, (unsigned long long)base);
        p = app(p, "\n");
        *p = 0;
        console_write(line);
    }

    rc = virtio_serial_init(&HAL, base);
    {
        char *p = line;
        p = app(p, "SHIM: init rc=");
        p = fmt_u64(p, (unsigned long long)(rc < 0 ? 0 : rc));
        p = app(p, rc < 0 ? " (error)\n" : "\n");
        *p = 0;
        console_write(line);
    }
after_init:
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
        {
            int cfd = open("/proc/cmdline", O_RDONLY);
            if (cfd >= 0) {
                char cb[512]; ssize_t cn = read(cfd, cb, sizeof(cb) - 1); close(cfd);
                if (cn > 0) {
                    cb[cn] = 0;
                    char *t = strstr(cb, "rpc_token=");
                    if (t) {
                        t += 10;
                        char tok[128]; int ti = 0;
                        while (*t && *t != ' ' && *t != '\n' && ti < 127) tok[ti++] = *t++;
                        tok[ti] = 0;
                        virtio_rpc_set_token((const uint8_t *)tok);
                    }
                }
            }
        }
        virtio_rpc_init(&RPC_OPS, (const uint8_t *)"linux", (const uint8_t *)"fileos-initramfs-1");
        console_write("SHIM: RPC mode\n");
        int loops = 0;
        while (loops++ < 200000) {
            virtio_serial_poll();
            (void)virtio_rpc_poll();
            usleep(1000);
            if (rpc_shutdown_mode >= 0) {
                /* give the serial TX buffer time to drain the reply */
                for (int i = 0; i < 200; i++) { virtio_serial_poll(); usleep(1000); }
                console_write("SHIM: RPC shutdown\n");
                break;
            }
        }
        console_write("SHIM: RPC done\n");
        if (rpc_shutdown_mode >= 0) {
            sync();
            if (rpc_shutdown_mode == 2) reboot(RB_AUTOBOOT);
            else if (rpc_shutdown_mode == 1) reboot(RB_HALT_SYSTEM);
            else reboot(RB_POWER_OFF);
        }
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
