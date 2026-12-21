// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): Dual-Slot Boot Guard & Pre-WindowServer Watchdog.
//
// Works in tandem with UniXNU UEFI BootGuard.c over PMK8550 sdam@7100@0xb8..0xbb:
//   - On normal/RAMDisk/stable boots (pending==0 or cell empty): purely passive RO
//     monitor; never writes SDAM and never triggers a watchdog reboot.
//   - On an armed canary boot (UniXNU.efi set pending=1 for macos-next):
//       1) Polls live processes every 2s for `WindowServer` (deadlock-free
//          proc_iterate -> proc_name).
//       2) Once WindowServer stays alive for 3 consecutive polls (6s), confirms
//          healthy (clears pending=0, fail_count=0 in sdam@71b8) and exits.
//       3) If WindowServer does not stabilize within boot-guard-timeout (default
//          120s, clamped 30..600s; 0 disables active reboot), triggers clean
//          sm8845_usbcon_psci_reset() so UniXNU.efi increments fail_count and
//          automatically falls back to `macos-stable` after max_failures.
//   - Exposes serial `bootguard [status|confirm|reset|arm next [fails]]` and
//     sysctls `kern.opd2515.boot_guard` (RO string) & `kern.opd2515.boot_guard_confirm` (RW).

#include "Opd2515BootGuardProto.h"

#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/proc.h>
#include <stdint.h>
#include <string.h>

extern "C" {
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
void sm8845_usbcon_register_cmd(int (*fn)(const char *line));
void sm8845_usbcon_psci_reset(void);
int  opd2515_sdam71_read_u32(uint8_t off, uint32_t *outVal, uint8_t *outSizeByte, uint8_t *outWrOk);
int  opd2515_sdam71_write_u32_bg(uint32_t newVal, uint32_t *outReadback);

typedef int (*opd_bg_proc_iter_fn)(proc_t, void *);
extern int proc_iterate(unsigned int flags, opd_bg_proc_iter_fn callout, void *arg,
                        opd_bg_proc_iter_fn filterfn, void *filterarg);
extern int proc_pid(proc_t p);
extern void proc_name(int pid, char *buf, int size);
}

using namespace opd2515_bootguard;

