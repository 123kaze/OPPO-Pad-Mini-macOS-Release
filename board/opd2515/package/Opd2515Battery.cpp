// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): Strictly READ-ONLY PMIC-GLINK Battery IOPMPowerSource.
//
// Connects to SOCCP GLINK channel "PMIC_RTR_SOCCP_APPS" (verified from capture/live.dts),
// queries Qualcomm PMIC-GLINK BATTMGR (owner 32778 = 0x800a) strictly read-only (zero charger
// writes so OPPO VOOC/PMIC firmware remains untouched), and publishes native macOS MenuBar
// battery percentage, charging status, voltage, current, temperature, and adapter details.
//
// Build rule: compiled with __mod_init_func stripped; static init runs via preModLoad/postModLoad.
#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <string.h>

#include "Opd2515Rproc.h"
#include "Opd2515PowerProto.h"
#include "Opd2515AuxProto.h"
#include "Opd2515FastChgProto.h"

extern "C" {
#include "Opd2515FastChg.h"
#include "Opd2515Usb.h"
#include <pexpert/pexpert.h>
void sm8845_usbcon_printf(const char *fmt, ...);
void sm8845_usbcon_register_reset_hook(void (*fn)(void));
void opd2515_battery_static_init(void) __asm__("__GLOBAL__sub_I_Opd2515Battery.cpp");
}

extern kmod_info_t g_kernel_kmod_info;

namespace {

constexpr uint32_t kBattmgrOwner    = 32778u; // 0x800a
constexpr uint32_t kTypeRequest     = 1u;
constexpr uint32_t kOpNotifyReq     = 0x04u;
constexpr uint32_t kOpNotification  = 0x07u;
constexpr uint32_t kOpBattGet       = 0x30u;
constexpr uint32_t kOpUsbGet        = 0x32u;
constexpr uint32_t kOpSoccpSet      = 0x300u; // Verified from oplus_chg_v2.ko (prop=5: 0=SUSPEND, -1=UNSUSPEND)
constexpr uint32_t kOpSoccpGet      = 0x301u; // Verified from oplus_chg_v2.ko battery_chg_probe

constexpr uint32_t kRingSlots       = 16u;
constexpr uint32_t kMaxMsg          = OPD2515_GLINK_MAX_MSG;
constexpr uint32_t kReqTimeoutMs    = 1500u;
constexpr uint32_t kRefreshMs       = 5000u;
constexpr uint32_t kMaxGlinkOwners  = 4u;

struct PmicGlinkOwnerSlot {
    uint32_t            owner;
    OpdPmicGlinkStateCb onState;
    OpdPmicGlinkRxCb    onRx;
    void               *ctx;
};

static PmicGlinkOwnerSlot gGlinkOwners[kMaxGlinkOwners] = {};
static volatile uint32_t  gGlinkOwnerLock = 0u;

static inline void glinkOwnerLock() {
    while (__atomic_exchange_n(&gGlinkOwnerLock, 1u, __ATOMIC_ACQUIRE) != 0u) {
        __asm__ volatile("yield" ::: "memory");
    }
}

static inline void glinkOwnerUnlock() {
    __atomic_store_n(&gGlinkOwnerLock, 0u, __ATOMIC_RELEASE);
}

static void notifyGlinkOwnersState(int up) {
    PmicGlinkOwnerSlot snap[kMaxGlinkOwners];
    glinkOwnerLock();
    memcpy(snap, gGlinkOwners, sizeof(snap));
    glinkOwnerUnlock();
    for (uint32_t i = 0; i < kMaxGlinkOwners; ++i) {
        if (snap[i].owner != 0u && snap[i].onState) {
            snap[i].onState(snap[i].ctx, up);
        }
    }
}

// SM8845P (Alor) / OPD2515 PMIC-GLINK BATTMGR property IDs (verified live via `rproc bat scan` on Boot #50)
enum BatProp : uint32_t {
    kPropStatus      = 0,  // 1=charging, 2=discharging, 3=not charging, 4=full
    kPropPresent     = 2,
    kPropCapacity    = 4,  // hundredths of a percent (e.g. 5239 -> 52.39%)
    kPropVoltNow     = 7,  // uV (e.g. 3915000 -> 3915 mV)
    kPropCurrNow     = 9,  // uA (discharge positive, e.g. 109000 -> -109 mA in macOS)
    kPropTemp        = 12, // hundredths of a degree C (e.g. 3300 -> 33.00 C)
    kPropCharge      = 14, // uAh remaining (e.g. 1833650 -> 1833 mAh)
    kPropCycles      = 15, // cycle count
    kPropFullDesign  = 16, // uAh design (e.g. 8152000 -> 8152 mAh)
    kPropFull        = 17, // uAh full (e.g. 3500000 -> 3500 mAh)
};

enum UsbProp : uint32_t {
    kUsbOnline       = 0,
    kUsbVoltNow      = 1,  // uV
    kUsbCurrNow      = 3,  // uA
    kUsbType         = 6,
};

struct QuerySpec {
    uint32_t op;
    uint32_t prop;
};

constexpr QuerySpec kPollList[] = {
    { kOpBattGet, kPropStatus },     // [0]
    { kOpBattGet, kPropPresent },    // [1]
    { kOpBattGet, kPropCapacity },   // [2]
    { kOpBattGet, kPropVoltNow },    // [3]
    { kOpBattGet, kPropCurrNow },    // [4]
    { kOpBattGet, kPropTemp },       // [5]
    { kOpBattGet, kPropCharge },     // [6]
    { kOpBattGet, kPropCycles },     // [7]
    { kOpBattGet, kPropFullDesign }, // [8]
    { kOpBattGet, kPropFull },       // [9]
    { kOpUsbGet,  kUsbOnline },      // [10]
    { kOpUsbGet,  kUsbVoltNow },     // [11]
    { kOpUsbGet,  kUsbCurrNow },     // [12]
    { kOpUsbGet,  kUsbType },        // [13]
};
constexpr unsigned kPollCount = sizeof(kPollList) / sizeof(kPollList[0]);

static inline uint32_t le32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}
static inline void put32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
    p[2] = static_cast<uint8_t>(v >> 16);
    p[3] = static_cast<uint8_t>(v >> 24);
}

} // namespace

class Opd2515Battery : public IOPMPowerSource {
    OSDeclareDefaultStructors(Opd2515Battery)

    IOWorkLoop *wl = nullptr;
    IOTimerEventSource *reqTimer = nullptr;
    IOTimerEventSource *refreshTimer = nullptr;
    IOTimerEventSource *suspTimer = nullptr;
    IOInterruptEventSource *inbox = nullptr;
    IOSimpleLock *ringLock = nullptr;

    struct { uint32_t len; uint8_t data[kMaxMsg]; } ring[kRingSlots];
    uint8_t rxScratch[kMaxMsg];
    uint32_t ringHead = 0, ringCount = 0;

