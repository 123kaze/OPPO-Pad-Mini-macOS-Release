// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): Zero-kernel-dependency unified telemetry &
// pluggable hardware subsystem registry ABI (shared by XNU kernel Opd2515HwMon,
// macOS OPDTouchControl ObjC++/Swift bridge, opd-hw-check CLI, and Gate C tests).
#ifndef OPD2515_TELEMETRY_PROTO_H
#define OPD2515_TELEMETRY_PROTO_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OPD_TELEMETRY_ABI_VERSION   1u
#define OPD_TSENS_SENSOR_COUNT      49u
#define OPD_TSENS_INVALID_DECI_C    (-1000)
#define OPD_SMMU_LED_COUNT          7u
#define OPD_SMMU_FSR_UNAVAILABLE    0xFFFFFFFFu
#define OPD_SMMU_FSR_CLEAN_ALT      0x00000400u

#define OPD_SUBSYS_MAX_SLOTS        32u
#define OPD_SUBSYS_MAX_KV           6u
#define OPD_SUBSYS_ID_LEN           16u
#define OPD_SUBSYS_NAME_LEN         32u
#define OPD_SUBSYS_SUMMARY_LEN      64u
#define OPD_SUBSYS_KV_KEY_LEN       16u
#define OPD_SUBSYS_KV_VAL_LEN       20u
#define OPD_SUBSYS_KV_UNIT_LEN      8u

#define OPD_CHG_LIMIT_MIN_PCT       60u
#define OPD_CHG_LIMIT_MAX_PCT       95u
#define OPD_CHG_LIMIT_DEFAULT_PCT   80u

// Feature validity flags for Opd2515CoreTelemetryV1.flags
#define OPD_TELEM_FLAG_TSENS        (1u << 0)
#define OPD_TELEM_FLAG_GPU          (1u << 1)
#define OPD_TELEM_FLAG_DPU          (1u << 2)
#define OPD_TELEM_FLAG_BATTERY      (1u << 3)
#define OPD_TELEM_FLAG_SENSORS      (1u << 4)
#define OPD_TELEM_FLAG_FB_PERF      (1u << 5)
#define OPD_TELEM_FLAG_PSCI         (1u << 6)
#define OPD_TELEM_FLAG_FASTCHG      (1u << 7)
#define OPD_TELEM_FLAG_FB_PERF_FULL (1u << 8)

// Canonical SMMU LED slot indices in Opd2515CoreTelemetryV1.smmuCbFsr[7]
enum {
    OPD_SMMU_IDX_CB0  = 0, // GPU / UFS
    OPD_SMMU_IDX_CB3  = 1, // DPU13
    OPD_SMMU_IDX_CB7  = 2, // ADSP Audio
    OPD_SMMU_IDX_CB8  = 3, // Iris 4 VPU
    OPD_SMMU_IDX_CB9  = 4, // ADSP Sensors
    OPD_SMMU_IDX_CB78 = 5, // WCN7750 Wi-Fi
    OPD_SMMU_IDX_CB79 = 6, // Goodix Touch
};

enum {
    OPD_SUBSYS_CAT_COMPUTE  = 0,
    OPD_SUBSYS_CAT_DISPLAY  = 1,
    OPD_SUBSYS_CAT_POWER    = 2,
    OPD_SUBSYS_CAT_WIRELESS = 3,
    OPD_SUBSYS_CAT_MEDIA    = 4,
    OPD_SUBSYS_CAT_SENSOR   = 5,
    OPD_SUBSYS_CAT_STORAGE  = 6,
    OPD_SUBSYS_CAT_BUS      = 7,
};

enum {
    OPD_SUBSYS_HEALTH_OK    = 0,
    OPD_SUBSYS_HEALTH_WARN  = 1,
    OPD_SUBSYS_HEALTH_FAULT = 2,
    OPD_SUBSYS_HEALTH_SLEEP = 3,
    OPD_SUBSYS_HEALTH_OFF   = 4,
};

