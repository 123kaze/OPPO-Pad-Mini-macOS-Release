// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): Zero-kernel-dependency Goodix GT9966 HBP
// type=0x05 active stylus frame parser, IQ demodulator, 1D centroid/tilt solver,
// and standard USB HID Pen/Stylus (UsagePage 0x0d, Usage 0x02/0x20, Report ID 8) encoder.
//
// Shared directly between Opd2515TouchProbe.cpp / Opd2515TouchHid.cpp (XNU kernel)
// and tests/stylus_host_test.cpp (Mac host ASan+UBSan Gate C suite).
//
// Ground-truth verified from OPD2515_16.0.8.310 libafepanel_gt9966.so (ParseFramedata,
// TpdParseStylusData, StylusDataPreProc, IqToRawDataBySqrt, AppStylusProc) & live Boot #179 captures.
#ifndef OPD2515_STYLUS_PROTO_H
#define OPD2515_STYLUS_PROTO_H

#include <stdint.h>
#include <stddef.h>

namespace opd2515_stylus {

static constexpr uint8_t  kStylusReportId  = 0x08u;
static constexpr uint32_t kStylusReportLen = 10u; // [id, flags, x(2), y(2), pressure(2), tiltX(1), tiltY(1)]

static constexpr uint32_t kTxNum = 32u; // X axis (0..26879)
static constexpr uint32_t kRxNum = 48u; // Y axis (0..40319)

// 16x sub-pixel logical range matching stock Android touchpanel_pen (event4: 26880 x 40320)
// Physical 8.8" BOE XN254 panel: 121 x 182 mm
static constexpr uint16_t kStylusMaxX     = 26879u;
static constexpr uint16_t kStylusMaxY     = 40319u;
static constexpr uint16_t kStylusMaxPress = 16383u;
static constexpr int8_t   kStylusMaxTilt  = 60;

// Signal detection thresholds (above per-axis far-from-peak baseline; noise floor ~10-15)
static constexpr int32_t  kTipDetectThresh  = 28;
static constexpr int32_t  kRingDetectThresh = 22;
static constexpr uint16_t kTipPressDeadzone = 4u;

static constexpr uint8_t kFlagTipSwitch    = (1u << 0);
static constexpr uint8_t kFlagBarrelSwitch = (1u << 1);
static constexpr uint8_t kFlagInvert       = (1u << 2);
static constexpr uint8_t kFlagEraser       = (1u << 3);
static constexpr uint8_t kFlagInRange      = (1u << 4);

static inline uint16_t rd16(const uint8_t *p) {
    return static_cast<uint16_t>(static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8));
}

static inline int16_t rd16s(const uint8_t *p) {
    return static_cast<int16_t>(rd16(p));
}

// Fast exact integer sqrt(n) for uint32_t (-mgeneral-regs-only safe)
static inline uint32_t isqrt32(uint32_t n) {
    uint32_t x = n;
    uint32_t y = 0u;
    uint32_t bit = 1u << 30;
    while (bit > x) bit >>= 2;
    while (bit != 0u) {
        if (x >= y + bit) {
            x -= y + bit;
            y = (y >> 1) + bit;
        } else {
            y >>= 1;
        }
        bit >>= 2;
    }
    return y;
}

struct ParsedFrame {
    uint16_t frameIndex = 0;
    uint16_t frameLen   = 0;
    uint8_t  mask       = 0;
    uint8_t  flags9     = 0;

    bool     hasTip     = false;
    bool     tipIsIq    = false;
    const uint8_t *tipData = nullptr;

    bool     hasRing    = false;
    bool     ringIsIq   = false;
    const uint8_t *ringData = nullptr;

    bool     hasInfo    = false;
    uint8_t  sideKeys   = 0;
    uint8_t  freqIdx    = 0;
    uint8_t  tipValid   = 0;
    uint8_t  ringValid  = 0;
    uint8_t  forceState = 0; // info[0x0a]
    uint8_t  penType    = 0; // info[0x16]: 3 = OPPO Pencil 3

