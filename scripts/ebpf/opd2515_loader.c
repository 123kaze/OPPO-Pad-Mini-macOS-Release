/* Zero-libc static AArch64 Linux eBPF kprobe loader & ringbuf consumer for OPD2515.
 *
 * Strictly READ-ONLY:
 *   - Uses Linux kprobe PMU (perf_event_open + PERF_EVENT_IOC_SET_BPF) so that
 *     every kprobe and eBPF program is automatically detached/unloaded by the
 *     kernel when the process exits or is killed (even on SIGKILL).
 *   - Writes captured binary opd_ev_hdr + payload frames to --out=<file> (or stdout).
 *
 * Compiled on macOS using LLVM clang + lld with zero Android NDK / libc dependency.
 */
#include "opd2515_trace_abi.h"
#include "bpf_progs_gen.h"

/* AArch64 Linux syscall numbers (asm-generic/unistd.h) */
#define __NR_ioctl              29
#define __NR_openat             56
#define __NR_close              57
#define __NR_read               63
#define __NR_write              64
#define __NR_ppoll              73
#define __NR_exit_group         94
#define __NR_clock_gettime      113
#define __NR_rt_sigaction       134
#define __NR_munmap             215
#define __NR_mmap               222
#define __NR_perf_event_open    241
#define __NR_bpf                280

#define AT_FDCWD                (-100)
#define O_RDONLY                0
#define O_WRONLY                1
#define O_CREAT                 0100
#define O_TRUNC                 01000

#define PROT_READ               1
#define PROT_WRITE              2
#define MAP_SHARED              1

#define POLLIN                  0x0001
#define SIGINT                  2
#define SIGTERM                 15
#define SA_RESTORER             0x04000000UL
#define CLOCK_MONOTONIC         1

#define BPF_MAP_CREATE          0
#define BPF_PROG_LOAD           5
#define BPF_MAP_TYPE_HASH       1
#define BPF_MAP_TYPE_RINGBUF    27
#define BPF_PROG_TYPE_KPROBE    2
#define BPF_PSEUDO_MAP_FD       1

#define PERF_EVENT_IOC_ENABLE   0x2400UL
#define PERF_EVENT_IOC_DISABLE  0x2401UL
#define PERF_EVENT_IOC_SET_BPF  0x40042408UL

#define BPF_RINGBUF_BUSY_BIT    (1u << 31)
#define BPF_RINGBUF_DISCARD_BIT (1u << 30)
#define BPF_RINGBUF_HDR_SZ      8u

/* Raw AArch64 Linux syscalls */
static inline long sys1(long n, long a0) {
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a0;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory");
    return x0;
}
static inline long sys2(long n, long a0, long a1) {
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1) : "memory");
    return x0;
}
static inline long sys3(long n, long a0, long a1, long a2) {
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
    return x0;
}
static inline long sys4(long n, long a0, long a1, long a2, long a3) {
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    register long x3 __asm__("x3") = a3;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3) : "memory");
    return x0;
}
static inline long sys5(long n, long a0, long a1, long a2, long a3, long a4) {
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    register long x3 __asm__("x3") = a3;
    register long x4 __asm__("x4") = a4;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4) : "memory");
    return x0;
}
static inline long sys6(long n, long a0, long a1, long a2, long a3, long a4, long a5) {
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    register long x3 __asm__("x3") = a3;
    register long x4 __asm__("x4") = a4;
    register long x5 __asm__("x5") = a5;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory");
    return x0;
}

/* Freestanding helpers (prevent compiler calls to libc) */
void *memset(void *dst, int c, unsigned long n) {
    unsigned char *p = (unsigned char *)dst;
    for (unsigned long i = 0; i < n; i++) p[i] = (unsigned char)c;
    return dst;
}
void *memcpy(void *dst, const void *src, unsigned long n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    for (unsigned long i = 0; i < n; i++) d[i] = s[i];
    return dst;
}