// Fixed high-frequency core telemetry block returned by `sysctl hw.opd2515.telemetry` (RO, < 80 us).
typedef struct Opd2515CoreTelemetryV1 {
    // Header (24 bytes)
    uint32_t abiVersion;
    uint32_t structSize;
    uint64_t uptimeMs;
    uint32_t flags;
    uint32_t pad0;

    // CPU & Thermal (116 bytes, cumulative 140)
    uint32_t cpuPerfMhz;
    uint32_t cpuPrimeMhz;
    uint8_t  freqGovOn;
    uint8_t  thermalPressure;
    uint8_t  tsensHotIdx;       // 0..48 linear index, 0xFF if invalid
    uint8_t  tsensValidCount;
    int32_t  tsensMaxDeciC;
    int16_t  tsensDeciC[OPD_TSENS_SENSOR_COUNT]; // 98 bytes, deci-degC
    int16_t  padTsens;

    // PSCI Idle Residency (12 bytes, cumulative 152)
    uint32_t idleMode;
    uint32_t idleFailCnt;
    uint8_t  wfiPct;            // 0..100
    uint8_t  c4Pct;             // 0..100
    uint8_t  cl5Pct;            // 0..100
    uint8_t  ss3Pct;            // 0..100

    // GPU (16 bytes, cumulative 168)
    uint8_t  gpuUp;
    uint8_t  gpuGxOn;
    uint8_t  gpuOppIdx;
    uint8_t  gpuBusyPct;
    uint8_t  gpuDcvsOn;
    uint8_t  gpuIfpcOn;
    uint8_t  gpuIfpcPct;
    uint8_t  padGpu;
    uint32_t gpuMhz;
    uint32_t gpuCb0Fsr;

    // Display & Frame Pacing (40 bytes, cumulative 208)
    uint8_t  dpuDirectLive;
    uint8_t  blPct;
    uint8_t  alsAutoOn;
    uint8_t  dpuRefreshHz;      // 60 / 90 / 120 / 144
    uint16_t displayRotDeg;     // 0 / 90 / 180 / 270
    uint16_t fpsX10;
    uint16_t distinctFpsX10;
    uint16_t padDisp;
    int32_t  alsLux;            // -1 if unavailable
    uint32_t intfFrame;
    uint32_t frameP50Us;
    uint32_t frameP99Us;
    uint32_t in2photonP95Us;
    uint32_t scanOvl;
    uint32_t dpuCb3Fsr;

    // Battery & Charge Limit (32 bytes, cumulative 240)
    uint8_t  batValid;
    uint8_t  socPct;
    uint8_t  dischg;
    uint8_t  usbOnline;
    uint8_t  chgSusp;
    uint8_t  chgLimitOn;
    uint8_t  chgLimitPct;
    uint8_t  chgLimitPaused;
    int32_t  vbatMv;
    int32_t  ibatMa;
    int32_t  powerMw;
    int32_t  batCentiC;
    int32_t  vbusMv;
    int32_t  ibusMa;

    // Sensors & RTC (16 bytes, cumulative 256)
    int32_t  accelMmS2[3];
    int8_t   imuOrient;         // -1 unknown, 0..3
    uint8_t  hallClosed;
    uint8_t  hallEnable;
    uint8_t  rtcValid;

    // Global Health Ledger (40 bytes, cumulative 296)
    uint32_t smmuErrCount;
    uint32_t subsysCount;
    uint32_t subsysFaultMask;
    uint32_t smmuCbFsr[OPD_SMMU_LED_COUNT];
} Opd2515CoreTelemetryV1;

typedef struct Opd2515SubsysKvV1 {
    char key[OPD_SUBSYS_KV_KEY_LEN];
    char val[OPD_SUBSYS_KV_VAL_LEN];
    char unit[OPD_SUBSYS_KV_UNIT_LEN];
} Opd2515SubsysKvV1;

typedef struct Opd2515SubsysEntryV1 {
    char              id[OPD_SUBSYS_ID_LEN];
    char              name[OPD_SUBSYS_NAME_LEN];
    uint8_t           category;
    uint8_t           health;
    int8_t            smmuCb;        // -1 if none
    uint8_t           kvCount;       // 0..OPD_SUBSYS_MAX_KV
    uint32_t          smmuFsr;       // OPD_SMMU_FSR_UNAVAILABLE if none/unmapped
    uint64_t          faultUptimeMs; // 0 if no fault recorded
    char              summary[OPD_SUBSYS_SUMMARY_LEN];
    Opd2515SubsysKvV1 kv[OPD_SUBSYS_MAX_KV];
} Opd2515SubsysEntryV1;