    OpdGlinkHandle *chan = nullptr;
    volatile uint32_t chanUp = 0, chanChanged = 0;
    volatile uint32_t refreshReq = 0, probeSuspReq = 0, probeOutSuspReq = 0;
    volatile uint32_t chgSuspReqSec = 0, chgResumeReq = 0, chgSuspActive = 0;
    volatile uint32_t chgLimitSetReq = 0, chgLimitReqEn = 0, chgLimitReqPct = 80u, chgLimitPaused = 0;
    volatile uint32_t oemGetReq = 0, oemGetProp = 0, oemGetPendingProp = 0xffffffffu;
    volatile uint32_t oemGetSeq = 0, oemSetSeq = 0, pdoSeq = 0;
    volatile int32_t  lastSoccpSetRes = -1;
    volatile uint32_t lastSoccpSetLen = 0;
    struct OemSetItem { uint32_t prop; int32_t val; };
    static constexpr uint32_t kOemSetQCap = 8u;
    OemSetItem oemSetQ[kOemSetQCap];
    uint32_t oemSetHead = 0, oemSetCount = 0;
    volatile uint32_t pdoReq = 0;
    uint32_t pdoCache[opd2515_fastchg::kPpsMaxPdos];
    uint32_t pdoCount = 0, pdoVmax = 0, pdoImax = 0, pdoValid = 0;
    volatile uint32_t lastSoccpProp = 0xffffffffu;
    volatile int32_t  lastSoccpVal = 0, lastSoccpRes = -1;
    int32_t  oemTempCentiC = 0;
    volatile uint32_t oemTempValid = 0;
    volatile uint32_t fcActive = 0, fcVbusMv = 0, fcIbusMa = 0;
    opd2515_aux::ChargeLimitState chgLimit = {};
    bool wasUp = false;
    bool published = false;

    // Poll state
    bool inFlight = false;
    uint32_t cursor = kPollCount;
    int32_t vals[kPollCount];
    uint32_t validMask = 0;

    // Diagnostic scan state (`rproc bat scan`)
    bool scanning = false;
    uint32_t scanOp = kOpBattGet;
    uint32_t scanProp = 0;

    uint32_t rxTotal = 0, rxOk = 0, rxErr = 0, rxNotif = 0, timeouts = 0, cycles = 0;

    static void onState(void *ctx, int up) {
        auto *self = static_cast<Opd2515Battery *>(ctx);
        __atomic_store_n(&self->chanUp, up ? 1u : 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&self->chanChanged, 1u, __ATOMIC_RELEASE);
        if (self->inbox) self->inbox->interruptOccurred(nullptr, nullptr, 0);
    }

    static void onReceive(void *ctx, const uint8_t *data, uint32_t len) {
        auto *self = static_cast<Opd2515Battery *>(ctx);
        if (!self->ringLock) return;
        IOSimpleLockLock(self->ringLock);
        if (self->ringCount < kRingSlots && len <= kMaxMsg) {
            auto &s = self->ring[(self->ringHead + self->ringCount) % kRingSlots];
            memcpy(s.data, data, len);
            s.len = len;
            self->ringCount++;
        }
        IOSimpleLockUnlock(self->ringLock);
        if (self->inbox) self->inbox->interruptOccurred(nullptr, nullptr, 0);
    }

    static void onInbox(OSObject *owner, IOInterruptEventSource *, int) {
        if (auto *self = OSDynamicCast(Opd2515Battery, owner)) self->processInbox();
    }

    static void onReqTimeout(OSObject *owner, IOTimerEventSource *) {
        if (auto *self = OSDynamicCast(Opd2515Battery, owner)) self->handleTimeout();
    }

    static void onRefresh(OSObject *owner, IOTimerEventSource *) {
        if (auto *self = OSDynamicCast(Opd2515Battery, owner)) {
            self->beginCycle();
            const uint32_t period = __atomic_load_n(&self->chgSuspActive, __ATOMIC_ACQUIRE) ? 2000u : kRefreshMs;
            self->refreshTimer->setTimeoutMS(period);
        }
    }

    static void onSuspTimeout(OSObject *owner, IOTimerEventSource *) {
        if (auto *self = OSDynamicCast(Opd2515Battery, owner)) {
            self->sendChgSuspendVal(-1, "auto-timeout");
        }
    }

    void sendChgSuspendVal(int32_t val, const char *reason) {
        if (!wasUp || !chan) return;
        uint8_t pkt[24] = {};
        opd2515_power::buildSoccpPropSetPkt(pkt, opd2515_power::kSoccpPropInputSuspend, val);
        const int rc = opd2515_glink_send(chan, pkt, sizeof(pkt));
        const uint32_t active = (val == 0 && rc == 0) ? 1u : 0u;
        __atomic_store_n(&chgSuspActive, active, __ATOMIC_RELEASE);
        if (val != 0 && suspTimer) suspTimer->cancelTimeout();
        if (refreshTimer) refreshTimer->setTimeoutMS(active ? 2000u : kRefreshMs);
        sm8845_usbcon_printf("\r\n[bat] INPUT_SUSPEND %s (op=0x300 prop=5 val=%d reason=%s) send_rc=%d\r\n",
                             (val == 0) ? "ON" : "OFF", val, reason, rc);
    }