static unsigned long str_len(const char *s) {
    unsigned long n = 0;
    while (s[n]) n++;
    return n;
}
static int str_eq(const char *a, const char *b) {
    while (*a && *b && *a == *b) { a++; b++; }
    return *a == *b;
}
static int str_startswith(const char *s, const char *pfx) {
    while (*pfx) {
        if (*s != *pfx) return 0;
        s++; pfx++;
    }
    return 1;
}
static long parse_int(const char *s) {
    long v = 0;
    int neg = 0;
    if (*s == '-') { neg = 1; s++; }
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (*s - '0');
        s++;
    }
    return neg ? -v : v;
}

static void write_all(int fd, const void *buf, unsigned long len) {
    const unsigned char *p = (const unsigned char *)buf;
    unsigned long off = 0;
    while (off < len) {
        long r = sys3(__NR_write, fd, (long)(p + off), (long)(len - off));
        if (r <= 0) break;
        off += (unsigned long)r;
    }
}
static void err_str(const char *s) { write_all(2, s, str_len(s)); }
static void err_i64(long long v) {
    char buf[32];
    int i = 0;
    unsigned long long uv;
    if (v < 0) { err_str("-"); uv = (unsigned long long)(-v); }
    else uv = (unsigned long long)v;
    if (uv == 0) { err_str("0"); return; }
    while (uv > 0) { buf[i++] = (char)('0' + (uv % 10)); uv /= 10; }
    while (i > 0) { char c = buf[--i]; write_all(2, &c, 1); }
}

/* Signal handling */
static volatile int g_stop = 0;
static void sig_handler(int sig) { (void)sig; g_stop = 1; }

struct kernel_sigaction {
    void (*sa_handler)(int);
    unsigned long sa_flags;
    void (*sa_restorer)(void);
    unsigned long sa_mask;
};

static void install_signal(int sig) {
    struct kernel_sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sig_handler;
    sys4(__NR_rt_sigaction, sig, (long)&sa, 0, 8);
}

struct timespec_k { long tv_sec; long tv_nsec; };
struct pollfd_k { int fd; short events; short revents; };

static u64 now_ns(void) {
    struct timespec_k ts = {0, 0};
    sys2(__NR_clock_gettime, CLOCK_MONOTONIC, (long)&ts);
    return (u64)ts.tv_sec * 1000000000ULL + (u64)ts.tv_nsec;
}

/* Read kprobe PMU type from /sys/bus/event_source/devices/kprobe/type */
static int read_kprobe_pmu_type(void) {
    long fd = sys4(__NR_openat, AT_FDCWD, (long)"/sys/bus/event_source/devices/kprobe/type", O_RDONLY, 0);
    if (fd < 0) return -1;
    char buf[32];
    memset(buf, 0, sizeof(buf));
    long n = sys3(__NR_read, fd, (long)buf, sizeof(buf) - 1);
    sys1(__NR_close, fd);
    if (n <= 0) return -1;
    return (int)parse_int(buf);
}

/* BPF syscall wrappers */
struct bpf_attr_map_create {
    u32 map_type;
    u32 key_size;
    u32 value_size;
    u32 max_entries;
    u32 map_flags;
    u8  pad[132];
};

struct bpf_attr_prog_load {
    u32 prog_type;
    u32 insn_cnt;
    u64 insns;
    u64 license;
    u32 log_level;
    u32 log_size;
    u64 log_buf;
    u32 kern_version;
    u32 prog_flags;
    char prog_name[16];
    u8  pad[88];
};

struct perf_event_attr_k {
    u32 type;
    u32 size;
    u64 config;
    u64 sample_period;
    u64 sample_type;
    u64 read_format;
    u64 flags;
    u32 wakeup_events;
    u32 bp_type;
    u64 config1;
    u64 config2;
    u8  pad[64];
};

static char g_verif_log[16384];
static unsigned long long g_insn_buf[2048];