typedef struct Opd2515SubsysSnapshotV1 {
    uint32_t             abiVersion;
    uint32_t             structSize;
    uint64_t             uptimeMs;
    uint32_t             count;      // 0..OPD_SUBSYS_MAX_SLOTS
    uint32_t             faultMask;  // bit i set iff entries[i].health == FAULT
    Opd2515SubsysEntryV1 entries[OPD_SUBSYS_MAX_SLOTS];
} Opd2515SubsysSnapshotV1;

// Callback provider registered by kernel drivers during start()/init().
// Must be strictly read-only, non-blocking, and MUST NOT wake sleeping hardware.
typedef void (*Opd2515HwMonSampleFn)(void *ctx, Opd2515SubsysEntryV1 *out);

typedef struct Opd2515HwMonProvider {
    const char          *id;         // unique short ASCII id, e.g. "wifi"
    const char          *name;       // display name, e.g. "WCN7750 Wi-Fi"
    uint8_t              category;
    int8_t               smmuCb;     // -1 if none
    void                *ctx;
    Opd2515HwMonSampleFn sample;
} Opd2515HwMonProvider;

typedef struct Opd2515HwMonRegistry {
    uint32_t             count;
    Opd2515HwMonProvider slots[OPD_SUBSYS_MAX_SLOTS];
    uint64_t             faultSinceMs[OPD_SUBSYS_MAX_SLOTS];
} Opd2515HwMonRegistry;

typedef struct Opd2515TsensZones {
    int32_t perfDeciC;
    int32_t primeDeciC;
    int32_t cpuDeciC;
    int32_t gpuDeciC;
    int32_t ddrDeciC;
    int32_t nspDeciC;
    int32_t mdmDeciC;
    int32_t maxDeciC;
    uint8_t hotIdx;
    uint8_t validCount;
} Opd2515TsensZones;

#ifdef __cplusplus
static_assert(sizeof(Opd2515CoreTelemetryV1) == 296, "Opd2515CoreTelemetryV1 ABI size");
static_assert(sizeof(Opd2515SubsysKvV1) == 44, "Opd2515SubsysKvV1 ABI size");
static_assert(sizeof(Opd2515SubsysEntryV1) == 392, "Opd2515SubsysEntryV1 ABI size");
static_assert(sizeof(Opd2515SubsysSnapshotV1) == 24 + 32 * 392, "Opd2515SubsysSnapshotV1 ABI size");
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(Opd2515CoreTelemetryV1) == 296, "Opd2515CoreTelemetryV1 ABI size");
_Static_assert(sizeof(Opd2515SubsysKvV1) == 44, "Opd2515SubsysKvV1 ABI size");
_Static_assert(sizeof(Opd2515SubsysEntryV1) == 392, "Opd2515SubsysEntryV1 ABI size");
_Static_assert(sizeof(Opd2515SubsysSnapshotV1) == 24 + 32 * 392, "Opd2515SubsysSnapshotV1 ABI size");
#endif

static inline int opd_smmu_fsr_is_present(uint32_t fsr) {
    return fsr != OPD_SMMU_FSR_UNAVAILABLE;
}

static inline int opd_smmu_fsr_is_clean(uint32_t fsr) {
    return (fsr == 0u) || (fsr == OPD_SMMU_FSR_CLEAN_ALT);
}

static inline int opd_smmu_fsr_is_fault(uint32_t fsr) {
    return opd_smmu_fsr_is_present(fsr) && !opd_smmu_fsr_is_clean(fsr);
}

static inline int opd_smmu_cb_fsr_is_fault(int cb, uint32_t fsr) {
    if (!opd_smmu_fsr_is_present(fsr)) return 0;
    if (cb == 0) return fsr != 0u;
    return !opd_smmu_fsr_is_clean(fsr);
}

static inline int opd_smmu_led_cb_number(uint32_t idx) {
    static const int kCbs[OPD_SMMU_LED_COUNT] = { 0, 3, 7, 8, 9, 78, 79 };
    return (idx < OPD_SMMU_LED_COUNT) ? kCbs[idx] : -1;
}

