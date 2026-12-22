// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): ADSP SSC Sensor Hub driver.
//   - ADSP GLINK "IPCRTR" QRTR v1 client + QCOM_SERVLOC (0x40) server
//   - ADSP GLINK "fastrpcglink-apps-dsp" read-only apps_std reverse tunnel on free SMMU CB9+
//   - QMI SNS_CLIENT_SVC (0x190 = 400) Nanopb client (accel, device_orient, ambient_light, hall, mag, gyro)
//   - iPadOS-grade 4-way orientation debounce (Opd2515OrientProto.h) + serial hot-toggle `s6 sns ...`
#include "Opd2515Sensors.h"
#include "Opd2515Rproc.h"
#include "Opd2515OrientProto.h"
#include "Opd2515AuxProto.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>

extern "C" void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
extern "C" void flush_dcache64(addr64_t addr, unsigned count, int phys);
extern "C" int  opd2515_vfs_fw_open(const char *path, void **handle, uint64_t *size);
extern "C" int  opd2515_vfs_fw_read(void *handle, uint64_t offset, void *to, size_t length);
extern "C" void opd2515_vfs_fw_close(void *handle);
extern "C" void opd2515_dpu_als_backlight_pct(int pct);
extern "C" int  opd2515_dpu_get_backlight_pct(void);
extern "C" void opd2515_buttons_set_screen_off(int off, const char *reason);
extern "C" int  opd2515_buttons_is_screen_off(void);

static const char *const kSensorsRegVfsPaths[] = {
    "/private/var/ngpu/firmware/sensors_registry.bin",
    "/Users/macos/Library/Firmware/sensors_registry.bin",
};

using namespace opd2515_orient;

namespace {

static constexpr uint64_t kSmmuPhys      = 0x15000000ULL;
static constexpr uint64_t kSmmuSize      = 0x00100000ULL;
static constexpr uint32_t kFrpcCbar      = 0x0001f300u; // Stage-1 + CBAR attrs matching Audio CB7/Iceland
static constexpr uint64_t kFrpcIova      = 0x10000000ULL;
static constexpr uint32_t kFrpcBufSize   = 65536u;      // 16 x 4 KiB slots
static constexpr uint32_t kServlocPort   = 1u;
static constexpr uint32_t kSnsClientPort = 0x4201u;

static inline uint32_t mmioRd32(volatile uint8_t *base, uint64_t off) {
    uint32_t v = 0;
    const volatile uint32_t *p = reinterpret_cast<const volatile uint32_t *>(base + off);
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(p) : "memory");
    return v;
}