static int bpf_create_map(u32 type, u32 ks, u32 vs, u32 max_e) {
    struct bpf_attr_map_create a;
    memset(&a, 0, sizeof(a));
    a.map_type = type;
    a.key_size = ks;
    a.value_size = vs;
    a.max_entries = max_e;
    return (int)sys3(__NR_bpf, BPF_MAP_CREATE, (long)&a, sizeof(a));
}

static int bpf_load_prog(const struct bpf_prog_desc *d, int rb_fd, int inflight_fd) {
    if (d->insn_cnt > 2048u) return -7;
    memcpy(g_insn_buf, d->insns, d->insn_cnt * 8u);

    /* Patch LD_IMM64 map fd relocations:
     * struct bpf_insn { u8 code; u8 dst_reg:4, src_reg:4; s16 off; s32 imm; }
     * little-endian 64-bit word:
     *   bits  0..7 : code (0x18 = LD_IMM64)
     *   bits  8..11: dst_reg
     *   bits 12..15: src_reg (set to BPF_PSEUDO_MAP_FD = 1)
     *   bits 16..31: off
     *   bits 32..63: imm (set to map_fd)
     */
    for (u32 i = 0; i < d->reloc_cnt; i++) {
        u32 idx = d->relocs[i].insn_idx;
        u32 map_idx = d->relocs[i].map_idx;
        int mfd = (map_idx == 0u) ? rb_fd : inflight_fd;
        u64 w = g_insn_buf[idx];
        w = (w & 0x00000000ffff0fffULL) | ((u64)BPF_PSEUDO_MAP_FD << 12) | ((u64)(u32)mfd << 32);
        g_insn_buf[idx] = w;
    }

    struct bpf_attr_prog_load a;
    memset(&a, 0, sizeof(a));
    a.prog_type = BPF_PROG_TYPE_KPROBE;
    a.insn_cnt  = d->insn_cnt;
    a.insns     = (u64)g_insn_buf;
    a.license   = (u64)"GPL";
    a.kern_version = (6u << 16) | (12u << 8) | 58u;
    for (int i = 0; i < 15 && d->default_sym[i]; i++) a.prog_name[i] = d->default_sym[i];

    long fd = sys3(__NR_bpf, BPF_PROG_LOAD, (long)&a, sizeof(a));
    if (fd < 0) {
        /* Retry once with verifier log enabled */
        memset(g_verif_log, 0, sizeof(g_verif_log));
        a.log_level = 1;
        a.log_size  = sizeof(g_verif_log) - 1;
        a.log_buf   = (u64)g_verif_log;
        fd = sys3(__NR_bpf, BPF_PROG_LOAD, (long)&a, sizeof(a));
        err_str("[ebpf] BPF_PROG_LOAD failed for ");
        err_str(d->sec_name);
        err_str(" rc="); err_i64(fd); err_str("\n");
        if (g_verif_log[0]) {
            err_str(g_verif_log);
            err_str("\n");
        }
    }
    return (int)fd;
}

static int attach_kprobe(int pmu_type, const char *sym, int is_retprobe, int prog_fd) {
    struct perf_event_attr_k attr;
    memset(&attr, 0, sizeof(attr));
    attr.type    = (u32)pmu_type;
    attr.size    = sizeof(attr);
    attr.config  = is_retprobe ? 1ULL : 0ULL;
    attr.flags   = 1ULL; /* disabled initially */
    attr.config1 = (u64)sym;
    attr.config2 = 0;

    /* pid = -1, cpu = 0 attaches kprobe globally across all CPUs */
    long pfd = sys5(__NR_perf_event_open, (long)&attr, -1, 0, -1, 8 /* PERF_FLAG_FD_CLOEXEC */);
    if (pfd < 0) {
        err_str("[ebpf] perf_event_open failed for ");
        err_str(is_retprobe ? "kretprobe/" : "kprobe/");
        err_str(sym);
        err_str(" rc="); err_i64(pfd); err_str("\n");
        return (int)pfd;
    }
    long rc = sys3(__NR_ioctl, pfd, (long)PERF_EVENT_IOC_SET_BPF, prog_fd);
    if (rc < 0) {
        err_str("[ebpf] PERF_EVENT_IOC_SET_BPF failed for ");
        err_str(sym);
        err_str(" rc="); err_i64(rc); err_str("\n");
        sys1(__NR_close, pfd);
        return (int)rc;
    }
    rc = sys3(__NR_ioctl, pfd, (long)PERF_EVENT_IOC_ENABLE, 0);
    if (rc < 0) {
        err_str("[ebpf] PERF_EVENT_IOC_ENABLE failed for ");
        err_str(sym);
        err_str(" rc="); err_i64(rc); err_str("\n");
        sys1(__NR_close, pfd);
        return (int)rc;
    }
    return (int)pfd;
}