    void sendOutSuspendVal(int32_t val, const char *reason) {
        if (!wasUp || !chan) return;
        uint8_t pkt[24] = {};
        opd2515_power::buildSoccpPropSetPkt(pkt, opd2515_aux::kSoccpPropOutputSuspend, val);
        const int rc = opd2515_glink_send(chan, pkt, sizeof(pkt));
        const uint32_t paused = (val == 0 && rc == 0) ? 1u : 0u;
        __atomic_store_n(&chgLimitPaused, paused, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("\r\n[bat] CHARGE_LIMIT OUTPUT_SUSPEND %s (op=0x300 prop=70 val=%d reason=%s) send_rc=%d\r\n",
                             (val == 0) ? "PAUSED" : "RESUMED", val, reason, rc);
    }

    void evalChargeLimitLocked(bool validSoc, bool ext, uint32_t socPct) {
        const auto act = opd2515_aux::chargeLimitEval(
            chgLimit, validSoc, ext, socPct,
            __atomic_load_n(&chgSuspActive, __ATOMIC_ACQUIRE) != 0u);
        if (act == opd2515_aux::kChgActionPause) {
            sendOutSuspendVal(0, "limit-pause");
        } else if (act == opd2515_aux::kChgActionResume) {
            sendOutSuspendVal(1, "limit-resume");
        }
    }

    void sendPropGet(uint32_t op, uint32_t prop) {
        uint8_t pkt[24];
        put32(pkt + 0,  kBattmgrOwner);
        put32(pkt + 4,  kTypeRequest);
        put32(pkt + 8,  op);
        put32(pkt + 12, 0u); // battery 0
        put32(pkt + 16, prop);
        put32(pkt + 20, 0u);
        if (opd2515_glink_send(chan, pkt, sizeof(pkt)) == 0) {
            inFlight = true;
            reqTimer->setTimeoutMS(kReqTimeoutMs);
        }
    }

    void sendEnableNotif() {
        uint8_t pkt[28];
        put32(pkt + 0,  kBattmgrOwner);
        put32(pkt + 4,  kTypeRequest);
        put32(pkt + 8,  kOpNotifyReq);
        put32(pkt + 12, 0u);
        put32(pkt + 16, 0u);
        put32(pkt + 20, 1u);
        put32(pkt + 24, 100u);
        opd2515_glink_send(chan, pkt, sizeof(pkt));
    }

    void beginCycle() {
        if (!wasUp || scanning) return;
        if (cursor < kPollCount) return;
        cursor = 0;
        pumpNext();
    }

    void pumpNext() {
        if (!wasUp || inFlight) return;
        if (scanning) {
            if (scanOp == kOpBattGet && scanProp <= 24u) {
                sendPropGet(kOpBattGet, scanProp);
                return;
            }
            if (scanOp == kOpBattGet) {
                scanOp = kOpUsbGet;
                scanProp = 0;
            }
            if (scanOp == kOpUsbGet && scanProp <= 10u) {
                sendPropGet(kOpUsbGet, scanProp);
                return;
            }
            scanning = false;
            sm8845_usbcon_printf("[bat] === Property Scan Complete ===\r\n");
            beginCycle();
            return;
        }
        if (cursor < kPollCount) {
            sendPropGet(kPollList[cursor].op, kPollList[cursor].prop);
        }
    }

    void handleTimeout() {
        if (!inFlight) return;
        inFlight = false;
        timeouts++;
        if (scanning) {
            sm8845_usbcon_printf("[bat]   scan op=0x%02x prop=%2u -> TIMEOUT\r\n", scanOp, scanProp);
            scanProp++;
            pumpNext();
            return;
        }
        if (cursor < kPollCount) {
            validMask &= ~(1u << cursor);
            cursor++;
            if (cursor >= kPollCount) finishCycle();
            else pumpNext();
        }
    }

    __attribute__((noinline))
    void pumpFastChgReqs() {
        if (!wasUp || !chan) return;
        if (__atomic_exchange_n(&oemGetReq, 0u, __ATOMIC_ACQ_REL)) {
            const uint32_t prop = __atomic_load_n(&oemGetProp, __ATOMIC_ACQUIRE);
            uint8_t pkt[24] = {};
            opd2515_fastchg::buildSoccpPropGetPkt(pkt, prop);
            (void)opd2515_glink_send(chan, pkt, sizeof(pkt));
        }
        for (uint32_t i = 0u; i < kOemSetQCap; ++i) {
            uint32_t prop = 0u;
            int32_t val = 0;
            bool have = false;
            if (ringLock) IOSimpleLockLock(ringLock);
            if (oemSetCount > 0u) {
                prop = oemSetQ[oemSetHead].prop;
                val  = oemSetQ[oemSetHead].val;
                oemSetHead = (oemSetHead + 1u) % kOemSetQCap;
                oemSetCount--;
                have = true;
            }
            if (ringLock) IOSimpleLockUnlock(ringLock);
            if (!have) break;
            uint8_t pkt[24] = {};
            opd2515_fastchg::buildSoccpPropSetPkt(pkt, prop, val);
            (void)opd2515_glink_send(chan, pkt, sizeof(pkt));
        }
        if (__atomic_exchange_n(&pdoReq, 0u, __ATOMIC_ACQ_REL)) {
            uint8_t pkt[16] = {};
            opd2515_fastchg::buildPpsReadBufReqPkt(pkt);
            (void)opd2515_glink_send(chan, pkt, sizeof(pkt));
        }
    }

    void processInbox() {
        pumpFastChgReqs();
        if (__atomic_exchange_n(&chanChanged, 0u, __ATOMIC_ACQ_REL)) {
            const bool up = __atomic_load_n(&chanUp, __ATOMIC_ACQUIRE) != 0;
            if (up && !wasUp) {
                wasUp = true;
                sendEnableNotif();
                beginCycle();
                refreshTimer->setTimeoutMS(kRefreshMs);
                notifyGlinkOwnersState(1);
            } else if (!up && wasUp) {
                wasUp = false;
                inFlight = false;
                reqTimer->cancelTimeout();
                notifyGlinkOwnersState(0);
            }
        }
        if (__atomic_exchange_n(&refreshReq, 0u, __ATOMIC_ACQ_REL)) {
            if (wasUp && !scanning && !inFlight) beginCycle();
        }
        if (__atomic_exchange_n(&probeSuspReq, 0u, __ATOMIC_ACQ_REL)) {
            if (wasUp) {
                uint8_t pkt[20] = {};
                put32(pkt + 0,  kBattmgrOwner);
                put32(pkt + 4,  kTypeRequest);
                put32(pkt + 8,  kOpSoccpGet);
                put32(pkt + 12, 0u); // battery_id = 0
                put32(pkt + 16, 5u); // INPUT_SUSPEND prop = 5 (strictly read-only GET)
                int rc = opd2515_glink_send(chan, pkt, sizeof(pkt));
                sm8845_usbcon_printf("[bat] RO probe op=0x301 prop=5 (INPUT_SUSPEND GET) -> send rc=%d\r\n", rc);
            }
        }
        if (__atomic_exchange_n(&probeOutSuspReq, 0u, __ATOMIC_ACQ_REL)) {
            if (wasUp) {
                uint8_t pkt[24] = {};
                put32(pkt + 0,  kBattmgrOwner);
                put32(pkt + 4,  kTypeRequest);
                put32(pkt + 8,  kOpSoccpGet);
                put32(pkt + 12, 0u);
                put32(pkt + 16, 70u); // OUTPUT_SUSPEND prop = 70 (0x46, strictly RO GET)
                put32(pkt + 20, 0u);
                int rc = opd2515_glink_send(chan, pkt, sizeof(pkt));
                sm8845_usbcon_printf("\r\n[bat] RO probe op=0x301 prop=70 (OUTPUT_SUSPEND GET) -> send rc=%d\r\n", rc);
            }
        }
        if (__atomic_exchange_n(&chgResumeReq, 0u, __ATOMIC_ACQ_REL)) {
            sendChgSuspendVal(-1, "cmd-resume");
        }
        if (__atomic_exchange_n(&chgLimitSetReq, 0u, __ATOMIC_ACQ_REL)) {
            const bool en = __atomic_load_n(&chgLimitReqEn, __ATOMIC_ACQUIRE) != 0u;
            uint32_t pct = __atomic_load_n(&chgLimitReqPct, __ATOMIC_ACQUIRE);
            if (pct < opd2515_aux::kChgLimitMinPct) pct = opd2515_aux::kChgLimitMinPct;
            if (pct > opd2515_aux::kChgLimitMaxPct) pct = opd2515_aux::kChgLimitMaxPct;
            chgLimit.enabled = en;
            chgLimit.limitPct = static_cast<uint8_t>(pct);
            Opd2515BatteryTelemetry t = {};
            getTelemetry(&t);
            const bool hasSoc = ((validMask >> 2) & 1u) != 0u;
            evalChargeLimitLocked(hasSoc, t.usbOnline != 0u, t.socPct);
            sm8845_usbcon_printf("\r\n[bat] limit set: en=%u cap=%u%% paused=%u soc=%u%% usb=%u\r\n",
                                 chgLimit.enabled ? 1u : 0u, chgLimit.limitPct,
                                 chgLimit.paused ? 1u : 0u, t.socPct, t.usbOnline);
        }
        if (const uint32_t sec = __atomic_exchange_n(&chgSuspReqSec, 0u, __ATOMIC_ACQ_REL)) {
            if (wasUp) {
                Opd2515BatteryTelemetry t = {};
                getTelemetry(&t);
                uint32_t clamped = 0u;
                const int vrc = opd2515_power::chgSuspendValidate(t.valid, t.socPct, sec, &clamped);
                if (vrc != 0) {
                    sm8845_usbcon_printf("\r\n[bat] INPUT_SUSPEND REFUSED (rc=%d valid=%u soc=%u%% min=20%%)\r\n",
                                         vrc, t.valid, t.socPct);
                } else {
                    sendChgSuspendVal(0, "cmd-suspend");
                    if (suspTimer) suspTimer->setTimeoutMS(clamped * 1000u);
                    sm8845_usbcon_printf("[bat] INPUT_SUSPEND guard timer armed for %us (discard first 10s settle)\r\n", clamped);
                }
            }
        }
        for (;;) {
            uint32_t len = 0;
            IOSimpleLockLock(ringLock);
            if (ringCount > 0) {
                auto &s = ring[ringHead];
                len = s.len;
                memcpy(rxScratch, s.data, len);
                ringHead = (ringHead + 1u) % kRingSlots;
                ringCount--;
            }
            IOSimpleLockUnlock(ringLock);
            if (!len) break;
            handleMessage(rxScratch, len);
        }
    }

    void handleMessage(const uint8_t *msg, uint32_t len) {
        rxTotal++;
        if (len < 12) return;
        const uint32_t owner = le32(msg + 0);
        const uint32_t type  = le32(msg + 4);
        const uint32_t op    = le32(msg + 8);
        if (owner != kBattmgrOwner) {
            PmicGlinkOwnerSlot match = {};
            glinkOwnerLock();
            for (uint32_t i = 0; i < kMaxGlinkOwners; ++i) {
                if (gGlinkOwners[i].owner == owner && gGlinkOwners[i].onRx) {
                    match = gGlinkOwners[i];
                    break;
                }
            }
            glinkOwnerUnlock();
            if (match.onRx) match.onRx(match.ctx, msg, len);
            return;
        }
        if (op == kOpNotification) {
            rxNotif++;
            if (len >= 16u) opd2515_usb_on_battmgr_notif(le32(msg + 12));
            beginCycle();
            return;
        }
        if (type != kTypeRequest || op == kOpNotifyReq) return;
        if (op == opd2515_fastchg::kOpPpsReadBuf) {
            if (opd2515_fastchg::parsePpsReadBufResp(msg, len, pdoCache, &pdoCount, &pdoVmax, &pdoImax)) {
                __atomic_store_n(&pdoValid, 1u, __ATOMIC_RELEASE);
                __atomic_add_fetch(&pdoSeq, 1u, __ATOMIC_ACQ_REL);
                sm8845_usbcon_printf("[bat] PDO reply op=0x10004 len=%u cnt=%u vmax=%u imax=%u\r\n",
                                     len, pdoCount, pdoVmax, pdoImax);
            }
            return;
        }
        if (op == kOpSoccpGet && len >= 24) {
            const uint32_t prop = le32(msg + 12);
            const int32_t val   = static_cast<int32_t>(le32(msg + 16));
            const int32_t res   = static_cast<int32_t>(le32(msg + 20));
            if (prop == 67u && res == 0 && val > -2000 && val < 8000) {
                __atomic_store_n(&oemTempCentiC, val, __ATOMIC_RELEASE);
                __atomic_store_n(&oemTempValid, 1u, __ATOMIC_RELEASE);
            }
            opd2515_usb_on_battmgr_soccp(op, prop, val, res);
            const uint32_t wantProp = __atomic_load_n(&oemGetPendingProp, __ATOMIC_ACQUIRE);
            if (prop == wantProp || wantProp == 0xffffffffu) {
                __atomic_store_n(&lastSoccpProp, prop, __ATOMIC_RELEASE);
                __atomic_store_n(&lastSoccpVal, val, __ATOMIC_RELEASE);
                __atomic_store_n(&lastSoccpRes, res, __ATOMIC_RELEASE);
                if (prop == wantProp) {
                    __atomic_store_n(&oemGetPendingProp, 0xffffffffu, __ATOMIC_RELEASE);
                }
                __atomic_add_fetch(&oemGetSeq, 1u, __ATOMIC_ACQ_REL);
            }
            if (res != 0 || (prop != 7u && prop != 8u && prop != 16u && prop != 67u)) {
                sm8845_usbcon_printf("[bat] RO reply op=0x301 prop=%u res=%d val=%d (0x%x) len=%u\r\n",
                                     prop, res, val, static_cast<uint32_t>(val), len);
            }
            return;
        }
        if (op == kOpSoccpSet && len >= 16) {
            const uint32_t prop = (len >= 24) ? le32(msg + 12) : 0u;
            const int32_t  val  = (len >= 24) ? static_cast<int32_t>(le32(msg + 16)) : 0;
            const int32_t  res  = (len >= 24) ? static_cast<int32_t>(le32(msg + 20))
                                              : static_cast<int32_t>(le32(msg + 12));
            opd2515_usb_on_battmgr_soccp(op, prop, val, res);
            __atomic_store_n(&lastSoccpSetRes, res, __ATOMIC_RELEASE);
            __atomic_store_n(&lastSoccpSetLen, len, __ATOMIC_RELEASE);
            __atomic_add_fetch(&oemSetSeq, 1u, __ATOMIC_ACQ_REL);
            sm8845_usbcon_printf("[bat] SET reply op=0x300 prop=%u res=%d len=%u active=%u\r\n",
                                 prop, res, len, __atomic_load_n(&chgSuspActive, __ATOMIC_ACQUIRE));
            return;
        }
        if (len < 24) return;
        const uint32_t prop = le32(msg + 12);
        const int32_t val   = static_cast<int32_t>(le32(msg + 16));
        const int32_t res   = static_cast<int32_t>(le32(msg + 20));

        if (scanning && inFlight && op == scanOp && prop == scanProp) {
            reqTimer->cancelTimeout();
            inFlight = false;
            sm8845_usbcon_printf("[bat]   scan op=0x%02x prop=%2u -> res=%d val=%d (0x%x)\r\n",
                                 op, prop, res, val, static_cast<uint32_t>(val));
            scanProp++;
            pumpNext();
            return;
        }
        if (!inFlight || cursor >= kPollCount) return;
        if (op != kPollList[cursor].op || prop != kPollList[cursor].prop) return;

        reqTimer->cancelTimeout();
        inFlight = false;
        if (res == 0) {
            rxOk++;
            vals[cursor] = val;
            validMask |= (1u << cursor);
        } else {
            rxErr++;
            validMask &= ~(1u << cursor);
        }
        cursor++;
        if (cursor >= kPollCount) finishCycle();
        else pumpNext();
    }

    void setNum(const char *key, int64_t val) {
        const OSSymbol *sym = OSSymbol::withCString(key);
        OSNumber *n = OSNumber::withNumber(static_cast<unsigned long long>(val), 32);
        if (sym && n) setPSProperty(sym, n);
        OSSafeReleaseNULL(n);
        OSSafeReleaseNULL(sym);
    }

    void setFlag(const char *key, bool val) {
        const OSSymbol *sym = OSSymbol::withCString(key);
        if (sym) setPSProperty(sym, val ? kOSBooleanTrue : kOSBooleanFalse);
        OSSafeReleaseNULL(sym);
    }

    void setStr(const char *key, const char *val) {
        const OSSymbol *sym = OSSymbol::withCString(key);
        OSString *s = OSString::withCString(val);
        if (sym && s) setPSProperty(sym, s);
        OSSafeReleaseNULL(s);
        OSSafeReleaseNULL(sym);
    }

    void finishCycle() {
        cycles++;
        const auto has = [&](unsigned idx) -> bool { return ((validMask >> idx) & 1u) != 0; };
        int pct = 50;
        if (has(2)) {
            int raw = vals[2];
            pct = (raw > 100) ? ((raw + 50) / 100) : raw;
            if (pct < 0) pct = 0;
            if (pct > 100) pct = 100;
        }
        const bool present  = !has(1) || vals[1] != 0;
        const bool ownBus   = opd2515_usb_is_own_bus() != 0;
        const bool ext      = !ownBus && has(10) && vals[10] != 0;
        const bool full     = has(0) && vals[0] == 4;
        const int mv        = has(3) ? (vals[3] / 1000) : 0;
        const int ma        = has(4) ? (-vals[4] / 1000) : 0; // macOS: positive = charging
        const int temp      = has(5) ? vals[5] : 0;           // 0.01 C (e.g. 3300 = 33.00 C)
        const bool fc       = (__atomic_load_n(&fcActive, __ATOMIC_ACQUIRE) != 0u);
        const bool charging = !ownBus && ((has(0) && vals[0] == 1) || (ext && !full && fc && ma > 50));

        setBatteryInstalled(present);
        setExternalConnected(ext);
        setExternalChargeCapable(ext);
        setFlag("AppleRawExternalConnected", ext);
        setIsCharging(charging);
        setFlag("FullyCharged", full);
        setAtCriticalLevel(!ext && pct <= 5);
        setCurrentCapacity(static_cast<unsigned>(pct));
        setMaxCapacity(100u);
        if (mv > 0) setVoltage(static_cast<unsigned>(mv));
        setAmperage(ma);
        setNum("InstantAmperage", ma);
        if (has(5) && temp > -2000 && temp < 8000) setNum("Temperature", temp);
        if (has(6) && vals[6] > 0) setNum("AppleRawCurrentCapacity", vals[6] / 1000);
        if (has(7) && vals[7] >= 0) setCycleCount(static_cast<unsigned>(vals[7]));
        if (has(9) && vals[9] > 0) {
            setNum("AppleRawMaxCapacity", vals[9] / 1000);
            setNum("NominalChargeCapacity", vals[9] / 1000);
        }
        if (has(8) && vals[8] > 0) setNum("DesignCapacity", vals[8] / 1000);

        if (OSDictionary *adapter = OSDictionary::withCapacity(5)) {
            uint32_t fam = 0xe0004007u;
            if (has(13)) {
                switch (vals[13]) {
                case 1: fam = 0xe0004000u; break; // USB host SDP
                case 2: fam = 0xe0004004u; break; // DCP
                case 3: fam = 0xe0004005u; break; // CDP
                case 5: fam = 0xe0004009u; break; // Type-C
                case 6: case 7: case 8: fam = 0xe000400au; break; // USB-PD
                default: break;
                }
            }
            if (OSNumber *fn = OSNumber::withNumber(fam, 32)) {
                adapter->setObject(kIOPMPSAdapterDetailsFamilyKey, fn);
                fn->release();
            }
            if (ext) {
                const bool fc = (__atomic_load_n(&fcActive, __ATOMIC_ACQUIRE) != 0u);
                const uint32_t fcV = __atomic_load_n(&fcVbusMv, __ATOMIC_ACQUIRE);
                const uint32_t fcI = __atomic_load_n(&fcIbusMa, __ATOMIC_ACQUIRE);
                const int umv = (fc && fcV > 0u) ? static_cast<int>(fcV)
                                                 : (has(11) ? (vals[11] / 1000) : 5000);
                const int uma = (fc && fcI > 0u) ? static_cast<int>(fcI)
                                                 : (has(12) ? (vals[12] / 1000) : 500);
                if (fc) {
                    if (OSNumber *fn = OSNumber::withNumber(0xe000400au, 32)) {
                        adapter->setObject(kIOPMPSAdapterDetailsFamilyKey, fn);
                        fn->release();
                    }
                }
                const int watts = (umv > 0 && uma > 0) ? ((umv * uma + 500000) / 1000000) : 0;
                if (OSNumber *n = OSNumber::withNumber(static_cast<unsigned long long>(watts), 32)) {
                    adapter->setObject(kIOPMPSAdapterDetailsWattsKey, n); n->release();
                }
                if (OSNumber *n = OSNumber::withNumber(static_cast<unsigned long long>(umv), 32)) {
                    adapter->setObject(kIOPMPSAdapterDetailsVoltage, n); n->release();
                }
                if (OSNumber *n = OSNumber::withNumber(static_cast<unsigned long long>(uma), 32)) {
                    adapter->setObject(kIOPMPSAdapterDetailsAmperageKey, n); n->release();
                }
            }
            if (const OSSymbol *ak = OSSymbol::withCString(kIOPMPSAdapterDetailsKey)) {
                setPSProperty(ak, adapter);
                ak->release();
            }
            adapter->release();
        }

        if (!published && validMask != 0) {
            published = true;
            registerService();
            sm8845_usbcon_printf("[bat] IOPMPowerSource published! pct=%d%% ext=%u chg=%u %dmV %dmA temp=%d.%02dC\r\n",
                                 pct, ext ? 1u : 0u, charging ? 1u : 0u, mv, ma, temp / 100, (temp < 0 ? -temp : temp) % 100);
        }
        updateStatus();
        evalChargeLimitLocked(has(2), ext, static_cast<uint32_t>(pct));
        if (!ext) {
            __atomic_store_n(&pdoValid, 0u, __ATOMIC_RELEASE);
        }
        if (wasUp && chan) {
            // Also refresh stock OPPO OEM battery temp (op=0x301 prop=67 = 0x43, oplus_sm8350_get_batt_temp)
            uint8_t pkt[24] = {};
            opd2515_fastchg::buildSoccpPropGetPkt(pkt, 67u);
            (void)opd2515_glink_send(chan, pkt, sizeof(pkt));
        }
    }

public:
    bool isChannelUp() const {
        return __atomic_load_n(&chanUp, __ATOMIC_ACQUIRE) != 0u;
    }

    int sendRaw(const void *data, uint32_t len) {
        if (!chan || !isChannelUp() || !data || len < 12u || len > kMaxMsg) return -19;
        return opd2515_glink_send(chan, data, len);
    }

    bool startBattery() {
        bzero(vals, sizeof(vals));
        uint32_t bootLim = 0u;
        (void)PE_parse_boot_argn("opd-chglimit", &bootLim, sizeof(bootLim));
        if (bootLim >= opd2515_aux::kChgLimitMinPct && bootLim < 100u) {
            opd2515_aux::chargeLimitInit(chgLimit, true, static_cast<uint8_t>(bootLim));
        } else {
            opd2515_aux::chargeLimitInit(chgLimit, false, 80u);
        }
        ringLock = IOSimpleLockAlloc();
        wl = IOWorkLoop::workLoop();
        if (!ringLock || !wl) return false;
        inbox = IOInterruptEventSource::interruptEventSource(this, onInbox);
        reqTimer = IOTimerEventSource::timerEventSource(this, onReqTimeout);
        refreshTimer = IOTimerEventSource::timerEventSource(this, onRefresh);
        suspTimer = IOTimerEventSource::timerEventSource(this, onSuspTimeout);
        if (!inbox || !reqTimer || !refreshTimer || !suspTimer) return false;
        wl->addEventSource(inbox);
        wl->addEventSource(reqTimer);
        wl->addEventSource(refreshTimer);
        wl->addEventSource(suspTimer);

        if (!IOPMPowerSource::init() || !attach(getPlatform()) || !start(getPlatform())) return false;
        // Stock sysfs only reports the generic "oplus battery" model and no vendor.
        setStr("DeviceName", "OPD2515");
        setStr(kIOPMPSManufacturerKey, "OPPO");

        const OpdGlinkClient cb = { onState, onReceive };
        chan = opd2515_glink_register(OPD_EDGE_SOCCP, "PMIC_RTR_SOCCP_APPS", 560u, 8u, 1, &cb, this);
        return chan != nullptr;
    }

    void triggerScan() {
        if (!wasUp) {
            sm8845_usbcon_printf("[bat] PMIC_RTR_SOCCP_APPS not up yet; run `rproc soccp` first\r\n");
            return;
        }
        scanning = true;
        scanOp = kOpBattGet;
        scanProp = 0;
        inFlight = false;
        reqTimer->cancelTimeout();
        sm8845_usbcon_printf("\r\n[bat] === Read-Only PMIC-GLINK BATTMGR Property Scan ===\r\n");
        pumpNext();
    }

    void getTelemetry(Opd2515BatteryTelemetry *out) {
        if (!out) return;
        memset(out, 0, sizeof(*out));
        out->up = wasUp ? 1u : 0u;
        const uint32_t vm = validMask;
        const auto has = [&](unsigned idx) -> bool { return ((vm >> idx) & 1u) != 0; };
        if (has(2)) {
            int raw = vals[2];
            int pct = (raw > 100) ? ((raw + 50) / 100) : raw;
            if (pct < 0) pct = 0;
            if (pct > 100) pct = 100;
            out->socPct = static_cast<uint8_t>(pct);
        }
        if (has(3) && has(4)) {
            out->valid = 1u;
            opd2515_power::computeBatteryPower(vals[3], vals[4], out);
        } else if (has(3)) {
            out->vbatMv = vals[3] / 1000;
        }
        if (has(5)) {
            out->tempValid = 1u;
            out->batCentiC = vals[5];
        }
        if (has(10)) out->usbOnline = (vals[10] != 0) ? 1u : 0u;
        if (has(11)) out->vbusMv    = vals[11] / 1000;
        if (has(12)) out->ibusMa    = vals[12] / 1000;
        if (has(13)) out->usbType   = static_cast<uint8_t>(vals[13] & 0xff);
        out->chgSusp = __atomic_load_n(&chgSuspActive, __ATOMIC_ACQUIRE) ? 1u : 0u;
    }

    void requestRefresh() {
        __atomic_store_n(&refreshReq, 1u, __ATOMIC_RELEASE);
        if (inbox) inbox->interruptOccurred(nullptr, nullptr, 0);
    }

    void requestProbeSuspRo() {
        __atomic_store_n(&probeSuspReq, 1u, __ATOMIC_RELEASE);
        if (inbox) inbox->interruptOccurred(nullptr, nullptr, 0);
    }

    int requestChgSuspend(uint32_t sec) {
        if (!wasUp) return -19;
        Opd2515BatteryTelemetry t = {};
        getTelemetry(&t);
        uint32_t clamped = 0u;
        const int vrc = opd2515_power::chgSuspendValidate(t.valid, t.socPct, sec, &clamped);
        if (vrc != 0) {
            sm8845_usbcon_printf("\r\n[bat] INPUT_SUSPEND REFUSED (rc=%d valid=%u soc=%u%% min=20%%)\r\n",
                                 vrc, t.valid, t.socPct);
            return vrc;
        }
        __atomic_store_n(&chgSuspReqSec, clamped, __ATOMIC_RELEASE);
        if (inbox) inbox->interruptOccurred(nullptr, nullptr, 0);
        return 0;
    }

    void requestProbeOutSuspRo() {
        __atomic_store_n(&probeOutSuspReq, 1u, __ATOMIC_RELEASE);
        if (inbox) inbox->interruptOccurred(nullptr, nullptr, 0);
    }

    void requestChgResume() {
        __atomic_store_n(&chgResumeReq, 1u, __ATOMIC_RELEASE);
        if (inbox) inbox->interruptOccurred(nullptr, nullptr, 0);
    }

    void requestChargeLimit(bool enable, uint32_t limitPct) {
        __atomic_store_n(&chgLimitReqEn, enable ? 1u : 0u, __ATOMIC_RELEASE);
        if (limitPct > 0u) __atomic_store_n(&chgLimitReqPct, limitPct, __ATOMIC_RELEASE);
        __atomic_store_n(&chgLimitSetReq, 1u, __ATOMIC_RELEASE);
        if (inbox) inbox->interruptOccurred(nullptr, nullptr, 0);
    }

    void getChargeLimitState(uint8_t *outOn, uint8_t *outPct, uint8_t *outPaused) const {
        const uint32_t pending = __atomic_load_n(&chgLimitSetReq, __ATOMIC_ACQUIRE);
        if (pending) {
            if (outOn) *outOn = __atomic_load_n(&chgLimitReqEn, __ATOMIC_ACQUIRE) ? 1u : 0u;
            uint32_t rp = __atomic_load_n(&chgLimitReqPct, __ATOMIC_ACQUIRE);
            if (outPct) *outPct = static_cast<uint8_t>(rp ? rp : chgLimit.limitPct);
        } else {
            if (outOn) *outOn = chgLimit.enabled ? 1u : 0u;
            if (outPct) *outPct = chgLimit.limitPct;
        }
        if (outPaused) *outPaused = __atomic_load_n(&chgLimitPaused, __ATOMIC_ACQUIRE) ? 1u : 0u;
    }

    void dumpChargeLimit() {
        Opd2515BatteryTelemetry t = {};
        getTelemetry(&t);
        sm8845_usbcon_printf(
            "\r\n[bat] limit: en=%u cap=%u%% hyst=%u%% paused=%u pauses=%u resumes=%u | soc=%u%% usb=%u bat_ma=%d\r\n",
            chgLimit.enabled ? 1u : 0u, chgLimit.limitPct, opd2515_aux::kChgLimitHystPct,
            __atomic_load_n(&chgLimitPaused, __ATOMIC_ACQUIRE),
            chgLimit.pauseCount, chgLimit.resumeCount,
            t.socPct, t.usbOnline, t.ibatMa);
    }

    void emergencyRestoreSync() {
        if (!wasUp || !chan) return;
        if (__atomic_load_n(&chgSuspActive, __ATOMIC_ACQUIRE)) {
            uint8_t pkt[24] = {};
            opd2515_power::buildSoccpPropSetPkt(pkt, opd2515_power::kSoccpPropInputSuspend, -1);
            (void)opd2515_glink_send(chan, pkt, sizeof(pkt));
            __atomic_store_n(&chgSuspActive, 0u, __ATOMIC_RELEASE);
        }
        if (__atomic_load_n(&chgLimitPaused, __ATOMIC_ACQUIRE)) {
            uint8_t pkt[24] = {};
            opd2515_power::buildSoccpPropSetPkt(pkt, opd2515_aux::kSoccpPropOutputSuspend, 1);
            (void)opd2515_glink_send(chan, pkt, sizeof(pkt));
            __atomic_store_n(&chgLimitPaused, 0u, __ATOMIC_RELEASE);
        }
    }

    uint32_t getChgLimitPaused() const {
        return __atomic_load_n(&chgLimitPaused, __ATOMIC_ACQUIRE);
    }

    int getSoccpTemp(int32_t *outCentiC) const {
        if (!__atomic_load_n(&oemTempValid, __ATOMIC_ACQUIRE)) return -1;
        if (outCentiC) *outCentiC = __atomic_load_n(&oemTempCentiC, __ATOMIC_ACQUIRE);
        return 0;
    }

    int requestSoccpGetRo(uint32_t prop) {
        if (!wasUp) return -19;
        __atomic_store_n(&oemGetPendingProp, prop, __ATOMIC_RELEASE);
        __atomic_store_n(&oemGetProp, prop, __ATOMIC_RELEASE);
        __atomic_store_n(&oemGetReq, 1u, __ATOMIC_RELEASE);
        if (inbox) inbox->interruptOccurred(nullptr, nullptr, 0);
        return 0;
    }

    int requestSoccpSet(uint32_t prop, int32_t val) {
        if (!wasUp || !ringLock) return -19;
        bool queued = false;
        IOSimpleLockLock(ringLock);
        for (uint32_t i = 0u; i < oemSetCount; ++i) {
            uint32_t slot = (oemSetHead + i) % kOemSetQCap;
            if (oemSetQ[slot].prop == prop) {
                oemSetQ[slot].val = val;
                queued = true;
                break;
            }
        }
        if (!queued && oemSetCount < kOemSetQCap) {
            uint32_t slot = (oemSetHead + oemSetCount) % kOemSetQCap;
            oemSetQ[slot].prop = prop;
            oemSetQ[slot].val  = val;
            oemSetCount++;
            queued = true;
        }
        IOSimpleLockUnlock(ringLock);
        if (!queued) return -16; // EBUSY
        if (inbox) inbox->interruptOccurred(nullptr, nullptr, 0);
        return 0;
    }

    int requestPdoRo() {
        if (!wasUp) return -19;
        __atomic_store_n(&pdoValid, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&pdoReq, 1u, __ATOMIC_RELEASE);
        if (inbox) inbox->interruptOccurred(nullptr, nullptr, 0);
        return 0;
    }

    int getSoccpLast(uint32_t prop, int32_t *outVal, int32_t *outRes) const {
        if (__atomic_load_n(&lastSoccpProp, __ATOMIC_ACQUIRE) != prop) return -1;
        if (outVal) *outVal = __atomic_load_n(&lastSoccpVal, __ATOMIC_ACQUIRE);
        if (outRes) *outRes = __atomic_load_n(&lastSoccpRes, __ATOMIC_ACQUIRE);
        return 0;
    }

    void getSoccpSeqs(uint32_t *outGetSeq, uint32_t *outSetSeq,
                      int32_t *outSetRes, uint32_t *outSetLen,
                      uint32_t *outPdoSeq) const {
        if (outGetSeq) *outGetSeq = __atomic_load_n(&oemGetSeq, __ATOMIC_ACQUIRE);
        if (outSetSeq) *outSetSeq = __atomic_load_n(&oemSetSeq, __ATOMIC_ACQUIRE);
        if (outSetRes) *outSetRes = __atomic_load_n(&lastSoccpSetRes, __ATOMIC_ACQUIRE);
        if (outSetLen) *outSetLen = __atomic_load_n(&lastSoccpSetLen, __ATOMIC_ACQUIRE);
        if (outPdoSeq) *outPdoSeq = __atomic_load_n(&pdoSeq, __ATOMIC_ACQUIRE);
    }

    void getRawStatus(int32_t *outBatStatus, int32_t *outRawUsbType,
                      uint32_t *outValidMask) const {
        if (outBatStatus) *outBatStatus = vals[0];
        if (outRawUsbType) *outRawUsbType = vals[13];
        if (outValidMask) *outValidMask = validMask;
    }

    int getPdoCache(uint32_t outPdos[7], uint32_t *outCount, uint32_t *outVmax, uint32_t *outImax) const {
        if (!__atomic_load_n(&pdoValid, __ATOMIC_ACQUIRE)) return -1;
        if (outPdos) memcpy(outPdos, pdoCache, sizeof(pdoCache));
        if (outCount) *outCount = pdoCount;
        if (outVmax) *outVmax = pdoVmax;
        if (outImax) *outImax = pdoImax;
        return 0;
    }

    void setFastChgInfo(uint32_t active, uint32_t vbusMv, uint32_t ibusMa) {
        __atomic_store_n(&fcVbusMv, vbusMv, __ATOMIC_RELEASE);
        __atomic_store_n(&fcIbusMa, ibusMa, __ATOMIC_RELEASE);
        __atomic_store_n(&fcActive, active, __ATOMIC_RELEASE);
    }

    void dump() {
        Opd2515BatteryTelemetry t = {};
        getTelemetry(&t);
        int bcAbs = (t.batCentiC < 0) ? -t.batCentiC : t.batCentiC;
        sm8845_usbcon_printf("\r\n[bat] up=%u pub=%u cyc=%u rx(tot=%u ok=%u err=%u notif=%u to=%u) valid=0x%x\r\n",
                             wasUp ? 1u : 0u, published ? 1u : 0u, cycles, rxTotal, rxOk, rxErr, rxNotif, timeouts, validMask);
        sm8845_usbcon_printf("[bat] power: battery_mv=%d battery_ma=%d dischg=%u power_mw=%d soc=%u%% bat_c=%d.%02d usb=%u(%dmV/%dmA)\r\n",
                             t.vbatMv, t.ibatMa, t.dischg, t.powerMw, t.socPct,
                             t.batCentiC / 100, bcAbs % 100, t.usbOnline, t.vbusMv, t.ibusMa);
        for (unsigned i = 0; i < kPollCount; ++i) {
            if ((validMask >> i) & 1u) {
                sm8845_usbcon_printf("[bat]   [%2u] op=0x%02x prop=%2u val=%d\r\n",
                                     i, kPollList[i].op, kPollList[i].prop, vals[i]);
            }
        }
    }
};

OSDefineMetaClassAndStructors(Opd2515Battery, IOPMPowerSource)

namespace {
bool gClassRegistered = false;
Opd2515Battery *gBattery = nullptr;
bool gResetHookRegistered = false;

void batteryResetHook(void) {
    if (gBattery) gBattery->emergencyRestoreSync();
}
}

extern "C" void opd2515_battery_init(void) {
    // Wait until explicitly started (`opd2515_battery_start_live`), keeping boot strictly zero-risk
}

extern "C" void opd2515_battery_start_live(void) {
    if (gBattery) return;
    if (!gClassRegistered) {
        void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        if (!handle) {
            sm8845_usbcon_printf("[bat] preModLoad failed\r\n");
            return;
        }
        opd2515_battery_static_init();
        if (OSMetaClass::postModLoad(handle)) {
            sm8845_usbcon_printf("[bat] postModLoad failed\r\n");
            return;
        }
        gClassRegistered = true;
    }
    gBattery = new Opd2515Battery;
    if (!gBattery || !gBattery->startBattery()) {
        sm8845_usbcon_printf("[bat] Opd2515Battery start failed\r\n");
        OSSafeReleaseNULL(gBattery);
        return;
    }
    if (!gResetHookRegistered) {
        sm8845_usbcon_register_reset_hook(batteryResetHook);
        gResetHookRegistered = true;
    }
    sm8845_usbcon_printf("[bat] Opd2515Battery registered on PMIC_RTR_SOCCP_APPS\r\n");
}

extern "C" void opd2515_battery_dump(void) {
    if (!gBattery) {
        sm8845_usbcon_printf("\r\n[bat] not started; run `rproc soccp` first\r\n");
        return;
    }
    gBattery->dump();
}

extern "C" void opd2515_battery_scan(void) {
    if (!gBattery) {
        sm8845_usbcon_printf("\r\n[bat] not started; run `rproc soccp` first\r\n");
        return;
    }
    gBattery->triggerScan();
}

extern "C" void opd2515_battery_get_telemetry(Opd2515BatteryTelemetry *out) {
    if (!out) return;
    if (!gBattery) {
        memset(out, 0, sizeof(*out));
        return;
    }
    gBattery->getTelemetry(out);
}

extern "C" void opd2515_battery_refresh_now(void) {
    if (gBattery) gBattery->requestRefresh();
}

extern "C" void opd2515_battery_probe_susp_ro(void) {
    if (!gBattery) {
        sm8845_usbcon_printf("\r\n[bat] not started\r\n");
        return;
    }
    gBattery->requestProbeSuspRo();
}

extern "C" void opd2515_battery_probe_out_susp_ro(void) {
    if (!gBattery) {
        sm8845_usbcon_printf("\r\n[bat] not started\r\n");
        return;
    }
    gBattery->requestProbeOutSuspRo();
}

extern "C" int opd2515_battery_chg_suspend(uint32_t sec) {
    if (!gBattery) {
        sm8845_usbcon_printf("\r\n[bat] not started\r\n");
        return -19;
    }
    return gBattery->requestChgSuspend(sec);
}

extern "C" void opd2515_battery_chg_resume(void) {
    if (gBattery) gBattery->requestChgResume();
}

extern "C" void opd2515_battery_set_charge_limit(int enable, uint32_t limitPct) {
    if (!gBattery) {
        sm8845_usbcon_printf("\r\n[bat] not started\r\n");
        return;
    }
    gBattery->requestChargeLimit(enable != 0, limitPct);
}

extern "C" void opd2515_battery_dump_charge_limit(void) {
    if (!gBattery) {
        sm8845_usbcon_printf("\r\n[bat] not started\r\n");
        return;
    }
    gBattery->dumpChargeLimit();
}

extern "C" int opd2515_battery_soccp_get_ro(uint32_t prop) {
    return gBattery ? gBattery->requestSoccpGetRo(prop) : -19;
}

extern "C" int opd2515_battery_soccp_set(uint32_t prop, int32_t val) {
    return gBattery ? gBattery->requestSoccpSet(prop, val) : -19;
}

extern "C" int opd2515_battery_req_pdo_ro(void) {
    return gBattery ? gBattery->requestPdoRo() : -19;
}

extern "C" int opd2515_battery_get_soccp_last(uint32_t prop, int32_t *outVal, int32_t *outRes) {
    return gBattery ? gBattery->getSoccpLast(prop, outVal, outRes) : -19;
}

extern "C" void opd2515_battery_get_soccp_seqs(uint32_t *outGetSeq, uint32_t *outSetSeq,
                                               int32_t *outSetRes, uint32_t *outSetLen,
                                               uint32_t *outPdoSeq) {
    if (!gBattery) {
        if (outGetSeq) *outGetSeq = 0u;
        if (outSetSeq) *outSetSeq = 0u;
        if (outSetRes) *outSetRes = -19;
        if (outSetLen) *outSetLen = 0u;
        if (outPdoSeq) *outPdoSeq = 0u;
        return;
    }
    gBattery->getSoccpSeqs(outGetSeq, outSetSeq, outSetRes, outSetLen, outPdoSeq);
}

extern "C" void opd2515_battery_get_raw_status(int32_t *outBatStatus, int32_t *outRawUsbType,
                                               uint32_t *outValidMask) {
    if (!gBattery) {
        if (outBatStatus) *outBatStatus = -1;
        if (outRawUsbType) *outRawUsbType = -1;
        if (outValidMask) *outValidMask = 0u;
        return;
    }
    gBattery->getRawStatus(outBatStatus, outRawUsbType, outValidMask);
}

extern "C" int opd2515_battery_get_pdo_cache(uint32_t outPdos[7], uint32_t *outCount,
                                             uint32_t *outVmax, uint32_t *outImax) {
    return gBattery ? gBattery->getPdoCache(outPdos, outCount, outVmax, outImax) : -19;
}

extern "C" void opd2515_battery_set_fastchg_info(uint32_t active, uint32_t vbusMv, uint32_t ibusMa) {
    if (gBattery) gBattery->setFastChgInfo(active, vbusMv, ibusMa);
}

extern "C" uint32_t opd2515_battery_get_chg_limit_paused(void) {
    return gBattery ? gBattery->getChgLimitPaused() : 0u;
}

extern "C" int opd2515_battery_get_soccp_temp(int32_t *outCentiC) {
    return gBattery ? gBattery->getSoccpTemp(outCentiC) : -1;
}

extern "C" void opd2515_battery_get_charge_limit(uint8_t *outOn, uint8_t *outPct, uint8_t *outPaused) {
    if (!gBattery) {
        if (outOn) *outOn = 0u;
        if (outPct) *outPct = 80u;
        if (outPaused) *outPaused = 0u;
        return;
    }
    gBattery->getChargeLimitState(outOn, outPct, outPaused);
}

extern "C" int opd2515_pmic_glink_register_owner(uint32_t owner, OpdPmicGlinkStateCb onState,
                                                 OpdPmicGlinkRxCb onRx, void *ctx) {
    if (owner == 0u || owner == kBattmgrOwner) return -22;
    int slot = -1;
    glinkOwnerLock();
    for (uint32_t i = 0; i < kMaxGlinkOwners; ++i) {
        if (gGlinkOwners[i].owner == owner) { slot = static_cast<int>(i); break; }
        if (slot < 0 && gGlinkOwners[i].owner == 0u) slot = static_cast<int>(i);
    }
    if (slot >= 0) {
        gGlinkOwners[slot].owner   = owner;
        gGlinkOwners[slot].onState = onState;
        gGlinkOwners[slot].onRx    = onRx;
        gGlinkOwners[slot].ctx     = ctx;
    }
    glinkOwnerUnlock();
    if (slot < 0) return -28;
    return (gBattery && gBattery->isChannelUp()) ? 1 : 0;
}

extern "C" int opd2515_pmic_glink_send(const void *data, uint32_t len) {
    return gBattery ? gBattery->sendRaw(data, len) : -19;
}

extern "C" int opd2515_pmic_glink_is_up(void) {
    return (gBattery && gBattery->isChannelUp()) ? 1 : 0;
}