static inline void mmioWr32(volatile uint8_t *base, uint64_t off, uint32_t v) {
    volatile uint32_t *p = reinterpret_cast<volatile uint32_t *>(base + off);
    __asm__ volatile("str %w0, [%1]" :: "r"(v), "r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline void cleanDcache(void *va, uint32_t len) {
    if (va && len) flush_dcache64(reinterpret_cast<addr64_t>(va), len, 0);
}

static uint64_t nowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

struct MmioWin {
    IOMemoryMap *map;
    volatile uint8_t *va;
    bool open(uint64_t phys, uint64_t size) {
        if (va) return true;
        IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(phys, size, kIODirectionInOut);
        if (!md) return false;
        map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
        md->release();
        if (!map) return false;
        va = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
        return va != nullptr;
    }
    void close() {
        if (map) { map->release(); map = nullptr; }
        va = nullptr;
    }
};

enum SnsKindIdx {
    kKindAccel = 0,
    kKindDevOrient = 1,
    kKindLight = 2,
    kKindHall = 3,
    kKindMag = 4,
    kKindGyro = 5,
    kKindPadWiseRgb = 6,
    kKindWiseRgb = 7,
    kKindCount = 8,
};

static const char *const kKindNames[kKindCount] = {
    "accel", "device_orient", "ambient_light", "hall", "mag", "gyro", "pad_wise_rgb", "wise_rgb"
};

static const bool kKindDefaultOnly[kKindCount] = {
    true, true, false, true, true, true, false, false
};

static const bool kKindIsStream[kKindCount] = {
    true, false, false, false, true, true, false, false
};

struct QrtrSvcRec {
    uint32_t svc;
    uint32_t inst;
    uint32_t node;
    uint32_t port;
};

struct FrpcFd {
    const uint8_t *data;
    uint32_t size;
    uint32_t pos;
    bool used;
};

struct SnsSlot {
    uint64_t low;
    uint64_t high;
    bool answered;
    bool found;
    bool active;
    uint32_t samples;
    uint32_t lastMsgId;
    int32_t lastVals[4];
    uint32_t lastValCount;
    uint32_t lastAcc;
    uint64_t lastSampleMs;
};

struct SensorState {
    // GLINK channels
    OpdGlinkHandle *ipcrtrChan;
    OpdGlinkHandle *frpcChan;
    volatile uint32_t ipcrtrUp;
    volatile uint32_t frpcUp;
    volatile uint32_t helloSent;
    volatile uint32_t servlocAnnounced;

    // QRTR service table (ADSP)
    uint32_t qrtrRxCnt;
    uint32_t qrtrDataCnt;
    uint32_t servlocReqs;
    uint32_t svcCount;
    QrtrSvcRec svcs[48];

    // Discovered SNS_CLIENT_SVC (0x190) endpoint
    volatile uint32_t snsNode;
    volatile uint32_t snsPort;
    volatile uint32_t snsInst;

    // SMMU compute-cb@1 (FastRPC)
    MmioWin smmu;
    uint32_t smmuNsmr, smmuNcb, smmuPage, smmuNpage;
    uint32_t smmuBank, smmuSmr;
    uint64_t smmuCbOff;
    uint32_t foundSmr[2], foundS2cr[2], ufsBefore[4];
    IOBufferMemoryDescriptor *ptDesc;
    IOBufferMemoryDescriptor *dmaDesc;
    uint8_t *ptVa;
    uint64_t ptPa;
    uint8_t *dmaVa;
    volatile uint32_t smmuLive;

    // FastRPC state
    volatile uint64_t frpcRspCtx;
    volatile int32_t  frpcRspRet;
    volatile uint32_t frpcRspSeq;
    uint32_t frpcSeq;
    volatile uint32_t frpcAttached;
    volatile uint32_t frpcThreadRunning;
    volatile uint32_t frpcStopReq;
    volatile uint32_t frpcOutstanding;
    uint32_t frpcReqsServed;
    uint32_t frpcOpens;
    uint32_t frpcOpenFails;
    uint32_t frpcReads;
    uint32_t frpcReadBytes;
    uint32_t frpcStats;
    uint32_t frpcStatMisses;
    FrpcFd fds[24];

    // Pinned sensor registry archive loaded lazily from VFS (/private/var/ngpu/firmware/sensors_registry.bin)
    uint8_t *regBlob;
    uint64_t regBlobSize;

    // Large static-lifetime working buffers (keeps all function stack frames <= 300 B!)
    uint8_t frpcData[kFrpcReadMax];
    uint8_t frpcRetEnc[kFrpcReadMax + 256u];
    uint8_t frpcInBufs[1024u];
    uint8_t frpcErrBuf[256u];
    char    tmpName[224u];
    char    tmpVpath[128u];
    char    tmpEnv[40u];
    char    tmpMode[16u];
    uint8_t qrtrTxBuf[OPD2515_GLINK_MAX_MSG];
    uint8_t qmiTxBuf[256u];
    uint8_t servlocRespBuf[256u];
    SnsIndEvent indEvs[8];

    // QMI SNS client state
    uint16_t snsTxn;
    uint32_t snsRespOk;
    uint32_t snsRespErr;
    uint32_t snsIndCnt;
    uint32_t snsAccelHz;
    SnsSlot  slots[kKindCount];

    // Orientation state
    OrientFilterState orientFilter;
    uint32_t orientSource;   // 0=auto (prefer device_orient if valid else accel), 1=device_orient, 2=accel
    volatile int32_t  pubOrient;     // -1 unknown, or 0..3
    volatile uint32_t pubOrientSeq;
    volatile int32_t  fakeOrient;    // -1 off, or 0..3
    volatile uint32_t sleeping;
    bool wasAccelActiveBeforeSleep;
    bool wasDoActiveBeforeSleep;
    bool wasLightActiveBeforeSleep;

    // A2.3 Auto-brightness (tcs3720 under-OLED pad_als / pad_wise_rgb / wise_rgb)
    opd2515_aux::AutoBrightnessState alsState;
    int32_t activeAlsKind; // -1 if none found, else kKindLight / kKindPadWiseRgb / kKindWiseRgb

    // A2.4 Hall magnetic cover (bu52053nvx msgId=770)
    opd2515_aux::HallCoverState hallState;
    uint32_t hallRawLogs;
    volatile uint32_t hallWorkBusy;
    volatile int32_t  hallPendingOff; // -1 none, 0 wake, 1 sleep

    void (*volatile orientCb)(int32_t orient, uint32_t seq);
};

static SensorState *gSns = nullptr;
static IOLock *gSnsLock = nullptr;

// Async worker for Hall cover screen-off / screen-on so GLINK RX never blocks in IOSleep.
static void hallActionWorker(void *, wait_result_t) {
    for (;;) {
        int32_t req = __atomic_exchange_n(&gSns->hallPendingOff, -1, __ATOMIC_ACQ_REL);
        if (req >= 0) {
            opd2515_buttons_set_screen_off(req ? 1 : 0, "hall");
            continue;
        }
        // Hand off to a new worker or consume a cover-open racing our exit.
        __atomic_store_n(&gSns->hallWorkBusy, 0u, __ATOMIC_RELEASE);
        if (__atomic_load_n(&gSns->hallPendingOff, __ATOMIC_ACQUIRE) < 0 ||
            __atomic_exchange_n(&gSns->hallWorkBusy, 1u, __ATOMIC_ACQ_REL)) break;
    }
    thread_terminate(current_thread());
}

__attribute__((noinline))
static void dispatchHallScreenAction(int wantOff) {
    if (!gSns) return;
    __atomic_store_n(&gSns->hallPendingOff, wantOff ? 1 : 0, __ATOMIC_RELEASE);
    if (__atomic_exchange_n(&gSns->hallWorkBusy, 1u, __ATOMIC_ACQ_REL) == 0u) {
        thread_t th = nullptr;
        if (kernel_thread_start(hallActionWorker, nullptr, &th) == KERN_SUCCESS) {
            thread_deallocate(th);
        } else {
            __atomic_store_n(&gSns->hallWorkBusy, 0u, __ATOMIC_RELEASE);
        }
    }
}

__attribute__((noinline))
static void processAlsReading(int32_t rawMilliLux, uint64_t tMs, const char *srcTag) {
    if (!gSns) return;
    if (opd2515_buttons_is_screen_off()) {
        gSns->alsState.lastRawMilliLux = rawMilliLux;
        return;
    }
    const uint32_t livePct = static_cast<uint32_t>(opd2515_dpu_get_backlight_pct());
    uint32_t nextPct = 0u;
    if (opd2515_aux::autoBrightnessUpdate(gSns->alsState, rawMilliLux, livePct, tMs, &nextPct)) {
        opd2515_dpu_als_backlight_pct(static_cast<int>(nextPct));
        sm8845_usbcon_printf("[sns] ALS(%s): raw=%d comp=%d mlux -> bl=%u%% (target=%u%%)\r\n",
                             srcTag, rawMilliLux, gSns->alsState.compMilliLux, nextPct, gSns->alsState.targetPct);
    }
}

__attribute__((noinline))
static void processHallEvent(int32_t rawMilli, uint64_t tMs, const char *srcTag) {
    if (!gSns) return;
    const auto act = opd2515_aux::hallCoverUpdate(gSns->hallState, rawMilli, tMs);
    if (act == opd2515_aux::kHallActionCloseSleep) {
        sm8845_usbcon_printf("[sns] HALL(%s): COVER CLOSED (milli=%d) -> sleep/lock\r\n", srcTag, rawMilli);
        dispatchHallScreenAction(1);
    } else if (act == opd2515_aux::kHallActionOpenWake) {
        sm8845_usbcon_printf("[sns] HALL(%s): COVER OPEN (milli=%d) -> wake\r\n", srcTag, rawMilli);
        dispatchHallScreenAction(0);
    }
}

// ---- Helpers: Publish Orientation ----
static void publishOrient(int32_t orient, const char *srcTag) {
    if (!gSns || orient < 0 || orient > 3) return;
    int32_t prev = __atomic_load_n(&gSns->pubOrient, __ATOMIC_ACQUIRE);
    if (prev == orient) return;
    uint32_t seq = __atomic_fetch_add(&gSns->pubOrientSeq, 1u, __ATOMIC_ACQ_REL) + 1u;
    __atomic_store_n(&gSns->pubOrient, orient, __ATOMIC_RELEASE);
    sm8845_usbcon_printf("[sns] ORIENT=%d (%u deg) seq=%u via=%s\r\n",
                         orient, (unsigned)(orient * 90), seq, srcTag);
    void (*cb)(int32_t, uint32_t) = __atomic_load_n(&gSns->orientCb, __ATOMIC_ACQUIRE);
    if (cb) cb(orient, seq);
}

// ---- QRTR TX helpers (caller holds gSnsLock or serializes on qrtrTxBuf) ----
static int adspQrtrSendRaw(uint32_t type, uint32_t srcPort, uint32_t dstNode, uint32_t dstPort,
                           const void *payload, uint32_t len) {
    if (!gSns || !gSns->ipcrtrChan || !__atomic_load_n(&gSns->ipcrtrUp, __ATOMIC_ACQUIRE)) return -1;
    if (kQrtrHdrSize + len > OPD2515_GLINK_MAX_MSG) return -2;
    IOLockLock(gSnsLock);
    QrtrHdr h = { kQrtrVer1, type, kQrtrNodeLocal, srcPort, 0u, len, dstNode, dstPort };
    encodeQrtrHdr(h, gSns->qrtrTxBuf);
    if (len && payload) memcpy(gSns->qrtrTxBuf + kQrtrHdrSize, payload, len);
    int rc = opd2515_glink_send(gSns->ipcrtrChan, gSns->qrtrTxBuf, kQrtrHdrSize + len);
    IOLockUnlock(gSnsLock);
    return rc;
}

static void adspQrtrSendHelloAndServloc(uint32_t dstNode) {
    uint32_t helloCtrl[5] = { kQrtrTypeHello, 0u, 0u, 0u, 0u };
    (void)adspQrtrSendRaw(kQrtrTypeHello, kQrtrPortCtrl, dstNode, kQrtrPortCtrl, helloCtrl, sizeof(helloCtrl));
    uint32_t newSrv[5] = { kQrtrTypeNewSrv, kQmiSvcServloc, 0x101u, kQrtrNodeLocal, kServlocPort };
    (void)adspQrtrSendRaw(kQrtrTypeNewSrv, kQrtrPortCtrl, dstNode, kQrtrPortCtrl, newSrv, sizeof(newSrv));
    gSns->servlocAnnounced = 1u;
    sm8845_usbcon_printf("[sns] ADSP QRTR HELLO + SERVLOC(0x40) announced to node=%u\r\n", dstNode);
}

// ---- QMI SERVLOC (0x40) Request Handler ----
__attribute__((noinline))
static void handleServlocReq(uint32_t srcNode, uint32_t srcPort, const uint8_t *data, uint32_t len) {
    if (!gSns || len < 7u) return;
    uint8_t flags = data[0];
    uint16_t txn = rdLe16(data + 1u);
    uint16_t msgId = rdLe16(data + 3u);
    uint16_t bodyLen = rdLe16(data + 5u);
    if (flags != kQmiFlagReq || 7u + bodyLen > len) return;
    gSns->servlocReqs++;
    if (msgId == kServlocGetDomainList) {
        uint32_t domOff = 0u;
        uint32_t at = 7u, end = 7u + bodyLen;
        while (at + 3u <= end) {
            uint8_t t = data[at];
            uint16_t tl = rdLe16(data + at + 1u);
            at += 3u;
            if (at + tl > end) break;
            if (t == 0x10u && tl >= 4u) domOff = rdLe32(data + at);
            at += tl;
        }
        uint32_t rlen = buildServlocDomainListResp(txn, domOff, gSns->servlocRespBuf, sizeof(gSns->servlocRespBuf));
        if (rlen > 0u) {
            (void)adspQrtrSendRaw(kQrtrTypeData, kServlocPort, srcNode, srcPort, gSns->servlocRespBuf, rlen);
            if (gSns->servlocReqs <= 8u) {
                sm8845_usbcon_printf("[sns] SERVLOC GET_DOMAIN_LIST txn=%u off=%u -> replied %uB\r\n",
                                     txn, domOff, rlen);
            }
        }
    }
}

// ---- QMI SNS_CLIENT_SVC (0x190) RX Handler ----
__attribute__((noinline))
static void handleSnsQmiData(const uint8_t *data, uint32_t len) {
    if (!gSns || len < 7u) return;
    uint8_t flags = data[0];
    uint16_t msgId = rdLe16(data + 3u);
    uint16_t bodyLen = rdLe16(data + 5u);
    if (7u + bodyLen > len) return;

    if (flags == kQmiFlagResp && msgId == kSnsMsgControl) {
        // Parse TLV 0x02 result/error
        uint16_t qRes = 0, qErr = 0;
        uint32_t at = 7u, end = 7u + bodyLen;
        while (at + 3u <= end) {
            uint8_t t = data[at];
            uint16_t tl = rdLe16(data + at + 1u);
            at += 3u;
            if (at + tl > end) break;
            if (t == 0x02u && tl >= 4u) {
                qRes = rdLe16(data + at);
                qErr = rdLe16(data + at + 2u);
                break;
            }
            at += tl;
        }
        if (qRes == 0u && qErr == 0u) gSns->snsRespOk++;
        else {
            gSns->snsRespErr++;
            sm8845_usbcon_printf("[sns] QMI RESP err: res=%u err=%u txn=%u\r\n", qRes, qErr, rdLe16(data + 1u));
        }
        return;
    }

    if (flags != kQmiFlagInd) return;
    gSns->snsIndCnt++;

    uint64_t suidLo = 0, suidHi = 0;
    uint32_t nEv = parseSnsQmiIndication(data, len, &suidLo, &suidHi, gSns->indEvs, 8u);
    uint64_t tMs = nowMs();

    for (uint32_t i = 0u; i < nEv; ++i) {
        const SnsIndEvent &ev = gSns->indEvs[i];
        if (ev.isSuid) {
            for (uint32_t k = 0u; k < kKindCount; ++k) {
                if (cstrEq(ev.suid.dataType, kKindNames[k])) {
                    gSns->slots[k].answered = true;
                    gSns->slots[k].found = (ev.suid.count > 0u);
                    gSns->slots[k].low = ev.suid.low;
                    gSns->slots[k].high = ev.suid.high;
                    sm8845_usbcon_printf("[sns] SUID %-14s count=%u suid=0x%016llx_%016llx\r\n",
                                         kKindNames[k], ev.suid.count,
                                         (unsigned long long)ev.suid.high, (unsigned long long)ev.suid.low);
                    break;
                }
            }
            continue;
        }

        // Match sensor slot by SUID
        int match = -1;
        for (uint32_t k = 0u; k < kKindCount; ++k) {
            if (gSns->slots[k].found && gSns->slots[k].low == suidLo && gSns->slots[k].high == suidHi) {
                match = (int)k;
                break;
            }
        }
        if (match < 0) continue;

        SnsSlot &sl = gSns->slots[match];
        sl.lastMsgId = ev.msgId;
        if (ev.isHall && match == kKindHall) {
            // Qualcomm sns_hall.proto: SNS_HALL_EVENT_TYPE_FAR=0 (OPEN -> 1000m), NEAR=1 (CLOSED -> 0m)
            const int32_t hallMilli = (ev.hallEventType == 0u) ? 1000 : 0;
            sl.samples++;
            sl.lastSampleMs = tMs;
            sl.lastValCount = 1u;
            sl.lastVals[0] = hallMilli;
            if (gSns->hallRawLogs < 4u) {
                gSns->hallRawLogs++;
                sm8845_usbcon_printf("[sns] hall msgId=770 #%u: type=%u (%s) raw(%u)=%02x %02x %02x %02x\r\n",
                                     gSns->hallRawLogs, ev.hallEventType,
                                     ev.hallEventType == 0u ? "FAR/OPEN" : "NEAR/CLOSED",
                                     ev.rawLen, ev.rawHead[0], ev.rawHead[1], ev.rawHead[2], ev.rawHead[3]);
            }
            processHallEvent(hallMilli, tMs, "adsp-770");
            continue;
        }
        if (!ev.isMeas) {
            if (sl.samples < 4u && ev.msgId != kSnsEventMeasurement) {
                sm8845_usbcon_printf("[sns] %s non-meas msgId=%u\r\n", kKindNames[match], ev.msgId);
            }
            continue;
        }

        sl.samples++;
        sl.lastSampleMs = tMs;
        sl.lastAcc = ev.meas.accuracy;
        sl.lastValCount = ev.meas.count < 4u ? ev.meas.count : 4u;
        for (uint32_t v = 0u; v < sl.lastValCount; ++v) sl.lastVals[v] = ev.meas.milli[v];

        if (sl.samples <= 3u) {
            sm8845_usbcon_printf("[sns] %s #%u: [%d, %d, %d] acc=%u\r\n",
                                 kKindNames[match], sl.samples,
                                 sl.lastVals[0], sl.lastVals[1], sl.lastVals[2], sl.lastAcc);
        }

        if (match == kKindWiseRgb) {
            int32_t milliLux = 0;
            if (wiseRgbMilliLux(ev.meas, &milliLux)) processAlsReading(milliLux, tMs, kKindNames[match]);
            continue;
        }
        if ((match == kKindLight || match == kKindPadWiseRgb) && sl.lastValCount >= 1u) {
            processAlsReading(sl.lastVals[0], tMs, kKindNames[match]);
            continue;
        }
        if (match == kKindHall && sl.lastValCount >= 1u) {
            processHallEvent(sl.lastVals[0], tMs, "adsp-meas");
            continue;
        }

        if (__atomic_load_n(&gSns->fakeOrient, __ATOMIC_ACQUIRE) >= 0) continue;

        if (match == kKindDevOrient && sl.lastValCount >= 1u) {
            int32_t q = mapDeviceOrientMilli(sl.lastVals[0], false, gSns->orientFilter.cfg.swapLr);
            sm8845_usbcon_printf("[sns] device_orient event raw=%d -> q=%d\r\n", sl.lastVals[0], q);
            if (q >= 0 && gSns->orientSource != 2u) {
                publishOrient(q, "device_orient");
            }
        } else if (match == kKindAccel && sl.lastValCount >= 3u) {
            bool chg = orientFilterUpdateAccel(gSns->orientFilter,
                                               sl.lastVals[0], sl.lastVals[1], sl.lastVals[2], tMs);
            if (chg && (gSns->orientSource == 2u ||
                        (gSns->orientSource == 0u && !gSns->slots[kKindDevOrient].active))) {
                publishOrient(gSns->orientFilter.currentOrient, "accel");
            }
        }
    }
}

// ---- ADSP GLINK "IPCRTR" Callbacks ----
static void adspIpcrtrStateCb(void *, int up) {
    if (!gSns) return;
    __atomic_store_n(&gSns->ipcrtrUp, up ? 1u : 0u, __ATOMIC_RELEASE);
    sm8845_usbcon_printf("[sns] ADSP IPCRTR state=%s\r\n", up ? "UP" : "DOWN");
    if (up && !gSns->helloSent) {
        gSns->helloSent = 1u;
        adspQrtrSendHelloAndServloc(5u); // ADSP node is 5 on SM8845P
    }
}

static void adspIpcrtrRecvCb(void *, const uint8_t *data, uint32_t len) {
    if (!gSns) return;
    gSns->qrtrRxCnt++;
    QrtrHdr h = {};
    if (!decodeQrtrHdr(data, len, h)) return;

    if (h.type == kQrtrTypeHello) {
        if (!gSns->helloSent) {
            gSns->helloSent = 1u;
            adspQrtrSendHelloAndServloc(h.srcNode);
        } else if (!gSns->servlocAnnounced) {
            uint32_t newSrv[5] = { kQrtrTypeNewSrv, kQmiSvcServloc, 0x101u, kQrtrNodeLocal, kServlocPort };
            (void)adspQrtrSendRaw(kQrtrTypeNewSrv, kQrtrPortCtrl, h.srcNode, kQrtrPortCtrl, newSrv, sizeof(newSrv));
            gSns->servlocAnnounced = 1u;
        }
        return;
    }

    if (h.type == kQrtrTypeNewSrv && h.size >= 20u) {
        uint32_t svc  = rdLe32(data + 36u);
        uint32_t inst = rdLe32(data + 40u);
        uint32_t node = rdLe32(data + 44u);
        uint32_t port = rdLe32(data + 48u);
        bool exists = false;
        for (uint32_t i = 0u; i < gSns->svcCount; ++i) {
            if (gSns->svcs[i].svc == svc && gSns->svcs[i].node == node && gSns->svcs[i].port == port) {
                gSns->svcs[i].inst = inst;
                exists = true;
                break;
            }
        }
        if (!exists && gSns->svcCount < 48u) {
            gSns->svcs[gSns->svcCount++] = { svc, inst, node, port };
        }
        if (svc == kQmiSvcSnsClient) {
            __atomic_store_n(&gSns->snsNode, node, __ATOMIC_RELEASE);
            __atomic_store_n(&gSns->snsPort, port, __ATOMIC_RELEASE);
            __atomic_store_n(&gSns->snsInst, inst, __ATOMIC_RELEASE);
            sm8845_usbcon_printf("[sns] ADSP QRTR NEW_SERVER SNS_CLIENT_SVC (0x190): node=%u port=0x%x inst=0x%x\r\n",
                                 node, port, inst);
        }
        return;
    }

    if (h.type == kQrtrTypeData) {
        gSns->qrtrDataCnt++;
        if (h.confirmRx && gSns->ipcrtrChan) {
            uint8_t rtx[52];
            buildQrtrResumeTx(h.srcNode, h.srcPort, h.dstPort, rtx);
            (void)opd2515_glink_send(gSns->ipcrtrChan, rtx, sizeof(rtx));
        }
        const uint8_t *pay = data + kQrtrHdrSize;
        if (h.dstPort == kServlocPort) {
            handleServlocReq(h.srcNode, h.srcPort, pay, h.size);
        } else if (h.dstPort == kSnsClientPort) {
            handleSnsQmiData(pay, h.size);
        }
    }
}

// ---- ADSP GLINK "fastrpcglink-apps-dsp" Callbacks ----
static void frpcStateCb(void *, int up) {
    if (!gSns) return;
    __atomic_store_n(&gSns->frpcUp, up ? 1u : 0u, __ATOMIC_RELEASE);
    sm8845_usbcon_printf("[sns] ADSP fastrpcglink-apps-dsp state=%s\r\n", up ? "UP" : "DOWN");
}

static void frpcRecvCb(void *, const uint8_t *data, uint32_t len) {
    if (!gSns || len < 12u) return;
    uint64_t ctx = rdLe64(data);
    int32_t  ret = static_cast<int32_t>(rdLe32(data + 8u));
    gSns->frpcRspCtx = ctx;
    gSns->frpcRspRet = ret;
    __atomic_fetch_add(&gSns->frpcRspSeq, 1u, __ATOMIC_ACQ_REL);
}

// ---- SMMU compute-cb@1 (CB9+, dma-coherent AttrIndx=1, SID 0x1003/0x80 & 0x1043/0x20) ----
static bool frpcUfsCensus(uint32_t out[4], const char *tag, const uint32_t *compare) {
    volatile uint8_t *base = gSns->smmu.va;
    uint32_t smr0  = mmioRd32(base, 0x800u);
    uint32_t s2cr0 = mmioRd32(base, 0xc00u);
    uint32_t bank  = s2cr0 & 0xffu;
    bool routed = (((s2cr0 >> 16) & 3u) == 0u) && (bank < gSns->smmuNcb) &&
                  (static_cast<uint64_t>(gSns->smmuNpage + bank + 1u) * gSns->smmuPage <= kSmmuSize);
    uint32_t sctlr = routed ? mmioRd32(base, static_cast<uint64_t>(gSns->smmuNpage + bank) * gSns->smmuPage) : 0u;
    uint32_t ttbr0 = routed ? mmioRd32(base, static_cast<uint64_t>(gSns->smmuNpage + bank) * gSns->smmuPage + 0x20u) : 0u;
    out[0] = smr0; out[1] = s2cr0; out[2] = sctlr; out[3] = ttbr0;
    const char *cmp = !compare ? "" : (memcmp(out, compare, 16u) == 0 ? " (UNCHANGED)" : " (CHANGED!)");
    sm8845_usbcon_printf("[sns] smmu UFS %s: SMR0=0x%08x S2CR0=0x%08x CB%u SCTLR=0x%08x%s\r\n",
                         tag, smr0, s2cr0, routed ? bank : 0u, sctlr, cmp);
    return smr0 != 0xffffffffu && s2cr0 != 0xffffffffu;
}

static bool frpcBankIsFree(uint32_t bank) {
    if (isForbiddenSmmuBank(bank) || bank >= gSns->smmuNcb) return false;
    uint64_t cbOff = static_cast<uint64_t>(gSns->smmuNpage + bank) * gSns->smmuPage;
    if (cbOff + gSns->smmuPage > kSmmuSize) return false;
    volatile uint8_t *base = gSns->smmu.va;
    uint32_t lim = gSns->smmuNsmr < 128u ? gSns->smmuNsmr : 128u;
    for (uint32_t i = 0u; i < lim; ++i) {
        uint32_t smr  = mmioRd32(base, 0x800u + 4u * i);
        uint32_t s2cr = mmioRd32(base, 0xc00u + 4u * i);
        if ((smr >> 31) && (((s2cr >> 16) & 3u) == 0u) && ((s2cr & 0xffu) == bank)) return false;
    }
    uint32_t sctlr = mmioRd32(base, cbOff);
    uint32_t cbar  = mmioRd32(base, gSns->smmuPage + 4u * bank);
    uint32_t fsr   = mmioRd32(base, cbOff + 0x58u);
    return ((sctlr & 1u) == 0u) && (cbar == 0u || cbar == kFrpcCbar) && ((fsr & 0xc00001feu) == 0u);
}

static void frpcTlbSync() {
    mmioWr32(gSns->smmu.va, gSns->smmuCbOff + 0x610u, gSns->smmuBank);
    mmioWr32(gSns->smmu.va, gSns->smmuCbOff + 0x7f0u, 0u);
    for (unsigned i = 0u; i < 1000u && (mmioRd32(gSns->smmu.va, gSns->smmuCbOff + 0x7f4u) & 1u); ++i) {
        IODelay(10);
    }
}

__attribute__((noinline))
static void frpcSmmuDown() {
    if (!gSns || !__atomic_load_n(&gSns->smmuLive, __ATOMIC_ACQUIRE) || !gSns->smmu.va) return;
    volatile uint8_t *base = gSns->smmu.va;
    uint32_t fsr = mmioRd32(base, gSns->smmuCbOff + 0x58u);
    sm8845_usbcon_printf("[sns] frpc smmu teardown: CB%u FSR=0x%08x\r\n", gSns->smmuBank, fsr);
    // SMR VALID off first, then S2CR, then CB SCTLR=0 + TLB + page regs. NEVER write CBAR=0!
    mmioWr32(base, 0x800u + 4u * gSns->smmuSmr, gSns->foundSmr[0]);
    mmioWr32(base, 0x800u + 4u * (gSns->smmuSmr + 1u), gSns->foundSmr[1]);
    mmioWr32(base, 0xc00u + 4u * gSns->smmuSmr, gSns->foundS2cr[0]);
    mmioWr32(base, 0xc00u + 4u * (gSns->smmuSmr + 1u), gSns->foundS2cr[1]);
    mmioWr32(base, gSns->smmuCbOff + 0x00u, 0u);
    frpcTlbSync();
    if (fsr) mmioWr32(base, gSns->smmuCbOff + 0x58u, fsr);
    mmioWr32(base, gSns->smmuCbOff + 0x20u, 0u);
    mmioWr32(base, gSns->smmuCbOff + 0x24u, 0u);
    mmioWr32(base, gSns->smmuCbOff + 0x30u, 0u);
    mmioWr32(base, gSns->smmuCbOff + 0x10u, 0u);
    mmioWr32(base, gSns->smmuCbOff + 0x38u, 0u);
    __atomic_store_n(&gSns->smmuLive, 0u, __ATOMIC_RELEASE);
    uint32_t ufsAfter[4] = {};
    (void)frpcUfsCensus(ufsAfter, "after-teardown", gSns->ufsBefore);
}

__attribute__((noinline))
static bool frpcSmmuUp() {
    if (!gSns) return false;
    if (__atomic_load_n(&gSns->smmuLive, __ATOMIC_ACQUIRE)) return true;
    if (!gSns->smmu.open(kSmmuPhys, kSmmuSize)) {
        sm8845_usbcon_printf("[sns] frpc smmu: map failed\r\n");
        return false;
    }
    volatile uint8_t *base = gSns->smmu.va;
    uint32_t id0 = mmioRd32(base, 0x20u);
    uint32_t id1 = mmioRd32(base, 0x24u);
    gSns->smmuNsmr  = id0 & 0xffu;
    gSns->smmuNcb   = id1 & 0xffu;
    gSns->smmuPage  = (id1 >> 31) ? 0x10000u : 0x1000u;
    gSns->smmuNpage = 1u << (((id1 >> 28) & 7u) + 1u);
    if (!frpcUfsCensus(gSns->ufsBefore, "before", nullptr)) {
        sm8845_usbcon_printf("[sns] frpc smmu: REFUSED (UFS census failed)\r\n");
        return false;
    }

    // Verify streams 0x1003 / 0x1043 are not already routed
    uint32_t lim = gSns->smmuNsmr < 128u ? gSns->smmuNsmr : 128u;
    for (uint32_t i = 0u; i < lim; ++i) {
        uint32_t smr = mmioRd32(base, 0x800u + 4u * i);
        if (smr >> 31) {
            uint32_t id = smr & 0x7fffu, mask = (smr >> 16) & 0x7fffu;
            if (((0x1003u ^ id) & ~mask & 0x7fffu) == 0u || ((0x1043u ^ id) & ~mask & 0x7fffu) == 0u) {
                sm8845_usbcon_printf("[sns] frpc smmu: stream 0x1003/0x1043 already matched by SMR[%u]=0x%08x\r\n", i, smr);
                return false;
            }
        }
    }

    // Allocate DMA page tables + 64 KiB buffer once
    if (!gSns->ptDesc) {
        gSns->ptDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) | kIOMemoryPhysicallyContiguous,
            0x4000u, 0x000000ffffffffffULL);
        if (!gSns->ptDesc || gSns->ptDesc->prepare() != kIOReturnSuccess) return false;
        gSns->ptVa = static_cast<uint8_t *>(gSns->ptDesc->getBytesNoCopy());
        IOByteCount segLen = 0;
        gSns->ptPa = gSns->ptDesc->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
        if (!gSns->ptVa || !gSns->ptPa || segLen < 0x3000u) return false;
    }
    if (!gSns->dmaDesc) {
        gSns->dmaDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, static_cast<IOOptionBits>(kIODirectionInOut),
            kFrpcBufSize, 0x000000ffffffffffULL);
        if (!gSns->dmaDesc || gSns->dmaDesc->prepare() != kIOReturnSuccess) return false;
        gSns->dmaVa = static_cast<uint8_t *>(gSns->dmaDesc->getBytesNoCopy());
        if (!gSns->dmaVa) return false;
    }

    // Pick first free writable CB in [9..77] (strictly skipping CB0/3/7/8/78/79)
    uint32_t bank = 0u;
    for (uint32_t b = 9u; b < gSns->smmuNcb && b < 78u; ++b) {
        if (!frpcBankIsFree(b)) continue;
        mmioWr32(base, gSns->smmuPage + 0x800u + 4u * b, 1u);
        mmioWr32(base, gSns->smmuPage + 4u * b, kFrpcCbar);
        if (mmioRd32(base, gSns->smmuPage + 4u * b) == kFrpcCbar) {
            bank = b;
            break;
        }
    }
    if (!bank) {
        sm8845_usbcon_printf("[sns] frpc smmu: no free writable CB in [9..77]\r\n");
        return false;
    }
    gSns->smmuBank  = bank;
    gSns->smmuCbOff = static_cast<uint64_t>(gSns->smmuNpage + bank) * gSns->smmuPage;

    // Build L1/L2/L3 page tables with AttrIndx=1 (WB-RWA 0xff, dma-coherent)
    bzero(gSns->ptVa, 0x3000u);
    bzero(gSns->dmaVa, kFrpcBufSize);
    uint64_t *l1 = reinterpret_cast<uint64_t *>(gSns->ptVa + 0x0000u);
    uint64_t *l2 = reinterpret_cast<uint64_t *>(gSns->ptVa + 0x1000u);
    uint64_t *l3 = reinterpret_cast<uint64_t *>(gSns->ptVa + 0x2000u);
    uint64_t pa1 = gSns->ptPa, pa2 = gSns->ptPa + 0x1000ULL, pa3 = gSns->ptPa + 0x2000ULL;
    l1[(kFrpcIova >> 30) & 0x1ffu] = pa2 | 3ULL;
    l2[(kFrpcIova >> 21) & 0x1ffu] = pa3 | 3ULL;
    for (uint32_t i = 0u; i < kFrpcBufSize / 4096u; ++i) {
        IOByteCount seg = 0;
        uint64_t pa = gSns->dmaDesc->getPhysicalSegment(static_cast<IOByteCount>(i) * 4096u, &seg, kIOMemoryMapperNone);
        // Page | AF | ISH | RW unpriv | AttrIndx=1 (WB-RWA dma-coherent) | nG | UXN+PXN
        l3[((kFrpcIova >> 12) & 0x1ffu) + i] =
            (pa & 0xfffffffff000ULL) | 3ULL | (1ULL << 10) | (3ULL << 8) | (1ULL << 6) |
            (1ULL << 2) | (1ULL << 11) | (3ULL << 53);
    }
    cleanDcache(gSns->ptVa, 0x3000u);
    cleanDcache(gSns->dmaVa, kFrpcBufSize);

    // Program CB registers
    mmioWr32(base, gSns->smmuCbOff + 0x10u, 2u); // TCR2: 40-bit PA
    mmioWr32(base, gSns->smmuCbOff + 0x20u, static_cast<uint32_t>(pa1));
    mmioWr32(base, gSns->smmuCbOff + 0x24u, static_cast<uint32_t>(pa1 >> 32) | (bank << 16));
    mmioWr32(base, gSns->smmuCbOff + 0x30u, (1u << 23) | (3u << 12) | (1u << 10) | (1u << 8) | 32u);
    mmioWr32(base, gSns->smmuCbOff + 0x38u, 0x44u | (0xffu << 8) | (0x04u << 16) | (0xf4u << 24));
    mmioWr32(base, gSns->smmuCbOff + 0x3cu, 0u);
    frpcTlbSync();
    uint32_t staleFsr = mmioRd32(base, gSns->smmuCbOff + 0x58u);
    if (staleFsr) mmioWr32(base, gSns->smmuCbOff + 0x58u, staleFsr);
    mmioWr32(base, gSns->smmuCbOff + 0x00u, (1u << 12) | (1u << 5) | (1u << 2) | (1u << 1) | 1u);

    // Program free SMR pair >= 14 for compute-cb@1: <0x1003 0x80> and <0x1043 0x20>
    const uint32_t want[2] = { (1u << 31) | (0x80u << 16) | 0x1003u, (1u << 31) | (0x20u << 16) | 0x1043u };
    bool paired = false;
    for (uint32_t at = 14u; isValidFastRpcSmrStart(at, lim); ++at) {
        uint32_t f0 = mmioRd32(base, 0x800u + 4u * at);
        uint32_t f1 = mmioRd32(base, 0x800u + 4u * (at + 1u));
        if ((f0 >> 31) || (f1 >> 31)) continue;
        uint32_t s0 = mmioRd32(base, 0xc00u + 4u * at);
        uint32_t s1 = mmioRd32(base, 0xc00u + 4u * (at + 1u));
        mmioWr32(base, 0xc00u + 4u * at, bank);
        mmioWr32(base, 0xc00u + 4u * (at + 1u), bank);
        mmioWr32(base, 0x800u + 4u * at, want[0]);
        mmioWr32(base, 0x800u + 4u * (at + 1u), want[1]);
        if (mmioRd32(base, 0x800u + 4u * at) == want[0] &&
            mmioRd32(base, 0x800u + 4u * (at + 1u)) == want[1]) {
            gSns->smmuSmr = at;
            gSns->foundSmr[0] = f0; gSns->foundSmr[1] = f1;
            gSns->foundS2cr[0] = s0; gSns->foundS2cr[1] = s1;
            paired = true;
            break;
        }
        mmioWr32(base, 0x800u + 4u * at, f0);
        mmioWr32(base, 0x800u + 4u * (at + 1u), f1);
        mmioWr32(base, 0xc00u + 4u * at, s0);
        mmioWr32(base, 0xc00u + 4u * (at + 1u), s1);
    }
    if (!paired) {
        mmioWr32(base, gSns->smmuCbOff + 0x00u, 0u);
        sm8845_usbcon_printf("[sns] frpc smmu: no free SMR pair accepted 0x1003/0x1043\r\n");
        return false;
    }

    __atomic_store_n(&gSns->smmuLive, 1u, __ATOMIC_RELEASE);
    uint64_t dspBase = kFrpcIova | (static_cast<uint64_t>(kFrpcSessionSid) << kFrpcSidPos);
    sm8845_usbcon_printf("[sns] frpc smmu UP: CB%u SMR[%u/%u]=0x%08x/0x%08x DSP=0x%llx FSR=0x%x\r\n",
                         bank, gSns->smmuSmr, gSns->smmuSmr + 1u, want[0], want[1],
                         (unsigned long long)dspBase, mmioRd32(base, gSns->smmuCbOff + 0x58u));
    return true;
}

