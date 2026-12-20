// SPDX-License-Identifier: BSD-2-Clause-Patent
// Mac host ASan+UBSan unit test for OPDRaw10Isp.h (real-source Gate C verification).
#include "../tools/tablet/OPDCamera/OPDRaw10Isp.h"

#include <cstdio>
#include <cstring>
#include <vector>

using namespace opd2515_isp;

static int gFail = 0;

#define EXPECT_TRUE(x) do { \
    if (!(x)) { \
        std::fprintf(stderr, "FAIL %s:%d: !(%s)\n", __FILE__, __LINE__, #x); \
        ++gFail; \
    } \
} while (0)

static void packBggr10Patch(std::vector<uint8_t> &raw, uint32_t w, uint32_t h, uint32_t stride,
                            uint16_t bVal, uint16_t gVal, uint16_t rVal) {
    raw.assign(static_cast<size_t>(stride) * h, 0u);
    for (uint32_t y = 0u; y < h; ++y) {
        uint8_t *row = raw.data() + static_cast<size_t>(y) * stride;
        const bool odd = (y & 1u) != 0u;
        for (uint32_t x = 0u; x < w; x += 4u) {
            const uint16_t p0 = odd ? gVal : bVal;
            const uint16_t p1 = odd ? rVal : gVal;
            uint8_t *g = row + (x >> 2) * 5u;
            g[0] = static_cast<uint8_t>(p0 >> 2);
            g[1] = static_cast<uint8_t>(p1 >> 2);
            g[2] = static_cast<uint8_t>(p0 >> 2);
            g[3] = static_cast<uint8_t>(p1 >> 2);
            g[4] = static_cast<uint8_t>((p0 & 3u) | ((p1 & 3u) << 2) |
                                        ((p0 & 3u) << 4) | ((p1 & 3u) << 6));
        }
    }
}

static void testFlatGreyAndAwbConvergence() {
    const uint32_t rawW = 64u, rawH = 48u, stride = 80u;
    const uint32_t dstW = rawW / 2u, dstH = rawH / 2u;
    std::vector<uint8_t> raw;
    // Warm tint input (R higher than B) -> AWB should converge toward neutral Cb~128, Cr~128
    packBggr10Patch(raw, rawW, rawH, stride, 260u, 360u, 460u);

    IspState st = {};
    initIspState(&st);
    std::vector<uint8_t> yPlane(dstW * dstH, 0u);
    std::vector<uint8_t> uvPlane(dstW * (dstH / 2u), 0u);

    for (int f = 0; f < 32; ++f) {
        EXPECT_TRUE(debayerRaw10ToNv12(raw.data(), rawW, rawH, stride, 64u, 0u,
                                       yPlane.data(), dstW, uvPlane.data(), dstW, dstW, dstH, &st));
    }

    const uint8_t midY  = yPlane[(dstH / 2u) * dstW + (dstW / 2u)];
    const uint8_t midCb = uvPlane[(dstH / 4u) * dstW + (dstW / 2u)];
    const uint8_t midCr = uvPlane[(dstH / 4u) * dstW + (dstW / 2u) + 1u];
    EXPECT_TRUE(midY >= 120u && midY <= 220u);
    EXPECT_TRUE(midCb >= 120u && midCb <= 136u);
    EXPECT_TRUE(midCr >= 120u && midCr <= 136u);
}

static void testBlackLevelFloor() {
    const uint32_t rawW = 32u, rawH = 24u, stride = 48u;
    const uint32_t dstW = rawW / 2u, dstH = rawH / 2u;
    std::vector<uint8_t> raw;
    packBggr10Patch(raw, rawW, rawH, stride, 64u, 64u, 64u);

    IspState st = {};
    initIspState(&st);
    std::vector<uint8_t> yPlane(dstW * dstH, 99u);
    std::vector<uint8_t> uvPlane(dstW * (dstH / 2u), 99u);

    EXPECT_TRUE(debayerRaw10ToNv12(raw.data(), rawW, rawH, stride, 64u, 0u,
                                   yPlane.data(), dstW, uvPlane.data(), dstW, dstW, dstH, &st));
    EXPECT_TRUE(yPlane[0] == 16u);
    EXPECT_TRUE(uvPlane[0] == 128u && uvPlane[1] == 128u);
}

