// SPDX-License-Identifier: BSD-2-Clause-Patent
// Mac host ASan+UBSan unit test for Opd2515CameraProto.h.
#include "../board/opd2515/package/Opd2515CameraProto.h"
#include "../board/opd2515/package/Opd2515CameraSensorTables.h"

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
    EXPECT_EQ(front.reg28Clk, 0x04u);
    EXPECT_EQ(rear.reg28Clk, 0x04u);
    EXPECT_EQ(front.resetExitVal, 0x02u);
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

    // Sequence-protected ring slot picker (normal BUF_DONE keep=1, re-arm keep=2)
    uint32_t q = 2u;
    uint64_t slotSeq[kCamRingSlots] = { 10u, 9u, 8u, 7u };
    // On BUF_DONE for slot 0 with curSeq=10 and keep=1: must skip slot 0
    const uint32_t b1 = pickNextRingSlotProtected(&q, kCamRingSlots, slotSeq, 10u, 0u, 1u);
    EXPECT_TRUE(b1 != 0u && b1 < kCamRingSlots);
    // On 2-address re-arm with curSeq=10 and keep=2: must protect slots 0 (seq 10) & 1 (seq 9)
    q = 0u;
    const uint32_t r1 = pickNextRingSlotProtected(&q, kCamRingSlots, slotSeq, 10u, kCamRingSlots, 2u);
    const uint32_t r2 = pickNextRingSlotProtected(&q, kCamRingSlots, slotSeq, 10u, kCamRingSlots, 2u);
    EXPECT_TRUE(r1 != 0u && r1 != 1u);
    EXPECT_TRUE(r2 != 0u && r2 != 1u && r2 != r1);

    // Whole-frame head+tail sentinel detection
    uint8_t dummySlot[256];
    std::memset(dummySlot, kCamBufFillByte, sizeof(dummySlot));
    EXPECT_TRUE(!isRingBufferFrameWhole(dummySlot, sizeof(dummySlot), kCamBufFillByte));
    dummySlot[10] = 0x12u; // only head written -> still torn!
    EXPECT_TRUE(!isRingBufferFrameWhole(dummySlot, sizeof(dummySlot), kCamBufFillByte));
    dummySlot[250] = 0x34u; // head + tail both written -> whole!
    EXPECT_TRUE(isRingBufferFrameWhole(dummySlot, sizeof(dummySlot), kCamBufFillByte));

    // Upright rotation (live-verified on OPD2515 Front SC820CS & Rear SC1320CS in portrait & landscape)
    EXPECT_EQ(computeUprightRotationCw(kCamFront, 0u), 270u);
    EXPECT_EQ(computeUprightRotationCw(kCamFront, 90u), 0u);
    EXPECT_EQ(computeUprightRotationCw(kCamFront, 180u), 90u);
    EXPECT_EQ(computeUprightRotationCw(kCamFront, 270u), 180u);
    EXPECT_EQ(computeUprightRotationCw(kCamRear, 0u), 90u);
    EXPECT_EQ(computeUprightRotationCw(kCamRear, 90u), 180u);
    EXPECT_EQ(computeUprightRotationCw(kCamRear, 180u), 270u);
    EXPECT_EQ(computeUprightRotationCw(kCamRear, 270u), 0u);

    // SHM layout, SMMU L3 PTE, RAW10 stats & E3 sensor tables
    EXPECT_TRUE(sizeof(Opd2515CamShmHeader) <= kCamShmHeaderBytes);
    EXPECT_TRUE(raw10SlotBytesPageAligned(kRearBinW, kRearBinH) <= kCamSlotBytes);
    const uint64_t pte = buildSmmuL3Pte(0x88123456ULL);
    EXPECT_EQ(pte & 0xfffULL, 3ULL | (1ULL << 10) | (2ULL << 8) | (1ULL << 6) | (1ULL << 11));
    EXPECT_EQ((pte >> 53) & 3ULL, 3ULL);
    EXPECT_EQ(pte & 0x0000fffffffff000ULL, 0x88123000ULL);
    uint8_t tinyFrame[4 * 16] = {};
    for (uint32_t y = 0; y < 4u; ++y) {
        tinyFrame[y * 16 + 0] = 0x40u;
        tinyFrame[y * 16 + 1] = 0x80u;
        tinyFrame[y * 16 + 2] = 0x40u;
        tinyFrame[y * 16 + 3] = 0x80u;
        tinyFrame[y * 16 + 4] = 0x00u;
    }
    CamBayerStats st = {};
    measureRaw10Frame(tinyFrame, 4u, 4u, 16u, 64u, 1u, &st);
    EXPECT_EQ(st.min[0], 256u);
    EXPECT_EQ(st.max[1], 512u);
    EXPECT_EQ(st.greenMean8, (384u - 64u) >> 2);
    EXPECT_EQ(measureRaw10GreenMean8(tinyFrame, 4u, 4u, 16u, 64u), (384u - 64u) >> 2);
    EXPECT_TRUE(kFrontBinVts30 > kFrontBinH + 400u);
    EXPECT_TRUE(kRearBinVts30  > kRearBinH + 400u);

    // Verify both base init tables end with PLL lock {0x37f9, 0x10} and binned modes end with {0x5901, 0x04}
    constexpr size_t kFrontBaseN = sizeof(kFrontBaseInit) / sizeof(kFrontBaseInit[0]);
    constexpr size_t kRearBaseN  = sizeof(kRearBaseInit) / sizeof(kRearBaseInit[0]);
    constexpr size_t kFrontModeN = sizeof(kFrontMode1632x1224) / sizeof(kFrontMode1632x1224[0]);
    constexpr size_t kRearModeN  = sizeof(kRearMode2104x1560) / sizeof(kRearMode2104x1560[0]);
    EXPECT_EQ(kFrontBaseInit[kFrontBaseN - 1].reg, 0x37f9u);
    EXPECT_EQ(kFrontBaseInit[kFrontBaseN - 1].val, 0x10u);
    EXPECT_EQ(kRearBaseInit[kRearBaseN - 1].reg, 0x37f9u);
    EXPECT_EQ(kRearBaseInit[kRearBaseN - 1].val, 0x10u);
    EXPECT_EQ(kFrontMode1632x1224[kFrontModeN - 1].reg, 0x5901u);
    EXPECT_EQ(kFrontMode1632x1224[kFrontModeN - 1].val, 0x04u);
    EXPECT_EQ(kRearMode2104x1560[kRearModeN - 1].reg, 0x5901u);
    EXPECT_EQ(kRearMode2104x1560[kRearModeN - 1].val, 0x04u);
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