// ---- FastRPC Invoke Engine ----
struct FrpcBuf {
    void *ptr;
    uint32_t len;
};

__attribute__((noinline))
static int32_t frpcInvoke(uint32_t clientId, uint32_t handle, uint32_t method,
                          const FrpcBuf *in, uint32_t nin,
                          const FrpcBuf *out, uint32_t nout,
                          uint32_t slot, uint32_t spanPages,
                          uint32_t waitMs, bool keepWaitingOnStop) {
    if (!gSns || !gSns->frpcChan || !__atomic_load_n(&gSns->frpcUp, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&gSns->smmuLive, __ATOMIC_ACQUIRE)) {
        return INT32_MIN;
    }
    const uint32_t n = nin + nout;
    if (n > 8u || slot + spanPages > (kFrpcBufSize / 4096u)) return INT32_MIN;

    uint8_t *b = gSns->dmaVa + static_cast<size_t>(slot) * 0x1000u;
    const uintptr_t va = reinterpret_cast<uintptr_t>(b);
    const uint64_t dsp = (kFrpcIova + static_cast<uint64_t>(slot) * 0x1000ULL) |
                         (static_cast<uint64_t>(kFrpcSessionSid) << kFrpcSidPos);
    const uint32_t spanBytes = spanPages * 0x1000u;
    const uint32_t meta = 40u * n + 8u * 16u + 4u * 64u + 4u;
    uint32_t off = (meta + 127u) & ~127u;

    bzero(b, spanBytes);
    for (uint32_t i = 0u; i < n; ++i) {
        const FrpcBuf &x = (i < nin) ? in[i] : out[i - nin];
        uint64_t pv = 0u, page = 0u, pages = 0u;
        if (x.len != 0u) {
            off = (off + 127u) & ~127u;
            if (off + x.len > spanBytes) return INT32_MIN;
            pv = static_cast<uint64_t>(va + off);
            page = (dsp + off) & ~0xfffULL;
            pages = (((dsp + off + x.len - 1ULL) & ~0xfffULL) - page) / 0x1000ULL + 1ULL;
            if (i < nin && x.ptr) memcpy(b + off, x.ptr, x.len);
            off += x.len;
        }
        wrLe64(b + 16u * i, pv);
        wrLe64(b + 16u * i + 8u, x.len);
        wrLe32(b + 16u * n + 8u * i, x.len ? 1u : 0u);
        wrLe32(b + 16u * n + 8u * i + 4u, i);
        wrLe64(b + 24u * n + 16u * i, page);
        wrLe64(b + 24u * n + 16u * i + 8u, pages * 0x1000ULL);
    }
    cleanDcache(b, spanBytes);

    gSns->frpcSeq++;
    uint64_t ctx = (static_cast<uint64_t>((slot + 1u) & 0xffu) << 8) |
                   (static_cast<uint64_t>(gSns->frpcSeq) << 16) | kFrpcPdSensors;
    uint32_t sc = ((method & 0x1fu) << 24) | ((nin & 0xffu) << 16) | ((nout & 0xffu) << 8);
    uint32_t w[10] = {
        clientId, 1001u,
        static_cast<uint32_t>(ctx), static_cast<uint32_t>(ctx >> 32),
        handle, sc,
        static_cast<uint32_t>(dsp), static_cast<uint32_t>(dsp >> 32),
        (off + 0xfffu) & ~0xfffu, 0u
    };

    uint32_t seq = __atomic_load_n(&gSns->frpcRspSeq, __ATOMIC_ACQUIRE);
    if (opd2515_glink_send(gSns->frpcChan, w, sizeof(w)) != 0) return INT32_MIN;
    __atomic_store_n(&gSns->frpcOutstanding, 1u, __ATOMIC_RELEASE);

    uint64_t t0 = nowMs();
    for (;;) {
        uint32_t cur = __atomic_load_n(&gSns->frpcRspSeq, __ATOMIC_ACQUIRE);
        if (cur != seq) {
            seq = cur;
            if (gSns->frpcRspCtx != ctx) continue;
            __atomic_store_n(&gSns->frpcOutstanding, 0u, __ATOMIC_RELEASE);
            cleanDcache(b, spanBytes);
            off = (meta + 127u) & ~127u;
            for (uint32_t i = 0u; i < n; ++i) {
                const FrpcBuf &x = (i < nin) ? in[i] : out[i - nin];
                if (x.len != 0u) {
                    off = (off + 127u) & ~127u;
                    if (i >= nin && x.ptr) memcpy(x.ptr, b + off, x.len);
                    off += x.len;
                }
            }
            return gSns->frpcRspRet;
        }
        if (__atomic_load_n(&gSns->frpcStopReq, __ATOMIC_ACQUIRE)) return INT32_MIN;
        if (!keepWaitingOnStop && (nowMs() - t0) >= waitMs) return INT32_MIN;
        IOSleep(keepWaitingOnStop ? 5 : 2);
    }
}