// Validate `hw.opd2515.charge_limit` input: 0 disables, 60..95 enables with limit%.
// Returns 1 if valid, 0 if out of range (caller returns EINVAL).
static inline int opd_charge_limit_validate(int32_t req, uint8_t *outEnable, uint8_t *outPct) {
    if (req == 0) {
        if (outEnable) *outEnable = 0u;
        if (outPct) *outPct = OPD_CHG_LIMIT_DEFAULT_PCT;
        return 1;
    }
    if (req >= (int32_t)OPD_CHG_LIMIT_MIN_PCT && req <= (int32_t)OPD_CHG_LIMIT_MAX_PCT) {
        if (outEnable) *outEnable = 1u;
        if (outPct) *outPct = (uint8_t)req;
        return 1;
    }
    return 0;
}

static inline void opd_str_copy_z(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0u) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t i = 0u;
    while (i + 1u < cap && src[i] != '\0') {
        dst[i] = src[i];
        i++;
    }
    dst[i] = '\0';
}

static inline void opd_subsys_add_kv(Opd2515SubsysEntryV1 *e,
                                     const char *key,
                                     const char *val,
                                     const char *unit) {
    if (!e || e->kvCount >= OPD_SUBSYS_MAX_KV) return;
    Opd2515SubsysKvV1 *kv = &e->kv[e->kvCount++];
    opd_str_copy_z(kv->key, sizeof(kv->key), key);
    opd_str_copy_z(kv->val, sizeof(kv->val), val);
    opd_str_copy_z(kv->unit, sizeof(kv->unit), unit ? unit : "");
}

static inline int opd_tsens_is_valid(int32_t deciC) {
    return (deciC > OPD_TSENS_INVALID_DECI_C) && (deciC >= -400) && (deciC <= 1600);
}

// Flatten 7-controller TSENS layout matching Opd2515PowerProto.h kTsensCtrls[7]:
//   ctrl 0 (perf-llc):  0..4   (5)
//   ctrl 1 (perf-cpu):  5..16  (12)
//   ctrl 2 (prime-llc): 17..23 (7)
//   ctrl 3 (prime-cpu): 24..27 (4)
//   ctrl 4 (nsp):       28..32 (5)
//   ctrl 5 (gpu):       33..40 (8)
//   ctrl 6 (ddr-mdm):   41..48 (8; [41]=ddr, [42..45]=mdm, [46..47]=cam, [48]=video)
static inline void opd_tsens_zone_summary(const int16_t tsens[OPD_TSENS_SENSOR_COUNT],
                                          Opd2515TsensZones *out) {
    if (!out) return;
    out->perfDeciC  = OPD_TSENS_INVALID_DECI_C;
    out->primeDeciC = OPD_TSENS_INVALID_DECI_C;
    out->cpuDeciC   = OPD_TSENS_INVALID_DECI_C;
    out->gpuDeciC   = OPD_TSENS_INVALID_DECI_C;
    out->ddrDeciC   = OPD_TSENS_INVALID_DECI_C;
    out->nspDeciC   = OPD_TSENS_INVALID_DECI_C;
    out->mdmDeciC   = OPD_TSENS_INVALID_DECI_C;
    out->maxDeciC   = OPD_TSENS_INVALID_DECI_C;
    out->hotIdx     = 0xFFu;
    out->validCount = 0u;
    if (!tsens) return;

    for (uint32_t i = 0u; i < OPD_TSENS_SENSOR_COUNT; i++) {
        int32_t v = (int32_t)tsens[i];
        if (!opd_tsens_is_valid(v)) continue;
        out->validCount++;
        if (v > out->maxDeciC) {
            out->maxDeciC = v;
            out->hotIdx = (uint8_t)i;
        }
        if (i < 17u) {
            if (v > out->perfDeciC) out->perfDeciC = v;
            if (v > out->cpuDeciC) out->cpuDeciC = v;
        } else if (i < 28u) {
            if (v > out->primeDeciC) out->primeDeciC = v;
            if (v > out->cpuDeciC) out->cpuDeciC = v;
        } else if (i < 33u) {
            if (v > out->nspDeciC) out->nspDeciC = v;
        } else if (i < 41u) {
            if (v > out->gpuDeciC) out->gpuDeciC = v;
        } else if (i == 41u) {
            out->ddrDeciC = v;
        } else {
            if (v > out->mdmDeciC) out->mdmDeciC = v;
        }
    }
}

