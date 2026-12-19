// Gate C real shared-source host unit test for BOE XN254 OLED / DPU 13.0 / DSI0 protocol codec.
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../board/opd2515/package/Opd2515DisplayProto.h"

#include "../board/opd2515/package/Opd2515Backlight.h"
using namespace opd2515_disp;

static void test_fps_modes_and_batches() {
    assert(findModeByHz(144u) && findModeByHz(144u)->timingId == kTimingId144Hz && findModeByHz(144u)->dcs2fVal == 0x00u);
    assert(findModeByHz(120u) && findModeByHz(120u)->timingId == kTimingId120Hz && findModeByHz(120u)->dcs2fVal == 0x01u);
    assert(findModeByHz(90u)  && findModeByHz(90u)->timingId  == kTimingId90Hz  && findModeByHz(90u)->dcs2fVal  == 0x02u);
    assert(findModeByHz(60u)  && findModeByHz(60u)->timingId  == kTimingId60Hz  && findModeByHz(60u)->dcs2fVal  == 0x03u);
    assert(findModeByHz(75u) == nullptr);
    assert(findModeByTimingId(1000u)->hz == 120u);
    assert(findModeByTimingId(1001u)->hz == 144u);
    assert(findModeByTimingId(1002u)->hz == 90u);
    assert(findModeByTimingId(1003u)->hz == 60u);
    assert(findModeByTimingId(999u) == nullptr);

    // 144 Hz batch exact live.dts verification
    DsiCmdBatch b144 = {};
    assert(buildFpsSwitchBatch(144u, &b144));
    assert(b144.count == 9u);
    assert(b144.cmds[0].words[0] == 0x8015002fu); // DCS 2F 00
    assert(b144.cmds[1].words[0] == 0xc0390006u); // Page 0 unlock (6 bytes)
    assert(b144.cmds[1].words[1] == 0x52aa55f0u);
    assert(b144.cmds[1].words[2] == 0x00000008u);
    assert(b144.cmds[2].words[0] == 0x8015416fu); // 6F 41
    assert(b144.cmds[3].words[0] == 0x80154bbeu); // BE 4B
    assert(b144.cmds[4].words[2] == 0x00000808u); // Page 8 unlock (08 08)
    assert(b144.cmds[5].words[0] == 0x8015106fu); // 6F 10
    assert(b144.cmds[6].words[0] == 0xc0390011u); // B7 17 bytes
    assert(b144.cmds[6].nWords == 6u);
    assert((b144.cmds[6].words[4] >> 8) == 0x08ca08u); // bytes 13..15 = 08 ca 08
    assert((b144.cmds[6].words[5] & 0xffu) == 0xcau);  // byte 16 = ca
    assert(b144.cmds[7].words[0] == 0x8015206fu); // 6F 20
    assert(b144.cmds[8].words[0] == 0xc039000fu); // B7 15 bytes
    assert(b144.cmds[8].words[1] == 0x093809b7u); // b7 09 38 09

    // 120 / 90 / 60 Hz specific values
    DsiCmdBatch b120 = {}, b90 = {}, b60 = {};
    assert(buildFpsSwitchBatch(120u, &b120));
    assert(b120.cmds[0].words[0] == 0x8015012fu);
    assert(b120.cmds[3].words[0] == 0x80154bbeu);
    assert(b120.cmds[8].words[1] == 0x06fe06b7u); // b7 06 fe 06

    assert(buildFpsSwitchBatch(90u, &b90));
    assert(b90.cmds[0].words[0] == 0x8015022fu);
    assert(b90.cmds[3].words[0] == 0x801540beu); // BE 40

    assert(buildFpsSwitchBatch(60u, &b60));
    assert(b60.cmds[0].words[0] == 0x8015032fu);
    assert(b60.cmds[3].words[0] == 0x80155fbeu); // BE 5F

    DsiCmdBatch bad = {};
    assert(!buildFpsSwitchBatch(48u, &bad));
}

static void testScreenOffPacing() {
    assert(screenOffDelayUs(false, 100, 101) == 0);
    assert(screenOffDelayUs(true, 0, 101) == 0);
    assert(screenOffDelayUs(true, 101, 100) == 0);
    assert(screenOffDelayUs(true, 100, 50100) == 450000);
    assert(screenOffDelayUs(true, 100, 500099) == 1);
    assert(screenOffDelayUs(true, 100, 500100) == 0);
    assert(screenOffDelayUs(true, 100, UINT64_MAX) == 0);
    assert(screenOffTimerUs(0) == 0);
    assert(screenOffTimerUs(123) == 123);
    assert(screenOffTimerUs(500000) == 100000);
}