// ---- Read-Only apps_std Handler ----
__attribute__((noinline))
static uint32_t handleAppsStd(uint32_t method, const uint8_t *const *p, const uint32_t *s,
                              uint32_t got, uint32_t nout, uint32_t *res) {
    uint32_t po[24];
    bzero(po, sizeof(po));
    const void *pp[4] = { po, gSns->frpcData, nullptr, nullptr };
    uint32_t sz[4] = { 0u, 0u, 0u, 0u };
    *res = kAeeEUnsupported;

    if (method == 19u && got >= 5u) { // fopen_with_env(env, delim, name, mode) -> fd
        uint32_t el = s[1] < sizeof(gSns->tmpEnv) - 1u ? s[1] : (uint32_t)sizeof(gSns->tmpEnv) - 1u;
        uint32_t nl = s[3] < sizeof(gSns->tmpName) - 1u ? s[3] : (uint32_t)sizeof(gSns->tmpName) - 1u;
        uint32_t ml = s[4] < sizeof(gSns->tmpMode) - 1u ? s[4] : (uint32_t)sizeof(gSns->tmpMode) - 1u;
        memcpy(gSns->tmpEnv, p[1], el); gSns->tmpEnv[el] = '\0';
        memcpy(gSns->tmpName, p[3], nl); gSns->tmpName[nl] = '\0';
        memcpy(gSns->tmpMode, p[4], ml); gSns->tmpMode[ml] = '\0';
        sz[0] = 4u;

        bool isWrite = (gSns->tmpMode[0] == 'w' || gSns->tmpMode[0] == 'a' || strchr(gSns->tmpMode, '+') != nullptr);
        bool isDir = false;
        const uint8_t *fdata = nullptr;
        uint32_t fsize = 0u;

        if (isWrite) {
            *res = kAeeEUnsupported;
            if (gSns->frpcOpenFails < 12u) {
                sm8845_usbcon_printf("[sns] apps_std fopen REFUSED write: '%s' mode='%s'\r\n", gSns->tmpName, gSns->tmpMode);
            }
            gSns->frpcOpenFails++;
        } else if (!mapDspPathToVirtual(gSns->tmpEnv, gSns->tmpName, gSns->tmpVpath, sizeof(gSns->tmpVpath), &isDir) || isDir) {
            *res = isDir ? kAeeEFailed : kAeeEBadParm;
            gSns->frpcOpenFails++;
            if (gSns->frpcOpenFails <= 64u) {
                sm8845_usbcon_printf("[sns] apps_std fopen UNMAPPED: '%s' (env='%s')\r\n", gSns->tmpName, gSns->tmpEnv);
            }
        } else if (!lookupSensorRegFile(gSns->regBlob, gSns->regBlobSize,
                                        gSns->tmpVpath, &fdata, &fsize)) {
            *res = kAeeEFailed;
            gSns->frpcOpenFails++;
            if (gSns->frpcOpenFails <= 64u) {
                sm8845_usbcon_printf("[sns] apps_std fopen MISS: '%s' -> '%s'\r\n", gSns->tmpName, gSns->tmpVpath);
            }
        } else {
            uint32_t f = 0u;
            while (f < 24u && gSns->fds[f].used) ++f;
            if (f >= 24u) {
                *res = kAeeEFailed;
            } else {
                gSns->fds[f] = { fdata, fsize, 0u, true };
                po[0] = f + 1u;
                *res = kAeeSuccess;
                gSns->frpcOpens++;
                if (gSns->frpcOpens <= 12u ||
                    cstrStartsWith(gSns->tmpVpath, "odm/") ||
                    cstrStartsWith(gSns->tmpVpath, "socinfo/")) {
                    sm8845_usbcon_printf("[sns] apps_std fopen OK #%u: '%s' (%u B)\r\n", gSns->frpcOpens, gSns->tmpVpath, fsize);
                }
            }
        }
    } else if (method == 4u && got >= 1u && s[0] >= 8u) { // fread(fd, want) -> written, eof, data[want]
        uint32_t fd = rdLe32(p[0]) - 1u;
        uint32_t want = rdLe32(p[0] + 4u);
        sz[0] = 8u;
        if (want > kFrpcReadMax || fd >= 24u || !gSns->fds[fd].used) {
            *res = kAeeEFailed;
        } else {
            bzero(gSns->frpcData, want);
            FrpcFd &f = gSns->fds[fd];
            uint32_t avail = (f.pos < f.size) ? (f.size - f.pos) : 0u;
            uint32_t n = (want < avail) ? want : avail;
            if (n > 0u) memcpy(gSns->frpcData, f.data + f.pos, n);
            f.pos += n;
            po[0] = n;
            po[1] = (n < want) ? 1u : 0u;
            sz[1] = want; // MUST return full `want` zero-padded bytes!
            *res = kAeeSuccess;
            gSns->frpcReads++;
            gSns->frpcReadBytes += n;
        }
    } else if (method == 9u && got >= 1u && s[0] >= 12u) { // fseek(fd, off, whence)
        uint32_t fd = rdLe32(p[0]) - 1u;
        int32_t off = static_cast<int32_t>(rdLe32(p[0] + 4u));
        uint32_t whence = rdLe32(p[0] + 8u);
        if (fd >= 24u || !gSns->fds[fd].used || whence > 2u) {
            *res = kAeeEFailed;
        } else {
            int64_t base = (whence == 0u) ? 0 : (whence == 1u ? (int64_t)gSns->fds[fd].pos : (int64_t)gSns->fds[fd].size);
            int64_t np = base + off;
            if (np < 0) *res = kAeeEFailed;
            else { gSns->fds[fd].pos = (uint32_t)np; *res = kAeeSuccess; }
        }
    } else if (method == 3u && got >= 1u && s[0] >= 4u) { // fclose(fd)
        uint32_t fd = rdLe32(p[0]) - 1u;
        *res = (fd < 24u && gSns->fds[fd].used) ? kAeeSuccess : kAeeEFailed;
        if (fd < 24u) gSns->fds[fd].used = false;
    } else if (method == 2u && got >= 1u && s[0] >= 4u) { // flen(fd) -> u64 size
        uint32_t fd = rdLe32(p[0]) - 1u;
        sz[0] = 8u;
        if (fd < 24u && gSns->fds[fd].used) {
            wrLe64(reinterpret_cast<uint8_t *>(po), gSns->fds[fd].size);
            *res = kAeeSuccess;
        } else {
            *res = kAeeEFailed;
        }
    } else if (method == 31u && got >= 2u) { // stat(name) -> 96B
        uint32_t nl = s[1] < sizeof(gSns->tmpName) - 1u ? s[1] : (uint32_t)sizeof(gSns->tmpName) - 1u;
        memcpy(gSns->tmpName, p[1], nl); gSns->tmpName[nl] = '\0';
        sz[0] = 96u;
        gSns->frpcStats++;
        bool isDir = false;
        const uint8_t *fdata = nullptr;
        uint32_t fsize = 0u;
        if (!mapDspPathToVirtual(nullptr, gSns->tmpName, gSns->tmpVpath, sizeof(gSns->tmpVpath), &isDir)) {
            *res = kAeeEFailed;
            gSns->frpcStatMisses++;
            if (gSns->frpcStatMisses <= 64u) {
                sm8845_usbcon_printf("[sns] apps_std stat UNMAPPED #%u: '%s'\r\n", gSns->frpcStatMisses, gSns->tmpName);
            }
        } else if (isDir || lookupSensorRegFile(gSns->regBlob, gSns->regBlobSize,
                                                gSns->tmpVpath, &fdata, &fsize)) {
            uint8_t *b = reinterpret_cast<uint8_t *>(po);
            wrLe64(b + 16u, static_cast<uint64_t>(gSns->frpcStats + 1u)); // ino
            po[6] = isDir ? 040555u : 0100444u; // mode
            po[7] = 1u;                         // nlink
            wrLe64(b + 40u, isDir ? 0ULL : static_cast<uint64_t>(fsize));
            *res = kAeeSuccess;
            if (gSns->frpcStats <= 16u || cstrStartsWith(gSns->tmpVpath, "odm/")) {
                sm8845_usbcon_printf("[sns] apps_std stat OK #%u: '%s' (%s %u B)\r\n",
                                     gSns->frpcStats, gSns->tmpName, isDir ? "dir" : "file", fsize);
            }
        } else {
            *res = kAeeEFailed;
            gSns->frpcStatMisses++;
            if (gSns->frpcStatMisses <= 64u) {
                sm8845_usbcon_printf("[sns] apps_std stat MISS #%u: '%s' -> '%s'\r\n",
                                     gSns->frpcStatMisses, gSns->tmpName, gSns->tmpVpath);
            }
        }
    } else {
        sm8845_usbcon_printf("[sns] apps_std unsupported method=%u (got=%u nout=%u)\r\n", method, got, nout);
    }

    if (*res != kAeeSuccess) {
        bzero(sz, sizeof(sz));
        sz[0] = (method == 19u) ? 4u : (method == 4u || method == 2u) ? 8u : (method == 31u) ? 96u : 0u;
        if (method == 4u && got >= 1u && s[0] >= 8u) {
            uint32_t want = rdLe32(p[0] + 4u);
            if (want <= kFrpcReadMax) {
                sz[1] = want;
                bzero(gSns->frpcData, want);
            }
        }
    }
    return frpcEnc(gSns->frpcRetEnc, sizeof(gSns->frpcRetEnc), pp, sz, nout < 4u ? nout : 4u);
}