    const uint8_t *uplink    = nullptr;
    uint8_t        uplinkLen = 0;
    uint16_t       compLen   = 0;
};

struct StylusSample {
    bool     valid    = false;
    bool     inRange  = false;
    bool     tipDown  = false;
    uint8_t  buttons  = 0;
    uint8_t  penType  = 0;
    uint16_t x        = 0;
    uint16_t y        = 0;
    uint16_t pressure = 0;
    int8_t   tiltX    = 0;
    int8_t   tiltY    = 0;
    int32_t  tipPeakX = 0;
    int32_t  tipPeakY = 0;
    uint16_t frameIdx = 0;
};

struct StylusFilter {
    bool     active    = false;
    uint8_t  missCount = 0;
    int32_t  fx        = 0; // Q4 fixed-point
    int32_t  fy        = 0; // Q4 fixed-point
    int32_t  ftx       = 0; // Q4 tiltX
    int32_t  fty       = 0; // Q4 tiltY

    void reset() {
        active = false;
        missCount = 0;
        fx = fy = ftx = fty = 0;
    }
};

// Parse GT9966 HBP type=0x05 stylus frame header, verify checksum & trailing frame_index,
// and locate exact sub-block pointers in strict TpdParseStylusData wire order.
static inline bool parseType05Frame(const uint8_t *buf, size_t readLen, ParsedFrame &out) {
    out = ParsedFrame{};
    if (!buf || readLen < 16u) return false;
    if (buf[0] != 0x80u || buf[1] != 0x05u) return false;

    const uint16_t flen = rd16(buf + 6u);
    if (flen < 16u || static_cast<size_t>(flen) > readLen) return false;

    const uint16_t fidx = rd16(buf + 4u);
    const uint16_t fidxEnd = rd16(buf + flen - 2u);
    if (fidx != fidxEnd) return false;

    uint32_t csum = 0u;
    for (uint32_t i = 0u; i < 12u; ++i) csum += buf[i];
    if ((csum & 0xffffu) != rd16(buf + 12u)) return false;

    const uint8_t mask = buf[2];
    const uint8_t flags9 = buf[9];
    const uint8_t customLen = buf[11];
    const size_t bodyEnd = static_cast<size_t>(flen) - 2u;
    size_t off = 14u;

    out.frameIndex = fidx;
    out.frameLen = flen;
    out.mask = mask;
    out.flags9 = flags9;

    // 1. Tip (bit 0 raw amp 160B, else bit 5 interleaved IQ 320B)
    if (mask & 0x01u) {
        if (off + 160u > bodyEnd) return false;
        out.hasTip = true; out.tipIsIq = false; out.tipData = buf + off;
        off += 160u;
    } else if (mask & 0x20u) {
        if (off + 320u > bodyEnd) return false;
        out.hasTip = true; out.tipIsIq = true; out.tipData = buf + off;
        off += 320u;
    }

    // 2. Ring (bit 1 raw amp 160B, else bit 6 interleaved IQ 320B)
    if (mask & 0x02u) {
        if (off + 160u > bodyEnd) return false;
        out.hasRing = true; out.ringIsIq = false; out.ringData = buf + off;
        off += 160u;
    } else if (mask & 0x40u) {
        if (off + 320u > bodyEnd) return false;
        out.hasRing = true; out.ringIsIq = true; out.ringData = buf + off;
        off += 320u;
    }

    // 3. Aux raw3 (bit 2, 160B)
    if (mask & 0x04u) {
        if (off + 160u > bodyEnd) return false;
        off += 160u;
    }

    // 4. Self-cap raw (bit 3, 160B)
    if (mask & 0x08u) {
        if (off + 160u > bodyEnd) return false;
        off += 160u;
    }

    // 5. Compressed mutual (bit 7, 14B header + comp_len; always advance 14 even when comp_len==0!)
    if (mask & 0x80u) {
        if (off + 14u > bodyEnd) return false;
        const uint16_t compLen = rd16(buf + off + 12u);
        if (off + 14u + compLen > bodyEnd) return false;
        out.compLen = compLen;
        off += 14u + compLen;
    }

    // 6. Stylus info block (bit 4, 32B)
    if (mask & 0x10u) {
        if (off + 32u > bodyEnd) return false;
        const uint8_t *info = buf + off;
        out.hasInfo    = true;
        out.sideKeys   = info[0x02];
        out.freqIdx    = info[0x04];
        out.tipValid   = info[0x06];
        out.ringValid  = info[0x07];
        out.forceState = info[0x0a];
        out.penType    = info[0x16];
        off += 32u;
    }

    // 7. Optional FW request / uplink block (flags9 bit 4)
    if (flags9 & 0x10u) {
        if (off + 1u > bodyEnd) return false;
        const uint8_t rlen = buf[off];
        if (rlen == 0u || off + 1u + rlen > bodyEnd) return false;
        out.uplink = buf + off + 1u;
        out.uplinkLen = rlen;
        off += 1u + rlen;
    }

    // 8. Optional custom OPPO tail (customLen != 0, typically 76B)
    if (customLen != 0u) {
        if (off + customLen > bodyEnd) return false;
        off += customLen;
    }

    return off <= bodyEnd;
}

