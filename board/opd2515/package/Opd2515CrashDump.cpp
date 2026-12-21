// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): Stage 5C Wave P2 online diagnostics & recovery.
//   - `ips [ls | frames [prefix]]`: sort DiagnosticReports by mtime, dump exception + crashing
//     thread stack frames + referenced usedImages over USB-C console (`sm8845_usbcon_printf`).
//   - `ws [status | kill [pid]]`: inspect live WindowServer/desktop processes and recover a hung
//     WindowServer via SIGKILL without rebooting the tablet.
#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <sys/dirent.h>
#include <sys/fcntl.h>
#include <sys/proc.h>
#include <sys/signal.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <string.h>

extern "C" {
void sm8845_usbcon_register_cmd(int (*fn)(const char *line));
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
typedef int (*opd_proc_iter_fn)(proc_t, void *);
extern void proc_iterate(unsigned int flags, opd_proc_iter_fn callout,
                         void *arg, opd_proc_iter_fn filterfn, void *filterarg);
extern void psignal(proc_t p, int sig);
}

namespace {

constexpr unsigned int kProcAllProcList = 1u << 0;
constexpr int kProcReturned = 0;

bool hasPrefix(const char *s, const char *p) {
    while (*p) {
        if (*s++ != *p++) return false;
    }
    return true;
}

bool hasSuffix(const char *s, const char *suf) {
    size_t sl = strlen(s), fl = strlen(suf);
    return sl >= fl && memcmp(s + sl - fl, suf, fl) == 0;
}

const char *findSub(const char *hay, size_t hayLen, const char *needle) {
    size_t nlen = strlen(needle);
    if (!nlen || nlen > hayLen) return nullptr;
    for (size_t i = 0; i + nlen <= hayLen; ++i) {
        if (hay[i] == needle[0] && memcmp(hay + i, needle, nlen) == 0) {
            return hay + i;
        }
    }
    return nullptr;
}

void dumpLines(const char *tag, const char *p, const char *end, unsigned maxLines) {
    if (!p || p >= end) return;
    sm8845_usbcon_printf("[ips] [%s]\r\n", tag);
    for (unsigned l = 0; l < maxLines && p < end; ++l) {
        char line[200];
        size_t n = 0;
        while (p < end && n + 1 < sizeof(line)) {
            char c = *p++;
            if (c == '\r') continue;
            if (c == '\n') break;
            line[n++] = (c >= 0x20 && c < 0x7f) ? c : ' ';
        }
        line[n] = '\0';
        if (n > 0) sm8845_usbcon_printf("[ips]   %s\r\n", line);
    }
}

bool parseJsonUint(const char *start, const char *end, const char *key, uint64_t &out) {
    const char *p = findSub(start, static_cast<size_t>(end - start), key);
    if (!p) return false;
    p += strlen(key);
    while (p < end && (*p == ' ' || *p == ':' || *p == '\t')) ++p;
    if (p >= end || *p < '0' || *p > '9') return false;
    uint64_t v = 0;
    while (p < end && *p >= '0' && *p <= '9') {
        v = v * 10u + static_cast<uint64_t>(*p - '0');
        ++p;
    }
    out = v;
    return true;
}

bool parseJsonStr(const char *start, const char *end, const char *key, char *out, size_t cap) {
    const char *p = findSub(start, static_cast<size_t>(end - start), key);
    if (!p) return false;
    p += strlen(key);
    while (p < end && (*p == ' ' || *p == ':' || *p == '\t')) ++p;
    if (p >= end || *p != '"') return false;
    ++p;
    size_t n = 0;
    while (p < end && *p != '"' && n + 1 < cap) {
        if (*p == '\\' && p + 1 < end) {
            ++p;
        }
        char c = *p++;
        out[n++] = (c >= 0x20 && c < 0x7f) ? c : ' ';
    }
    out[n] = '\0';
    return n > 0;
}

struct IpsEntry {
    char path[224];
    char name[128];
    int64_t mtime;
    uint64_t size;
};

constexpr unsigned kMaxEntries = 24;

bool matchesFilter(const char *name, const char *prefix) {
    if (!hasSuffix(name, ".ips")) return false;
    if (prefix && prefix[0] != '\0') {
        if (strcmp(prefix, "*") == 0) return true;
        return hasPrefix(name, prefix);
    }
    return hasPrefix(name, "WindowServer") || hasPrefix(name, "loginwindow") ||
           hasPrefix(name, "Safari") || hasPrefix(name, "com.apple.WebKit");
}

void collectIpsFromDir(const char *dirPath, const char *prefix, IpsEntry *arr, unsigned &count) {
    struct CollectScratch {
        char dbuf[8192];
        char name[128];
        char full[224];
        struct vnode_attr va;
    };
    vfs_context_t ctx = vfs_context_kernel();
    vnode_t dir = NULLVP;
    if (vnode_lookup(dirPath, 0, &dir, ctx) != 0 || !dir) return;
    if (vnode_vtype(dir) != VDIR) {
        vnode_put(dir);
        return;
    }
    CollectScratch *sc = static_cast<CollectScratch *>(IOMallocData(sizeof(CollectScratch)));
    if (!sc) {
        vnode_put(dir);
        return;
    }
    char *dbuf = sc->dbuf;

    off_t offset = 0;
    for (int eof = 0; !eof;) {
        uio_t uio = uio_create(1, offset, UIO_SYSSPACE, UIO_READ);
        if (!uio) break;
        uio_addiov(uio, CAST_USER_ADDR_T(dbuf), sizeof(sc->dbuf));
        int dcount = 0;
        int err = VNOP_READDIR(dir, uio, 0, &eof, &dcount, ctx);
        const size_t got = sizeof(sc->dbuf) - static_cast<size_t>(uio_resid(uio));
        offset = uio_offset(uio);
        uio_free(uio);
        if (err || !got) break;
        for (size_t at = 0; at + offsetof(struct dirent, d_name) <= got;) {
            const struct dirent *d = reinterpret_cast<const struct dirent *>(dbuf + at);
            if (!d->d_reclen) { eof = 1; break; }
            at += d->d_reclen;
            if (!d->d_ino || d->d_namlen == 0 || d->d_namlen >= 120) continue;
            char *name = sc->name;
            memcpy(name, d->d_name, d->d_namlen);
            name[d->d_namlen] = '\0';
            if (!matchesFilter(name, prefix)) continue;

            char *full = sc->full;
            snprintf(full, sizeof(sc->full), "%s/%s", dirPath, name);
            int64_t mt = 0;
            uint64_t sz = 0;
            vnode_t vp = NULLVP;
            if (vnode_lookup(full, 0, &vp, ctx) == 0 && vp) {
                VATTR_INIT(&sc->va);
                VATTR_WANTED(&sc->va, va_modify_time);
                VATTR_WANTED(&sc->va, va_data_size);
                if (vnode_getattr(vp, &sc->va, ctx) == 0) {
                    if (VATTR_IS_SUPPORTED(&sc->va, va_modify_time)) mt = sc->va.va_modify_time.tv_sec;
                    if (VATTR_IS_SUPPORTED(&sc->va, va_data_size))   sz = sc->va.va_data_size;
                }
                vnode_put(vp);
            }

            // Insert sorted by mtime desc (tie-break: name desc)
            unsigned pos = count < kMaxEntries ? count : kMaxEntries;
            for (unsigned i = 0; i < count; ++i) {
                if (mt > arr[i].mtime || (mt == arr[i].mtime && strcmp(name, arr[i].name) > 0)) {
                    pos = i;
                    break;
                }
            }
            if (pos < kMaxEntries) {
                unsigned limit = count < kMaxEntries ? count : (kMaxEntries - 1);
                for (unsigned j = limit; j > pos; --j) {
                    arr[j] = arr[j - 1];
                }
                strlcpy(arr[pos].path, full, sizeof(arr[pos].path));
                strlcpy(arr[pos].name, name, sizeof(arr[pos].name));
                arr[pos].mtime = mt;
                arr[pos].size = sz;
                if (count < kMaxEntries) ++count;
            }
        }
    }
    IOFreeData(sc, sizeof(CollectScratch));
    vnode_put(dir);
}

void dumpCrashFramesAndImages(const char *buf, size_t len) {
    const char *end = buf + len;
    const char *trig = findSub(buf, len, "\"triggered\":true");
    if (!trig) trig = findSub(buf, len, "\"triggered\" : true");
    if (!trig) {
        sm8845_usbcon_printf("[ips] [FRAMES] triggered thread not found\r\n");
        return;
    }

    // In Apple .ips JSON, "frames" may appear BEFORE or AFTER "triggered":true inside the thread object!
    // Search backward up to 2048 bytes for the thread's opening '{"' or '"frames"', and forward up to 4096 bytes.
    const char *framesKey = nullptr;
    const char *fwdEnd = (trig + 6144 < end) ? (trig + 6144) : end;
    framesKey = findSub(trig, static_cast<size_t>(fwdEnd - trig), "\"frames\"");
    if (!framesKey) {
        // Search backward inside same thread object
        const char *backStart = (trig > buf + 8192) ? (trig - 8192) : buf;
        const char *cur = backStart;
        while (cur < trig) {
            const char *f = findSub(cur, static_cast<size_t>(trig - cur), "\"frames\"");
            if (!f) break;
            framesKey = f;
            cur = f + 8;
        }
    }

    if (!framesKey) {
        sm8845_usbcon_printf("[ips] [FRAMES] no frames array near triggered thread\r\n");
        return;
    }

    const char *arrStart = framesKey + 8;
    while (arrStart < end && *arrStart != '[') ++arrStart;
    if (arrStart >= end) return;

    uint64_t usedImgMask[4] = {}; // track imageIndex 0..255
    auto markImg = [&](uint64_t idx) {
        if (idx < 256u) usedImgMask[idx >> 6] |= (1ULL << (idx & 63u));
    };

    sm8845_usbcon_printf("[ips] [FRAMES]\r\n");
    const char *p = arrStart + 1;
    unsigned frameNo = 0;
    while (p < end && *p != ']' && frameNo < 24u) {
        while (p < end && *p != '{' && *p != ']') ++p;
        if (p >= end || *p == ']') break;
        const char *objStart = p++;
        int depth = 1;
        while (p < end && depth > 0) {
            if (*p == '{') ++depth;
            else if (*p == '}') --depth;
            ++p;
        }
        const char *objEnd = p;
        uint64_t imgIdx = 9999, imgOff = 0, symLoc = 0;
        char sym[96] = {};
        parseJsonUint(objStart, objEnd, "\"imageIndex\"", imgIdx);
        parseJsonUint(objStart, objEnd, "\"imageOffset\"", imgOff);
        parseJsonUint(objStart, objEnd, "\"symbolLocation\"", symLoc);
        parseJsonStr(objStart, objEnd, "\"symbol\"", sym, sizeof(sym));
        markImg(imgIdx);
        if (sym[0]) {
            sm8845_usbcon_printf("[ips]   #%02u img[%llu]+0x%llx  %s + %llu\r\n",
                                 frameNo, (unsigned long long)imgIdx, (unsigned long long)imgOff,
                                 sym, (unsigned long long)symLoc);
        } else {
            sm8845_usbcon_printf("[ips]   #%02u img[%llu]+0x%llx\r\n",
                                 frameNo, (unsigned long long)imgIdx, (unsigned long long)imgOff);
        }
        ++frameNo;
    }

    // Resolve only the referenced imageIndex entries from "usedImages"
    const char *ui = findSub(buf, len, "\"usedImages\"");
    if (!ui) return;
    const char *uiArr = ui + 12;
    while (uiArr < end && *uiArr != '[') ++uiArr;
    if (uiArr >= end) return;

    sm8845_usbcon_printf("[ips] [REFERENCED_IMAGES]\r\n");
    const char *q = uiArr + 1;
    uint64_t idx = 0;
    while (q < end && *q != ']' && idx < 256u) {
        while (q < end && *q != '{' && *q != ']') ++q;
        if (q >= end || *q == ']') break;
        const char *oStart = q++;
        int depth = 1;
        while (q < end && depth > 0) {
            if (*q == '{') ++depth;
            else if (*q == '}') --depth;
            ++q;
        }
        const char *oEnd = q;
        if ((usedImgMask[idx >> 6] & (1ULL << (idx & 63u))) != 0) {
            char ipath[160] = {}, iname[64] = {};
            uint64_t base = 0;
            parseJsonStr(oStart, oEnd, "\"path\"", ipath, sizeof(ipath));
            parseJsonStr(oStart, oEnd, "\"name\"", iname, sizeof(iname));
            parseJsonUint(oStart, oEnd, "\"base\"", base);
            sm8845_usbcon_printf("[ips]   img[%llu] base=0x%llx %s (%s)\r\n",
                                 (unsigned long long)idx, (unsigned long long)base,
                                 ipath[0] ? ipath : "?", iname[0] ? iname : "?");
        }
        ++idx;
    }
}

void dumpSingleIps(const char *path) {
    vfs_context_t ctx = vfs_context_kernel();
    vnode_t vp = NULLVP;
    int err = vnode_open(path, FREAD, 0, 0, &vp, ctx);
    if (err || !vp) {
        sm8845_usbcon_printf("\r\n[ips] open %s failed (%d)\r\n", path, err);
        return;
    }

    constexpr size_t kCap = 131072; // 128 KiB to cover frames + usedImages
    char *buf = static_cast<char *>(IOMallocData(kCap));
    if (!buf) {
        vnode_close(vp, FREAD, ctx);
        return;
    }
    int resid = static_cast<int>(kCap);
    err = vn_rdwr(UIO_READ, vp, buf, static_cast<int>(kCap), 0, UIO_SYSSPACE, 0,
                  vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
    vnode_close(vp, FREAD, ctx);

    const size_t len = (err == 0 && resid >= 0 && resid <= static_cast<int>(kCap))
                           ? (kCap - static_cast<size_t>(resid))
                           : 0;
    sm8845_usbcon_printf("\r\n[ips] === %s (%zu B, err=%d) ===\r\n", path, len, err);
    if (len > 0) {
        const char *end = buf + len;
        dumpLines("HEADER", buf, end, 4);
        dumpLines("EXCEPTION", findSub(buf, len, "\"exception\""), end, 4);
        dumpLines("TERMINATION", findSub(buf, len, "\"termination\""), end, 4);
        dumpLines("VMREGION", findSub(buf, len, "\"vmregioninfo\""), end, 2);
        dumpCrashFramesAndImages(buf, len);
    }
    IOFreeData(buf, kCap);
}

// ---- `ws` live process inspection & WindowServer recovery ----

struct WsProcEntry {
    int pid;
    int ppid;
};

struct WsListCtx {
    uint32_t total;
    uint32_t count;
    WsProcEntry *entries;
    uint32_t cap;
};

bool isInterestingProc(const char *name) {
    return hasPrefix(name, "WindowServer") || hasPrefix(name, "loginwindow") ||
           hasPrefix(name, "Safari") || hasPrefix(name, "com.apple.WebKit") ||
           hasPrefix(name, "ControlCenter") || hasPrefix(name, "SystemUIServer") ||
           hasPrefix(name, "Dock") || hasPrefix(name, "sshd") ||
           hasPrefix(name, "ReportCrash") || hasPrefix(name, "Wallpaper");
}

// NEVER call proc_name() inside proc_iterate() (proc_name acquires proc_list_lock -> self-deadlock!).
int wsProcIterCb(proc_t p, void *arg) {
    auto *ctx = static_cast<WsListCtx *>(arg);
    ctx->total++;
    if (ctx->count < ctx->cap) {
        ctx->entries[ctx->count].pid = proc_pid(p);
        ctx->entries[ctx->count].ppid = proc_ppid(p);
        ctx->count++;
    }
    return kProcReturned;
}

int scanDesktopProcs(bool printAll) {
    constexpr uint32_t kCap = 1024u;
    WsProcEntry *arr = static_cast<WsProcEntry *>(IOMallocData(sizeof(WsProcEntry) * kCap));
    if (!arr) return 0;
    WsListCtx ctx = { 0, 0, arr, kCap };
    proc_iterate(kProcAllProcList, wsProcIterCb, &ctx, nullptr, nullptr);

    int wsPid = 0;
    uint32_t shown = 0;
    if (printAll) {
        sm8845_usbcon_printf("\r\n[ws] === Live Desktop Processes ===\r\n");
    }
    for (uint32_t i = 0; i < ctx.count; ++i) {
        char name[48] = {};
        proc_name(arr[i].pid, name, sizeof(name));
        if (strcmp(name, "WindowServer") == 0) {
            wsPid = arr[i].pid;
        }
        if (printAll && isInterestingProc(name) && shown < 32u) {
            sm8845_usbcon_printf("[ws]   pid=%-5d ppid=%-5d %s\r\n", arr[i].pid, arr[i].ppid, name);
            shown++;
        }
    }
    if (printAll) {
        sm8845_usbcon_printf("[ws] total_procs=%u shown=%u WindowServer_pid=%d\r\n",
                             ctx.total, shown, wsPid);
    }
    IOFreeData(arr, sizeof(WsProcEntry) * kCap);
    return wsPid;
}

void runWsStatus() {
    (void)scanDesktopProcs(true);
}

void runWsKill(int targetPid) {
    if (targetPid == 0) {
        targetPid = scanDesktopProcs(false);
    }
    if (targetPid <= 1) {
        sm8845_usbcon_printf("\r\n[ws] kill aborted: no valid target pid (%d)\r\n", targetPid);
        return;
    }
    proc_t p = proc_find(targetPid);
    if (!p) {
        sm8845_usbcon_printf("\r\n[ws] pid %d not found\r\n", targetPid);
        return;
    }
    char name[48] = {};
    proc_name(targetPid, name, sizeof(name));
    psignal(p, SIGKILL);
    proc_rele(p);
    sm8845_usbcon_printf("\r\n[ws] sent SIGKILL to pid=%d (%s); launchd will respawn WindowServer\r\n",
                         targetPid, name);
}

// ---- Async worker state ----

enum WorkMode : uint32_t {
    kWorkIpsDump = 1,
    kWorkIpsLs   = 2,
    kWorkWsList  = 3,
    kWorkWsKill  = 4,
};

volatile uint32_t gBusy = 0;
volatile uint32_t gMode = 0;
volatile int gKillPid = 0;
char gPrefix[64] = {};
volatile int64_t gLastAutoIpsMtime = 0;
volatile uint32_t gForceAutoIps = 1u;

void diagWorkerThread(void *, wait_result_t) {
    const uint32_t mode = __atomic_load_n(&gMode, __ATOMIC_ACQUIRE);
    const uint32_t forceDump = __atomic_load_n(&gForceAutoIps, __ATOMIC_ACQUIRE);
    static const char *const kDirs[] = {
        "/Library/Logs/DiagnosticReports",
        "/private/var/root/Library/Logs/DiagnosticReports",
        "/Library/Logs/DiagnosticReports/Retired",
    };

    if (mode == kWorkIpsLs) {
        IpsEntry *arr = static_cast<IpsEntry *>(IOMallocData(sizeof(IpsEntry) * kMaxEntries));
        if (arr) {
            unsigned cnt = 0;
            for (unsigned i = 0; i < 3u; ++i) {
                collectIpsFromDir(kDirs[i], gPrefix[0] ? gPrefix : "*", arr, cnt);
            }
            sm8845_usbcon_printf("\r\n[ips] === DiagnosticReports (%u newest by mtime) ===\r\n", cnt);
            for (unsigned i = 0; i < cnt; ++i) {
                sm8845_usbcon_printf("[ips]   [%02u] mtime=%lld  %7llu B  %s\r\n",
                                     i, (long long)arr[i].mtime, (unsigned long long)arr[i].size, arr[i].name);
            }
            IOFreeData(arr, sizeof(IpsEntry) * kMaxEntries);
        }
    } else if (mode == kWorkIpsDump) {
        IpsEntry *arr = static_cast<IpsEntry *>(IOMallocData(sizeof(IpsEntry) * kMaxEntries));
        if (arr) {
            unsigned cnt = 0;
            const unsigned dirCount = forceDump ? 3u : 2u; // Auto-poll skips /Retired to prevent 10s jitter spam
            for (unsigned i = 0; i < dirCount; ++i) {
                collectIpsFromDir(kDirs[i], gPrefix, arr, cnt);
            }
            if (cnt > 0) {
                if (forceDump) {
                    dumpSingleIps(arr[0].path);
                } else if (arr[0].mtime > gLastAutoIpsMtime) {
                    const int64_t prev = gLastAutoIpsMtime;
                    gLastAutoIpsMtime = arr[0].mtime;
                    if (prev != 0) dumpSingleIps(arr[0].path); // Only dump newly created crashes since boot!
                }
            } else if (forceDump) {
                sm8845_usbcon_printf("\r\n[ips] no matching .ips reports found (filter='%s')\r\n",
                                     gPrefix[0] ? gPrefix : "WS/loginwindow/Safari/WebKit");
            }
            IOFreeData(arr, sizeof(IpsEntry) * kMaxEntries);
        }
    } else if (mode == kWorkWsList) {
        runWsStatus();
    } else if (mode == kWorkWsKill) {
        runWsKill(__atomic_load_n(&gKillPid, __ATOMIC_ACQUIRE));
    }

    __atomic_store_n(&gBusy, 0u, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}

void launchDiag(uint32_t mode, const char *prefix, int killPid, uint32_t forceDump = 1u) {
    if (__atomic_exchange_n(&gBusy, 1u, __ATOMIC_ACQ_REL) != 0) {
        if (forceDump) sm8845_usbcon_printf("\r\n[diag] worker busy\r\n");
        return;
    }
    __atomic_store_n(&gForceAutoIps, forceDump, __ATOMIC_RELEASE);
    strlcpy(gPrefix, prefix ? prefix : "", sizeof(gPrefix));
    __atomic_store_n(&gKillPid, killPid, __ATOMIC_RELEASE);
    __atomic_store_n(&gMode, mode, __ATOMIC_RELEASE);
    thread_t th = nullptr;
    if (kernel_thread_start(diagWorkerThread, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    } else {
        __atomic_store_n(&gBusy, 0u, __ATOMIC_RELEASE);
    }
}

int parseIntSimple(const char *s) {
    while (*s == ' ') ++s;
    int v = 0;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (*s - '0');
        ++s;
    }
    return v;
}

int opd2515IpsUsbconCmd(const char *line) {
    if (strcmp(line, "ips") == 0) {
        launchDiag(kWorkIpsDump, "", 0);
        return 1;
    }
    if (strncmp(line, "ips ", 4) == 0) {
        const char *arg = line + 4;
        while (*arg == ' ') ++arg;
        if (strcmp(arg, "help") == 0) {
            sm8845_usbcon_printf(
                "\r\n[ips] commands:\r\n"
                "  ips                  - dump newest WS/loginwindow/Safari/WebKit .ips + stack frames\r\n"
                "  ips ls [prefix]      - list up to 24 newest .ips reports sorted by mtime\r\n"
                "  ips frames [prefix]  - dump newest .ips matching prefix (e.g. 'ips frames WindowServer')\r\n");
            return 1;
        }
        if (strcmp(arg, "ls") == 0) {
            launchDiag(kWorkIpsLs, "*", 0);
            return 1;
        }
        if (strncmp(arg, "ls ", 3) == 0) {
            const char *p = arg + 3;
            while (*p == ' ') ++p;
            launchDiag(kWorkIpsLs, p, 0);
            return 1;
        }
        if (strcmp(arg, "frames") == 0) {
            launchDiag(kWorkIpsDump, "", 0);
            return 1;
        }
        if (strncmp(arg, "frames ", 7) == 0) {
            const char *p = arg + 7;
            while (*p == ' ') ++p;
            launchDiag(kWorkIpsDump, p, 0);
            return 1;
        }
        launchDiag(kWorkIpsDump, arg, 0);
        return 1;
    }
    if (strcmp(line, "ws") == 0 || strcmp(line, "ws status") == 0) {
        launchDiag(kWorkWsList, "", 0);
        return 1;
    }
    if (strncmp(line, "ws ", 3) == 0) {
        const char *arg = line + 3;
        while (*arg == ' ') ++arg;
        if (strcmp(arg, "help") == 0) {
            sm8845_usbcon_printf(
                "\r\n[ws] commands:\r\n"
                "  ws | ws status   - list live WindowServer & desktop process PIDs\r\n"
                "  ws kill [pid]    - send SIGKILL to WindowServer (or given pid) for instant respawn\r\n");
            return 1;
        }
        if (strcmp(arg, "kill") == 0) {
            launchDiag(kWorkWsKill, "", 0);
            return 1;
        }
        if (strncmp(arg, "kill ", 5) == 0) {
            int pid = parseIntSimple(arg + 5);
            launchDiag(kWorkWsKill, "", pid);
            return 1;
        }
        sm8845_usbcon_printf("\r\n[ws] unknown subcommand; try 'ws help'\r\n");
        return 1;
    }
    return 0;
}

}  // namespace

extern "C" void opd2515_crash_dump_init(void) {
    sm8845_usbcon_register_cmd(opd2515IpsUsbconCmd);
}

extern "C" int opd2515_dump_ws_crash(int force) {
    launchDiag(kWorkIpsDump, "", 0, force ? 1u : 0u);
    return 1;
}