static void loadRegArchiveIfNeeded() {
    if (!gSns || gSns->regBlob) return;
    void *hdl = nullptr;
    uint64_t sz = 0;
    int err = -1;
    const char *usedPath = nullptr;
    for (size_t i = 0; i < sizeof(kSensorsRegVfsPaths) / sizeof(kSensorsRegVfsPaths[0]); ++i) {
        err = opd2515_vfs_fw_open(kSensorsRegVfsPaths[i], &hdl, &sz);
        if (err == 0 && sz >= kRegHeaderSize && sz <= 2u * 1024u * 1024u) {
            usedPath = kSensorsRegVfsPaths[i];
            break;
        }
        if (hdl) { opd2515_vfs_fw_close(hdl); hdl = nullptr; }
    }
    if (!usedPath) {
        sm8845_usbcon_printf("[sns] VFS open sensors_registry.bin failed (last err=%d sz=%llu)\r\n",
                             err, (unsigned long long)sz);
        return;
    }
    uint8_t *buf = static_cast<uint8_t *>(IOMallocData(static_cast<vm_size_t>(sz)));
    if (!buf) {
        opd2515_vfs_fw_close(hdl);
        return;
    }
    err = opd2515_vfs_fw_read(hdl, 0, buf, static_cast<size_t>(sz));
    opd2515_vfs_fw_close(hdl);
    if (err != 0 || memcmp(buf, "OPDSNSR1", 8) != 0) {
        IOFreeData(buf, static_cast<vm_size_t>(sz));
        sm8845_usbcon_printf("[sns] VFS read/magic failed (err=%d)\r\n", err);
        return;
    }
    gSns->regBlob = buf;
    gSns->regBlobSize = sz;
    sm8845_usbcon_printf("[sns] loaded VFS sensor registry (%s): %llu B (%u files)\r\n",
                         usedPath, (unsigned long long)sz, rdLe32(buf + 8u));
}