// Compute 0..100 integer percentages from 4 non-negative buckets (sum rounded).
static inline void opd_psci_residency_pct(uint64_t wfi, uint64_t c4,
                                          uint64_t cl5, uint64_t ss3,
                                          uint64_t totalWindow,
                                          uint8_t *outWfi, uint8_t *outC4,
                                          uint8_t *outCl5, uint8_t *outSs3) {
    uint64_t sum = wfi + c4 + cl5 + ss3;
    uint64_t denom = (totalWindow > sum) ? totalWindow : sum;
    if (denom == 0u) {
        if (outWfi) *outWfi = 0u;
        if (outC4)  *outC4  = 0u;
        if (outCl5) *outCl5 = 0u;
        if (outSs3) *outSs3 = 0u;
        return;
    }
    uint64_t pWfi = (wfi * 100u + denom / 2u) / denom;
    uint64_t pC4  = (c4  * 100u + denom / 2u) / denom;
    uint64_t pCl5 = (cl5 * 100u + denom / 2u) / denom;
    uint64_t pSs3 = (ss3 * 100u + denom / 2u) / denom;
    if (pWfi > 100u) pWfi = 100u;
    if (pC4  > 100u) pC4  = 100u;
    if (pCl5 > 100u) pCl5 = 100u;
    if (pSs3 > 100u) pSs3 = 100u;
    if (outWfi) *outWfi = (uint8_t)pWfi;
    if (outC4)  *outC4  = (uint8_t)pC4;
    if (outCl5) *outCl5 = (uint8_t)pCl5;
    if (outSs3) *outSs3 = (uint8_t)pSs3;
}

// Upsert a provider by `id` into the 32-slot registry. Returns slot index [0..31], or -1 on error/full.
static inline int opd_hwmon_reg_upsert(Opd2515HwMonRegistry *reg,
                                       const Opd2515HwMonProvider *prov) {
    if (!reg || !prov || !prov->id || prov->id[0] == '\0' || !prov->sample) {
        return -1;
    }
    for (uint32_t i = 0u; i < reg->count && i < OPD_SUBSYS_MAX_SLOTS; i++) {
        if (reg->slots[i].id && strcmp(reg->slots[i].id, prov->id) == 0) {
            reg->slots[i] = *prov;
            return (int)i;
        }
    }
    if (reg->count >= OPD_SUBSYS_MAX_SLOTS) {
        return -1;
    }
    uint32_t idx = reg->count++;
    reg->slots[idx] = *prov;
    reg->faultSinceMs[idx] = 0u;
    return (int)idx;
}