// Compute 1D peak & 1/16-channel centroid from N channels (either IQ or raw int16).
// Uses an inline 48-entry buffer on caller's scratch (192B max, caller keeps frame <= 512B).
// Returns peak-minus-baseline amplitude; writes pos16 in [0 .. (N-1)*16].
static inline int32_t solveAxis1D(const uint8_t *data, bool isIq, uint32_t chOff, uint32_t n,
                                  int32_t *ampScratch, int32_t &outPos16) {
    int32_t maxV = -1;
    uint32_t maxI = 0u;
    for (uint32_t i = 0u; i < n; ++i) {
        const uint32_t idx = chOff + i;
        int32_t v = 0;
        if (isIq) {
            const int32_t re = rd16s(data + idx * 4u);
            const int32_t im = rd16s(data + idx * 4u + 2u);
            v = static_cast<int32_t>(isqrt32(static_cast<uint32_t>(re * re + im * im)));
        } else {
            int32_t s = rd16s(data + idx * 2u);
            v = (s < 0) ? -s : s;
        }
        ampScratch[i] = v;
        if (v > maxV) {
            maxV = v;
            maxI = i;
        }
    }

    // Estimate per-axis floor from channels at least 6 away from peak (avoids DC offset bias)
    int32_t baseSum = 0;
    int32_t baseCnt = 0;
    for (uint32_t i = 0u; i < n; ++i) {
        uint32_t dist = (i > maxI) ? (i - maxI) : (maxI - i);
        if (dist >= 6u) {
            baseSum += ampScratch[i];
            baseCnt++;
        }
    }
    const int32_t base = (baseCnt > 0) ? (baseSum / baseCnt) : 0;
    const int32_t peak = maxV - base;
    if (peak <= 0) {
        outPos16 = static_cast<int32_t>(maxI) * 16;
        return 0;
    }

    // 5-point weighted centroid around maxI (clamped to [0 .. n-1])
    int32_t wSum = 0;
    int32_t wiSum = 0;
    const int32_t lo = (maxI >= 2u) ? static_cast<int32_t>(maxI) - 2 : 0;
    const int32_t hi = (maxI + 2u < n) ? static_cast<int32_t>(maxI) + 2 : static_cast<int32_t>(n) - 1;
    for (int32_t i = lo; i <= hi; ++i) {
        int32_t w = ampScratch[i] - base;
        if (w > 0) {
            wSum += w;
            wiSum += w * (i - static_cast<int32_t>(maxI));
        }
    }
    int32_t pos16 = static_cast<int32_t>(maxI) * 16;
    if (wSum > 0) {
        // Round toward nearest 1/16 channel
        int32_t num = wiSum * 16;
        pos16 += (num >= 0) ? ((num + wSum / 2) / wSum) : ((num - wSum / 2) / wSum);
    }
    const int32_t maxPos = static_cast<int32_t>(n - 1u) * 16;
    if (pos16 < 0) pos16 = 0;
    if (pos16 > maxPos) pos16 = maxPos;
    outPos16 = pos16;
    return peak;
}

