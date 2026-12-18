// SPDX-License-Identifier: BSD-2-Clause-Patent
// Zero-XNU-dependency shared helpers for OPD2515 Wi-Fi / RPMh diagnostics & concurrency.
// Included directly by kernel drivers (Opd2515Rproc, Opd2515Stage6, Opd2515Wifi, Opd2515WifiNet)
// and Gate C Mac host unit tests (tests/wifi_host_test.cpp).
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- 1. Multi-client RPMh VRM max-aggregator (prevents BT/Wi-Fi shared rail downgrade) ----
#define OPD_VRM_AGG_MAX_RAILS   16u
#define OPD_VRM_AGG_MAX_CLIENTS 4u

typedef struct {
    uint32_t mv;
    uint32_t mode;
    uint8_t  enable;
} OpdVrmClientVote;

typedef struct {
    uint32_t         base;
    uint8_t          committed;
    uint8_t          lastEnable;
    uint32_t         lastMv;
    uint32_t         lastMode;
    OpdVrmClientVote clients[OPD_VRM_AGG_MAX_CLIENTS];
} OpdVrmRailSlot;

typedef struct {
    OpdVrmRailSlot rails[OPD_VRM_AGG_MAX_RAILS];
    uint32_t       count;
} OpdVrmAggregator;

static inline OpdVrmRailSlot *opd_vrm_agg_find_or_add(OpdVrmAggregator *agg, uint32_t base) {
    if (!agg || base == 0u) return NULL;
    for (uint32_t i = 0u; i < agg->count; ++i) {
        if (agg->rails[i].base == base) return &agg->rails[i];
    }
    if (agg->count >= OPD_VRM_AGG_MAX_RAILS) return NULL;
    OpdVrmRailSlot *slot = &agg->rails[agg->count++];
    memset(slot, 0, sizeof(*slot));
    slot->base = base;
    return slot;
}

static inline void opd_vrm_agg_compute(const OpdVrmRailSlot *slot,
                                       uint32_t *outMv, uint32_t *outMode, uint8_t *outEn) {
    uint32_t maxMv = 0u, maxMode = 0u;
    uint8_t anyEn = 0u;
    if (slot) {
        for (uint32_t c = 0u; c < OPD_VRM_AGG_MAX_CLIENTS; ++c) {
            if (!slot->clients[c].enable) continue;
            anyEn = 1u;
            if (slot->clients[c].mv > maxMv) maxMv = slot->clients[c].mv;
            if (slot->clients[c].mode > maxMode) maxMode = slot->clients[c].mode;
        }
    }
    if (outMv) *outMv = maxMv;
    if (outMode) *outMode = maxMode;
    if (outEn) *outEn = anyEn;
}

// Applies a client's vote and computes effective aggregated (mv, mode, enable).
// Returns true if the effective HW vote changed (or was never committed yet).
static inline bool opd_vrm_agg_stage(OpdVrmRailSlot *slot, uint32_t clientId,
                                     uint32_t mv, uint32_t mode, int enable,
                                     OpdVrmClientVote *outPrev,
                                     uint32_t *outEffMv, uint32_t *outEffMode, uint8_t *outEffEn) {
    if (!slot) return false;
    if (clientId >= OPD_VRM_AGG_MAX_CLIENTS) clientId = OPD_VRM_AGG_MAX_CLIENTS - 1u;
    if (outPrev) *outPrev = slot->clients[clientId];
    slot->clients[clientId].mv = mv;
    slot->clients[clientId].mode = mode;
    slot->clients[clientId].enable = enable ? 1u : 0u;

    uint32_t effMv = 0u, effMode = 0u;
    uint8_t effEn = 0u;
    opd_vrm_agg_compute(slot, &effMv, &effMode, &effEn);
    if (outEffMv) *outEffMv = effMv;
    if (outEffMode) *outEffMode = effMode;
    if (outEffEn) *outEffEn = effEn;

    if (!slot->committed) return true;
    return (effEn != slot->lastEnable) || (effMv != slot->lastMv) || (effMode != slot->lastMode);
}