// Collect snapshot across all registered providers into caller-supplied `snap`.
// Caller holds any synchronization lock guarding `reg`.
static inline void opd_hwmon_reg_snapshot(Opd2515HwMonRegistry *reg,
                                          uint64_t uptimeMs,
                                          Opd2515SubsysSnapshotV1 *snap) {
    if (!snap) return;
    memset(snap, 0, sizeof(*snap));
    snap->abiVersion = OPD_TELEMETRY_ABI_VERSION;
    snap->structSize = (uint32_t)sizeof(*snap);
    snap->uptimeMs   = uptimeMs;
    if (!reg) return;

    uint32_t n = reg->count;
    if (n > OPD_SUBSYS_MAX_SLOTS) n = OPD_SUBSYS_MAX_SLOTS;
    snap->count = n;

    uint32_t mask = 0u;
    for (uint32_t i = 0u; i < n; i++) {
        const Opd2515HwMonProvider *p = &reg->slots[i];
        Opd2515SubsysEntryV1 *e = &snap->entries[i];
        opd_str_copy_z(e->id, sizeof(e->id), p->id);
        opd_str_copy_z(e->name, sizeof(e->name), p->name ? p->name : p->id);
        e->category = p->category;
        e->health   = OPD_SUBSYS_HEALTH_OK;
        e->smmuCb   = p->smmuCb;
        e->kvCount  = 0u;
        e->smmuFsr  = OPD_SMMU_FSR_UNAVAILABLE;
        e->faultUptimeMs = 0u;

        if (p->sample) {
            p->sample(p->ctx, e);
        }
        // Clamp defensively against buggy provider callbacks
        if (e->kvCount > OPD_SUBSYS_MAX_KV) {
            e->kvCount = OPD_SUBSYS_MAX_KV;
        }
        e->id[OPD_SUBSYS_ID_LEN - 1u] = '\0';
        e->name[OPD_SUBSYS_NAME_LEN - 1u] = '\0';
        e->summary[OPD_SUBSYS_SUMMARY_LEN - 1u] = '\0';
        for (uint8_t k = 0u; k < e->kvCount; k++) {
            e->kv[k].key[OPD_SUBSYS_KV_KEY_LEN - 1u] = '\0';
            e->kv[k].val[OPD_SUBSYS_KV_VAL_LEN - 1u] = '\0';
            e->kv[k].unit[OPD_SUBSYS_KV_UNIT_LEN - 1u] = '\0';
        }

        // Automatically elevate to FAULT if an assigned SMMU CB reports an unexpected FSR
        if (e->smmuCb >= 0 && opd_smmu_cb_fsr_is_fault(e->smmuCb, e->smmuFsr)) {
            e->health = OPD_SUBSYS_HEALTH_FAULT;
        }
        if (e->health == OPD_SUBSYS_HEALTH_FAULT) {
            if (reg->faultSinceMs[i] == 0u) {
                reg->faultSinceMs[i] = (uptimeMs != 0u) ? uptimeMs : 1u;
            }
            e->faultUptimeMs = reg->faultSinceMs[i];
            mask |= (1u << i);
        } else {
            reg->faultSinceMs[i] = 0u;
            e->faultUptimeMs = 0u;
        }
    }
    snap->faultMask = mask;
}

// Bounded slice size used when streaming the sm8845_usbcon kernel log ring to userspace.
#define OPD_KLOG_SLICE_BYTES 4096u

// Compute the newest readable [start, start + len) monotonic byte window inside a
// ring of capacity `cap` given total bytes written `total`. If `maxBytes > 0`,
// clamps `len` to at most `maxBytes`.
static inline void opd_klog_ring_window(uint64_t total, uint32_t cap,
                                        uint32_t maxBytes,
                                        uint64_t *outStart, uint32_t *outLen) {
    uint64_t avail = (cap == 0u) ? 0ull
                                 : ((total > (uint64_t)cap) ? (uint64_t)cap : total);
    uint64_t want = (maxBytes == 0u || avail < (uint64_t)maxBytes)
                        ? avail
                        : (uint64_t)maxBytes;
    if (outStart) *outStart = total - want;
    if (outLen)   *outLen   = (uint32_t)want;
}

// Compute incremental bytes written between `lastTotal` and `curTotal` inside a
// ring of capacity `cap`, clamping forward and reporting `outDropped` if the ring
// wrapped past `lastTotal`.
static inline void opd_klog_ring_delta(uint64_t lastTotal, uint64_t curTotal,
                                       uint32_t cap,
                                       uint64_t *outStart, uint32_t *outLen,
                                       uint64_t *outDropped) {
    if (cap == 0u || curTotal <= lastTotal) {
        if (outStart)   *outStart   = curTotal;
        if (outLen)     *outLen     = 0u;
        if (outDropped) *outDropped = 0ull;
        return;
    }
    uint64_t oldest = (curTotal > (uint64_t)cap) ? (curTotal - (uint64_t)cap) : 0ull;
    uint64_t start = lastTotal;
    uint64_t dropped = 0ull;
    if (start < oldest) {
        dropped = oldest - start;
        start = oldest;
    }
    if (outStart)   *outStart   = start;
    if (outLen)     *outLen     = (uint32_t)(curTotal - start);
    if (outDropped) *outDropped = dropped;
}

#ifdef __cplusplus
}
#endif

#endif // OPD2515_TELEMETRY_PROTO_H
