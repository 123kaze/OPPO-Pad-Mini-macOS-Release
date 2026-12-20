// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): Zero-dependency RAW10 BGGR -> NV12 ('420v') lightweight ISP.
// Shared directly between OPDCamera.systemextension and Mac host ASan+UBSan Gate C unit tests.
#ifndef OPD2515_RAW10_ISP_H
#define OPD2515_RAW10_ISP_H

#include <cmath>
#include <cstdint>
#include <cstring>

namespace opd2515_isp {

struct IspState {
    uint8_t  gammaLut[1024]; // linear [0..1023] -> sRGB [0..255]
    uint32_t gainRQ10;       // EMA-smoothed R AWB gain (1024 = 1.0x)
    uint32_t gainGQ10;       // G reference gain (1024 = 1.0x)
    uint32_t gainBQ10;       // EMA-smoothed B AWB gain (1024 = 1.0x)
    bool     inited;
};

static inline void initIspState(IspState *st) {
    if (!st) return;
    for (uint32_t i = 0u; i < 1024u; ++i) {
        const double x = static_cast<double>(i) / 1023.0;
        const double s = (x <= 0.0031308) ? (12.92 * x)
                                          : (1.055 * std::pow(x, 1.0 / 2.4) - 0.055);
        int v = static_cast<int>(s * 255.0 + 0.5);
        if (v < 0) v = 0;
        if (v > 255) v = 255;
        st->gammaLut[i] = static_cast<uint8_t>(v);
    }
    st->gainRQ10 = 1350u; // Mild daylight starting point (converges via grey-world EMA in ~8 frames)
    st->gainGQ10 = 1024u;
    st->gainBQ10 = 1450u;
    st->inited   = true;
}

static inline uint32_t clampU32(uint32_t v, uint32_t lo, uint32_t hi) {
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

// Fast RGB8 -> BT.601 Video Range YCbCr ('420v': Y in [16..235], Cb/Cr in [16..240]).
static inline void rgbToYCbCr601(uint32_t r, uint32_t g, uint32_t b,
                                 uint8_t *outY, uint8_t *outCb, uint8_t *outCr) {
    const int32_t y  = ((66 * static_cast<int32_t>(r) + 129 * static_cast<int32_t>(g) +
                         25 * static_cast<int32_t>(b) + 128) >> 8) + 16;
    const int32_t cb = ((-38 * static_cast<int32_t>(r) - 74 * static_cast<int32_t>(g) +
                         112 * static_cast<int32_t>(b) + 128) >> 8) + 128;
    const int32_t cr = ((112 * static_cast<int32_t>(r) - 94 * static_cast<int32_t>(g) -
                         18 * static_cast<int32_t>(b) + 128) >> 8) + 128;
    *outY  = static_cast<uint8_t>(y < 16 ? 16 : (y > 235 ? 235 : y));
    *outCb = static_cast<uint8_t>(cb < 16 ? 16 : (cb > 240 ? 240 : cb));
    *outCr = static_cast<uint8_t>(cr < 16 ? 16 : (cr > 240 ? 240 : cr));
}

// Decode one 2x2 BGGR Bayer quad at output pixel (ox, oy) from RAW10 buffer (rawW x rawH, stride).
// Output dimensions of unrotated 2x2 debayer are (rawW/2) x (rawH/2).
static inline void sampleBggr2x2(const uint8_t *raw, uint32_t stride,
                                 uint32_t ox, uint32_t oy,
                                 uint32_t blackLevel,
                                 uint32_t gainRQ10, uint32_t gainBQ10,
                                 const uint8_t gammaLut[1024],
                                 uint8_t *outR, uint8_t *outG, uint8_t *outB,
                                 uint64_t *sumR, uint64_t *sumG, uint64_t *sumB) {
    const uint32_t rx = ox << 1;
    const uint32_t ry = oy << 1;
    const uint8_t *row0 = raw + static_cast<size_t>(ry) * stride;
    const uint8_t *row1 = row0 + stride;
    const uint32_t grp  = (rx >> 2) * 5u;
    const uint32_t sub  = rx & 2u; // 0 or 2

    const uint8_t lsb0 = row0[grp + 4u];
    const uint8_t lsb1 = row1[grp + 4u];
    uint32_t pB, pGb, pGr, pR;
    if (sub == 0u) {
        pB  = (static_cast<uint32_t>(row0[grp + 0u]) << 2) | ((lsb0 >> 0) & 3u);
        pGb = (static_cast<uint32_t>(row0[grp + 1u]) << 2) | ((lsb0 >> 2) & 3u);
        pGr = (static_cast<uint32_t>(row1[grp + 0u]) << 2) | ((lsb1 >> 0) & 3u);
        pR  = (static_cast<uint32_t>(row1[grp + 1u]) << 2) | ((lsb1 >> 2) & 3u);
    } else {
        pB  = (static_cast<uint32_t>(row0[grp + 2u]) << 2) | ((lsb0 >> 4) & 3u);
        pGb = (static_cast<uint32_t>(row0[grp + 3u]) << 2) | ((lsb0 >> 6) & 3u);
        pGr = (static_cast<uint32_t>(row1[grp + 2u]) << 2) | ((lsb1 >> 4) & 3u);
        pR  = (static_cast<uint32_t>(row1[grp + 3u]) << 2) | ((lsb1 >> 6) & 3u);
    }

    const uint32_t blR = (pR  > blackLevel) ? (pR  - blackLevel) : 0u;
    const uint32_t blG = (((pGb + pGr) >> 1) > blackLevel) ? (((pGb + pGr) >> 1) - blackLevel) : 0u;
    const uint32_t blB = (pB  > blackLevel) ? (pB  - blackLevel) : 0u;

    if (sumR) {
        *sumR += blR;
        *sumG += blG;
        *sumB += blB;
    }

    // Scale to full [0..1023] range after black-level subtraction + AWB gain
    // Boost ~1.12x (1024 / (1023 - 64) ~ 1.068) baked into Q10 shift
    const uint32_t linR = clampU32((blR * gainRQ10) >> 10, 0u, 1023u);
    const uint32_t linG = clampU32((blG * 1094u)    >> 10, 0u, 1023u);
    const uint32_t linB = clampU32((blB * gainBQ10) >> 10, 0u, 1023u);

    *outR = gammaLut[linR];
    *outG = gammaLut[linG];
    *outB = gammaLut[linB];
}

// Convert RAW10 BGGR (rawW x rawH, rawStride) into NV12 ('420v') of size (dstW x dstH)
// where dstW == rawW/2 and dstH == rawH/2 (both even!), applying upright CW rotation (0/90/180/270).
// - rotCw == 0 or 180: 1:1 full-frame debayer with zero scaling overhead.
// - rotCw == 90 or 270: aspect-preserving upright rotated frame centered inside dstW x dstH
//   with clean video-range black pillarbox bars (Y=16, CbCr=128) so active capture sessions
//   never tear or abort when the tablet rotates between landscape and portrait.
static inline bool debayerRaw10ToNv12(const uint8_t *raw,
                                      uint32_t rawW, uint32_t rawH, uint32_t rawStride,
                                      uint32_t blackLevel,
                                      uint32_t rotCwDeg,
                                      uint8_t *dstY, uint32_t dstYStride,
                                      uint8_t *dstUV, uint32_t dstUVStride,
                                      uint32_t dstW, uint32_t dstH,
                                      IspState *st) {
    if (!raw || !dstY || !dstUV || !st) return false;
    if (!st->inited) initIspState(st);
    const uint32_t srcW = rawW >> 1;
    const uint32_t srcH = rawH >> 1;
    if (srcW < 4u || srcH < 4u || dstW < 4u || dstH < 4u) return false;
    if ((dstW & 1u) != 0u || (dstH & 1u) != 0u) return false;
    if (rawStride < ((rawW + 3u) >> 2) * 5u) return false;
    if (dstYStride < dstW || dstUVStride < dstW) return false;

    const uint32_t rot = (rotCwDeg / 90u) * 90u % 360u;
    const uint32_t gR = st->gainRQ10;
    const uint32_t gB = st->gainBQ10;
    uint64_t sumR = 0ULL, sumG = 0ULL, sumB = 0ULL;
    uint64_t awbSamples = 0ULL;

    if ((rot == 0u || rot == 180u) && dstW == srcW && dstH == srcH) {
        // Fast 1:1 full-frame landscape path (2x2 pixel blocks for exact 4:2:0 chroma)
        for (uint32_t y = 0u; y < dstH; y += 2u) {
            uint8_t *yRow0 = dstY  + static_cast<size_t>(y) * dstYStride;
            uint8_t *yRow1 = yRow0 + dstYStride;
            uint8_t *uvRow = dstUV + static_cast<size_t>(y >> 1) * dstUVStride;
            const uint32_t sy0 = (rot == 0u) ? y : (srcH - 1u - y);
            const uint32_t sy1 = (rot == 0u) ? (y + 1u) : (srcH - 2u - y);
            const bool sampleAwb = ((y & 7u) == 0u);

            for (uint32_t x = 0u; x < dstW; x += 2u) {
                const uint32_t sx0 = (rot == 0u) ? x : (srcW - 1u - x);
                const uint32_t sx1 = (rot == 0u) ? (x + 1u) : (srcW - 2u - x);

                uint8_t r00, g00, b00, r01, g01, b01, r10, g10, b10, r11, g11, b11;
                const bool doAwb = sampleAwb && ((x & 7u) == 0u);
                sampleBggr2x2(raw, rawStride, sx0, sy0, blackLevel, gR, gB, st->gammaLut,
                              &r00, &g00, &b00, doAwb ? &sumR : nullptr, &sumG, &sumB);
                if (doAwb) awbSamples++;
                sampleBggr2x2(raw, rawStride, sx1, sy0, blackLevel, gR, gB, st->gammaLut,
                              &r01, &g01, &b01, nullptr, nullptr, nullptr);
                sampleBggr2x2(raw, rawStride, sx0, sy1, blackLevel, gR, gB, st->gammaLut,
                              &r10, &g10, &b10, nullptr, nullptr, nullptr);
                sampleBggr2x2(raw, rawStride, sx1, sy1, blackLevel, gR, gB, st->gammaLut,
                              &r11, &g11, &b11, nullptr, nullptr, nullptr);

                uint8_t y00, y01, y10, y11, cb0, cr0, cb1, cr1, cb2, cr2, cb3, cr3;
                rgbToYCbCr601(r00, g00, b00, &y00, &cb0, &cr0);
                rgbToYCbCr601(r01, g01, b01, &y01, &cb1, &cr1);
                rgbToYCbCr601(r10, g10, b10, &y10, &cb2, &cr2);
                rgbToYCbCr601(r11, g11, b11, &y11, &cb3, &cr3);

                yRow0[x]     = y00;
                yRow0[x + 1] = y01;
                yRow1[x]     = y10;
                yRow1[x + 1] = y11;
                uvRow[x]     = static_cast<uint8_t>((cb0 + cb1 + cb2 + cb3 + 2u) >> 2);
                uvRow[x + 1] = static_cast<uint8_t>((cr0 + cr1 + cr2 + cr3 + 2u) >> 2);
            }
        }
    } else {
        // Aspect-preserving fit inside dstW x dstH (covers 90/270 portrait pillarbox or scaled sizes)
        const uint32_t effW = (rot == 90u || rot == 270u) ? srcH : srcW;
        const uint32_t effH = (rot == 90u || rot == 270u) ? srcW : srcH;

        // Compute fit rectangle (even coordinates for clean 4:2:0 NV12 alignment)
        uint32_t fitW = dstW;
        uint32_t fitH = dstH;
        if (static_cast<uint64_t>(effW) * dstH > static_cast<uint64_t>(effH) * dstW) {
            fitH = static_cast<uint32_t>((static_cast<uint64_t>(dstW) * effH) / effW) & ~1u;
        } else {
            fitW = static_cast<uint32_t>((static_cast<uint64_t>(dstH) * effW) / effH) & ~1u;
        }
        if (fitW < 2u) fitW = 2u;
        if (fitH < 2u) fitH = 2u;
        const uint32_t offX = ((dstW - fitW) >> 1) & ~1u;
        const uint32_t offY = ((dstH - fitH) >> 1) & ~1u;

        // Fill black bars (video-range black: Y=16, UV=128)
        for (uint32_t y = 0u; y < dstH; ++y) {
            std::memset(dstY + static_cast<size_t>(y) * dstYStride, 16, dstW);
        }
        for (uint32_t y = 0u; y < (dstH >> 1); ++y) {
            std::memset(dstUV + static_cast<size_t>(y) * dstUVStride, 128, dstW);
        }

        for (uint32_t fy = 0u; fy < fitH; fy += 2u) {
            const uint32_t dy = offY + fy;
            uint8_t *yRow0 = dstY  + static_cast<size_t>(dy) * dstYStride;
            uint8_t *yRow1 = yRow0 + dstYStride;
            uint8_t *uvRow = dstUV + static_cast<size_t>(dy >> 1) * dstUVStride;
            const bool sampleAwb = ((fy & 7u) == 0u);

            for (uint32_t fx = 0u; fx < fitW; fx += 2u) {
                const uint32_t dx = offX + fx;
                uint32_t cbSum = 0u, crSum = 0u;
                for (uint32_t subY = 0u; subY < 2u; ++subY) {
                    for (uint32_t subX = 0u; subX < 2u; ++subX) {
                        const uint32_t ex = ((fx + subX) * effW) / fitW;
                        const uint32_t ey = ((fy + subY) * effH) / fitH;
                        uint32_t sx = ex, sy = ey;
                        if (rot == 90u) {
                            sx = ey;
                            sy = srcH - 1u - ex;
                        } else if (rot == 180u) {
                            sx = srcW - 1u - ex;
                            sy = srcH - 1u - ey;
                        } else if (rot == 270u) {
                            sx = srcW - 1u - ey;
                            sy = ex;
                        }
                        if (sx >= srcW) sx = srcW - 1u;
                        if (sy >= srcH) sy = srcH - 1u;

                        uint8_t r, g, b, yy, cb, cr;
                        const bool doAwb = sampleAwb && (subX == 0u) && (subY == 0u) && ((fx & 7u) == 0u);
                        sampleBggr2x2(raw, rawStride, sx, sy, blackLevel, gR, gB, st->gammaLut,
                                      &r, &g, &b, doAwb ? &sumR : nullptr, &sumG, &sumB);
                        if (doAwb) awbSamples++;
                        rgbToYCbCr601(r, g, b, &yy, &cb, &cr);
                        (subY == 0u ? yRow0 : yRow1)[dx + subX] = yy;
                        cbSum += cb;
                        crSum += cr;
                    }
                }
                uvRow[dx]     = static_cast<uint8_t>((cbSum + 2u) >> 2);
                uvRow[dx + 1] = static_cast<uint8_t>((crSum + 2u) >> 2);
            }
        }
    }

    // Update EMA-smoothed Grey-World AWB (only when scene isn't pitch black)
    if (awbSamples > 0ULL && (sumG / awbSamples) >= 8ULL) {
        const uint64_t avgR = sumR / awbSamples;
        const uint64_t avgG = sumG / awbSamples;
        const uint64_t avgB = sumB / awbSamples;
        const uint32_t targetR = (avgR >= 4ULL)
            ? clampU32(static_cast<uint32_t>((avgG * 1094ULL) / avgR), 650u, 2600u) : st->gainRQ10;
        const uint32_t targetB = (avgB >= 4ULL)
            ? clampU32(static_cast<uint32_t>((avgG * 1094ULL) / avgB), 650u, 2600u) : st->gainBQ10;
        st->gainRQ10 = (st->gainRQ10 * 7u + targetR + 4u) >> 3;
        st->gainBQ10 = (st->gainBQ10 * 7u + targetB + 4u) >> 3;
    }
    return true;
}

} // namespace opd2515_isp

#endif // OPD2515_RAW10_ISP_H