static const struct bpf_prog_desc *find_prog(const char *sec_name) {
    for (u32 i = 0; i < OPD_BPF_PROG_COUNT; i++) {
        if (str_eq(g_bpf_progs[i].sec_name, sec_name)) return &g_bpf_progs[i];
    }
    return 0;
}

/* Probe attachment table */
#define MAX_ATTACHED 48
struct attached_probe {
    int prog_fd;
    int perf_fd;
};
static struct attached_probe g_attached[MAX_ATTACHED];
static int g_attached_cnt = 0;

static int load_and_attach_one(int pmu_type, int rb_fd, int inflight_fd,
                               const char *sec_name, const char *override_sym, int optional) {
    if (g_attached_cnt >= MAX_ATTACHED) return -1;
    const struct bpf_prog_desc *d = find_prog(sec_name);
    if (!d) {
        err_str("[ebpf] unknown prog section: "); err_str(sec_name); err_str("\n");
        return -1;
    }
    const char *sym = override_sym ? override_sym : d->default_sym;
    int prog_fd = bpf_load_prog(d, rb_fd, inflight_fd);
    if (prog_fd < 0) return optional ? 0 : -1;

    int perf_fd = attach_kprobe(pmu_type, sym, d->is_retprobe, prog_fd);
    if (perf_fd < 0) {
        sys1(__NR_close, prog_fd);
        if (optional) {
            err_str("[ebpf] (optional probe skipped: "); err_str(sym); err_str(")\n");
            return 0;
        }
        return -1;
    }
    g_attached[g_attached_cnt].prog_fd = prog_fd;
    g_attached[g_attached_cnt].perf_fd = perf_fd;
    g_attached_cnt++;
    return 1;
}

static void detach_all(void) {
    for (int i = 0; i < g_attached_cnt; i++) {
        if (g_attached[i].perf_fd >= 0) {
            sys3(__NR_ioctl, g_attached[i].perf_fd, (long)PERF_EVENT_IOC_DISABLE, 0);
            sys1(__NR_close, g_attached[i].perf_fd);
        }
        if (g_attached[i].prog_fd >= 0) {
            sys1(__NR_close, g_attached[i].prog_fd);
        }
    }
    g_attached_cnt = 0;
}

/* Buffered output writer (64 KiB buffer) */
static u8 g_out_buf[65536];
static unsigned long g_out_pos = 0;
static int g_out_fd = 1;
static u64 g_total_bytes = 0;

static void out_flush(void) {
    if (g_out_pos > 0) {
        write_all(g_out_fd, g_out_buf, g_out_pos);
        g_total_bytes += g_out_pos;
        g_out_pos = 0;
    }
}
static void out_append(const void *data, unsigned long len) {
    if (len > sizeof(g_out_buf)) {
        out_flush();
        write_all(g_out_fd, data, len);
        g_total_bytes += len;
        return;
    }
    if (g_out_pos + len > sizeof(g_out_buf)) out_flush();
    memcpy(g_out_buf + g_out_pos, data, len);
    g_out_pos += len;
}