static inline void opd_vrm_agg_commit(OpdVrmRailSlot *slot, uint32_t effMv, uint32_t effMode, uint8_t effEn) {
    if (!slot) return;
    slot->committed = 1u;
    slot->lastMv = effMv;
    slot->lastMode = effMode;
    slot->lastEnable = effEn;
}

static inline void opd_vrm_agg_rollback(OpdVrmRailSlot *slot, uint32_t clientId, const OpdVrmClientVote *prev) {
    if (!slot || !prev) return;
    if (clientId >= OPD_VRM_AGG_MAX_CLIENTS) clientId = OPD_VRM_AGG_MAX_CLIENTS - 1u;
    slot->clients[clientId] = *prev;
}

// ---- 2. Boot health bitmask (exported via sysctl kern.opd2515.wifi_diag) ----
enum OpdWifiHealthBit {
    OPD_WHEALTH_FW_INIT_DONE = (1u << 0),
    OPD_WHEALTH_CAL_OK       = (1u << 1),
    OPD_WHEALTH_REGDB_OK     = (1u << 2),
    OPD_WHEALTH_MAC_QMI_OK   = (1u << 3),
    OPD_WHEALTH_QMP_OK       = (1u << 4),
    OPD_WHEALTH_SOC_WAKE_OK  = (1u << 5),
    OPD_WHEALTH_HTC_OK       = (1u << 6),
    OPD_WHEALTH_HTT_OK       = (1u << 7),
    OPD_WHEALTH_WMI_OK       = (1u << 8),
    OPD_WHEALTH_MAC_MATCH    = (1u << 9),
    OPD_WHEALTH_DP_OK        = (1u << 10),
    OPD_WHEALTH_MGMT_SRNG_OK = (1u << 11),
    OPD_WHEALTH_CHANLIST_OK  = (1u << 12),
    OPD_WHEALTH_VDEV_OK      = (1u << 13),
    OPD_WHEALTH_ATTACHED     = (1u << 14),
    OPD_WHEALTH_AWDL_OK      = (1u << 15),
};

// ---- 3. Join failure stage & black-box ring buffer ----
enum OpdWifiJoinStage {
    OPD_JSTG_NONE        = 0,
    OPD_JSTG_OK          = 1,
    OPD_JSTG_INIT        = 2,
    OPD_JSTG_NOT_FOUND   = 3,
    OPD_JSTG_NO_PASS     = 4,
    OPD_JSTG_PMK         = 5,
    OPD_JSTG_PEER_CREATE = 6,
    OPD_JSTG_VDEV_START  = 7,
    OPD_JSTG_SAE         = 8,
    OPD_JSTG_AUTH        = 9,
    OPD_JSTG_ASSOC       = 10,
    OPD_JSTG_PEER_ASSOC  = 11,
    OPD_JSTG_VDEV_UP     = 12,
    OPD_JSTG_EAPOL_TO    = 13,
    OPD_JSTG_MIC_FAIL    = 14,
    OPD_JSTG_KEY_INSTALL = 15,
    OPD_JSTG_KICKOUT     = 16,
    OPD_JSTG_DEAUTH      = 17,
};

#define OPD_WIFI_DIAG_HIST_CAP 8u

typedef struct {
    uint32_t seq;
    uint16_t freqMhz;
    uint16_t status;
    uint8_t  stage;
    uint8_t  akm;
    uint8_t  eapolRx;
    uint8_t  eapolTx;
    uint8_t  ssidLen;
    char     ssid[17];
} OpdWifiJoinEvent;

typedef struct {
    OpdWifiJoinEvent entries[OPD_WIFI_DIAG_HIST_CAP];
    uint32_t         nextSeq;
} OpdWifiDiagRing;