static inline int8_t clampTilt(int32_t v) {
    if (v < -kStylusMaxTilt) return -kStylusMaxTilt;
    if (v > kStylusMaxTilt) return kStylusMaxTilt;
    return static_cast<int8_t>(v);
}

// Decode a parsed type=0x05 frame into a StylusSample (combines BLE pressure).
// ampScratch must have >= 48 int32_t entries (passed by caller to keep stack small).
static inline void decodeStylusSample(const ParsedFrame &pf, uint16_t blePressure,
                                      int32_t *ampScratch, StylusSample &out) {
    out = StylusSample{};
    out.frameIdx = pf.frameIndex;
    out.penType = pf.penType;
    if (!pf.hasTip || (pf.hasInfo && pf.forceState != 0u)) return;

    int32_t tipX16 = 0, tipY16 = 0;
    const int32_t pkX = solveAxis1D(pf.tipData, pf.tipIsIq, 0u, kTxNum, ampScratch, tipX16);
    const int32_t pkY = solveAxis1D(pf.tipData, pf.tipIsIq, kTxNum, kRxNum, ampScratch, tipY16);
    out.tipPeakX = pkX;
    out.tipPeakY = pkY;

    const bool infoOk = !pf.hasInfo || (pf.tipValid != 0u || pf.ringValid != 0u);
    if (!infoOk || pkX < kTipDetectThresh || pkY < kTipDetectThresh) {
        return;
    }

    out.valid = true;
    out.inRange = true;
    out.x = static_cast<uint16_t>((static_cast<uint32_t>(tipX16) * kStylusMaxX) / ((kTxNum - 1u) * 16u));
    out.y = static_cast<uint16_t>((static_cast<uint32_t>(tipY16) * kStylusMaxY) / ((kRxNum - 1u) * 16u));

    uint32_t p = blePressure;
    if (p > kStylusMaxPress) p = kStylusMaxPress;
    out.pressure = static_cast<uint16_t>(p);
    out.tipDown = (p >= kTipPressDeadzone);

    if (pf.hasInfo) {
        out.buttons = static_cast<uint8_t>((pf.sideKeys & 0x01u) ? 1u : 0u);
    }

    if (pf.hasRing && (!pf.hasInfo || pf.ringValid == 1u)) {
        int32_t ringX16 = 0, ringY16 = 0;
        const int32_t rPkX = solveAxis1D(pf.ringData, pf.ringIsIq, 0u, kTxNum, ampScratch, ringX16);
        const int32_t rPkY = solveAxis1D(pf.ringData, pf.ringIsIq, kTxNum, kRxNum, ampScratch, ringY16);
        if (rPkX >= kRingDetectThresh && rPkY >= kRingDetectThresh) {
            out.tiltX = clampTilt(((ringX16 - tipX16) * 30) / 16);
            out.tiltY = clampTilt(((ringY16 - tipY16) * 30) / 16);
        }
    }
}

