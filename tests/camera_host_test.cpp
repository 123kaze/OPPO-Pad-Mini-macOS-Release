// SPDX-License-Identifier: BSD-2-Clause-Patent
// Mac host ASan+UBSan unit test for Opd2515CameraProto.h.
#include "../board/opd2515/package/Opd2515CameraProto.h"

#include <cstdio>
#include <cstring>

using namespace opd2515_cam;

static int gFail = 0;

#define EXPECT_EQ(a, b) do { \
    auto _a = (a); auto _b = (b); \
    if (_a != _b) { \
        std::fprintf(stderr, "FAIL %s:%d: %s (0x%llx) != %s (0x%llx)\n", \
            __FILE__, __LINE__, #a, (unsigned long long)_a, #b, (unsigned long long)_b); \
        ++gFail; \
    } \
} while (0)

#define EXPECT_TRUE(x) do { \
    if (!(x)) { \
        std::fprintf(stderr, "FAIL %s:%d: !(%s)\n", __FILE__, __LINE__, #x); \
        ++gFail; \
    } \
} while (0)

static void testSmmuForbiddenGuards() {
    // Forbidden CBs: 0..9 and 78..79
    for (uint32_t cb = 0u; cb < 10u; ++cb) {
        EXPECT_TRUE(!isSmmuCbAllowedForCamera(cb));
    }
    EXPECT_TRUE(isSmmuCbAllowedForCamera(10u));
    EXPECT_TRUE(isSmmuCbAllowedForCamera(77u));
    EXPECT_TRUE(!isSmmuCbAllowedForCamera(78u));
    EXPECT_TRUE(!isSmmuCbAllowedForCamera(79u));

    // Forbidden SMRs: 0..15
    for (uint32_t smr = 0u; smr < 16u; ++smr) {
        EXPECT_TRUE(!isSmmuSmrAllowedForCamera(smr));
    }
    EXPECT_TRUE(isSmmuSmrAllowedForCamera(16u));
    EXPECT_TRUE(isSmmuSmrAllowedForCamera(127u));
    EXPECT_TRUE(!isSmmuSmrAllowedForCamera(128u));

    // Never allow BYPASS (0x10000) or FAULT (0x20000)
    EXPECT_TRUE(isS2crSafe(0x0000000au));  // TYPE=0 (TRANSLATION), CBNDX=10
    EXPECT_TRUE(!isS2crSafe(0x00010000u)); // TYPE=1 (BYPASS) -> FORBIDDEN!
    EXPECT_TRUE(!isS2crSafe(0x00020000u)); // TYPE=2 (FAULT)
}

static void testStockAndroidExposureAndGainVectors() {
    // Live Android logcat vector 1 (SC820CS Front):
    //   A_Reg_Gain=2639, linecount=1500, reg_fline=2500 -> reg_line=3000, gain_A=8, fine=165 (0xa5)
    const SmartSensExpRegs f1 = encodeSmartSensExposure(kCamFront, 1500u, 2500u, 2639u);
    EXPECT_EQ(f1.coarseGainAddr, 0x3e08u);
    EXPECT_EQ(f1.fineGainAddr, 0x3e07u);
    EXPECT_EQ(f1.vtsHi2, 0x00u);
    EXPECT_EQ(f1.vtsHi, 0x09u);
    EXPECT_EQ(f1.vtsLo, 0xc4u); // 2500 = 0x09c4
    // reg_line = 3000 = 0x0bb8 -> expHi=0x00, expMid=0xbb, expLo=0x80
    EXPECT_EQ(f1.exp20, 0x00u);
    EXPECT_EQ(f1.expHi, 0x00u);
    EXPECT_EQ(f1.expMid, 0xbbu);
    EXPECT_EQ(f1.expLo, 0x80u);
    EXPECT_EQ(f1.coarseGain, 0x08u);
    EXPECT_EQ(f1.fineGain, 165u); // round(2639 * 128 / 2048) = round(164.9375) = 165

    // Live Android logcat vector 2 (SC1320CS Rear):
    //   gain=16384 (16x), linecount=3999, reg_fline=4004 -> reg_line=7998 (0x1f3e), gain_A=15 (0x0f), fine=128 (0x80)
    const SmartSensExpRegs r1 = encodeSmartSensExposure(kCamRear, 3999u, 4004u, 16384u);
    EXPECT_EQ(r1.coarseGainAddr, 0x3e09u);
    EXPECT_EQ(r1.fineGainAddr, 0x3e08u);
    EXPECT_EQ(r1.vtsHi, 0x0fu);
    EXPECT_EQ(r1.vtsLo, 0xa4u); // 4004 = 0x0fa4
    EXPECT_EQ(r1.expHi, 0x01u);
    EXPECT_EQ(r1.expMid, 0xf3u);
    EXPECT_EQ(r1.expLo, 0xe0u);
    EXPECT_EQ(r1.coarseGain, 0x0fu);
    EXPECT_EQ(r1.fineGain, 0x80u);
}