/* Drain ringbuf */
static u64 drain_ringbuf(volatile unsigned long *cons_ptr,
                         const volatile unsigned long *prod_ptr,
                         const u8 *ring_data,
                         u64 mask) {
    u64 count = 0;
    unsigned long cons = __atomic_load_n(cons_ptr, __ATOMIC_RELAXED);
    unsigned long prod = __atomic_load_n(prod_ptr, __ATOMIC_ACQUIRE);

    while (cons < prod) {
        const u8 *rec = ring_data + (cons & mask);
        u32 len_raw = __atomic_load_n((const u32 *)rec, __ATOMIC_ACQUIRE);
        if (len_raw & BPF_RINGBUF_BUSY_BIT) break;

        u32 len = len_raw & 0x3fffffffu;
        if (!(len_raw & BPF_RINGBUF_DISCARD_BIT) && len >= sizeof(struct opd_ev_hdr)) {
            const struct opd_ev_hdr *h = (const struct opd_ev_hdr *)(rec + BPF_RINGBUF_HDR_SZ);
            if (h->magic == OPD_TRACE_MAGIC) {
                u32 cap = h->cap_len;
                if (cap > OPD_MAX_PAYLOAD) cap = OPD_MAX_PAYLOAD;
                u32 avail = len - (u32)sizeof(struct opd_ev_hdr);
                if (cap > avail) cap = avail;
                out_append(h, sizeof(struct opd_ev_hdr) + cap);
                count++;
            }
        }
        u64 step = ((u64)BPF_RINGBUF_HDR_SZ + (u64)len + 7ULL) & ~7ULL;
        cons += step;
        __atomic_store_n(cons_ptr, cons, __ATOMIC_RELEASE);
    }
    return count;
}