// Adaptive integer EMA smoother + 3-frame lift hysteresis.
// Returns true if a HID report should be emitted.
static inline bool filterStylusSample(StylusFilter &st, const StylusSample &raw, StylusSample &out) {
    if (!raw.inRange) {
        if (!st.active) return false;
        if (++st.missCount < 3u) return false;
        int32_t lx = (st.fx + 8) / 16;
        int32_t ly = (st.fy + 8) / 16;
        if (lx < 0) lx = 0; else if (lx > kStylusMaxX) lx = kStylusMaxX;
        if (ly < 0) ly = 0; else if (ly > kStylusMaxY) ly = kStylusMaxY;
        st.reset();
        out = StylusSample{};
        out.valid = true;
        out.inRange = false;
        out.tipDown = false;
        out.x = static_cast<uint16_t>(lx);
        out.y = static_cast<uint16_t>(ly);
        out.frameIdx = raw.frameIdx;
        return true; // emit InRange=0 lift report at last valid (x, y)
    }

    st.missCount = 0;
    const int32_t rx = static_cast<int32_t>(raw.x) * 16;
    const int32_t ry = static_cast<int32_t>(raw.y) * 16;
    const int32_t rtx = static_cast<int32_t>(raw.tiltX) * 16;
    const int32_t rty = static_cast<int32_t>(raw.tiltY) * 16;

    if (!st.active) {
        st.active = true;
        st.fx = rx; st.fy = ry;
        st.ftx = rtx; st.fty = rty;
    } else {
        int32_t dx = rx - st.fx; if (dx < 0) dx = -dx;
        int32_t dy = ry - st.fy; if (dy < 0) dy = -dy;
        // Fast move (> ~4 logical px = 64 subpx): alpha = 3/4; slow/still: alpha = 3/8
        const bool fast = (dx + dy) > (64 * 16);
        if (fast) {
            st.fx += ((rx - st.fx) * 3) / 4;
            st.fy += ((ry - st.fy) * 3) / 4;
        } else {
            st.fx += ((rx - st.fx) * 3) / 8;
            st.fy += ((ry - st.fy) * 3) / 8;
        }
        st.ftx += (rtx - st.ftx) / 4;
        st.fty += (rty - st.fty) / 4;
    }

    out = raw;
    int32_t ox = (st.fx + 8) / 16;
    int32_t oy = (st.fy + 8) / 16;
    if (ox < 0) ox = 0; else if (ox > kStylusMaxX) ox = kStylusMaxX;
    if (oy < 0) oy = 0; else if (oy > kStylusMaxY) oy = kStylusMaxY;
    out.x = static_cast<uint16_t>(ox);
    out.y = static_cast<uint16_t>(oy);
    out.tiltX = clampTilt((st.ftx >= 0 ? (st.ftx + 8) : (st.ftx - 8)) / 16);
    out.tiltY = clampTilt((st.fty >= 0 ? (st.fty + 8) : (st.fty - 8)) / 16);
    return true;
}

static inline void encodeStylusReport(const StylusSample &s, uint8_t out[kStylusReportLen]) {
    uint8_t flags = 0u;
    if (s.inRange) {
        flags |= kFlagInRange;
        if (s.tipDown) flags |= kFlagTipSwitch;
        if (s.buttons & 1u) flags |= kFlagBarrelSwitch;
    }
    const uint16_t press = (s.inRange && s.tipDown) ? s.pressure : 0u;
    out[0] = kStylusReportId;
    out[1] = flags;
    out[2] = static_cast<uint8_t>(s.x & 0xffu);
    out[3] = static_cast<uint8_t>((s.x >> 8) & 0xffu);
    out[4] = static_cast<uint8_t>(s.y & 0xffu);
    out[5] = static_cast<uint8_t>((s.y >> 8) & 0xffu);
    out[6] = static_cast<uint8_t>(press & 0xffu);
    out[7] = static_cast<uint8_t>((press >> 8) & 0xffu);
    out[8] = static_cast<uint8_t>(s.tiltX);
    out[9] = static_cast<uint8_t>(s.tiltY);
}