namespace {

constexpr unsigned int kProcAllProcList = 0x1u;
constexpr int kProcReturned = 0;

struct BgDriverState {
    bool             started;
    bool             sdamOk;
    uint8_t          sdamSize;
    uint8_t          sdamWrOk;
    uint32_t         initialRaw;
    uint32_t         lastRaw;
    int              wsPid;
    uint32_t         confirmUptimeS;
    BgWatchdogState  wdog;
    volatile uint32_t busy;
    volatile uint32_t cmdReq;
    volatile uint32_t cmdArg;
};

static BgDriverState gBg = {};
static char gBgCmdStatusBuf[256] = {};

struct BgProcList {
    int     *pids;
    uint32_t count;
    uint32_t cap;
};

int bgProcIterCb(proc_t p, void *arg) {
    auto *ctx = static_cast<BgProcList *>(arg);
    if (ctx->count < ctx->cap) {
        ctx->pids[ctx->count++] = proc_pid(p);
    }
    return kProcReturned;
}

__attribute__((noinline))
int findWindowServerPid() {
    constexpr uint32_t kCap = 1024u;
    int *pids = static_cast<int *>(IOMallocData(sizeof(int) * kCap));
    if (!pids) return 0;
    BgProcList ctx = { pids, 0u, kCap };
    proc_iterate(kProcAllProcList, bgProcIterCb, &ctx, nullptr, nullptr);
    int found = 0;
    for (uint32_t i = 0u; i < ctx.count; ++i) {
        char name[32] = {};
        proc_name(pids[i], name, sizeof(name));
        if (strcmp(name, "WindowServer") == 0) {
            found = pids[i];
            break;
        }
    }
    IOFreeData(pids, sizeof(int) * kCap);
    return found;
}

uint32_t uptimeSeconds() {
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return static_cast<uint32_t>(ns / 1000000000ULL);
}

const char *cellStateName(BgCellState st) {
    switch (st) {
    case kBgCellEmpty: return "empty";
    case kBgCellValid: return "valid";
    default:           return "foreign";
    }
}

const char *slotName(uint8_t slot) {
    switch (slot) {
    case kBgSlotStable: return "stable";
    case kBgSlotNext:   return "next";
    default:            return "none";
    }
}

__attribute__((noinline))
void refreshSdamSnapshot() {
    uint32_t raw = 0u;
    uint8_t sz = 0u, wrOk = 0u;
    int rc = opd2515_sdam71_read_u32(kSdamBgOffCell, &raw, &sz, &wrOk);
    gBg.sdamSize = sz;
    gBg.sdamWrOk = wrOk;
    if (rc == 0) {
        gBg.sdamOk = true;
        gBg.lastRaw = raw;
    } else {
        gBg.sdamOk = false;
    }
}

__attribute__((noinline))
int doConfirmHealthy(const char *why) {
    refreshSdamSnapshot();
    if (!gBg.sdamOk) return -1;
    uint32_t newRaw = 0u;
    if (!bgComputeConfirmHealthy(gBg.lastRaw, &newRaw)) {
        gBg.wdog.confirmed = true;
        return 0;
    }
    uint32_t rb = 0u;
    int rc = opd2515_sdam71_write_u32_bg(newRaw, &rb);
    if (rc == 0) {
        gBg.lastRaw = rb;
        gBg.wdog.confirmed = true;
        gBg.wdog.armed = false;
        gBg.confirmUptimeS = uptimeSeconds();
        sm8845_usbcon_printf("\r\n[boot-guard] confirmed healthy (%s, ws_pid=%d, up=%us): sdam@71b8 -> 0x%08x\r\n",
                             why, gBg.wsPid, gBg.confirmUptimeS, rb);
    } else {
        sm8845_usbcon_printf("\r\n[boot-guard] confirm write FAILED rc=%d (new=0x%08x rb=0x%08x)\r\n",
                             rc, newRaw, rb);
    }
    return rc;
}

__attribute__((noinline))
int doResetCell() {
    refreshSdamSnapshot();
    if (!gBg.sdamOk) return -1;
    if (bgClassify(gBg.lastRaw) == kBgCellForeign) {
        sm8845_usbcon_printf("\r\n[boot-guard] REFUSED reset: sdam@71b8=0x%08x is foreign!\r\n", gBg.lastRaw);
        return -2;
    }
    uint32_t rb = 0u;
    int rc = opd2515_sdam71_write_u32_bg(0u, &rb);
    if (rc == 0) {
        gBg.lastRaw = rb;
        gBg.wdog.armed = false;
        gBg.wdog.confirmed = false;
        sm8845_usbcon_printf("\r\n[boot-guard] sdam@71b8 cleared -> 0x%08x\r\n", rb);
    } else {
        sm8845_usbcon_printf("\r\n[boot-guard] reset write FAILED rc=%d\r\n", rc);
    }
    return rc;
}

__attribute__((noinline))
int doArmNext(uint32_t fails) {
    refreshSdamSnapshot();
    if (!gBg.sdamOk) return -1;
    if (bgClassify(gBg.lastRaw) == kBgCellForeign) {
        sm8845_usbcon_printf("\r\n[boot-guard] REFUSED arm: sdam@71b8=0x%08x is foreign!\r\n", gBg.lastRaw);
        return -2;
    }
    BgRecord rec = {
        kBgSlotNext,
        true,
        false,
        static_cast<uint8_t>((fails <= kBgMaxFailCap) ? fails : kBgMaxFailCap),
    };
    uint32_t packed = bgPack(rec), rb = 0u;
    int rc = opd2515_sdam71_write_u32_bg(packed, &rb);
    if (rc == 0) {
        gBg.lastRaw = rb;
        sm8845_usbcon_printf("\r\n[boot-guard] armed next pending=1 fails=%u -> sdam@71b8=0x%08x\r\n",
                             rec.failCount, rb);
    } else {
        sm8845_usbcon_printf("\r\n[boot-guard] arm write FAILED rc=%d\r\n", rc);
    }
    return rc;
}

__attribute__((noinline))
void formatStatus(char *buf, size_t cap) {
    const BgCellState st = bgClassify(gBg.lastRaw);
    BgRecord rec = {};
    const bool valid = bgUnpack(gBg.lastRaw, &rec);
    snprintf(buf, cap,
             "sdam=%u sz=0x%02x wr=%u state=%s slot=%s pending=%u fails=%u tripped=%u wdog=%u timeout=%u ws_pid=%d confirmed=%u raw=0x%08x",
             gBg.sdamOk ? 1u : 0u, gBg.sdamSize, gBg.sdamWrOk,
             cellStateName(st),
             valid ? slotName(rec.slot) : "none",
             valid && rec.pending ? 1u : 0u,
             valid ? rec.failCount : 0u,
             valid && rec.fallbackTripped ? 1u : 0u,
             gBg.wdog.armed ? 1u : 0u,
             gBg.wdog.timeoutSec,
             gBg.wsPid,
             gBg.wdog.confirmed ? 1u : 0u,
             gBg.lastRaw);
}

enum BgCmdCode : uint32_t {
    kCmdStatus  = 1u,
    kCmdConfirm = 2u,
    kCmdReset   = 3u,
    kCmdArmNext = 4u,
};

void bgCmdWorker(void *, wait_result_t) {
    const uint32_t req = __atomic_load_n(&gBg.cmdReq, __ATOMIC_ACQUIRE);
    const uint32_t arg = __atomic_load_n(&gBg.cmdArg, __ATOMIC_ACQUIRE);
    if (req == kCmdStatus) {
        refreshSdamSnapshot();
        int pid = findWindowServerPid();
        if (pid > 1) gBg.wsPid = pid;
        formatStatus(gBgCmdStatusBuf, sizeof(gBgCmdStatusBuf));
        sm8845_usbcon_printf("\r\n[boot-guard] %s\r\n", gBgCmdStatusBuf);
    } else if (req == kCmdConfirm) {
        (void)doConfirmHealthy("serial");
    } else if (req == kCmdReset) {
        (void)doResetCell();
    } else if (req == kCmdArmNext) {
        (void)doArmNext(arg);
    }
    __atomic_store_n(&gBg.busy, 0u, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}

void launchBgCmd(uint32_t req, uint32_t arg) {
    if (__atomic_exchange_n(&gBg.busy, 1u, __ATOMIC_ACQ_REL) != 0u) {
        sm8845_usbcon_printf("\r\n[boot-guard] worker busy\r\n");
        return;
    }
    __atomic_store_n(&gBg.cmdReq, req, __ATOMIC_RELEASE);
    __atomic_store_n(&gBg.cmdArg, arg, __ATOMIC_RELEASE);
    thread_t th = nullptr;
    if (kernel_thread_start(bgCmdWorker, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    } else {
        __atomic_store_n(&gBg.busy, 0u, __ATOMIC_RELEASE);
    }
}

void bgMonitorThread(void *, wait_result_t) {
    // Allow early boot & launchd to settle before first SPMI/proc poll.
    IOSleep(8000);

    uint32_t timeoutSec = kBgDefaultTimeoutS;
    (void)PE_parse_boot_argn("boot-guard-timeout", &timeoutSec, sizeof(timeoutSec));

    refreshSdamSnapshot();
    gBg.initialRaw = gBg.lastRaw;
    bgWatchdogInit(gBg.wdog, gBg.sdamOk ? gBg.lastRaw : 0u, timeoutSec);

    if (gBg.wdog.armed) {
        BgRecord rec = {};
        (void)bgUnpack(gBg.lastRaw, &rec);
        sm8845_usbcon_printf(
            "\r\n[boot-guard] ARMED: slot=%s fails=%u timeout=%us (waiting for WindowServer...)\r\n",
            slotName(rec.slot), rec.failCount, gBg.wdog.timeoutSec);
    }

    // If not armed, observe for at most 90s to record ws_pid then exit cleanly.
    const uint32_t maxPassiveWaitS = 90u;
    for (;;) {
        const uint32_t up = uptimeSeconds();
        const int pid = findWindowServerPid();
        if (pid > 1) gBg.wsPid = pid;

        const BgWatchdogAction act = bgWatchdogStep(gBg.wdog, pid > 1, up);
        if (act == kBgWdogConfirm) {
            (void)doConfirmHealthy("WindowServer-alive");
            break;
        }
        if (act == kBgWdogDone) {
            break;
        }
        if (act == kBgWdogReboot) {
            sm8845_usbcon_printf(
                "\r\n[boot-guard] WATCHDOG TIMEOUT (%us >= %us) before WindowServer healthy (raw=0x%08x) -> PSCI reset!\r\n",
                up, gBg.wdog.timeoutSec, gBg.lastRaw);
            IOSleep(150);
            sm8845_usbcon_psci_reset();
            break;
        }
        if (!gBg.wdog.armed && up >= maxPassiveWaitS) {
            break;
        }
        IOSleep(2000);
    }

    thread_terminate(current_thread());
}

int opd2515BootGuardUsbconCmd(const char *line) {
    if (strncmp(line, "bootguard", 9) != 0 || (line[9] != '\0' && line[9] != ' ')) return 0;
    const char *arg = line + 9;
    while (*arg == ' ') ++arg;
    if (*arg == '\0' || strcmp(arg, "status") == 0) {
        launchBgCmd(kCmdStatus, 0u);
        return 1;
    }
    if (strcmp(arg, "confirm") == 0) {
        launchBgCmd(kCmdConfirm, 0u);
        return 1;
    }
    if (strcmp(arg, "reset") == 0) {
        launchBgCmd(kCmdReset, 0u);
        return 1;
    }
    if (strncmp(arg, "arm next", 8) == 0 && (arg[8] == '\0' || arg[8] == ' ')) {
        uint32_t fails = 0u;
        const char *p = arg + 8;
        while (*p == ' ') ++p;
        while (*p >= '0' && *p <= '9') {
            fails = fails * 10u + static_cast<uint32_t>(*p - '0');
            ++p;
        }
        launchBgCmd(kCmdArmNext, fails);
        return 1;
    }
    sm8845_usbcon_printf(
        "\r\n[boot-guard] commands: bootguard [status | confirm | reset | arm next [fails]]\r\n");
    return 1;
}

} // namespace

extern "C" void opd2515_boot_guard_format_status(char *buf, size_t cap) {
    if (!buf || cap == 0u) return;
    formatStatus(buf, cap);
}

extern "C" const char *opd2515_boot_guard_slot_name(void) {
    BgRecord rec = {};
    return bgUnpack(gBg.lastRaw, &rec) ? slotName(rec.slot) : "unknown";
}

extern "C" int opd2515_boot_guard_is_confirmed(void) {
    return gBg.wdog.confirmed ? 1 : 0;
}

extern "C" int opd2515_boot_guard_ctl(int op) {
    if (op == 1) return doConfirmHealthy("sysctl");
    if (op == 2) return doResetCell();
    return -22; // EINVAL
}

extern "C" void opd2515_boot_guard_init(void) {
    if (gBg.started) return;
    gBg.started = true;
    sm8845_usbcon_register_cmd(opd2515BootGuardUsbconCmd);
    thread_t th = nullptr;
    if (kernel_thread_start(bgMonitorThread, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    }
}