static inline const char *opd_wifi_diag_stage_name(uint8_t stage) {
    switch (stage) {
    case OPD_JSTG_NONE:        return "NONE";
    case OPD_JSTG_OK:          return "OK";
    case OPD_JSTG_INIT:        return "INIT";
    case OPD_JSTG_NOT_FOUND:   return "NO_AP";
    case OPD_JSTG_NO_PASS:     return "NO_PASS";
    case OPD_JSTG_PMK:         return "PMK";
    case OPD_JSTG_PEER_CREATE: return "PEER_CR";
    case OPD_JSTG_VDEV_START:  return "VDEV_ST";
    case OPD_JSTG_SAE:         return "SAE";
    case OPD_JSTG_AUTH:        return "AUTH";
    case OPD_JSTG_ASSOC:       return "ASSOC";
    case OPD_JSTG_PEER_ASSOC:  return "PEER_AS";
    case OPD_JSTG_VDEV_UP:     return "VDEV_UP";
    case OPD_JSTG_EAPOL_TO:    return "EAPOL_TO";
    case OPD_JSTG_MIC_FAIL:    return "MIC_FAIL";
    case OPD_JSTG_KEY_INSTALL: return "KEY_INST";
    case OPD_JSTG_KICKOUT:     return "KICKOUT";
    case OPD_JSTG_DEAUTH:      return "DEAUTH";
    default:                   return "UNK";
    }
}

static inline void opd_wifi_diag_push(OpdWifiDiagRing *ring, uint8_t stage, uint16_t status,
                                      uint16_t freqMhz, uint8_t akm, uint8_t eapolRx, uint8_t eapolTx,
                                      const uint8_t *ssid, uint8_t ssidLen) {
    if (!ring) return;
    uint32_t seq = ++ring->nextSeq;
    if (seq == 0u) seq = ++ring->nextSeq;
    OpdWifiJoinEvent *ev = &ring->entries[(seq - 1u) % OPD_WIFI_DIAG_HIST_CAP];
    memset(ev, 0, sizeof(*ev));
    ev->seq = seq;
    ev->stage = stage;
    ev->status = status;
    ev->freqMhz = freqMhz;
    ev->akm = akm;
    ev->eapolRx = eapolRx;
    ev->eapolTx = eapolTx;
    uint8_t n = ssidLen < 16u ? ssidLen : 16u;
    if (ssid && n > 0u) {
        for (uint8_t i = 0u; i < n; ++i) {
            uint8_t c = ssid[i];
            ev->ssid[i] = (c >= 32u && c < 127u && c != '\'' && c != '"' && c != '\\')
                              ? (char)c : '?';
        }
        ev->ssid[n] = '\0';
        ev->ssidLen = n;
    }
}

// ---- 4. Scan-guard timeout & join generation helpers ----
static inline bool opd_scan_guard_expired(uint32_t scanning, uint64_t startMs, uint64_t nowMs, uint64_t maxMs) {
    if (!scanning) return false;
    if (nowMs < startMs) return false;
    return (nowMs - startMs) >= maxMs;
}

typedef struct {
    uint32_t activeGen;
    bool     pending;
} OpdJoinGenTracker;

static inline uint32_t opd_join_gen_begin(OpdJoinGenTracker *t) {
    if (!t) return 0u;
    if (++t->activeGen == 0u) t->activeGen = 1u;
    t->pending = true;
    return t->activeGen;
}

static inline bool opd_join_gen_cancel(OpdJoinGenTracker *t) {
    if (!t) return false;
    bool was = t->pending;
    if (++t->activeGen == 0u) t->activeGen = 1u;
    t->pending = false;
    return was;
}

// Returns true iff this completion matches the currently pending join generation.
static inline bool opd_join_gen_complete(OpdJoinGenTracker *t, uint32_t gen) {
    if (!t || !t->pending || gen == 0u || gen != t->activeGen) return false;
    t->pending = false;
    return true;
}

// ---- 5. Stage-6 Wi-Fi diag summary (Stage6 -> Wifi) ----
typedef struct {
    uint32_t healthBits;   // subset of OPD_WHEALTH_*
    uint32_t qmiDropCnt;
    uint32_t qmiTruncCnt;
    uint32_t qmiStaleTxnCnt;
    int32_t  qmpRc;
    uint8_t  fwInitDone;
    uint8_t  calDone;
    uint8_t  fwReadyInd;
    uint8_t  dlBound;
} OpdStage6WifiDiag;

#ifdef __cplusplus
}
#endif
