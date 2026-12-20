// SPDX-License-Identifier: BSD-2-Clause-Patent
// Zero-kernel-dependency 32x48 HBP (Host-Based Processing) capacitive touch imaging,
// watershed segmentation, 2nd-moment ellipse fitting, Hungarian global multi-finger tracker,
// and per-contact iPadOS/macOS-grade palm/edge/satellite rejection engine for OPPO Pad Mini
// (OPD2515, BOE XN254 8.8" 1680x2520 @ 3.8 mm pitch, Goodix GT9966).
//
// Shared directly between kernel driver (Opd2515TouchProbe.cpp) and Mac host ASan/UBSan
// benchmark & unit tests (tests/touch_eval_bench.cpp -> Gate C).
//
// Constraints:
//   - Zero floating-point registers (pure integer / Q8 / Q16 fixed-point).
//   - Zero dynamic allocation and strictly <512 B per-function kernel stack frames
//     (all working buffers live inside heap-allocated HbpEngineState).

#pragma once

#include <stdint.h>
#include <string.h>

#include "Opd2515TouchProto.h"

namespace opd2515_touch {

constexpr uint32_t kHbpMaxRows       = 48u;
constexpr uint32_t kHbpMaxCols       = 48u;
constexpr uint32_t kHbpMaxTaxels     = 32u * 48u; // 1536
constexpr uint32_t kHbpMaxPeaks      = 12u;
constexpr uint32_t kHbpInternalSlots = 10u; // tracks fingers + palms + edge grips simultaneously
constexpr uint32_t kHbpPalmHistCap   = 8u;
constexpr int32_t  kHbpPitch01Mm     = 38;  // 3.8 mm physical taxel pitch in 0.1 mm (0.01 cm)

enum ContactRole : uint8_t {
    kRoleNone          = 0,
    kRoleFinger        = 1,
    kRoleEdgeGuard     = 2, // stationary contact inside logical L/R bezel guard band
    kRolePalm          = 3, // large/flat/elongated palm or heel (one-way ratchet until lift!)
    kRolePalmSatellite = 4, // small fragment near an active/recent palm
    kRoleCancelled     = 5, // previously reported finger demoted to palm/edge/satellite
};

struct HbpConfig {
    int32_t  thresh;            // primary peak detection threshold (default 120)
    int32_t  hystNum;           // local hysteresis numerator (default 70 -> 0.70 * thresh)
    int32_t  hystDen;           // local hysteresis denominator (default 100)
    int32_t  subThreshDiv;      // centroid/watershed floor = thresh / subThreshDiv (default 3)
    uint32_t cmrMode;           // 0=off, 1=masked row, 2=masked row+col (default 2)
    uint32_t smoothLevel;       // 1-Euro strength (0=raw, 2=balanced iPadOS feel)
    bool     palmRejectEnable;  // enable multi-feature palm + satellite rejection
    bool     edgeGuardEnable;   // enable per-contact logical L/R bezel guard band
    int32_t  edgeMarginPx;      // logical L/R bezel width in px (default 56 px ~= 4.0 mm)
    int32_t  edgeUnlockPx;      // inward displacement to promote EdgeGuard -> Finger (default 44 px)
    int32_t  edgeCornerTopPx;   // top menu bar corner exemption height (default 140 px ~= 10 mm)
    int32_t  edgeCornerBotPx;   // bottom keyboard/dock corner exemption height (default 170 px ~= 12 mm)
    uint32_t edgeTapMaxMs;      // max duration for mid-edge deferred quick-tap replay (default 220 ms)
    int32_t  edgeTapMaxMovePx;  // max travel for mid-edge deferred quick-tap replay (default 36 px)
    int32_t  palmAreaTaxels;    // compact palm area threshold (default 22)
    int32_t  palmSpanMin;       // both-axis span threshold (default 6)
    int32_t  palmEdgeSpanMin;   // elongated edge-touch span threshold (default 5)
    int32_t  palmEdgeAreaMin;   // elongated edge-touch area threshold (default 12)
    int32_t  palmSatRadiusPx;   // satellite suppression radius around palm center (default 620 px ~= 45 mm)
    uint32_t palmSatHoldMs;     // temporal satellite suppression window after palm (default 250 ms)
    int32_t  saddleMergePct;    // merge peaks <= 8.5 mm apart if midpoint >= min(v1,v2)*pct/100 (default 88)
    uint8_t  displayRotation;   // 0=0, 1=90, 2=180, 3=270 (macOS CGDisplayRotation)
    uint8_t  layout;            // 0=32x48 (row->X, col->Y), 1=48x32 (row->Y, col->X)
    bool     swapXY;
    bool     flipX;
    bool     flipY;
    bool     zInstabilityGuard; // damp 1-Euro alpha on rapid Z rise/drop to stop tip-roll drift
};

inline HbpConfig defaultHbpConfig() {
    HbpConfig c = {};
    c.thresh            = 120;
    c.hystNum           = 70;
    c.hystDen           = 100;
    c.subThreshDiv      = 3;
    c.cmrMode           = 2u;
    c.smoothLevel       = 2u;
    c.palmRejectEnable  = true;
    c.edgeGuardEnable   = true;
    c.edgeMarginPx      = 56;   // ~4.0 mm (balances 8.8" macOS narrow-bezel UI & grip rejection)
    c.edgeUnlockPx      = 44;   // ~3.2 mm inward swipe promotes to Finger
    c.edgeCornerTopPx   = 140;  // ~10.0 mm top menu bar (Apple logo / clock / Control Center)
    c.edgeCornerBotPx   = 170;  // ~12.2 mm bottom corners (virtual keyboard dismiss / Dock)
    c.edgeTapMaxMs      = 220u; // quick tap <= 220 ms replays on lift; sustained grip > 220 ms drops
    c.edgeTapMaxMovePx  = 36;
    c.palmAreaTaxels    = 22;
    c.palmSpanMin       = 6;
    c.palmEdgeSpanMin   = 5;
    c.palmEdgeAreaMin   = 15;
    c.palmSatRadiusPx   = 620;  // ~45 mm
    c.palmSatHoldMs     = 250u;
    c.saddleMergePct    = 88;
    c.displayRotation   = 0u;
    c.layout            = 0u;
    c.swapXY            = false;
    c.flipX             = false;
    c.flipY             = false;
    c.zInstabilityGuard = true;
    return c;
}

struct HbpBlob {
    int32_t  peakR;
    int32_t  peakC;
    int32_t  peakVal;
    int32_t  sumW;
    int32_t  rQ8;           // sub-pixel row centroid * 256
    int32_t  cQ8;           // sub-pixel col centroid * 256
    int32_t  px;            // physical screen X (0..1679)
    int32_t  py;            // physical screen Y (0..2519)
    int32_t  density;       // sumW / areaTaxels
    int32_t  major01Mm;     // 2nd-moment major axis diameter in 0.1 mm (0.01 cm)
    int32_t  minor01Mm;     // 2nd-moment minor axis diameter in 0.1 mm (0.01 cm)
    int32_t  aspectQ8;      // major/minor * 256
    uint16_t areaTaxels;
    uint8_t  spanR;
    uint8_t  spanC;
    bool     touchesBorder;
    bool     elongatedAlongBorder;
    bool     isPalm;
};

struct HbpTrackSlot {
    bool            active;
    bool            everPalm;      // one-way ratchet: never revert Palm -> Finger until full lift
    bool            everCancelled; // once cancelled mid-touch, stay silent until full lift
    ContactRole     role;
    int8_t          hidSlot;       // 0..kMaxContacts-1 if currently emitted, else -1
    uint16_t        ageFrames;
    uint16_t        stableFrames;  // consecutive frames above low-SNR threshold
    int32_t         rawX;
    int32_t         rawY;
    int32_t         smoothX;
    int32_t         smoothY;
    int32_t         vx;            // px/frame velocity for prediction
    int32_t         vy;
    int32_t         downLogX;      // logical X at initial touch-down (for inward unlock)
    int32_t         downLogY;
    int32_t         maxLogTravel;  // max Manhattan travel in logical px (for quick-tap replay)
    int32_t         lastPeak;
    int32_t         lastR;
    int32_t         lastC;
    uint8_t         major01Mm;
    uint8_t         minor01Mm;
    uint16_t        areaTaxels;
    uint16_t        aspectQ8;
    uint32_t        downMs;
    TouchOneEuroSlot oneEuro;
};

struct HbpPalmHistory {
    bool     valid;
    int32_t  cx;
    int32_t  cy;
    uint32_t lastMs;
};

struct HbpStats {
    uint32_t frames;
    uint32_t peaksRaw;
    uint32_t peaksMerged;
    uint32_t palmRejects;
    uint32_t palmSatRejects;
    uint32_t edgeGuardDrops;
    uint32_t edgeGuardPromotes;
    uint32_t edgeCornerPasses;
    uint32_t edgeTapReplays;
    uint32_t singleCancels;
    uint32_t zInstabilityClamps;
    uint32_t idSwapsAvoided;
};

struct HbpFrameOutput {
    uint32_t count;                      // 0..kMaxContacts active Finger contacts to emit
    int32_t  xs[kMaxContacts];
    int32_t  ys[kMaxContacts];
    int32_t  ids[kMaxContacts];          // pinned external HID slot IDs (0..4)
    int32_t  strengths[kMaxContacts];    // peak signal
    uint8_t  widths01Mm[kMaxContacts];   // true ellipse width in 0.1 mm
    uint8_t  heights01Mm[kMaxContacts];  // true ellipse height in 0.1 mm
    int32_t  rawRs[kMaxContacts];
    int32_t  rawCs[kMaxContacts];
    uint32_t cancelMask;                 // bitmask of external HID slots to cancel (Confidence=0)
    int32_t  maxValidPeak;
    uint32_t activeInternalCount;        // total tracked contacts including palms/edges
};

struct HbpEngineState {
    HbpConfig      cfg;
    HbpStats       stats;
    uint8_t        fgMask[kHbpMaxTaxels];
    uint8_t        label[kHbpMaxTaxels];
    uint8_t        localHyst[kHbpMaxTaxels];
    int32_t        tmpLine[kHbpMaxCols]; // scratch for exact median CMR (off kernel stack)
    int16_t        peakR[kHbpMaxPeaks];
    int16_t        peakC[kHbpMaxPeaks];
    int32_t        peakV[kHbpMaxPeaks];
    uint8_t        peakAlive[kHbpMaxPeaks];
    uint32_t       peakCount;
    HbpBlob        blobs[kHbpMaxPeaks];
    uint32_t       blobCount;
    // Per-blob integer moment accumulators (kept off kernel stack)
    int64_t        accW[kHbpMaxPeaks];
    int64_t        accR[kHbpMaxPeaks];
    int64_t        accC[kHbpMaxPeaks];
    int64_t        accPosW[kHbpMaxPeaks];
    int64_t        accPosR[kHbpMaxPeaks];
    int64_t        accPosC[kHbpMaxPeaks];
    int64_t        accRR[kHbpMaxPeaks];
    int64_t        accCC[kHbpMaxPeaks];
    int64_t        accRC[kHbpMaxPeaks];
    int16_t        minR[kHbpMaxPeaks];
    int16_t        maxR[kHbpMaxPeaks];
    int16_t        minC[kHbpMaxPeaks];
    int16_t        maxC[kHbpMaxPeaks];
    uint16_t       area[kHbpMaxPeaks];
    // Hungarian global matching workspace (1-indexed, N <= kHbpMaxPeaks)
    int32_t        cost[kHbpMaxPeaks + 1u][kHbpMaxPeaks + 1u];
    int32_t        huU[kHbpMaxPeaks + 1u];
    int32_t        huV[kHbpMaxPeaks + 1u];
    int32_t        huP[kHbpMaxPeaks + 1u];
    int32_t        huWay[kHbpMaxPeaks + 1u];
    int32_t        huMinv[kHbpMaxPeaks + 1u];
    uint8_t        huUsed[kHbpMaxPeaks + 1u];
    int8_t         oldIdxList[kHbpInternalSlots];
    int8_t         blobToSlot[kHbpMaxPeaks];
    int8_t         slotToBlob[kHbpInternalSlots];
    uint8_t        hidSlotUsed[kMaxContacts];
    // Persistent tracking slots & palm history
    HbpTrackSlot   slots[kHbpInternalSlots];
    HbpPalmHistory palms[kHbpPalmHistCap];
    uint32_t       palmHistCursor;
    // Deferred mid-edge quick-tap replay pulse (emits 1-frame Down on lift, then clean Up next frame)
    bool           deferredTapActive;
    uint8_t        deferredTapFramesLeft;
    int32_t        deferredTapX;
    int32_t        deferredTapY;
    int32_t        deferredTapPeak;
    uint8_t        deferredTapW;
    uint8_t        deferredTapH;
};

inline void initHbpEngine(HbpEngineState &st) {
    memset(&st, 0, sizeof(st));
    st.cfg = defaultHbpConfig();
    for (uint32_t i = 0; i < kHbpInternalSlots; ++i) {
        st.slots[i].hidSlot = -1;
    }
}

inline void resetHbpTracks(HbpEngineState &st) {
    memset(st.slots, 0, sizeof(st.slots));
    for (uint32_t i = 0; i < kHbpInternalSlots; ++i) {
        st.slots[i].hidSlot = -1;
    }
    memset(st.palms, 0, sizeof(st.palms));
    st.palmHistCursor = 0u;
    st.deferredTapActive = false;
    st.deferredTapFramesLeft = 0u;
}

inline uint32_t hbpIsqrt64(uint64_t x) {
    if (x == 0ULL) return 0u;
    uint64_t res = 0ULL;
    uint64_t bit = 1ULL << 62;
    while (bit > x) bit >>= 2;
    while (bit != 0ULL) {
        if (x >= res + bit) {
            x -= res + bit;
            res = (res >> 1) + bit;
        } else {
            res >>= 1;
        }
        bit >>= 2;
    }
    return static_cast<uint32_t>(res);
}

inline void hbpPhysToLogical(int32_t px, int32_t py, uint8_t rot, int32_t &lx, int32_t &ly,
                             int32_t &logMaxX, int32_t &logMaxY) {
    if (px < 0) px = 0; else if (px > kPanelMaxX) px = kPanelMaxX;
    if (py < 0) py = 0; else if (py > kPanelMaxY) py = kPanelMaxY;
    if ((rot & 1u) != 0u) {
        logMaxX = kPanelMaxY;
        logMaxY = kPanelMaxX;
    } else {
        logMaxX = kPanelMaxX;
        logMaxY = kPanelMaxY;
    }
    switch (rot & 3u) {
        case 1u: lx = kPanelMaxY - py; ly = px; break;
        case 2u: lx = kPanelMaxX - px; ly = kPanelMaxY - py; break;
        case 3u: lx = py; ly = kPanelMaxX - px; break;
        default: lx = px; ly = py; break;
    }
}

inline uint8_t hbpClampDiam01Mm(int32_t v) {
    if (v < 45) return 45u;
    if (v > 250) return 250u;
    return static_cast<uint8_t>(v);
}

inline int32_t hbpMedianInPlace(int32_t *buf, uint32_t n) {
    if (n == 0u) return 0;
    for (uint32_t i = 1u; i < n; ++i) {
        int32_t key = buf[i];
        uint32_t j = i;
        while (j > 0u && buf[j - 1u] > key) {
            buf[j] = buf[j - 1u];
            --j;
        }
        buf[j] = key;
    }
    return buf[n / 2u];
}

// Stage A: Foreground-masked median-seeded Common-Mode Rejection (CMR).
// Uses exact row/col median (50% breakdown point) to seed foreground masking so 4-5 fingers
// on the same line or a large resting palm NEVER bias the OLED background offset estimate.
inline void hbpApplyMaskedCmr(HbpEngineState &st, int32_t *delta, uint32_t rows, uint32_t cols) {
    const uint32_t cmr = st.cfg.cmrMode;
    if (cmr == 0u || !delta || rows == 0u || cols == 0u) return;
    if (rows > kHbpMaxRows || cols > kHbpMaxCols) return;
    const uint32_t n = rows * cols;
    const int32_t fgCut = (st.cfg.thresh * 2) / 3; // e.g. 80 for thresh=120
    memset(st.fgMask, 0, n);

    // Pass 0: subtract rough row median first to remove large OLED row stripes before fg masking
    if (cmr >= 1u) {
        for (uint32_t r = 0; r < rows; ++r) {
            int32_t *rp = delta + r * cols;
            for (uint32_t c = 0; c < cols; ++c) st.tmpLine[c] = rp[c];
            int32_t med = hbpMedianInPlace(st.tmpLine, cols);
            for (uint32_t c = 0; c < cols; ++c) rp[c] -= med;
        }
    }
    if (cmr >= 2u) {
        for (uint32_t c = 0; c < cols; ++c) {
            for (uint32_t r = 0; r < rows; ++r) st.tmpLine[r] = delta[r * cols + c];
            int32_t med = hbpMedianInPlace(st.tmpLine, rows);
            for (uint32_t r = 0; r < rows; ++r) delta[r * cols + c] -= med;
        }
    }

    // Pass 1: flag true foreground taxels & their 3x3 shoulders (now that row/col stripes are gone)
    for (uint32_t r = 0; r < rows; ++r) {
        for (uint32_t c = 0; c < cols; ++c) {
            int32_t d = delta[r * cols + c];
            if (d < 0) d = -d;
            if (d >= fgCut) {
                for (int32_t dr = -1; dr <= 1; ++dr) {
                    int32_t rr = static_cast<int32_t>(r) + dr;
                    if (rr < 0 || rr >= static_cast<int32_t>(rows)) continue;
                    for (int32_t dc = -1; dc <= 1; ++dc) {
                        int32_t cc = static_cast<int32_t>(c) + dc;
                        if (cc < 0 || cc >= static_cast<int32_t>(cols)) continue;
                        st.fgMask[static_cast<uint32_t>(rr) * cols + static_cast<uint32_t>(cc)] = 1u;
                    }
                }
            }
        }
    }

    // Pass 2: refine residual row/col background using ONLY unmasked background taxels
    if (cmr >= 1u) {
        for (uint32_t r = 0; r < rows; ++r) {
            int32_t *rp = delta + r * cols;
            const uint8_t *mp = st.fgMask + r * cols;
            int32_t sum = 0, cnt = 0;
            for (uint32_t c = 0; c < cols; ++c) {
                if (!mp[c]) { sum += rp[c]; ++cnt; }
            }
            if (cnt >= 6) {
                int32_t cm = sum / cnt;
                for (uint32_t c = 0; c < cols; ++c) rp[c] -= cm;
            }
        }
    }
    if (cmr >= 2u) {
        for (uint32_t c = 0; c < cols; ++c) {
            int32_t sum = 0, cnt = 0;
            for (uint32_t r = 0; r < rows; ++r) {
                uint32_t idx = r * cols + c;
                if (!st.fgMask[idx]) { sum += delta[idx]; ++cnt; }
            }
            if (cnt >= 6) {
                int32_t cm = sum / cnt;
                for (uint32_t r = 0; r < rows; ++r) delta[r * cols + c] -= cm;
            }
        }
    }
}

// Stage B: Per-contact local hysteresis + 3x3 local maxima + saddle-prominence merge
// + steepest-ascent watershed segmentation (replaces legacy 7x7 greedy box suppression).
inline void hbpSegmentBlobs(HbpEngineState &st, const int32_t *posDelta, uint32_t rows, uint32_t cols) {
    const uint32_t n = rows * cols;
    const int32_t thresh = st.cfg.thresh > 10 ? st.cfg.thresh : 120;
    const int32_t hystThresh = (thresh * st.cfg.hystNum) / (st.cfg.hystDen > 0 ? st.cfg.hystDen : 100);
    const int32_t subThresh = thresh / (st.cfg.subThreshDiv > 0 ? st.cfg.subThreshDiv : 3);

    // 1. Mark local hysteresis zones ONLY around currently active internal slots (5x5 neighborhood)
    memset(st.localHyst, 0, n);
    for (uint32_t s = 0; s < kHbpInternalSlots; ++s) {
        if (!st.slots[s].active) continue;
        const int32_t sr = st.slots[s].lastR;
        const int32_t sc = st.slots[s].lastC;
        for (int32_t dr = -2; dr <= 2; ++dr) {
            int32_t rr = sr + dr;
            if (rr < 0 || rr >= static_cast<int32_t>(rows)) continue;
            for (int32_t dc = -2; dc <= 2; ++dc) {
                int32_t cc = sc + dc;
                if (cc < 0 || cc >= static_cast<int32_t>(cols)) continue;
                st.localHyst[static_cast<uint32_t>(rr) * cols + static_cast<uint32_t>(cc)] = 1u;
            }
        }
    }

    // 2. Collect top-K 8-neighborhood local maxima
    st.peakCount = 0u;
    for (uint32_t r = 0; r < rows; ++r) {
        for (uint32_t c = 0; c < cols; ++c) {
            const uint32_t idx = r * cols + c;
            const int32_t v = posDelta[idx];
            const int32_t need = st.localHyst[idx] ? hystThresh : thresh;
            if (v < need) continue;

            bool isMax = true;
            for (int32_t dr = -1; dr <= 1 && isMax; ++dr) {
                int32_t rr = static_cast<int32_t>(r) + dr;
                if (rr < 0 || rr >= static_cast<int32_t>(rows)) continue;
                for (int32_t dc = -1; dc <= 1; ++dc) {
                    if (dr == 0 && dc == 0) continue;
                    int32_t cc = static_cast<int32_t>(c) + dc;
                    if (cc < 0 || cc >= static_cast<int32_t>(cols)) continue;
                    uint32_t nidx = static_cast<uint32_t>(rr) * cols + static_cast<uint32_t>(cc);
                    int32_t nv = posDelta[nidx];
                    if (nv > v || (nv == v && nidx < idx)) {
                        isMax = false;
                        break;
                    }
                }
            }
            if (!isMax) continue;

            // Insert into peak list keeping strongest kHbpMaxPeaks
            uint32_t pos = st.peakCount;
            if (pos < kHbpMaxPeaks) {
                st.peakCount++;
            } else if (v <= st.peakV[kHbpMaxPeaks - 1u]) {
                continue;
            } else {
                pos = kHbpMaxPeaks - 1u;
            }
            while (pos > 0u && st.peakV[pos - 1u] < v) {
                st.peakR[pos] = st.peakR[pos - 1u];
                st.peakC[pos] = st.peakC[pos - 1u];
                st.peakV[pos] = st.peakV[pos - 1u];
                --pos;
            }
            st.peakR[pos] = static_cast<int16_t>(r);
            st.peakC[pos] = static_cast<int16_t>(c);
            st.peakV[pos] = v;
        }
    }
    st.stats.peaksRaw += st.peakCount;

    // 3. Saddle-prominence merge: suppress shallow noise double-peaks on the same flat fingerpad
    //    while preserving genuinely close fingers (2..3 taxels = 7.6..11.4 mm apart) with a valley.
    for (uint32_t i = 0; i < st.peakCount; ++i) st.peakAlive[i] = 1u;
    for (uint32_t i = 0; i < st.peakCount; ++i) {
        if (!st.peakAlive[i]) continue;
        for (uint32_t j = i + 1u; j < st.peakCount; ++j) {
            if (!st.peakAlive[j]) continue;
            int32_t dr = st.peakR[i] - st.peakR[j];
            int32_t dc = st.peakC[i] - st.peakC[j];
            int32_t d2 = dr * dr + dc * dc;
            if (d2 <= 2) {
                // Directly adjacent (<= 5.4 mm): cannot be two distinct fingertips
                st.peakAlive[j] = 0u;
                st.stats.peaksMerged++;
                continue;
            }
            if (d2 <= 10) {
                // Sample minimum along straight discrete line between peak i and peak j (3 samples)
                int32_t minBridge = st.peakV[j]; // j is weaker since sorted descending
                for (int32_t step = 1; step <= 3; ++step) {
                    int32_t mr = st.peakR[j] + (dr * step + (dr >= 0 ? 2 : -2)) / 4;
                    int32_t mc = st.peakC[j] + (dc * step + (dc >= 0 ? 2 : -2)) / 4;
                    if (mr >= 0 && mr < static_cast<int32_t>(rows) &&
                        mc >= 0 && mc < static_cast<int32_t>(cols)) {
                        int32_t mv = posDelta[static_cast<uint32_t>(mr) * cols + static_cast<uint32_t>(mc)];
                        if (mv < minBridge) minBridge = mv;
                    }
                }
                // Merge if valley is shallower than (100 - saddleMergePct)% (e.g. < 12% dip)
                if (minBridge * 100 >= st.peakV[j] * st.cfg.saddleMergePct) {
                    st.peakAlive[j] = 0u;
                    st.stats.peaksMerged++;
                }
            }
        }
    }

    // Compact surviving peaks
    uint32_t kept = 0u;
    for (uint32_t i = 0; i < st.peakCount; ++i) {
        if (!st.peakAlive[i]) continue;
        if (kept != i) {
            st.peakR[kept] = st.peakR[i];
            st.peakC[kept] = st.peakC[i];
            st.peakV[kept] = st.peakV[i];
        }
        kept++;
    }
    st.peakCount = kept;
    st.blobCount = 0u;
    if (kept == 0u) return;

    // 4. Steepest-ascent watershed labeling (zero recursion, path-compressed, O(active taxels))
    memset(st.label, 0, n);
    for (uint32_t p = 0; p < kept; ++p) {
        st.label[static_cast<uint32_t>(st.peakR[p]) * cols + static_cast<uint32_t>(st.peakC[p])] =
            static_cast<uint8_t>(p + 1u);
    }
    for (uint32_t r = 0; r < rows; ++r) {
        for (uint32_t c = 0; c < cols; ++c) {
            uint32_t idx = r * cols + c;
            if (st.label[idx] != 0u || posDelta[idx] < subThresh) continue;
            int32_t cr = static_cast<int32_t>(r);
            int32_t cc = static_cast<int32_t>(c);
            uint8_t assigned = 0u;
            for (int hop = 0; hop < 16; ++hop) {
                uint32_t cidx = static_cast<uint32_t>(cr) * cols + static_cast<uint32_t>(cc);
                if (st.label[cidx] != 0u) {
                    assigned = st.label[cidx];
                    break;
                }
                int32_t bestV = posDelta[cidx];
                int32_t bestR = cr, bestC = cc;
                for (int32_t dr = -1; dr <= 1; ++dr) {
                    int32_t nr = cr + dr;
                    if (nr < 0 || nr >= static_cast<int32_t>(rows)) continue;
                    for (int32_t dc = -1; dc <= 1; ++dc) {
                        if (dr == 0 && dc == 0) continue;
                        int32_t nc = cc + dc;
                        if (nc < 0 || nc >= static_cast<int32_t>(cols)) continue;
                        uint32_t nidx = static_cast<uint32_t>(nr) * cols + static_cast<uint32_t>(nc);
                        int32_t nv = posDelta[nidx];
                        if (nv > bestV || (nv == bestV && nidx < cidx)) {
                            bestV = nv;
                            bestR = nr;
                            bestC = nc;
                        }
                    }
                }
                if (bestR == cr && bestC == cc) {
                    // Hit a merged sub-peak; attach to nearest surviving peak within 4 taxels
                    int32_t bestD2 = 17;
                    for (uint32_t p = 0; p < kept; ++p) {
                        int32_t dpr = cr - st.peakR[p];
                        int32_t dpc = cc - st.peakC[p];
                        int32_t d2 = dpr * dpr + dpc * dpc;
                        if (d2 < bestD2) {
                            bestD2 = d2;
                            assigned = static_cast<uint8_t>(p + 1u);
                        }
                    }
                    break;
                }
                cr = bestR;
                cc = bestC;
            }
            st.label[idx] = assigned;
        }
    }

    // 5. Stage C: Accumulate 0th, 1st, and 2nd moments per watershed basin (pure integer)
    const int32_t areaCut = (thresh * 2) / 3; // area measured at ~0.67 * thresh
    for (uint32_t p = 0; p < kept; ++p) {
        st.accW[p] = st.accR[p] = st.accC[p] = 0;
        st.accPosW[p] = st.accPosR[p] = st.accPosC[p] = 0;
        st.accRR[p] = st.accCC[p] = st.accRC[p] = 0;
        st.minR[p] = st.peakR[p];
        st.maxR[p] = st.peakR[p];
        st.minC[p] = st.peakC[p];
        st.maxC[p] = st.peakC[p];
        st.area[p] = 0u;
    }
    for (uint32_t r = 0; r < rows; ++r) {
        for (uint32_t c = 0; c < cols; ++c) {
            uint32_t idx = r * cols + c;
            uint8_t lb = st.label[idx];
            if (lb == 0u || lb > kept) continue;
            uint32_t p = static_cast<uint32_t>(lb - 1u);
            int32_t v = posDelta[idx];
            int64_t w = static_cast<int64_t>(v);
            int64_t rr = static_cast<int64_t>(r);
            int64_t cc = static_cast<int64_t>(c);
            st.accW[p]  += w;
            st.accR[p]  += w * rr;
            st.accC[p]  += w * cc;
            st.accRR[p] += w * rr * rr;
            st.accCC[p] += w * cc * cc;
            st.accRC[p] += w * rr * cc;
            // Continuous soft-floor (v - subThresh) within 5x5 peak neighborhood for 1st-moment
            // centroid eliminates +-subThresh fringe step discontinuities while preserving exact
            // 2nd-moment ellipse & palm accumulators above.
            if (v > subThresh) {
                const int32_t dr = static_cast<int32_t>(r) - static_cast<int32_t>(st.peakR[p]);
                const int32_t dc = static_cast<int32_t>(c) - static_cast<int32_t>(st.peakC[p]);
                if (dr >= -2 && dr <= 2 && dc >= -2 && dc <= 2) {
                    const int64_t wp = static_cast<int64_t>(v - subThresh);
                    st.accPosW[p] += wp;
                    st.accPosR[p] += wp * rr;
                    st.accPosC[p] += wp * cc;
                }
            }
            if (v >= areaCut) {
                st.area[p]++;
                if (static_cast<int16_t>(r) < st.minR[p]) st.minR[p] = static_cast<int16_t>(r);
                if (static_cast<int16_t>(r) > st.maxR[p]) st.maxR[p] = static_cast<int16_t>(r);
                if (static_cast<int16_t>(c) < st.minC[p]) st.minC[p] = static_cast<int16_t>(c);
                if (static_cast<int16_t>(c) > st.maxC[p]) st.maxC[p] = static_cast<int16_t>(c);
            }
        }
    }

    for (uint32_t p = 0; p < kept; ++p) {
        if (st.accW[p] <= 0) continue;
        HbpBlob &b = st.blobs[st.blobCount++];
        memset(&b, 0, sizeof(b));
        b.peakR = st.peakR[p];
        b.peakC = st.peakC[p];
        b.peakVal = st.peakV[p];
        b.sumW = static_cast<int32_t>(st.accW[p] > 0x7fffffffLL ? 0x7fffffffLL : st.accW[p]);
        b.areaTaxels = st.area[p] > 0u ? st.area[p] : 1u;
        b.spanR = static_cast<uint8_t>((st.maxR[p] - st.minR[p]) + 1);
        b.spanC = static_cast<uint8_t>((st.maxC[p] - st.minC[p]) + 1);
        b.density = b.sumW / static_cast<int32_t>(b.areaTaxels);

        const int64_t sw = st.accW[p];
        const int64_t mrQ8 = (st.accR[p] * 256LL) / sw;
        const int64_t mcQ8 = (st.accC[p] * 256LL) / sw;
        const int64_t posRQ8 = (st.accPosW[p] > 0) ? ((st.accPosR[p] * 256LL) / st.accPosW[p]) : mrQ8;
        const int64_t posCQ8 = (st.accPosW[p] > 0) ? ((st.accPosC[p] * 256LL) / st.accPosW[p]) : mcQ8;
        b.rQ8 = static_cast<int32_t>(posRQ8);
        b.cQ8 = static_cast<int32_t>(posCQ8);

        // 2nd central moments in Q16 taxel^2 + uniform pixel quantization floor (1/12)
        constexpr int64_t kQuantQ16 = 5461LL;
        int64_t mrr = (st.accRR[p] * 65536LL) / sw - mrQ8 * mrQ8;
        int64_t mcc = (st.accCC[p] * 65536LL) / sw - mcQ8 * mcQ8;
        int64_t mrc = (st.accRC[p] * 65536LL) / sw - mrQ8 * mcQ8;
        if (mrr < 0) mrr = 0;
        if (mcc < 0) mcc = 0;
        mrr += kQuantQ16;
        mcc += kQuantQ16;

        int64_t trace = mrr + mcc;
        int64_t diff = mrr - mcc;
        uint64_t discArg = static_cast<uint64_t>(diff * diff + 4LL * mrc * mrc);
        int64_t disc = static_cast<int64_t>(hbpIsqrt64(discArg));
        int64_t lam1 = (trace + disc) / 2LL;
        int64_t lam2 = (trace > disc) ? (trace - disc) / 2LL : 0LL;
        int32_t sig1Q8 = static_cast<int32_t>(hbpIsqrt64(static_cast<uint64_t>(lam1)));
        int32_t sig2Q8 = static_cast<int32_t>(hbpIsqrt64(static_cast<uint64_t>(lam2)));

        // Diameter ~= 3.2 * sigma * pitch (0.1 mm): 3.2 * 38 / 256 ~= 0.475
        b.major01Mm = (sig1Q8 * 475) / 1000;
        b.minor01Mm = (sig2Q8 * 475) / 1000;
        b.aspectQ8  = (sig2Q8 > 0) ? ((sig1Q8 * 256) / sig2Q8) : 1024;

        // Border proximity & elongation-along-border check
        const bool nearRBorder = (st.minR[p] <= 2) || (st.maxR[p] >= static_cast<int16_t>(rows) - 3);
        const bool nearCBorder = (st.minC[p] <= 2) || (st.maxC[p] >= static_cast<int16_t>(cols) - 3);
        b.touchesBorder = nearRBorder || nearCBorder;
        b.elongatedAlongBorder = (nearRBorder && mcc > (mrr * 7) / 4) ||
                                 (nearCBorder && mrr > (mcc * 7) / 4);

        // Map Q8 soft-floor centroid coordinates to physical screen coordinates (0..1679, 0..2519)
        int32_t px = 0, py = 0;
        if (st.cfg.layout == 0u) {
            px = static_cast<int32_t>((posRQ8 * 1679LL) / (static_cast<int64_t>(rows - 1u) * 256LL));
            py = static_cast<int32_t>((posCQ8 * 2519LL) / (static_cast<int64_t>(cols - 1u) * 256LL));
        } else {
            px = static_cast<int32_t>((posCQ8 * 1679LL) / (static_cast<int64_t>(cols - 1u) * 256LL));
            py = static_cast<int32_t>((posRQ8 * 2519LL) / (static_cast<int64_t>(rows - 1u) * 256LL));
        }
        if (st.cfg.swapXY) {
            int32_t nx = (py * 1679) / 2519;
            int32_t ny = (px * 2519) / 1679;
            px = nx; py = ny;
        }
        if (px < 0) px = 0; else if (px > kPanelMaxX) px = kPanelMaxX;
        if (py < 0) py = 0; else if (py > kPanelMaxY) py = kPanelMaxY;
        if (st.cfg.flipX) px = kPanelMaxX - px;
        if (st.cfg.flipY) py = kPanelMaxY - py;
        b.px = px;
        b.py = py;

        // Multi-feature palm classification (never kills the whole frame!)
        if (st.cfg.palmRejectEnable) {
            const uint8_t maxSpan = b.spanR > b.spanC ? b.spanR : b.spanC;
            const bool hugeArea = (static_cast<int32_t>(b.areaTaxels) >= st.cfg.palmAreaTaxels);
            const bool wideBoth = (static_cast<int32_t>(b.spanR) >= st.cfg.palmSpanMin &&
                                   static_cast<int32_t>(b.spanC) >= st.cfg.palmSpanMin);
            const bool edgeLong = b.touchesBorder &&
                                  (static_cast<int32_t>(maxSpan) >= st.cfg.palmEdgeSpanMin) &&
                                  (static_cast<int32_t>(b.areaTaxels) >= st.cfg.palmEdgeAreaMin) &&
                                  (b.elongatedAlongBorder || b.aspectQ8 >= 430); // aspect >= 1.68
            const bool hugeMajor = (b.major01Mm >= 210); // >= 21.0 mm (2x normal fingertip)
            b.isPalm = hugeArea || wideBoth || edgeLong || hugeMajor;
        }
    }
}

// Stage D: Global minimum-cost assignment via Hungarian algorithm (O(N^3), N <= 12).
// Prevents ContactID swaps when fast fingers cross or invert relative peak strength.
inline void hbpMatchGlobal(HbpEngineState &st) {
    uint32_t nOld = 0u;
    for (uint32_t s = 0; s < kHbpInternalSlots; ++s) {
        st.slotToBlob[s] = -1;
        if (st.slots[s].active) {
            st.oldIdxList[nOld++] = static_cast<int8_t>(s);
        }
    }
    const uint32_t nNew = st.blobCount;
    for (uint32_t b = 0; b < nNew; ++b) st.blobToSlot[b] = -1;
    if (nOld == 0u || nNew == 0u) return;

    const uint32_t n = (nOld > nNew) ? nOld : nNew;
    constexpr int32_t kMaxDistPx = 320;
    constexpr int32_t kNoMatchCost = kMaxDistPx * kMaxDistPx; // 102,400

    for (uint32_t i = 1u; i <= n; ++i) {
        for (uint32_t j = 1u; j <= n; ++j) {
            if (i <= nOld && j <= nNew) {
                const HbpTrackSlot &sl = st.slots[static_cast<uint32_t>(st.oldIdxList[i - 1u])];
                const HbpBlob &bl = st.blobs[j - 1u];
                // Velocity-predicted position (half-step damped extrapolation)
                int32_t predX = sl.smoothX + (sl.vx / 2);
                int32_t predY = sl.smoothY + (sl.vy / 2);
                int32_t dx = bl.px - predX;
                int32_t dy = bl.py - predY;
                int32_t d2 = dx * dx + dy * dy;
                // Modest size consistency penalty so a tiny fingertip doesn't steal a palm slot
                int32_t dd = bl.major01Mm - static_cast<int32_t>(sl.major01Mm);
                int32_t c = d2 + (dd * dd) / 2;
                st.cost[i][j] = (c < kNoMatchCost) ? c : kNoMatchCost;
            } else {
                st.cost[i][j] = kNoMatchCost;
            }
        }
    }

    for (uint32_t i = 0u; i <= n; ++i) {
        st.huU[i] = 0;
        st.huV[i] = 0;
        st.huP[i] = 0;
        st.huWay[i] = 0;
    }

    constexpr int32_t kInf = 0x3fffffff;
    for (uint32_t i = 1u; i <= n; ++i) {
        st.huP[0] = static_cast<int32_t>(i);
        uint32_t j0 = 0u;
        for (uint32_t j = 0u; j <= n; ++j) {
            st.huMinv[j] = kInf;
            st.huUsed[j] = 0u;
        }
        do {
            st.huUsed[j0] = 1u;
            uint32_t i0 = static_cast<uint32_t>(st.huP[j0]);
            int32_t delta = kInf;
            uint32_t j1 = 0u;
            for (uint32_t j = 1u; j <= n; ++j) {
                if (st.huUsed[j]) continue;
                int32_t cur = st.cost[i0][j] - st.huU[i0] - st.huV[j];
                if (cur < st.huMinv[j]) {
                    st.huMinv[j] = cur;
                    st.huWay[j] = static_cast<int32_t>(j0);
                }
                if (st.huMinv[j] < delta) {
                    delta = st.huMinv[j];
                    j1 = j;
                }
            }
            for (uint32_t j = 0u; j <= n; ++j) {
                if (st.huUsed[j]) {
                    st.huU[static_cast<uint32_t>(st.huP[j])] += delta;
                    st.huV[j] -= delta;
                } else {
                    st.huMinv[j] -= delta;
                }
            }
            j0 = j1;
        } while (st.huP[j0] != 0);

        do {
            uint32_t j1 = static_cast<uint32_t>(st.huWay[j0]);
            st.huP[j0] = st.huP[j1];
            j0 = j1;
        } while (j0 != 0u);
    }

    for (uint32_t j = 1u; j <= n; ++j) {
        if (st.huP[j] > 0) {
            uint32_t i = static_cast<uint32_t>(st.huP[j]);
            if (i <= nOld && j <= nNew && st.cost[i][j] < kNoMatchCost) {
                int8_t sIdx = st.oldIdxList[i - 1u];
                int8_t bIdx = static_cast<int8_t>(j - 1u);
                st.slotToBlob[static_cast<uint32_t>(sIdx)] = bIdx;
                st.blobToSlot[static_cast<uint32_t>(bIdx)] = sIdx;
            }
        }
    }
}

inline void hbpRecordPalm(HbpEngineState &st, int32_t cx, int32_t cy, uint32_t nowMs) {
    // Update existing nearby palm entry if present
    for (uint32_t i = 0; i < kHbpPalmHistCap; ++i) {
        if (!st.palms[i].valid) continue;
        int32_t dx = st.palms[i].cx - cx;
        int32_t dy = st.palms[i].cy - cy;
        if (dx * dx + dy * dy <= 250 * 250) {
            st.palms[i].cx = cx;
            st.palms[i].cy = cy;
            st.palms[i].lastMs = nowMs;
            return;
        }
    }
    uint32_t idx = st.palmHistCursor % kHbpPalmHistCap;
    st.palmHistCursor++;
    st.palms[idx].valid = true;
    st.palms[idx].cx = cx;
    st.palms[idx].cy = cy;
    st.palms[idx].lastMs = nowMs;
}

inline bool hbpIsNearRecentPalm(const HbpEngineState &st, int32_t px, int32_t py, uint32_t nowMs) {
    const int64_t r2 = static_cast<int64_t>(st.cfg.palmSatRadiusPx) *
                       static_cast<int64_t>(st.cfg.palmSatRadiusPx);
    for (uint32_t i = 0; i < kHbpPalmHistCap; ++i) {
        if (!st.palms[i].valid) continue;
        if ((nowMs - st.palms[i].lastMs) > st.cfg.palmSatHoldMs) continue;
        int64_t dx = static_cast<int64_t>(px) - st.palms[i].cx;
        int64_t dy = static_cast<int64_t>(py) - st.palms[i].cy;
        if (dx * dx + dy * dy <= r2) return true;
    }
    return false;
}

// Main per-frame entry point.
// Expects `posDelta` already subtracted from baseline, CMR-cleaned (or call hbpApplyMaskedCmr first),
// and sign-flipped so touch contacts are POSITIVE.
inline void processHbpFrame(
    HbpEngineState &st,
    const int32_t *posDelta,
    uint32_t rows,
    uint32_t cols,
    uint32_t nowMs,
    HbpFrameOutput &out
) {
    memset(&out, 0, sizeof(out));
    st.stats.frames++;
    if (!posDelta || rows == 0u || cols == 0u || rows * cols > kHbpMaxTaxels) return;

    // 1. Expire stale palm history entries
    for (uint32_t i = 0; i < kHbpPalmHistCap; ++i) {
        if (st.palms[i].valid && (nowMs - st.palms[i].lastMs) > st.cfg.palmSatHoldMs) {
            st.palms[i].valid = false;
        }
    }

    // 2. Segment watershed blobs & fit 2nd-moment ellipses
    hbpSegmentBlobs(st, posDelta, rows, cols);

    // 3. Global minimum-cost velocity-predicted tracking
    hbpMatchGlobal(st);

    // 4. Release unmatched old slots cleanly (normal lift, NOT cancel!)
    //    If a compact mid-edge EdgeGuard contact lifted quickly with tiny travel (<= edgeTapMaxMs),
    //    queue a deferred 1-frame Tap pulse (Apple Edge Hold / Tentative semantics) so intentional
    //    taps on bezel-adjacent UI (e.g. keyboard Q/P/A/L, scrollbars) succeed while grips drop!
    for (uint32_t s = 0; s < kHbpInternalSlots; ++s) {
        if (st.slots[s].active && st.slotToBlob[s] < 0) {
            const HbpTrackSlot &sl = st.slots[s];
            const uint32_t durMs = (nowMs >= sl.downMs) ? (nowMs - sl.downMs) : 0u;
            if (sl.role == kRoleEdgeGuard && !sl.everPalm && !sl.everCancelled &&
                st.cfg.edgeTapMaxMs > 0u && durMs <= st.cfg.edgeTapMaxMs &&
                sl.maxLogTravel <= st.cfg.edgeTapMaxMovePx &&
                sl.areaTaxels <= 12u && sl.aspectQ8 < 420u) {
                st.deferredTapActive = true;
                st.deferredTapFramesLeft = 1u;
                st.deferredTapX = sl.smoothX;
                st.deferredTapY = sl.smoothY;
                st.deferredTapPeak = sl.lastPeak;
                st.deferredTapW = sl.minor01Mm;
                st.deferredTapH = sl.major01Mm;
                st.stats.edgeTapReplays++;
            }
            memset(&st.slots[s], 0, sizeof(st.slots[s]));
            st.slots[s].hidSlot = -1;
        }
    }

    // 5. Allocate free internal slots for newly arrived unmatched blobs
    for (uint32_t b = 0; b < st.blobCount; ++b) {
        if (st.blobToSlot[b] >= 0) continue;
        int32_t freeS = -1;
        for (uint32_t s = 0; s < kHbpInternalSlots; ++s) {
            if (!st.slots[s].active && st.slotToBlob[s] < 0) { freeS = static_cast<int32_t>(s); break; }
        }
        if (freeS < 0) continue;
        st.blobToSlot[b] = static_cast<int8_t>(freeS);
        st.slotToBlob[static_cast<uint32_t>(freeS)] = static_cast<int8_t>(b);
    }

    // 6. Record all palms from this frame BEFORE evaluating satellites
    if (st.cfg.palmRejectEnable) {
        for (uint32_t b = 0; b < st.blobCount; ++b) {
            if (st.blobs[b].isPalm) {
                hbpRecordPalm(st, st.blobs[b].px, st.blobs[b].py, nowMs);
            }
        }
    }

    // 7. Update each matched internal slot: role state machine, smoothing, and per-slot cancel
    memset(st.hidSlotUsed, 0, sizeof(st.hidSlotUsed));
    for (uint32_t s = 0; s < kHbpInternalSlots; ++s) {
        if (st.slots[s].active && st.slots[s].hidSlot >= 0 &&
            st.slots[s].hidSlot < static_cast<int8_t>(kMaxContacts)) {
            st.hidSlotUsed[static_cast<uint32_t>(st.slots[s].hidSlot)] = 1u;
        }
    }

    const int32_t highSnrThresh = (st.cfg.thresh * 3) / 2;
    for (uint32_t s = 0; s < kHbpInternalSlots; ++s) {
        int8_t bIdx = st.slotToBlob[s];
        if (bIdx < 0) continue;
        HbpTrackSlot &sl = st.slots[s];
        const HbpBlob &bl = st.blobs[static_cast<uint32_t>(bIdx)];
        const bool isNew = !sl.active;
        int32_t lx = 0, ly = 0, logMaxX = kPanelMaxX, logMaxY = kPanelMaxY;
        hbpPhysToLogical(bl.px, bl.py, st.cfg.displayRotation, lx, ly, logMaxX, logMaxY);

        if (isNew) {
            memset(&sl, 0, sizeof(sl));
            sl.active = true;
            sl.hidSlot = -1;
            sl.role = kRoleFinger;
            sl.downLogX = lx;
            sl.downLogY = ly;
            sl.downMs = nowMs;
            resetOneEuroSlot(sl.oneEuro);
            sl.lastPeak = bl.peakVal;
            sl.smoothX = bl.px;
            sl.smoothY = bl.py;
        }
        sl.ageFrames++;

        // Z-instability damping during rapid touch-down / lift-off prevents tip-roll centroid drift
        // (mirrors Apple InstabilityFilter::computeZSignalInstability: caps alpha directly so
        //  a sudden false jump on lift-off cannot fool the 1-Euro speed ramp into 98% tracking).
        bool zUnstable = false;
        if (!isNew && st.cfg.zInstabilityGuard && sl.lastPeak > 0) {
            int32_t dz = bl.peakVal - sl.lastPeak;
            if (dz < 0) dz = -dz;
            if (dz * 100 >= sl.lastPeak * 35) {
                zUnstable = true;
                st.stats.zInstabilityClamps++;
            }
        }
        int32_t prevSmX = sl.smoothX;
        int32_t prevSmY = sl.smoothY;
        int32_t fx = bl.px, fy = bl.py;
        if (zUnstable) {
            // Hold 80% of prior stable position while Z is collapsing/spiking; sync 1-Euro state
            fx = prevSmX + (bl.px - prevSmX) / 5;
            fy = prevSmY + (bl.py - prevSmY) / 5;
            sl.oneEuro.xQ8 = fx * 256;
            sl.oneEuro.yQ8 = fy * 256;
        } else {
            filterOneEuroStep(sl.oneEuro, bl.px, bl.py, st.cfg.smoothLevel, fx, fy);
        }
        sl.rawX = bl.px;
        sl.rawY = bl.py;
        sl.smoothX = fx;
        sl.smoothY = fy;
        sl.vx = isNew ? 0 : (fx - prevSmX);
        sl.vy = isNew ? 0 : (fy - prevSmY);
        sl.lastPeak = bl.peakVal;
        sl.lastR = bl.peakR;
        sl.lastC = bl.peakC;
        sl.major01Mm = hbpClampDiam01Mm(bl.major01Mm);
        sl.minor01Mm = hbpClampDiam01Mm(bl.minor01Mm);
        sl.areaTaxels = bl.areaTaxels;
        sl.aspectQ8 = static_cast<uint16_t>(bl.aspectQ8 > 65535 ? 65535 : bl.aspectQ8);
        {
            int32_t dlx = lx - sl.downLogX; if (dlx < 0) dlx = -dlx;
            int32_t dly = ly - sl.downLogY; if (dly < 0) dly = -dly;
            if (dlx + dly > sl.maxLogTravel) sl.maxLogTravel = dlx + dly;
        }

        // Low-SNR debounce: high-SNR single peak OR integrated multi-taxel finger (handles a
        // real fingertip centered cleanly on the gap between 4 taxels where single-taxel peak
        // dips ~30% while total integrated energy sumW stays high!) passes on frame 1 (0 delay).
        const bool clearMultiTaxelFinger = (bl.peakVal >= (st.cfg.thresh * 115) / 100) &&
                                           (bl.areaTaxels >= 3u) &&
                                           (bl.sumW >= st.cfg.thresh * 4);
        if (bl.peakVal >= highSnrThresh || clearMultiTaxelFinger) {
            sl.stableFrames = 2u;
        } else if (sl.stableFrames < 2u) {
            sl.stableFrames++;
        }

        // Per-contact role classification (one-way ratchet for Palm & Cancelled!)
        if (sl.everPalm || bl.isPalm) {
            if (!sl.everPalm) st.stats.palmRejects++;
            sl.everPalm = true;
            sl.role = kRolePalm;
        } else if (sl.everCancelled) {
            sl.role = kRoleCancelled;
        } else if (st.cfg.palmRejectEnable && isNew && hbpIsNearRecentPalm(st, bl.px, bl.py, nowMs)) {
            sl.everPalm = true; // lock satellite until lift
            sl.role = kRolePalmSatellite;
            st.stats.palmSatRejects++;
        } else if (st.cfg.palmRejectEnable && !isNew && sl.ageFrames <= 3u &&
                   sl.hidSlot >= 0 && hbpIsNearRecentPalm(st, bl.px, bl.py, nowMs) &&
                   bl.areaTaxels >= 12u) {
            // Fragment landed slightly before main palm blob formed -> retroactive cancel!
            sl.everPalm = true;
            sl.role = kRolePalmSatellite;
            st.stats.palmSatRejects++;
        } else if (st.cfg.edgeGuardEnable && st.cfg.edgeMarginPx > 0) {
            const bool inLeftEdge  = (sl.downLogX < st.cfg.edgeMarginPx);
            const bool inRightEdge = (sl.downLogX > (logMaxX - st.cfg.edgeMarginPx));
            const bool inCornerUi  = (sl.downLogY < st.cfg.edgeCornerTopPx) ||
                                     (sl.downLogY > (logMaxY - st.cfg.edgeCornerBotPx));
            const bool isCompactTip = (bl.areaTaxels <= 12u) && (bl.aspectQ8 < 420);
            if (isNew && (inLeftEdge || inRightEdge)) {
                if (inCornerUi && isCompactTip) {
                    // Exempt compact fingertip taps in the 4 UI corners (Apple logo, menu bar
                    // clock/CC, virtual keyboard dismiss, Dock) while still blocking palms!
                    sl.role = kRoleFinger;
                    st.stats.edgeCornerPasses++;
                } else {
                    sl.role = kRoleEdgeGuard;
                    st.stats.edgeGuardDrops++;
                }
            } else if (sl.role == kRoleEdgeGuard) {
                const int32_t inward = inLeftEdge ? (lx - sl.downLogX) : (sl.downLogX - lx);
                // Promote ONLY if this specific contact moves decisively inward (never because
                // a second finger landed in the center of the screen!)
                if (inward >= st.cfg.edgeUnlockPx) {
                    sl.role = kRoleFinger;
                    sl.stableFrames = 2u;
                    st.stats.edgeGuardPromotes++;
                }
            }
        }

        // Handle retroactive single-contact cancellation!
        if (sl.role != kRoleFinger) {
            if (sl.hidSlot >= 0) {
                out.cancelMask |= (1u << static_cast<uint32_t>(sl.hidSlot));
                st.hidSlotUsed[static_cast<uint32_t>(sl.hidSlot)] = 0u;
                sl.hidSlot = -1;
                sl.everCancelled = true;
                st.stats.singleCancels++;
            }
            continue;
        }

        if (sl.stableFrames < 2u) continue;

        // Bind a persistent external HID slot (0..kMaxContacts-1)
        if (sl.hidSlot < 0) {
            for (uint32_t hs = 0; hs < kMaxContacts; ++hs) {
                if (!st.hidSlotUsed[hs]) {
                    sl.hidSlot = static_cast<int8_t>(hs);
                    st.hidSlotUsed[hs] = 1u;
                    break;
                }
            }
        }
        if (sl.hidSlot < 0 || out.count >= kMaxContacts) continue;

        uint32_t oi = out.count++;
        out.xs[oi] = sl.smoothX;
        out.ys[oi] = sl.smoothY;
        out.ids[oi] = sl.hidSlot;
        out.strengths[oi] = sl.lastPeak;
        out.widths01Mm[oi] = sl.minor01Mm;
        out.heights01Mm[oi] = sl.major01Mm;
        out.rawRs[oi] = sl.lastR;
        out.rawCs[oi] = sl.lastC;
        if (sl.lastPeak > out.maxValidPeak) out.maxValidPeak = sl.lastPeak;
    }

    // 8. Emit queued deferred mid-edge quick-tap pulse (1-frame Down -> next frame clean Up)
    if (st.deferredTapActive) {
        if (st.deferredTapFramesLeft > 0u && out.count < kMaxContacts) {
            int32_t hs = -1;
            for (uint32_t k = 0; k < kMaxContacts; ++k) {
                if (!st.hidSlotUsed[k]) { hs = static_cast<int32_t>(k); st.hidSlotUsed[k] = 1u; break; }
            }
            if (hs >= 0) {
                uint32_t oi = out.count++;
                out.xs[oi] = st.deferredTapX;
                out.ys[oi] = st.deferredTapY;
                out.ids[oi] = hs;
                out.strengths[oi] = st.deferredTapPeak;
                out.widths01Mm[oi] = st.deferredTapW;
                out.heights01Mm[oi] = st.deferredTapH;
                if (st.deferredTapPeak > out.maxValidPeak) out.maxValidPeak = st.deferredTapPeak;
            }
            st.deferredTapFramesLeft--;
        } else {
            st.deferredTapActive = false;
        }
    }

    uint32_t actInt = 0u;
    for (uint32_t s = 0; s < kHbpInternalSlots; ++s) {
        if (st.slots[s].active) actInt++;
    }
    out.activeInternalCount = actInt;
}

} // namespace opd2515_touch