static void testCsiphyAndRaw10Geometry() {
    const CsiphyVariantParams front = getCsiphyParams(kCamFront);
    const CsiphyVariantParams rear  = getCsiphyParams(kCamRear);
    EXPECT_EQ(front.reg04Val, 0x2eu);
    EXPECT_EQ(front.reg14Val, 0x20u);
    EXPECT_EQ(rear.reg04Val, 0x0cu);
    EXPECT_EQ(rear.reg14Val, 0x60u);
    EXPECT_EQ(front.ctrl7Val, 0x7au);
    EXPECT_EQ(front.laneEnable, 0xd5u);

    // Settle count check against live Android dmesg (Rear 1324.8 Mbps -> ~29..30; Front 736 Mbps -> ~31)
    const uint32_t sRear = computeCsiphySettleCnt(1324800000ULL, 400000000u);
    const uint32_t sFront = computeCsiphySettleCnt(736000000ULL, 400000000u);
    EXPECT_TRUE(sRear >= 28u && sRear <= 32u);
    EXPECT_TRUE(sFront >= 30u && sFront <= 40u);

    // RAW10 geometry: 1632x1224 -> bpl=2040, stride16=2048, slot=2506752 -> 0x264000
    EXPECT_EQ(raw10BytesPerLine(kFrontBinW), 2040u);
    EXPECT_EQ(raw10Stride16(kFrontBinW), 2048u);
    EXPECT_EQ(raw10SlotBytesPageAligned(kFrontBinW, kFrontBinH), 0x264000u);

    // RAW10 pixel unpack: 4 pixels = {0x3ff, 0x101, 0x202, 0x003}
    // top 8 bits: {0xff, 0x40, 0x80, 0x00}, low 2 bits byte: (3<<0)|(1<<2)|(2<<4)|(3<<6) = 0xe7
    const uint8_t pkt[5] = { 0xffu, 0x40u, 0x80u, 0x00u, 0xe7u };
    EXPECT_EQ(raw10UnpackPixel(pkt, 0u), 0x3ffu);
    EXPECT_EQ(raw10UnpackPixel(pkt, 1u), 0x101u);
    EXPECT_EQ(raw10UnpackPixel(pkt, 2u), 0x202u);
    EXPECT_EQ(raw10UnpackPixel(pkt, 3u), 0x003u);
}

static void testAeRingAndRotation() {
    // Dark frame -> exposure increases first, then gain
    uint32_t lines = 500u, gain = 0x0400u;
    EXPECT_TRUE(stepAutoExposure(&lines, &gain, kFrontDefaultVts, 14u));
    EXPECT_EQ(lines, 2000u);
    EXPECT_EQ(gain, 0x0400u);
    EXPECT_TRUE(stepAutoExposure(&lines, &gain, kFrontDefaultVts, 14u));
    EXPECT_EQ(lines, kFrontDefaultVts - 5u);
    EXPECT_TRUE(gain > 0x0400u);
    // In deadband [42..70] -> no change
    EXPECT_TRUE(!stepAutoExposure(&lines, &gain, kFrontDefaultVts, 56u));

    // Ring buffer slot picker never returns armed or published slot
    const uint32_t next = pickNextRingSlot(0u, 1u, kCamRingSlots);
    EXPECT_TRUE(next != 0u && next != 1u && next < kCamRingSlots);

    // Upright rotation
    EXPECT_EQ(computeUprightRotationCw(kCamFront, 0u), 270u);
    EXPECT_EQ(computeUprightRotationCw(kCamFront, 90u), 0u);
    EXPECT_EQ(computeUprightRotationCw(kCamRear, 0u), 90u);
    EXPECT_EQ(computeUprightRotationCw(kCamRear, 90u), 0u);
}

int main() {
    testSmmuForbiddenGuards();
    testStockAndroidExposureAndGainVectors();
    testCsiphyAndRaw10Geometry();
    testAeRingAndRotation();
    if (gFail != 0) {
        std::fprintf(stderr, "camera_host_test: %d failure(s)\n", gFail);
        return 1;
    }
    std::printf("camera_host_test: ALL 4 SUITES PASSED (SC820CS/SC1320CS/CSIPHY/SMMU E3 verified)\n");
    return 0;
}