// ---- FastRPC Background Reverse-Tunnel Thread ----
static void frpcWorkerThread(void *, wait_result_t) {
    loadRegArchiveIfNeeded();
    sm8845_usbcon_printf("[sns] frpc attach starting (regArchive=%llu B)...\r\n",
                         (unsigned long long)gSns->regBlobSize);
    if (!__atomic_load_n(&gSns->frpcUp, __ATOMIC_ACQUIRE)) {
        sm8845_usbcon_printf("[sns] frpc attach FAILED: fastrpcglink-apps-dsp not UP\r\n");
        __atomic_store_n(&gSns->frpcThreadRunning, 0u, __ATOMIC_RELEASE);
        thread_terminate(current_thread());
        return;
    }
    if (!frpcSmmuUp()) {
        __atomic_store_n(&gSns->frpcThreadRunning, 0u, __ATOMIC_RELEASE);
        thread_terminate(current_thread());
        return;
    }

    // 1. INIT_ATTACH (SENSORS_PD = 2, client_id = 1)
    uint32_t cid = 1u;
    FrpcBuf attachIn = { &cid, sizeof(cid) };
    int32_t r = frpcInvoke(0u, kFrpcHandleInit, kFrpcRmidAttach, &attachIn, 1u, nullptr, 0u, 0u, 1u, 3000u, false);
    if (r != 0) {
        sm8845_usbcon_printf("[sns] frpc INIT_ATTACH(PD=2) FAILED rc=%d\r\n", r);
        if (!__atomic_load_n(&gSns->frpcOutstanding, __ATOMIC_ACQUIRE)) frpcSmmuDown();
        __atomic_store_n(&gSns->frpcThreadRunning, 0u, __ATOMIC_RELEASE);
        thread_terminate(current_thread());
        return;
    }
    __atomic_store_n(&gSns->frpcAttached, 1u, __ATOMIC_RELEASE);
    sm8845_usbcon_printf("[sns] frpc INIT_ATTACH(PD=2) PASS!\r\n");

    // 2. remotectl_open("adsp_default_listener")
    static const char kLstName[] = "adsp_default_listener";
    uint32_t openInP[2] = { sizeof(kLstName), 256u };
    uint32_t openOutP[2] = { 0u, 0u };
    bzero(gSns->frpcErrBuf, sizeof(gSns->frpcErrBuf));
    FrpcBuf openIn[2]  = { { openInP, sizeof(openInP) }, { const_cast<char *>(kLstName), sizeof(kLstName) } };
    FrpcBuf openOut[2] = { { openOutP, sizeof(openOutP) }, { gSns->frpcErrBuf, 256u } };
    r = frpcInvoke(1u, 0u, 0u, openIn, 2u, openOut, 2u, 4u, 1u, 3000u, false);
    if (r != 0 || openOutP[1] != 0u) {
        sm8845_usbcon_printf("[sns] frpc remotectl_open(listener) FAILED rc=%d dlerr=0x%x\r\n", r, openOutP[1]);
        __atomic_store_n(&gSns->frpcThreadRunning, 0u, __ATOMIC_RELEASE);
        thread_terminate(current_thread());
        return;
    }
    uint32_t lstHdl = openOutP[0];

    // 3. adsp_default_listener_register + adsp_listener_init2
    r = frpcInvoke(1u, lstHdl, 0u, nullptr, 0u, nullptr, 0u, 5u, 1u, 3000u, false);
    if (r != 0) {
        sm8845_usbcon_printf("[sns] frpc listener_register FAILED rc=%d\r\n", r);
        __atomic_store_n(&gSns->frpcThreadRunning, 0u, __ATOMIC_RELEASE);
        thread_terminate(current_thread());
        return;
    }
    r = frpcInvoke(1u, kFrpcHandleListener, 3u, nullptr, 0u, nullptr, 0u, 2u, 1u, 3000u, false);
    if (r != 0) {
        sm8845_usbcon_printf("[sns] frpc listener_init2 FAILED rc=%d\r\n", r);
        __atomic_store_n(&gSns->frpcThreadRunning, 0u, __ATOMIC_RELEASE);
        thread_terminate(current_thread());
        return;
    }
    sm8845_usbcon_printf("[sns] frpc reverse-tunnel READY (serving RO apps_std)\r\n");

    // 4. Reverse-tunnel next2 loop (stays resident serving ADSP until frpcStopReq)
    uint32_t rctx = 0u, res = 0xffffffffu, retLen = 0u;
    while (!__atomic_load_n(&gSns->frpcStopReq, __ATOMIC_ACQUIRE)) {
        uint32_t pin[4] = { rctx, res, retLen, sizeof(gSns->frpcInBufs) };
        uint32_t pout[4] = { 0u, 0u, 0u, 0u };
        bzero(gSns->frpcInBufs, sizeof(gSns->frpcInBufs));
        FrpcBuf nin[2]  = { { pin, sizeof(pin) }, { gSns->frpcRetEnc, retLen } };
        FrpcBuf nout[2] = { { pout, sizeof(pout) }, { gSns->frpcInBufs, sizeof(gSns->frpcInBufs) } };

        r = frpcInvoke(1u, kFrpcHandleListener, 4u, nin, 2u, nout, 2u, 6u, 10u, 0u, true);
        if (r != 0) break;

        uint32_t method  = (pout[2] >> 24) & 0x1fu;
        uint32_t nInArg  = (pout[2] >> 16) & 0xffu;
        uint32_t nOutArg = (pout[2] >> 8)  & 0xffu;
        uint32_t inLen   = pout[3] < sizeof(gSns->frpcInBufs) ? pout[3] : (uint32_t)sizeof(gSns->frpcInBufs);

        const uint8_t *argP[8] = {};
        uint32_t argS[8] = {};
        uint32_t got = frpcDec(gSns->frpcInBufs, inLen, nInArg, argP, argS);

        rctx   = pout[0];
        res    = 0xffffffffu;
        retLen = 0u;
        gSns->frpcReqsServed++;

        if (pout[1] == 0u && method == 0u && got >= 2u) { // apps_remotectl open
            uint32_t po[2] = { 0u, 0u };
            uint32_t sz[2] = { sizeof(po), 0u };
            bzero(gSns->frpcErrBuf, sizeof(gSns->frpcErrBuf));
            const void *pp[2] = { po, gSns->frpcErrBuf };
            char nm[32];
            bzero(nm, sizeof(nm));
            uint32_t nml = argS[1] < sizeof(nm) - 1u ? argS[1] : (uint32_t)sizeof(nm) - 1u;
            memcpy(nm, argP[1], nml);
            uint32_t h = cstrEq(nm, "apps_std") ? 1u : (cstrEq(nm, "apps_mem") ? 2u : 0u);
            po[0] = h;
            po[1] = h ? 0u : 0xffffffffu;
            if (argS[0] >= 8u) {
                uint32_t el = rdLe32(argP[0] + 4u);
                sz[1] = el < sizeof(gSns->frpcErrBuf) ? el : (uint32_t)sizeof(gSns->frpcErrBuf);
            }
            retLen = frpcEnc(gSns->frpcRetEnc, sizeof(gSns->frpcRetEnc), pp, sz, nOutArg < 2u ? nOutArg : 2u);
            res = h ? 0u : 0xffffffffu;
            sm8845_usbcon_printf("[sns] frpc remotectl open('%s') -> hdl=%u\r\n", nm, h);
        } else if (pout[1] == 0u && method == 1u) { // apps_remotectl close
            uint32_t po[1] = { 0u };
            uint32_t sz[2] = { 4u, 0u };
            const void *pp[2] = { po, nullptr };
            retLen = frpcEnc(gSns->frpcRetEnc, sizeof(gSns->frpcRetEnc), pp, sz, nOutArg < 2u ? nOutArg : 2u);
            res = 0u;
        } else if (pout[1] == 1u) { // apps_std
            retLen = handleAppsStd(method, argP, argS, got, nOutArg, &res);
        } else {
            uint32_t sz[4] = { 0u, 0u, 0u, 0u };
            const void *pp[4] = { nullptr, nullptr, nullptr, nullptr };
            retLen = frpcEnc(gSns->frpcRetEnc, sizeof(gSns->frpcRetEnc), pp, sz, nOutArg < 4u ? nOutArg : 4u);
        }
    }

    sm8845_usbcon_printf("[sns] frpc worker exiting (reqs=%u opens=%u miss=%u reads=%u bytes=%u outstanding=%u)\r\n",
                         gSns->frpcReqsServed, gSns->frpcOpens, gSns->frpcOpenFails,
                         gSns->frpcReads, gSns->frpcReadBytes, gSns->frpcOutstanding);
    if (!__atomic_load_n(&gSns->frpcOutstanding, __ATOMIC_ACQUIRE)) {
        frpcSmmuDown();
        __atomic_store_n(&gSns->frpcAttached, 0u, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&gSns->frpcThreadRunning, 0u, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}

// ---- SNS_CLIENT_SVC (0x190) Helpers ----
static bool sendSnsQmi(uint32_t qlen) {
    uint32_t node = __atomic_load_n(&gSns->snsNode, __ATOMIC_ACQUIRE);
    uint32_t port = __atomic_load_n(&gSns->snsPort, __ATOMIC_ACQUIRE);
    if (!node || !port || !qlen) return false;
    return adspQrtrSendRaw(kQrtrTypeData, kSnsClientPort, node, port, gSns->qmiTxBuf, qlen) == 0;
}

static void snsProbeAllSuids() {
    uint32_t node = __atomic_load_n(&gSns->snsNode, __ATOMIC_ACQUIRE);
    uint32_t port = __atomic_load_n(&gSns->snsPort, __ATOMIC_ACQUIRE);
    if (!node || !port) {
        sm8845_usbcon_printf("[sns] probe: SNS_CLIENT_SVC (0x190) not yet announced on ADSP IPCRTR\r\n");
        return;
    }
    sm8845_usbcon_printf("[sns] probing %u SUIDs on node=%u port=0x%x...\r\n", kKindCount, node, port);
    for (uint32_t k = 0u; k < kKindCount; ++k) {
        gSns->slots[k].answered = false;
        uint16_t txn = ++gSns->snsTxn;
        uint32_t qlen = buildSnsSuidQuery(txn, kKindNames[k], gSns->qmiTxBuf, sizeof(gSns->qmiTxBuf), kKindDefaultOnly[k]);
        if (!sendSnsQmi(qlen)) {
            sm8845_usbcon_printf("[sns] probe %s TX failed\r\n", kKindNames[k]);
            continue;
        }
        for (int wait = 0; wait < 80 && !gSns->slots[k].answered; ++wait) IOSleep(10);
        if (!gSns->slots[k].answered) {
            sm8845_usbcon_printf("[sns] SUID %-14s TIMEOUT\r\n", kKindNames[k]);
        }
    }
}

static bool snsSetStream(uint32_t kind, bool enable, uint32_t hz) {
    if (!gSns || kind >= kKindCount || !gSns->slots[kind].found) return false;
    SnsSlot &sl = gSns->slots[kind];
    uint16_t txn = ++gSns->snsTxn;
    uint32_t qlen = 0u;
    if (!enable) {
        qlen = buildSnsDisableReq(txn, sl.low, sl.high, gSns->qmiTxBuf, sizeof(gSns->qmiTxBuf));
    } else if (kKindIsStream[kind]) {
        qlen = buildSnsStreamReq(txn, sl.low, sl.high, hz ? hz : 10u, gSns->qmiTxBuf, sizeof(gSns->qmiTxBuf));
    } else {
        qlen = buildSnsOnChangeReq(txn, sl.low, sl.high, gSns->qmiTxBuf, sizeof(gSns->qmiTxBuf));
    }
    if (!sendSnsQmi(qlen)) return false;
    sl.active = enable;
    return true;
}

static void snsStartDefault(uint32_t hz) {
    if (!gSns->slots[kKindAccel].found && !gSns->slots[kKindDevOrient].found) {
        snsProbeAllSuids();
    }
    gSns->snsAccelHz = (hz >= 1u && hz <= 50u) ? hz : 10u;
    bool okDo  = snsSetStream(kKindDevOrient, true, 0u);
    bool okAcc = snsSetStream(kKindAccel, true, gSns->snsAccelHz);
    int alsKind = -1;
    if (gSns->slots[kKindLight].found)           alsKind = kKindLight;
    else if (gSns->slots[kKindPadWiseRgb].found) alsKind = kKindPadWiseRgb;
    else if (gSns->slots[kKindWiseRgb].found)    alsKind = kKindWiseRgb;
    gSns->activeAlsKind = alsKind;
    bool okAls = (alsKind >= 0) ? snsSetStream(static_cast<uint32_t>(alsKind), true, 0u) : false;
    bool okHall = snsSetStream(kKindHall, true, 0u);
    sm8845_usbcon_printf("[sns] start(%u Hz): device_orient=%d accel=%d als=%d(%s) hall=%d\r\n",
                         gSns->snsAccelHz, okDo ? 1 : 0, okAcc ? 1 : 0, okAls ? 1 : 0,
                         alsKind >= 0 ? kKindNames[alsKind] : "none", okHall ? 1 : 0);
}

static void snsStopAll() {
    for (uint32_t k = 0u; k < kKindCount; ++k) {
        if (gSns->slots[k].active) (void)snsSetStream(k, false, 0u);
    }
    sm8845_usbcon_printf("[sns] stopped all active sensor streams\r\n");
}

static void printStatus() {
    uint32_t fsr = opd2515_sensors_get_cb_fsr();
    sm8845_usbcon_printf(
        "\r\n[sns] status: ipcrtr=%u frpc=%u attached=%u cb=%u fsr=0x%x svcs=%u qrtrRx=%u servloc=%u\r\n"
        "[sns]   sns0x190=node:%u/port:0x%x resp=%u/%u ind=%u frpcReqs=%u opens=%u miss=%u stats=%u(smiss=%u) reads=%u(%uB)\r\n"
        "[sns]   orient=%d(%ddeg) seq=%u fake=%d src=%u sleep=%u flatRej=%u shakeRej=%u hystRej=%u\r\n",
        gSns->ipcrtrUp, gSns->frpcUp, gSns->frpcAttached,
        gSns->smmuLive ? gSns->smmuBank : 0u, fsr,
        gSns->svcCount, gSns->qrtrRxCnt, gSns->servlocReqs,
        gSns->snsNode, gSns->snsPort, gSns->snsRespOk, gSns->snsRespErr, gSns->snsIndCnt,
        gSns->frpcReqsServed, gSns->frpcOpens, gSns->frpcOpenFails, gSns->frpcStats, gSns->frpcStatMisses, gSns->frpcReads, gSns->frpcReadBytes,
        gSns->pubOrient, gSns->pubOrient >= 0 ? gSns->pubOrient * 90 : -1,
        gSns->pubOrientSeq, gSns->fakeOrient, gSns->orientSource, gSns->sleeping,
        gSns->orientFilter.rejectedFlat, gSns->orientFilter.rejectedShake, gSns->orientFilter.rejectedHyst);
    for (uint32_t k = 0u; k < kKindCount; ++k) {
        const SnsSlot &sl = gSns->slots[k];
        if (sl.found || sl.samples) {
            sm8845_usbcon_printf("[sns]   %-14s found=%u on=%u n=%u vals=[%d,%d,%d] acc=%u\r\n",
                                 kKindNames[k], sl.found ? 1u : 0u, sl.active ? 1u : 0u,
                                 sl.samples, sl.lastVals[0], sl.lastVals[1], sl.lastVals[2], sl.lastAcc);
        }
    }
}

static void printRead() {
    const SnsSlot &a = gSns->slots[kKindAccel];
    const SnsSlot &d = gSns->slots[kKindDevOrient];
    const SnsSlot &l = gSns->slots[kKindLight];
    int64_t magSq = (int64_t)a.lastVals[0] * a.lastVals[0] +
                    (int64_t)a.lastVals[1] * a.lastVals[1] +
                    (int64_t)a.lastVals[2] * a.lastVals[2];
    // Integer sqrt of magSq -> milli-m/s^2
    uint64_t x = magSq > 0 ? (uint64_t)magSq : 0ULL;
    uint64_t r = 0, bit = 1ULL << 62;
    while (bit > x) bit >>= 2;
    while (bit != 0) {
        if (x >= r + bit) { x -= r + bit; r = (r >> 1) + bit; }
        else r >>= 1;
        bit >>= 2;
    }
    sm8845_usbcon_printf(
        "\r\n[sns] read: accel=(%d,%d,%d) mm/s2 |a|=%llu mm/s2 (n=%u) device_orient=%d (n=%u) als=%d mlux (n=%u) orient=%d seq=%u\r\n",
        a.lastVals[0], a.lastVals[1], a.lastVals[2], (unsigned long long)r, a.samples,
        d.lastVals[0], d.samples, l.lastVals[0], l.samples,
        gSns->pubOrient, gSns->pubOrientSeq);
}

static void launchFrpcAttach() {
    if (__atomic_load_n(&gSns->frpcThreadRunning, __ATOMIC_ACQUIRE)) {
        sm8845_usbcon_printf("[sns] frpc worker already running (attached=%u)\r\n", gSns->frpcAttached);
        return;
    }
    __atomic_store_n(&gSns->frpcStopReq, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gSns->frpcThreadRunning, 1u, __ATOMIC_RELEASE);
    thread_t th = nullptr;
    if (kernel_thread_start(frpcWorkerThread, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    } else {
        __atomic_store_n(&gSns->frpcThreadRunning, 0u, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("[sns] frpc worker thread start failed\r\n");
    }
}

static void snsAutoStartThread(void *, wait_result_t) {
    // Wait up to 60s for ADSP IPCRTR + FastRPC + SNS_CLIENT_SVC + VFS sensors_registry.bin
    for (uint32_t sec = 0u; sec < 60u; ++sec) {
        IOSleep(1000);
        if (!gSns) break;
        if (__atomic_load_n(&gSns->frpcThreadRunning, __ATOMIC_ACQUIRE)) {
            thread_terminate(current_thread());
            return;
        }
        if (!__atomic_load_n(&gSns->ipcrtrUp, __ATOMIC_ACQUIRE) ||
            !__atomic_load_n(&gSns->frpcUp, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&gSns->snsPort, __ATOMIC_ACQUIRE) == 0u) {
            continue;
        }
        loadRegArchiveIfNeeded();
        if (!gSns->regBlob) continue;

        sm8845_usbcon_printf("[sns] auto-start: VFS registry ready, attaching ADSP SSC sensors...\r\n");
        launchFrpcAttach();
        // Wait up to 6s for FastRPC attach + ODM/vendor registry parse (typically ~1.5s)
        for (uint32_t w = 0u; w < 30u; ++w) {
            IOSleep(200);
            if (__atomic_load_n(&gSns->frpcAttached, __ATOMIC_ACQUIRE) && gSns->frpcOpens >= 65u) {
                IOSleep(800);
                break;
            }
        }
        if (__atomic_load_n(&gSns->frpcAttached, __ATOMIC_ACQUIRE)) {
            snsProbeAllSuids();
            if (!gSns->slots[kKindAccel].found) {
                IOSleep(1500);
                snsProbeAllSuids();
            }
            if (gSns->slots[kKindAccel].found || gSns->slots[kKindDevOrient].found) {
                snsStartDefault(10u);
            }
        }
        break;
    }
    thread_terminate(current_thread());
}

} // namespace

extern "C" void opd2515_sensors_init(void) {
    static bool sInit = false;
    if (sInit) return;
    sInit = true;
    gSnsLock = IOLockAlloc();
    gSns = static_cast<SensorState *>(IOMallocZero(sizeof(SensorState)));
    if (!gSnsLock || !gSns) return;

    orientFilterInit(gSns->orientFilter);
    opd2515_aux::autoBrightnessInit(gSns->alsState, 55u);
    opd2515_aux::hallCoverInit(gSns->hallState, true);
    gSns->activeAlsKind = -1;
    gSns->hallPendingOff = -1;
    uint32_t bootAls = 0u;
    (void)PE_parse_boot_argn("opd-als", &bootAls, sizeof(bootAls));
    if (bootAls != 0u) gSns->alsState.enabled = true;
    gSns->pubOrient  = -1;
    gSns->fakeOrient = -1;
    gSns->snsAccelHz = 10u;

    const OpdGlinkClient ipcrtrCb = { adspIpcrtrStateCb, adspIpcrtrRecvCb };
    gSns->ipcrtrChan = opd2515_glink_register(OPD_EDGE_ADSP, "IPCRTR", 4096u, 8u, 0, &ipcrtrCb, nullptr);

    const OpdGlinkClient frpcCb = { frpcStateCb, frpcRecvCb };
    gSns->frpcChan = opd2515_glink_register(OPD_EDGE_ADSP, "fastrpcglink-apps-dsp", 512u, 8u, 0, &frpcCb, nullptr);

    uint32_t autoSns = 1u;
    (void)PE_parse_boot_argn("opd-sns", &autoSns, sizeof(autoSns));
    if (autoSns != 0u) {
        thread_t ath = nullptr;
        if (kernel_thread_start(snsAutoStartThread, nullptr, &ath) == KERN_SUCCESS) {
            thread_deallocate(ath);
        }
    }
}

extern "C" int opd2515_sensors_handle_s6_cmd(const char *arg) {
    if (!gSns || !arg) return 0;
    if (strcmp(arg, "sns") != 0 && strncmp(arg, "sns ", 4) != 0) return 0;
    const char *sub = (arg[3] == ' ') ? (arg + 4) : "status";
    while (*sub == ' ') ++sub;

    if (strcmp(sub, "status") == 0 || *sub == '\0') {
        printStatus();
    } else if (strcmp(sub, "list") == 0) {
        sm8845_usbcon_printf("\r\n[sns] ADSP QRTR services (%u):\r\n", gSns->svcCount);
        for (uint32_t i = 0u; i < gSns->svcCount; ++i) {
            const QrtrSvcRec &r = gSns->svcs[i];
            sm8845_usbcon_printf("[sns]   #%02u svc=0x%04x (%u) inst=0x%x node=%u port=0x%x%s\r\n",
                                 i, r.svc, r.svc, r.inst, r.node, r.port,
                                 r.svc == kQmiSvcSnsClient ? "  <-- SNS_CLIENT_SVC" : "");
        }
    } else if (strcmp(sub, "attach") == 0) {
        launchFrpcAttach();
    } else if (strcmp(sub, "detach") == 0) {
        __atomic_store_n(&gSns->frpcStopReq, 1u, __ATOMIC_RELEASE);
        sm8845_usbcon_printf("[sns] frpc detach requested\r\n");
    } else if (strcmp(sub, "probe") == 0) {
        snsProbeAllSuids();
    } else if (strcmp(sub, "start") == 0 || strncmp(sub, "start ", 6) == 0) {
        uint32_t hz = 10u;
        if (sub[5] == ' ') {
            const char *p = sub + 6;
            uint32_t v = 0u;
            while (*p >= '0' && *p <= '9') { v = v * 10u + (uint32_t)(*p - '0'); ++p; }
            if (v >= 1u && v <= 50u) hz = v;
        }
        snsStartDefault(hz);
    } else if (strcmp(sub, "stop") == 0) {
        snsStopAll();
    } else if (strcmp(sub, "read") == 0) {
        printRead();
    } else if (strcmp(sub, "orient") == 0 || strncmp(sub, "orient ", 7) == 0) {
        if (strncmp(sub, "orient ", 7) == 0) {
            const char *m = sub + 7;
            if (strcmp(m, "auto") == 0) gSns->orientSource = 0u;
            else if (strcmp(m, "do") == 0) gSns->orientSource = 1u;
            else if (strcmp(m, "accel") == 0) gSns->orientSource = 2u;
            else if (strcmp(m, "swaplr") == 0) gSns->orientFilter.cfg.swapLr ^= 1u;
            else if (strcmp(m, "invertud") == 0) gSns->orientFilter.cfg.invertUd ^= 1u;
        }
        sm8845_usbcon_printf("\r\n[sns] orient=%d (%ddeg) seq=%u src=%u swapLr=%u invertUd=%u fake=%d\r\n",
                             gSns->pubOrient, gSns->pubOrient >= 0 ? gSns->pubOrient * 90 : -1,
                             gSns->pubOrientSeq, gSns->orientSource,
                             gSns->orientFilter.cfg.swapLr, gSns->orientFilter.cfg.invertUd, gSns->fakeOrient);
    } else if (strncmp(sub, "fake ", 5) == 0) {
        const char *f = sub + 5;
        if (strcmp(f, "off") == 0) {
            __atomic_store_n(&gSns->fakeOrient, -1, __ATOMIC_RELEASE);
            sm8845_usbcon_printf("\r\n[sns] fake orient OFF (live IMU resumed)\r\n");
        } else {
            int32_t deg = 0;
            while (*f >= '0' && *f <= '9') { deg = deg * 10 + (*f - '0'); ++f; }
            int32_t q = (deg == 0) ? 0 : (deg == 90) ? 1 : (deg == 180) ? 2 : (deg == 270) ? 3 : (deg & 3);
            __atomic_store_n(&gSns->fakeOrient, q, __ATOMIC_RELEASE);
            publishOrient(q, "fake");
        }
    } else if (strcmp(sub, "als") == 0 || strncmp(sub, "als ", 4) == 0) {
        const char *m = (sub[3] == ' ') ? (sub + 4) : "status";
        while (*m == ' ') ++m;
        if (strcmp(m, "on") == 0) {
            gSns->alsState.enabled = true;
            gSns->alsState.anchorMilliLux = -1;
        } else if (strcmp(m, "off") == 0) {
            gSns->alsState.enabled = false;
        } else if (strncmp(m, "fake ", 5) == 0) {
            const char *p = m + 5;
            int32_t lux = 0;
            while (*p >= '0' && *p <= '9') { lux = lux * 10 + (*p - '0'); ++p; }
            gSns->alsState.lastStepMs = 0u; // allow immediate step in test
            gSns->alsState.anchorMilliLux = -1;
            processAlsReading(lux * 1000, nowMs(), "fake");
        }
        sm8845_usbcon_printf(
            "\r\n[sns] als: en=%u kind=%s raw=%d comp=%d mlux bl=%u%%->%u%% updates=%u\r\n",
            gSns->alsState.enabled ? 1u : 0u,
            gSns->activeAlsKind >= 0 ? kKindNames[gSns->activeAlsKind] : "none",
            gSns->alsState.lastRawMilliLux, gSns->alsState.compMilliLux,
            gSns->alsState.currentPct, gSns->alsState.targetPct, gSns->alsState.updates);
    } else if (strcmp(sub, "hall") == 0 || strncmp(sub, "hall ", 5) == 0) {
        const char *m = (sub[4] == ' ') ? (sub + 5) : "status";
        while (*m == ' ') ++m;
        if (strcmp(m, "on") == 0) {
            gSns->hallState.enabled = true;
        } else if (strcmp(m, "off") == 0) {
            gSns->hallState.enabled = false;
        } else if (strcmp(m, "fake_close") == 0) {
            if (!gSns->hallState.initialized) opd2515_aux::hallCoverUpdate(gSns->hallState, 1000, nowMs() > 500 ? nowMs() - 500 : 0);
            processHallEvent(0, nowMs(), "fake");
        } else if (strcmp(m, "fake_open") == 0) {
            if (!gSns->hallState.initialized) opd2515_aux::hallCoverUpdate(gSns->hallState, 0, nowMs() > 500 ? nowMs() - 500 : 0);
            processHallEvent(1000, nowMs(), "fake");
        }
        sm8845_usbcon_printf(
            "\r\n[sns] hall: en=%u init=%u closed=%u closes=%u opens=%u samples=%u lastMsg=%u screenOff=%d\r\n",
            gSns->hallState.enabled ? 1u : 0u, gSns->hallState.initialized ? 1u : 0u,
            gSns->hallState.closed ? 1u : 0u, gSns->hallState.closeCount, gSns->hallState.openCount,
            gSns->slots[kKindHall].samples, gSns->slots[kKindHall].lastMsgId,
            opd2515_buttons_is_screen_off());
    } else {
        sm8845_usbcon_printf(
            "\r\n[sns] commands: s6 sns <status|list|attach|detach|probe|start [hz]|stop|read|orient [...]|fake <...>|als <on|off|status|fake <lux>>|hall <on|off|status|fake_close|fake_open>>\r\n");
    }
    return 1;
}

extern "C" void opd2515_sensors_set_orient_cb(void (*cb)(int32_t orient, uint32_t seq)) {
    if (gSns) __atomic_store_n(&gSns->orientCb, cb, __ATOMIC_RELEASE);
}

extern "C" int32_t opd2515_sensors_get_orient(uint32_t *out_seq) {
    if (!gSns) {
        if (out_seq) *out_seq = 0u;
        return -1;
    }
    if (out_seq) *out_seq = __atomic_load_n(&gSns->pubOrientSeq, __ATOMIC_ACQUIRE);
    return __atomic_load_n(&gSns->pubOrient, __ATOMIC_ACQUIRE);
}

extern "C" void opd2515_sensors_set_sleep(int sleeping) {
    if (!gSns) return;
    if (sleeping) {
        if (__atomic_exchange_n(&gSns->sleeping, 1u, __ATOMIC_ACQ_REL) == 0u) {
            gSns->wasAccelActiveBeforeSleep = gSns->slots[kKindAccel].active;
            gSns->wasDoActiveBeforeSleep    = gSns->slots[kKindDevOrient].active;
            gSns->wasLightActiveBeforeSleep = (gSns->activeAlsKind >= 0 && gSns->slots[gSns->activeAlsKind].active);
            if (gSns->wasAccelActiveBeforeSleep) (void)snsSetStream(kKindAccel, false, 0u);
            if (gSns->wasDoActiveBeforeSleep)    (void)snsSetStream(kKindDevOrient, false, 0u);
            if (gSns->wasLightActiveBeforeSleep) (void)snsSetStream(static_cast<uint32_t>(gSns->activeAlsKind), false, 0u);
            // NOTE: kKindHall stays ACTIVE during sleep so opening the magnetic cover wakes the screen!
            sm8845_usbcon_printf("[sns] sleep: paused streams (accel=%u do=%u als=%u; hall kept ACTIVE)\r\n",
                                 gSns->wasAccelActiveBeforeSleep ? 1u : 0u,
                                 gSns->wasDoActiveBeforeSleep ? 1u : 0u,
                                 gSns->wasLightActiveBeforeSleep ? 1u : 0u);
        }
    } else {
        if (__atomic_exchange_n(&gSns->sleeping, 0u, __ATOMIC_ACQ_REL) == 1u) {
            if (gSns->wasDoActiveBeforeSleep)    (void)snsSetStream(kKindDevOrient, true, 0u);
            if (gSns->wasAccelActiveBeforeSleep) (void)snsSetStream(kKindAccel, true, gSns->snsAccelHz);
            if (gSns->wasLightActiveBeforeSleep && gSns->activeAlsKind >= 0) {
                (void)snsSetStream(static_cast<uint32_t>(gSns->activeAlsKind), true, 0u);
            }
            sm8845_usbcon_printf("[sns] wake: resumed streams (accel=%u do=%u als=%u)\r\n",
                                 gSns->wasAccelActiveBeforeSleep ? 1u : 0u,
                                 gSns->wasDoActiveBeforeSleep ? 1u : 0u,
                                 gSns->wasLightActiveBeforeSleep ? 1u : 0u);
        }
    }
}

extern "C" uint32_t opd2515_sensors_get_cb_fsr(void) {
    if (!gSns || !__atomic_load_n(&gSns->smmuLive, __ATOMIC_ACQUIRE) || !gSns->smmu.va) return 0xffffffffu;
    return mmioRd32(gSns->smmu.va, gSns->smmuCbOff + 0x58u);
}

extern "C" int opd2515_sensors_get_telemetry(int32_t outAccelMmS2[3],
                                             int8_t *outOrient,
                                             uint8_t *outAlsOn,
                                             int32_t *outAlsLux,
                                             uint8_t *outHallOn,
                                             uint8_t *outHallClosed) {
    if (!gSns) return 0;
    if (outAccelMmS2) {
        const SnsSlot &acc = gSns->slots[kKindAccel];
        if (acc.lastValCount >= 3u) {
            outAccelMmS2[0] = acc.lastVals[0];
            outAccelMmS2[1] = acc.lastVals[1];
            outAccelMmS2[2] = acc.lastVals[2];
        } else {
            outAccelMmS2[0] = outAccelMmS2[1] = outAccelMmS2[2] = 0;
        }
    }
    if (outOrient) {
        int32_t o = __atomic_load_n(&gSns->pubOrient, __ATOMIC_ACQUIRE);
        *outOrient = (o >= 0 && o <= 3) ? static_cast<int8_t>(o) : static_cast<int8_t>(-1);
    }
    if (outAlsOn) *outAlsOn = gSns->alsState.enabled ? 1u : 0u;
    if (outAlsLux) {
        int32_t mlux = gSns->alsState.compMilliLux > 0 ? gSns->alsState.compMilliLux : gSns->alsState.lastRawMilliLux;
        *outAlsLux = (gSns->alsState.updates > 0u || mlux > 0) ? (mlux / 1000) : -1;
    }
    if (outHallOn) *outHallOn = gSns->hallState.enabled ? 1u : 0u;
    if (outHallClosed) *outHallClosed = (gSns->hallState.initialized && gSns->hallState.closed) ? 1u : 0u;
    return 1;
}

extern "C" int opd2515_sensors_set_als_enable(int enable) {
    if (!gSns) return 0;
    if (gSnsLock) IOLockLock(gSnsLock);
    gSns->alsState.enabled = (enable != 0);
    if (enable != 0) gSns->alsState.anchorMilliLux = -1;
    if (gSnsLock) IOLockUnlock(gSnsLock);
    return 1;
}

extern "C" int opd2515_sensors_set_hall_enable(int enable) {
    if (!gSns) return 0;
    if (gSnsLock) IOLockLock(gSnsLock);
    gSns->hallState.enabled = (enable != 0);
    if (gSnsLock) IOLockUnlock(gSnsLock);
    return 1;
}