// Standard USB HID Pen / Stylus descriptor (UsagePage 0x0d, Usage 0x02 Pen / 0x20 Stylus)
// Matches macOS BKHIDDirectTouchEventProcessor & IOHIDEventDriver natively.
#define OPD2515_STYLUS_HID_DESCRIPTOR \
    0x05, 0x0d,             /* Usage Page (Digitizers) */ \
    0x09, 0x02,             /* Usage (Pen) */ \
    0xa1, 0x01,             /* Collection (Application) */ \
    0x85, kStylusReportId,  /*   Report ID (8) */ \
    0x09, 0x20,             /*   Usage (Stylus) */ \
    0xa1, 0x00,             /*   Collection (Physical) */ \
    0x09, 0x42,             /*     Usage (Tip Switch) */ \
    0x09, 0x44,             /*     Usage (Barrel Switch) */ \
    0x09, 0x3c,             /*     Usage (Invert) */ \
    0x09, 0x45,             /*     Usage (Eraser) */ \
    0x09, 0x32,             /*     Usage (In Range) */ \
    0x15, 0x00,             /*     Logical Minimum (0) */ \
    0x25, 0x01,             /*     Logical Maximum (1) */ \
    0x75, 0x01,             /*     Report Size (1) */ \
    0x95, 0x05,             /*     Report Count (5) */ \
    0x81, 0x02,             /*     Input (Data, Var, Abs) */ \
    0x95, 0x03,             /*     Report Count (3) padding */ \
    0x81, 0x03,             /*     Input (Const, Var, Abs) */ \
    0x05, 0x01,             /*     Usage Page (Generic Desktop) */ \
    0x09, 0x30,             /*     Usage (X) */ \
    0x55, 0x0e,             /*     Unit Exponent (-2) -> 0.01 cm */ \
    0x65, 0x11,             /*     Unit (Centimeter, SI Linear) */ \
    0x35, 0x00,             /*     Physical Minimum (0) */ \
    0x46, 0xba, 0x04,       /*     Physical Maximum (1210 = 12.10 cm = 121.0 mm) */ \
    0x26, 0xff, 0x68,       /*     Logical Maximum (26879) */ \
    0x75, 0x10,             /*     Report Size (16) */ \
    0x95, 0x01,             /*     Report Count (1) */ \
    0x81, 0x02,             /*     Input (Data, Var, Abs) */ \
    0x09, 0x31,             /*     Usage (Y) */ \
    0x46, 0x1c, 0x07,       /*     Physical Maximum (1820 = 18.20 cm = 182.0 mm) */ \
    0x27, 0x7f, 0x9d, 0x00, 0x00, /* Logical Maximum (40319; 32-bit so signed HID parser stays positive) */ \
    0x81, 0x02,             /*     Input (Data, Var, Abs) */ \
    0x05, 0x0d,             /*     Usage Page (Digitizers) */ \
    0x09, 0x30,             /*     Usage (Tip Pressure) */ \
    0x55, 0x00,             /*     Unit Exponent (0) */ \
    0x65, 0x00,             /*     Unit (None) */ \
    0x35, 0x00,             /*     Physical Minimum (0) */ \
    0x46, 0xff, 0x3f,       /*     Physical Maximum (16383) */ \
    0x26, 0xff, 0x3f,       /*     Logical Maximum (16383) */ \
    0x81, 0x02,             /*     Input (Data, Var, Abs) */ \
    0x09, 0x3d,             /*     Usage (X Tilt) */ \
    0x09, 0x3e,             /*     Usage (Y Tilt) */ \
    0x15, 0xc4,             /*     Logical Minimum (-60) */ \
    0x25, 0x3c,             /*     Logical Maximum (60) */ \
    0x35, 0xc4,             /*     Physical Minimum (-60) */ \
    0x45, 0x3c,             /*     Physical Maximum (60) */ \
    0x65, 0x14,             /*     Unit (Degrees, Eng Rot) */ \
    0x75, 0x08,             /*     Report Size (8) */ \
    0x95, 0x02,             /*     Report Count (2) */ \
    0x81, 0x02,             /*     Input (Data, Var, Abs) */ \
    0xc0,                   /*   End Collection (Physical) */ \
    0xc0                    /* End Collection (Application) */

} // namespace opd2515_stylus

#endif // OPD2515_STYLUS_PROTO_H