int c_main(int argc, char **argv) {
    const char *subsys = "wifi";
    const char *out_path = 0;
    const char *custom_probes = 0;
    long duration_sec = 0;
    int include_qmi = 1;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (str_startswith(a, "--subsys="))        subsys = a + 9;
        else if (str_startswith(a, "--out="))      out_path = a + 6;
        else if (str_startswith(a, "--duration=")) duration_sec = parse_int(a + 11);
        else if (str_startswith(a, "--probe="))    custom_probes = a + 8;
        else if (str_eq(a, "--no-qmi"))            include_qmi = 0;
        else if (str_eq(a, "--help") || str_eq(a, "-h")) {
            err_str("Usage: opd2515_ebpf_trace --subsys=<wifi|bt|power|custom> [--out=PATH] [--duration=SEC] [--probe=sym1,sym2]\n");
            return 0;
        }
    }

    install_signal(SIGINT);
    install_signal(SIGTERM);

    int pmu_type = read_kprobe_pmu_type();
    if (pmu_type < 0) {
        err_str("[ebpf] failed to read /sys/bus/event_source/devices/kprobe/type\n");
        return 2;
    }

    if (out_path) {
        long fd = sys4(__NR_openat, AT_FDCWD, (long)out_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) {
            err_str("[ebpf] failed to open output file "); err_str(out_path); err_str("\n");
            return 3;
        }
        g_out_fd = (int)fd;
    }

    int rb_fd = bpf_create_map(BPF_MAP_TYPE_RINGBUF, 0, 0, OPD_RINGBUF_SIZE);
    if (rb_fd < 0) {
        err_str("[ebpf] BPF_MAP_TYPE_RINGBUF creation failed rc="); err_i64(rb_fd); err_str("\n");
        return 4;
    }
    int inflight_fd = bpf_create_map(BPF_MAP_TYPE_HASH, sizeof(u64), 40, 1024);
    if (inflight_fd < 0) {
        err_str("[ebpf] BPF_MAP_TYPE_HASH creation failed rc="); err_i64(inflight_fd); err_str("\n");
        sys1(__NR_close, rb_fd);
        return 4;
    }

    /* Map ringbuf (4 KiB page size on OPD2515 -4k kernel) */
    const unsigned long page_sz = 4096UL;
    long cons_map = sys6(__NR_mmap, 0, page_sz, PROT_READ | PROT_WRITE, MAP_SHARED, rb_fd, 0);
    long prod_map = sys6(__NR_mmap, 0, page_sz + 2UL * OPD_RINGBUF_SIZE, PROT_READ, MAP_SHARED, rb_fd, page_sz);
    if (cons_map < 0 && cons_map > -4096) {
        err_str("[ebpf] mmap consumer_pos failed rc="); err_i64(cons_map); err_str("\n");
        return 5;
    }
    if (prod_map < 0 && prod_map > -4096) {
        err_str("[ebpf] mmap producer_pos failed rc="); err_i64(prod_map); err_str("\n");
        return 5;
    }

    volatile unsigned long *cons_ptr = (volatile unsigned long *)cons_map;
    const volatile unsigned long *prod_ptr = (const volatile unsigned long *)prod_map;
    const u8 *ring_data = (const u8 *)prod_map + page_sz;
    const u64 mask = (u64)OPD_RINGBUF_SIZE - 1ULL;

    int rc = 0;
    if (str_eq(subsys, "wifi")) {
        /* WMI TX + ret + WMI RX (required) */
        if (load_and_attach_one(pmu_type, rb_fd, inflight_fd, "kprobe/wmi_unified_cmd_send_fl", 0, 0) < 0) rc = -1;
        if (load_and_attach_one(pmu_type, rb_fd, inflight_fd, "kretprobe/wmi_unified_cmd_send_fl", 0, 0) < 0) rc = -1;
        if (load_and_attach_one(pmu_type, rb_fd, inflight_fd, "kprobe/__wmi_control_rx", 0, 0) < 0) rc = -1;
        /* QMI TX/RX (required unless --no-qmi) */
        if (include_qmi) {
            load_and_attach_one(pmu_type, rb_fd, inflight_fd, "kprobe/qmi_send_message", 0, 1);
            load_and_attach_one(pmu_type, rb_fd, inflight_fd, "kretprobe/qmi_encode_message", 0, 1);
            load_and_attach_one(pmu_type, rb_fd, inflight_fd, "kretprobe/qmi_send_message", 0, 1);
            load_and_attach_one(pmu_type, rb_fd, inflight_fd, "kprobe/qmi_invoke_handler", 0, 1);
            load_and_attach_one(pmu_type, rb_fd, inflight_fd, "kprobe/qmi_decode_message", 0, 1);
        }
        /* icnss2 SMP2P & power triggers (optional graceful) */
        load_and_attach_one(pmu_type, rb_fd, inflight_fd, "kprobe/icnss_send_smp2p", 0, 1);
        load_and_attach_one(pmu_type, rb_fd, inflight_fd, "kretprobe/icnss_send_smp2p", 0, 1);
        load_and_attach_one(pmu_type, rb_fd, inflight_fd, "kprobe/icnss_power_on", 0, 1);
        load_and_attach_one(pmu_type, rb_fd, inflight_fd, "kprobe/icnss_power_off", 0, 1);
        load_and_attach_one(pmu_type, rb_fd, inflight_fd, "kprobe/icnss_hw_power_on", 0, 1);
        load_and_attach_one(pmu_type, rb_fd, inflight_fd, "kprobe/icnss_hw_power_off", 0, 1);
        load_and_attach_one(pmu_type, rb_fd, inflight_fd, "kprobe/icnss_driver_event_post", 0, 1);
        load_and_attach_one(pmu_type, rb_fd, inflight_fd, "kprobe/wlfw_wlan_mode_send_sync_msg", 0, 1);
    } else if (str_eq(subsys, "bt")) {
        load_and_attach_one(pmu_type, rb_fd, inflight_fd, "kprobe/hci_send_frame", 0, 1);
        load_and_attach_one(pmu_type, rb_fd, inflight_fd, "kprobe/hci_recv_frame", 0, 1);
        if (include_qmi) {
            load_and_attach_one(pmu_type, rb_fd, inflight_fd, "kprobe/qmi_send_message", 0, 1);
            load_and_attach_one(pmu_type, rb_fd, inflight_fd, "kretprobe/qmi_encode_message", 0, 1);
            load_and_attach_one(pmu_type, rb_fd, inflight_fd, "kprobe/qmi_invoke_handler", 0, 1);
            load_and_attach_one(pmu_type, rb_fd, inflight_fd, "kprobe/qmi_decode_message", 0, 1);
        }
    } else if (str_eq(subsys, "power")) {
        load_and_attach_one(pmu_type, rb_fd, inflight_fd, "kprobe/rpmh_write", 0, 1);
        load_and_attach_one(pmu_type, rb_fd, inflight_fd, "kprobe/rpmh_write_async", 0, 1);
        load_and_attach_one(pmu_type, rb_fd, inflight_fd, "kprobe/clk_core_set_rate_nolock", 0, 1);
        load_and_attach_one(pmu_type, rb_fd, inflight_fd, "kprobe/regulator_enable", 0, 1);
    } else if (str_eq(subsys, "custom") && custom_probes && custom_probes[0]) {
        /* Comma-separated symbol list; prefix with 'r:' for kretprobe */
        const char *p = custom_probes;
        char sym[128];
        while (*p) {
            int j = 0;
            while (*p && *p != ',' && j < 127) sym[j++] = *p++;
            sym[j] = 0;
            if (*p == ',') p++;
            if (j == 0) continue;
            if (sym[0] == 'r' && sym[1] == ':') {
                load_and_attach_one(pmu_type, rb_fd, inflight_fd, "kretprobe/custom_exit", sym + 2, 1);
            } else {
                load_and_attach_one(pmu_type, rb_fd, inflight_fd, "kprobe/custom_enter", sym, 1);
            }
        }
    } else {
        err_str("[ebpf] invalid --subsys or missing --probe\n");
        rc = -1;
    }

    if (rc < 0 || g_attached_cnt == 0) {
        detach_all();
        err_str("[ebpf] failed to attach required probes\n");
        return 6;
    }

    err_str("OPD2515_TRACE_READY subsys="); err_str(subsys);
    err_str(" probes="); err_i64(g_attached_cnt);
    err_str(" pmu_type="); err_i64(pmu_type);
    err_str("\n");

    u64 start_ns = now_ns();
    u64 deadline_ns = (duration_sec > 0) ? (start_ns + (u64)duration_sec * 1000000000ULL) : 0ULL;
    u64 total_events = 0;

    while (!g_stop) {
        if (deadline_ns && now_ns() >= deadline_ns) break;
        struct pollfd_k pfd = { rb_fd, POLLIN, 0 };
        struct timespec_k ts = { 0, 100000000L }; /* 100 ms */
        sys5(__NR_ppoll, (long)&pfd, 1, (long)&ts, 0, 0);
        total_events += drain_ringbuf(cons_ptr, prod_ptr, ring_data, mask);
        out_flush();
    }

    /* Detach probes first, then drain any last in-flight ringbuf events */
    detach_all();
    total_events += drain_ringbuf(cons_ptr, prod_ptr, ring_data, mask);
    out_flush();

    sys2(__NR_munmap, prod_map, page_sz + 2UL * OPD_RINGBUF_SIZE);
    sys2(__NR_munmap, cons_map, page_sz);
    sys1(__NR_close, inflight_fd);
    sys1(__NR_close, rb_fd);
    if (out_path && g_out_fd > 2) sys1(__NR_close, g_out_fd);

    err_str("OPD2515_TRACE_DONE events="); err_i64((long long)total_events);
    err_str(" bytes="); err_i64((long long)g_total_bytes);
    err_str("\n");
    return 0;
}

/* Raw AArch64 Linux _start entry point: sp points to argc, argv[0]... */
__attribute__((naked)) void _start(void) {
    __asm__ volatile(
        "mov x29, #0\n"
        "mov x30, #0\n"
        "ldr x0, [sp]\n"      /* argc */
        "add x1, sp, #8\n"    /* argv */
        "and sp, x1, #-16\n"  /* 16-byte align sp (keep argv in x1) */
        "bl c_main\n"
        "mov x8, #94\n"       /* __NR_exit_group */
        "svc #0\n"
    );
}