static void test_ulps_helpers() {
    // Active-low bits [12:8] in DSI_LANE_STATUS (+0x0a8)
    assert(dsiLanesInUlps(0x00001f00u) == 0x00u); // all 5 active (none in ULPS)
    assert(dsiLanesInUlps(0x00000000u) == 0x1fu); // all 5 in ULPS
    assert(dsiLanesInUlps(0x00001000u) == 0x0fu); // 4 data lanes in ULPS, clk active
    assert(dsiLanesInUlps(0x00000f00u) == 0x10u); // clk lane in ULPS only

    // DSI PHY v7.2 (+0x148 active-LOW ULPS status, +0x14c active-HIGH idle status)
    assert(dsiPhyLanesInUlps(0x1fu) == 0x00u);
    assert(dsiPhyLanesInUlps(0x00u) == 0x1fu);
    assert(dsiPhyLanesInUlps(0x10u) == 0x0fu);
    assert(dsiPhyLanesIdle(0x1fu, kDsiLanesAll5));
    assert(!dsiPhyLanesIdle(0x1eu, kDsiLanesAll5));

    // Preserve bit 24 on exit/clear/idle per msm_drm.ko dsi_ctrl_hw_cmn_ulps_exit
    const uint32_t cur = 0x0100001fu;
    assert(dsiUlpsReqWord(0x01000000u, kDsiLanesAll5) == 0x0100001fu);
    assert(dsiUlpsExitWord(cur, kDsiLanesAll5) == 0x01001f00u);
    assert(dsiUlpsClearWord(cur, kDsiLanesAll5) == 0x011f0000u);
    assert(dsiUlpsIdleWord(cur) == 0x01000000u);
}

static void test_dci_p3_edid_chromaticity() {
    // Verify sRGB round-trip matches standard EDID bytes
    uint8_t srgb[10] = {};
    encodeEdidChromaticityQ16(41943u, 21627u, 19661u, 39322u, 9830u, 3932u, 20493u, 21561u, srgb);
    // Red (0.64, 0.33) -> 655/1024 (0x28f -> hi=0xa3, lo=3), 338/1024 (0x152 -> hi=0x54, lo=2)
    assert(srgb[2] == 0xa3u);
    assert(srgb[3] == 0x54u);

    // Verify BOE XN254 DCI-P3 D65 (R: 0.680,0.320 G: 0.265,0.690 B: 0.150,0.060 W: 0.3127,0.3290)
    uint8_t p3[10] = {};
    encodeEdidChromaticityQ16(kP3RedX_Q16, kP3RedY_Q16, kP3GreenX_Q16, kP3GreenY_Q16,
                              kP3BlueX_Q16, kP3BlueY_Q16, kD65WhiteX_Q16, kD65WhiteY_Q16, p3);
    // Reconstruct 10-bit values and verify within 0.002 of DCI-P3 spec
    uint32_t rx = (uint32_t(p3[2]) << 2) | ((p3[0] >> 6) & 3u);
    uint32_t ry = (uint32_t(p3[3]) << 2) | ((p3[0] >> 4) & 3u);
    uint32_t gx = (uint32_t(p3[4]) << 2) | ((p3[0] >> 2) & 3u);
    uint32_t gy = (uint32_t(p3[5]) << 2) | (p3[0] & 3u);
    uint32_t bx = (uint32_t(p3[6]) << 2) | ((p3[1] >> 6) & 3u);
    uint32_t by = (uint32_t(p3[7]) << 2) | ((p3[1] >> 4) & 3u);
    uint32_t wx = (uint32_t(p3[8]) << 2) | ((p3[1] >> 2) & 3u);
    uint32_t wy = (uint32_t(p3[9]) << 2) | (p3[1] & 3u);
    assert(rx == 696u && ry == 328u);   // 0.6797, 0.3203
    assert(gx == 271u && gy == 707u);   // 0.2646, 0.6904
    assert(bx == 154u && by == 61u);    // 0.1504, 0.0596
    assert(wx == 320u && wy == 337u);   // 0.3125, 0.3291
}

static void testNativeBrightness() {
    using namespace opd2515_bl;
    assert(pctFromFixedNits(-1) == 5 && pctFromFixedNits(0) == 5);
    assert(pctFromFixedNits(300 << 16) == 50 && pctFromFixedNits(INT32_MAX) == 100);
    assert(pctFromSlider(0) == 5 && pctFromSlider(65536) == 100);
    assert(pctFromSlider(UINT32_MAX) == 100 && dbv(100) == kDsiBlNormalMax);
    for (int p = 5; p <= 100; ++p) {
        assert(pctFromSlider(slider(p)) == static_cast<unsigned>(p));
        assert(pctFromFixedNits((6 * p) << 16) == static_cast<unsigned>(p));
        assert(dbv(p) > 0 && dbv(p) <= kDsiBlNormalMax);
        if (p > 5) assert(dbv(p) > dbv(p-1));
    }
}

int main() {
    testNativeBrightness();
    test_fps_modes_and_batches();
    test_ulps_helpers();
    testScreenOffPacing();
    test_dci_p3_edid_chromaticity();
    printf("display_host_test: ALL PASS (fps batches, DSI0 ULPS, DCI-P3 EDID)\n");
    return 0;
}