static void testFourWayRotationsAndPillarbox() {
    const uint32_t rawW = 64u, rawH = 48u, stride = 80u;
    const uint32_t dstW = rawW / 2u, dstH = rawH / 2u; // 32 x 24
    std::vector<uint8_t> raw(stride * rawH, 0u);
    // Top-left quadrant bright (R=G=B=900), rest dark (64)
    for (uint32_t y = 0u; y < rawH; ++y) {
        uint8_t *row = raw.data() + static_cast<size_t>(y) * stride;
        for (uint32_t x = 0u; x < rawW; x += 4u) {
            const uint16_t v = (x < rawW / 2u && y < rawH / 2u) ? 900u : 64u;
            uint8_t *g = row + (x >> 2) * 5u;
            g[0] = g[1] = g[2] = g[3] = static_cast<uint8_t>(v >> 2);
            g[4] = static_cast<uint8_t>((v & 3u) * 0x55u);
        }
    }

    IspState st = {};
    initIspState(&st);
    st.gainRQ10 = 1094u;
    st.gainBQ10 = 1094u;
    std::vector<uint8_t> yPlane(dstW * dstH, 0u);
    std::vector<uint8_t> uvPlane(dstW * (dstH / 2u), 0u);

    // 0 deg: top-left bright, bottom-right dark
    EXPECT_TRUE(debayerRaw10ToNv12(raw.data(), rawW, rawH, stride, 64u, 0u,
                                   yPlane.data(), dstW, uvPlane.data(), dstW, dstW, dstH, &st));
    EXPECT_TRUE(yPlane[2u * dstW + 2u] > 180u);
    EXPECT_TRUE(yPlane[(dstH - 3u) * dstW + (dstW - 3u)] == 16u);

    // 180 deg: bottom-right bright, top-left dark
    EXPECT_TRUE(debayerRaw10ToNv12(raw.data(), rawW, rawH, stride, 64u, 180u,
                                   yPlane.data(), dstW, uvPlane.data(), dstW, dstW, dstH, &st));
    EXPECT_TRUE(yPlane[2u * dstW + 2u] == 16u);
    EXPECT_TRUE(yPlane[(dstH - 3u) * dstW + (dstW - 3u)] > 180u);

    // 90 deg CW: portrait pillarbox (left/right bars are video black Y=16, top-right inside fit is bright)
    EXPECT_TRUE(debayerRaw10ToNv12(raw.data(), rawW, rawH, stride, 64u, 90u,
                                   yPlane.data(), dstW, uvPlane.data(), dstW, dstW, dstH, &st));
    EXPECT_TRUE(yPlane[(dstH / 2u) * dstW + 0u] == 16u);            // left pillarbox bar
    EXPECT_TRUE(yPlane[(dstH / 2u) * dstW + (dstW - 1u)] == 16u);   // right pillarbox bar
    // Center-right upper region should be bright (top-left rotated 90 CW -> top-right)
    EXPECT_TRUE(yPlane[4u * dstW + (dstW / 2u + 3u)] > 180u);

    // 270 deg CW: top-left rotated 270 CW -> bottom-left inside fit is bright
    EXPECT_TRUE(debayerRaw10ToNv12(raw.data(), rawW, rawH, stride, 64u, 270u,
                                   yPlane.data(), dstW, uvPlane.data(), dstW, dstW, dstH, &st));
    EXPECT_TRUE(yPlane[(dstH / 2u) * dstW + 0u] == 16u);
    EXPECT_TRUE(yPlane[(dstH - 5u) * dstW + (dstW / 2u - 3u)] > 180u);

    // Verify 4-slice parallel debayer is bit-exact against single-pass across all 4 rotations
    std::vector<uint8_t> ySlice(dstW * dstH, 0u), uvSlice(dstW * (dstH / 2u), 0u);
    for (uint32_t rot : { 0u, 90u, 180u, 270u }) {
        IspState s1 = st, s2 = st;
        EXPECT_TRUE(debayerRaw10ToNv12(raw.data(), rawW, rawH, stride, 64u, rot,
                                       yPlane.data(), dstW, uvPlane.data(), dstW, dstW, dstH, &s1));
        AwbAccum tot = {};
        for (uint32_t s = 0u; s < 4u; ++s) {
            const uint32_t y0 = ((s * dstH) / 4u) & ~1u;
            const uint32_t y1 = (s == 3u) ? dstH : ((((s + 1u) * dstH) / 4u) & ~1u);
            AwbAccum part = {};
            EXPECT_TRUE(debayerRaw10ToNv12Slice(raw.data(), rawW, rawH, stride, 64u, rot,
                                                ySlice.data(), dstW, uvSlice.data(), dstW, dstW, dstH,
                                                y0, y1, &s2, &part));
            tot.sumR += part.sumR; tot.sumG += part.sumG; tot.sumB += part.sumB; tot.samples += part.samples;
        }
        updateIspAwb(&s2, tot);
        EXPECT_TRUE(yPlane == ySlice);
        EXPECT_TRUE(uvPlane == uvSlice);
        EXPECT_TRUE(s1.gainRQ10 == s2.gainRQ10 && s1.gainBQ10 == s2.gainBQ10);
    }

    // Verify mirrorX flips left<->right cleanly in landscape (0/180) and portrait (90/270)
    // Top-left bright at rot=0 -> with mirrorX=true, top-RIGHT is bright and top-LEFT is dark!
    EXPECT_TRUE(debayerRaw10ToNv12(raw.data(), rawW, rawH, stride, 64u, 0u,
                                   yPlane.data(), dstW, uvPlane.data(), dstW, dstW, dstH, &st, true));
    EXPECT_TRUE(yPlane[2u * dstW + 2u] == 16u);
    EXPECT_TRUE(yPlane[2u * dstW + (dstW - 3u)] > 180u);

    // Verify 16:9 scaled output (64x36 from 32x24 4:3) fills edge-to-edge without black bars in landscape
    const uint32_t hdW = 64u, hdH = 36u;
    std::vector<uint8_t> yHd(hdW * hdH, 0u), uvHd(hdW * (hdH / 2u), 0u);
    EXPECT_TRUE(debayerRaw10ToNv12(raw.data(), rawW, rawH, stride, 64u, 0u,
                                   yHd.data(), hdW, uvHd.data(), hdW, hdW, hdH, &st, false));
    EXPECT_TRUE(yHd[2u * hdW + 2u] > 180u);
    EXPECT_TRUE(yHd[(hdH - 3u) * hdW + (hdW - 3u)] == 16u);
}

int main() {
    testFlatGreyAndAwbConvergence();
    testBlackLevelFloor();
    testFourWayRotationsAndPillarbox();
    if (gFail != 0) {
        std::fprintf(stderr, "camera_isp_host_test: %d FAILURES\n", gFail);
        return 1;
    }
    std::printf("camera_isp_host_test: ALL 3 SUITES PASSED (RAW10->NV12 + AWB + 4-way rotation)\n");
    return 0;
}
