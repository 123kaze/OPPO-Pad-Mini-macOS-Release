// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C real-source host unit test for OPD2515 DisplayPort Alt-Mode (Opd2515DpProto.h).
#include "Opd2515DpProto.h"
#include "qcom/ShengAudioReach.h"
#include "qcom/ShengAudioReach.c"
#define le32 gpr_host_le32
#include "qcom/ShengGpr.c"
#undef le32

#include <cassert>
#include <cstdio>
#include <cstring>

using namespace opd2515_dp;

static void testWas4783Arbitration() {
    // 1. Idle USB default: 0x04=0x98, 0x05=0x18
    //    OPD2515 project 0x6548 flips SBU polarity: Normal(CC1) -> 0x05[6:5]=0x60, Reverse(CC2) -> 0x05[6:5]=0x00
    const Was4783Plan norm = planWas4783DpAux(0x98u, 0x18u, true, false);
    assert(norm.changed);
    assert(norm.breakEn   == 0x98u); // MUST preserve USB 0x18 bits during break-before-make!
    assert(norm.targetSel == 0x78u); // 0x18 | 0x60
    assert(norm.targetEn  == 0xf8u); // 0x98 | 0x60

    const Was4783Plan rev = planWas4783DpAux(0x98u, 0x18u, true, true);
    assert(rev.changed);
    assert(rev.breakEn   == 0x98u);
    assert(rev.targetSel == 0x18u); // 0x18 | 0x00
    assert(rev.targetEn  == 0xf8u);

    // No-op when already configured in Normal orientation
    const Was4783Plan same = planWas4783DpAux(0xf8u, 0x78u, true, false);
    assert(!same.changed);

    // Flip Normal -> Reverse: breakEn clears ONLY 0x60, keeps USB 0x18 intact!
    const Was4783Plan flip = planWas4783DpAux(0xf8u, 0x78u, true, true);
    assert(flip.changed);
    assert(flip.breakEn   == 0x98u);
    assert(flip.targetSel == 0x18u);
    assert(flip.targetEn  == 0xf8u);

    // Disconnect clears SBU bits cleanly while keeping USB 0x18/0x98
    const Was4783Plan off = planWas4783DpAux(0xf8u, 0x78u, false, false);
    assert(off.changed);
    assert(off.targetSel == 0x18u);
    assert(off.targetEn  == 0x98u);

    // FastChg bit-masked RMW MUST preserve active DP SBU bits [6:5]
    uint8_t fc04 = 0u, fc05 = 0u;
    planWas4783FastChg(0xf8u, 0x78u, true, &fc04, &fc05);
    assert(fc04 == 0xf8u); // SBU enable 0x60 preserved!
    assert(fc05 == 0xe0u); // 0x80 (FastChg) | 0x60 (DP SBU Normal) preserved!
    planWas4783FastChg(fc04, fc05, false, &fc04, &fc05);
    assert(fc04 == 0xf8u);
    assert(fc05 == 0x78u); // Back to USB 0x18 | DP SBU Normal 0x60!

    assert(isWas4783AuxStatusValid(0x1cu));
    assert(isWas4783AuxStatusValid(0x23u));
    assert(!isWas4783AuxStatusValid(0x00u));
}

static void testQmpComCoexistence() {
    // Pin D 2-lane combo while USB3 Host is active: NEVER pulse COM SW_RESET, preserve USB3 mode bit
    const QmpComPlan c1 = planQmpComForDp(0x01u, true, false, true);
    assert(!c1.needComReset);
    assert(c1.modeCtrl == 0x03u);
    assert(c1.typecCtrl == 0x02u);
    assert(c1.resetOvrdMaskClear == 0x03u);

    const QmpComPlan c2 = planQmpComForDp(0x01u, true, true, false);
    assert(!c2.needComReset);
    assert(c2.modeCtrl == 0x03u);
    assert(c2.typecCtrl == 0x03u);

    // Pin C/E 4-lane DP-only when USB3 is NOT active: allowed to pulse COM reset & set mode=0x02
    const QmpComPlan c4 = planQmpComForDp(0x01u, false, true, false);
    assert(c4.needComReset);
    assert(c4.modeCtrl == 0x02u);
    assert(c4.typecCtrl == 0x03u);
}

static void testPllAndSwingTables() {
    const DpPllRateCfg *rbr  = findDpPllRate(kRateRbr);
    const DpPllRateCfg *hbr  = findDpPllRate(kRateHbr);
    const DpPllRateCfg *hbr2 = findDpPllRate(kRateHbr2);
    const DpPllRateCfg *hbr3 = findDpPllRate(kRateHbr3);
    assert(rbr && hbr && hbr2 && hbr3);
    assert(!findDpPllRate(0x00u));

    // Cross-verify HBR3 against live OPD2515 Android trace (`ipc_drm_dp.txt`)
    assert(hbr3->linkKhz == 810000u && hbr3->vcoDivKhz == 1350000u);
    assert(hbr3->hsclkSel1 == 0x00u && hbr3->decStart == 0x34u);
    assert(hbr3->frac1 == 0x00u && hbr3->frac2 == 0xc0u && hbr3->frac3 == 0x0bu);
    assert(hbr3->lockCmp1 == 0x17u && hbr3->lockCmp2 == 0x15u && hbr3->phyVcoDiv == 0x00u);
    assert(hbr3->nvidMult == 3u);

    // OPD2515 DT swing/pre-emphasis (live-verified HBR3 v=0/p=0 -> 0x22/0x20, v=2/p=0 -> 0x30/0x22)
    uint8_t vx = 0u, px = 0u;
    assert(lookupTxSwingPre(kRateHbr3, 0u, 0u, &vx, &px) && vx == 0x22u && px == 0x20u);
    assert(lookupTxSwingPre(kRateHbr3, 2u, 0u, &vx, &px) && vx == 0x30u && px == 0x22u);
    // OPD2515 RBR/HBR [2][0] diff vs SM8850: 0x38 / 0x22
    assert(lookupTxSwingPre(kRateHbr, 2u, 0u, &vx, &px) && vx == 0x38u && px == 0x22u);
    assert(!lookupTxSwingPre(kRateHbr3, 3u, 1u, &vx, &px)); // 0xff invalid

    assert(dpPhyPdCtl(2u, false) == 0x75u);
    assert(dpPhyPdCtl(2u, true)  == 0x6du);
    assert(dpPhyPdCtl(4u, false) == 0x7du);
    assert(dpPhyModeReg(false)   == 0x5cu);
    assert(dpPhyModeReg(true)    == 0x4cu);
    assert(dpPhySpare0(2u, false) == 0x12u);
    assert(dpPhySpare0(2u, true)  == 0x22u);
}

static void testAuxAndDpcd() {
    uint8_t req[20] = {};
    assert(buildAuxRequest(kAuxNativeRead, 0x00000u, nullptr, 16u, req) == 4u);
    assert(req[0] == 0x90u && req[1] == 0x00u && req[2] == 0x00u && req[3] == 0x0fu);

    const uint8_t wr[2] = { 0x1eu, 0x82u };
    assert(buildAuxRequest(kAuxNativeWrite, 0x00100u, wr, 2u, req) == 6u);
    assert(req[0] == 0x80u && req[1] == 0x01u && req[2] == 0x00u && req[3] == 0x01u);
    assert(req[4] == 0x1eu && req[5] == 0x82u);

    assert(buildDpAuxTransCtrl(true, true, false) == kAuxTransGo);
    assert(buildDpAuxTransCtrl(false, false, true) == (kAuxTransGo | kAuxTransI2c | kAuxTransNoStop | kAuxTransNoAddr));
    assert(buildDpAuxTransCtrl(false, true, true)  == (kAuxTransGo | kAuxTransI2c | kAuxTransNoStop));
    assert(decodeAuxReplyCmd(0x00u, false) == kAuxReplyAck);
    assert(decodeAuxReplyCmd(0x20u, false) == kAuxReplyDefer);
    assert(decodeAuxReplyCmd(0x80u, true)  == kAuxReplyDefer);

    const uint8_t rawDpcd[16] = {
        0x14u, 0x1eu, 0xc2u, 0x81u, 0x01u, 0x00u, 0x01u, 0x00u,
        0x02u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x80u, 0x00u
    };
    const DpcdCaps caps = parseDpcdCaps(rawDpcd);
    assert(caps.valid);
    assert(caps.rev == 0x14u && caps.maxBwCode == kRateHbr3 && caps.maxLanes == 2u);
    assert(caps.enhancedFrame && caps.tps3Supported && caps.tps4Supported && caps.downspread && caps.extCapsPresent);
}

static void testRealCapturedDellD2421hEdid() {
    // Exact 256-byte EDID captured live on OPD2515 stock Android (`capture/dp-groundtruth/post_plug/ipc_drm_dp_aux.txt`)
    static const uint8_t kDellEdid[256] = {
        0x00,0xff,0xff,0xff,0xff,0xff,0xff,0x00,0x10,0xac,0x11,0x20,0x45,0x58,0x36,0x35,
        0x0c,0x1f,0x01,0x04,0xc5,0x35,0x1e,0x78,0x3a,0xa3,0xa5,0xa7,0x56,0x51,0x9c,0x22,
        0x0f,0x50,0x54,0xa5,0x4b,0x00,0x71,0x4f,0x81,0x80,0xa9,0xc0,0xd1,0xc0,0x01,0x01,
        0x01,0x01,0x01,0x01,0x01,0x01,0x02,0x3a,0x80,0x18,0x71,0x38,0x2d,0x40,0x58,0x2c,
        0x45,0x00,0x0f,0x28,0x21,0x00,0x00,0x1e,0x00,0x00,0x00,0xfd,0x00,0x38,0x4c,0x1e,
        0x53,0x11,0x00,0x0a,0x20,0x20,0x20,0x20,0x20,0x20,0x00,0x00,0x00,0xfc,0x00,0x44,
        0x45,0x4c,0x4c,0x20,0x44,0x32,0x34,0x32,0x31,0x48,0x0a,0x20,0x00,0x00,0x00,0xff,
        0x00,0x42,0x52,0x46,0x48,0x4b,0x33,0x33,0x0a,0x20,0x20,0x20,0x20,0x20,0x01,0x2e,
        0x02,0x03,0x1d,0xf3,0x49,0x90,0x04,0x03,0x02,0x90,0x00,0x12,0x13,0x1f,0x23,0x09,
        0x07,0x07,0x67,0x03,0x0c,0x00,0x10,0x00,0x02,0x3a,0xe2,0x0f,0x01,0x01,0x1d,0x80,
        0x18,0x71,0x1c,0x16,0x20,0x58,0x2c,0x25,0x00,0x0f,0x28,0x21,0x00,0x00,0x9e,0x01,
        0x1d,0x00,0x72,0x51,0xd0,0x1e,0x20,0x6e,0x28,0x55,0x00,0x0f,0x28,0x21,0x00,0x00,
        0x1e,0x8c,0x0a,0xd0,0x8a,0x20,0xe0,0x2d,0x10,0x10,0x3e,0x96,0x00,0x0f,0x28,0x21,
        0x00,0x00,0x18,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
        0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
        0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x5e
    };
    const EdidSummary e = parseEdid(kDellEdid, sizeof(kDellEdid));
    assert(e.valid);
    assert(std::strcmp(e.mfg, "DEL") == 0);
    assert(e.productCode == 0x2011u);
    assert(std::strcmp(e.name, "DELL D2421H") == 0);
    assert(e.widthMm == 530u && e.heightMm == 300u);
    assert(e.extCount == 1u && e.extValid && e.basicAudio);
    assert(e.modeCount >= 3u);
    // Preferred mode: 1920x1080@60Hz (148.5 MHz, hfp=88, hsync=44, hbp=148, vfp=4, vsync=5, vbp=36)
    assert(e.modes[0].preferred == 1u);
    assert(e.modes[0].hdisplay == 1920u && e.modes[0].vdisplay == 1080u);
    assert(e.modes[0].pclkKhz == 148500u);
    assert(e.modes[0].hfp == 88u && e.modes[0].hsync == 44u && e.modes[0].hbp == 148u);
    assert(e.modes[0].vfp == 4u && e.modes[0].vsync == 5u && e.modes[0].vbp == 36u);
    assert(e.modes[0].vrefreshMhz == 60000u);

    // Corrupt checksum must fail cleanly
    uint8_t bad[128];
    std::memcpy(bad, kDellEdid, 128u);
    bad[127] ^= 1u;
    assert(!parseEdid(bad, 128u).valid);

    // Phase 3: range limits, standard timings, CTA SVDs, established 75Hz & refresh-rate dedup
    assert(!e.placeholder);
    assert(e.rangeVmin == 56u && e.rangeVmax == 76u);
    assert(e.rangeHminKhz == 30u && e.rangeHmaxKhz == 83u);
    assert(e.rangePclkKhz == 170000u);
    assert(e.modeCount >= 14u); // DTD + std(75Hz) + established(60/75Hz) + CTA SVDs(50/60Hz)
    auto hasMode = [&](uint16_t w, uint16_t h, uint32_t hz) {
        for (uint32_t i = 0; i < e.modeCount; ++i) {
            const auto &m = e.modes[i];
            if (m.hdisplay == w && m.vdisplay == h &&
                m.vrefreshMhz + 500u >= hz * 1000u && m.vrefreshMhz <= hz * 1000u + 500u) {
                return dpModeFitsAll(m, e, kRateHbr3, 2u, 2560u, 0u);
            }
        }
        return false;
    };
    // Both 60Hz and 50Hz MUST survive dedup and rangeVmin=56 (same pclk=148.5/74.25 MHz!)
    assert(hasMode(1920u, 1080u, 60u));
    assert(hasMode(1920u, 1080u, 50u));
    assert(hasMode(1280u,  720u, 60u));
    assert(hasMode(1280u,  720u, 50u));
    // Established & Standard 75Hz modes MUST survive alongside 60Hz
    assert(hasMode(1280u, 1024u, 60u) && hasMode(1280u, 1024u, 75u));
    assert(hasMode(1152u,  864u, 75u));
    assert(hasMode(1024u,  768u, 60u) && hasMode(1024u,  768u, 75u));
    assert(hasMode( 800u,  600u, 60u) && hasMode( 800u,  600u, 75u));
    assert(hasMode( 640u,  480u, 60u) && hasMode( 640u,  480u, 75u));
    const int best = pickBestDpMode(e, kRateHbr3, 2u, 2560u, 0u);
    assert(best == 0); // 1920x1080@60 preferred
    assert(pickMinRateIdxForMode(e.modes[best].pclkKhz, 3, 2u) == 1); // HBR (2.7G) is minimum for 1080p60 x2L

    // High-refresh & 4K60 CTA-861 VIC lookup + hardware width/link bounds
    EdidSummary hi = {};
    findAndAppendBuiltin(&hi, 0u, 0u, 0u, 16u); // 1080p60
    findAndAppendBuiltin(&hi, 0u, 0u, 0u, 63u); // 1080p120
    findAndAppendBuiltin(&hi, 2560u, 1440u, 120u, 0u);
    findAndAppendBuiltin(&hi, 0u, 0u, 0u, 97u); // 4K60
    assert(hi.modeCount == 4u);
    assert(dpModeFitsAll(hi.modes[1], hi, kRateHbr3, 2u, 2560u, 0u));  // 1080p120 fits 2L HBR3 & 2560px LM
    assert(dpModeFitsAll(hi.modes[2], hi, kRateHbr3, 2u, 2560u, 0u));  // 1440p120 fits 2L HBR3 (497.75 <= 536.76 MHz)
    assert(!dpModeFitsAll(hi.modes[3], hi, kRateHbr3, 2u, 2560u, 0u)); // 4K60 rejected by 2560px single-LM & 2L BW
    assert(dpModeFitsAll(hi.modes[3], hi, kRateHbr2, 4u, 3840u, 0u));  // 4K60 fits 4L HBR2 when maxW=3840
}

static void testPixel0MndAndTu() {
    // 148.5 MHz from 1350 MHz (HBR/HBR2/HBR3 vco_div_clk): exact M=11, N=100
    const Pixel0Mnd m1080 = solvePixel0Mnd(148500u, 1350000u);
    assert(m1080.useMnd && m1080.m == 11u && m1080.n == 100u && m1080.d == 100u);
    assert(m1080.mReg == 11u);
    assert(m1080.nReg == ((~(100u - 11u)) & 0xffffu));
    assert(m1080.dReg == ((~100u) & 0xffffu));

    // 74.25 MHz from 1350 MHz: exact M=11, N=200
    const Pixel0Mnd m720 = solvePixel0Mnd(74250u, 1350000u);
    assert(m720.useMnd && m720.m == 11u && m720.n == 200u);

    // 25.175 MHz from 810 MHz (RBR): exact 1007 / 32400
    const Pixel0Mnd mVga = solvePixel0Mnd(25175u, 810000u);
    assert(mVga.useMnd && mVga.m == 1007u && mVga.n == 32400u);

    // Stock Android OPD2515 verified HBR3 2L TU vector (`ipc_drm_dp.txt`: TU: 11 43 0 0 0 0 31)
    DpTimingMode fhd = {};
    fhd.pclkKhz = 148500u; fhd.hdisplay = 1920u; fhd.hfp = 88u; fhd.hsync = 44u; fhd.hbp = 148u;
    fhd.vdisplay = 1080u; fhd.vfp = 4u; fhd.vsync = 5u; fhd.vbp = 36u;
    const DpTuResult tuHbr3 = calcDpTu(fhd, kRateHbr3, 2u);
    assert(tuHbr3.fromTable);
    assert(tuHbr3.tuReg == 0x1fu);
    assert(tuHbr3.validBoundary == 0x002b000bu);
    assert(tuHbr3.validBoundary2 == 0u);

    // Linux moderated row: 1080p60 HBR2 2L
    const DpTuResult tuHbr2 = calcDpTu(fhd, kRateHbr2, 2u);
    assert(tuHbr2.fromTable && tuHbr2.tuReg == 31u);
    assert((tuHbr2.validBoundary & 0xffffu) == 14u && (tuHbr2.validBoundary >> 16) == 38u);
    assert((tuHbr2.validBoundary2 & 1u) == 1u);

    // Q32.32 fallback: 1080p60 HBR 2L
    const DpTuResult tuHbr = calcDpTu(fhd, kRateHbr, 2u);
    assert(!tuHbr.fromTable && tuHbr.tuReg >= 31u && tuHbr.tuReg <= 63u);
    assert((tuHbr.validBoundary & 0xffffu) >= 1u && (tuHbr.validBoundary & 0xffffu) <= (tuHbr.tuReg + 1u));
}

static void testLinkTrainingAndFallback() {
    const uint8_t crPass2L[6] = { 0x11u, 0x00u, 0x00u, 0x00u, 0x55u, 0x00u };
    assert(dpCrOk(crPass2L, 2u));
    assert(!dpCrOk(crPass2L, 4u));
    assert(!dpEqOk(crPass2L, 2u));

    const uint8_t eqPass2L[6] = { 0x77u, 0x00u, 0x01u, 0x00u, 0x00u, 0x00u };
    assert(dpCrOk(eqPass2L, 2u) && dpEqOk(eqPass2L, 2u));

    uint8_t v = 0u, p = 0u;
    const uint8_t reqAdj[6] = { 0x11u, 0x00u, 0x00u, 0x00u, 0x2au, 0x00u }; // ln0: v=2,p=2 -> clamp p=1; ln1: v=2,p=0
    dpAdjustLevels(reqAdj, 2u, &v, &p);
    assert(v == 2u && p == 1u);
    assert(dpEncodeTrainLaneByte(3u, 0u) == 0x07u); // max swing bit2 set

    int ri = 2; uint8_t ln = 2u;
    const uint8_t failAll[6] = {};
    assert(dpTrainFallback(false, failAll, &ri, 3, &ln) && ri == 1 && ln == 2u);
    assert(dpTrainFallback(false, failAll, &ri, 3, &ln) && ri == 0 && ln == 2u);
    const uint8_t cr1Only[6] = { 0x01u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u };
    assert(dpTrainFallback(false, cr1Only, &ri, 3, &ln) && ri == 3 && ln == 1u);
    assert(dpTrainFallback(true, cr1Only, &ri, 3, &ln) == false); // 1 lane EQ fail -> stop
}

static void testDpoIntfTiming() {
    // 1920x1080@60 CEA VIC 16 (wideBus=false)
    const DpoIntfTiming t = computeDpoIntfTiming(1920u, 88u, 44u, 148u, 1080u, 4u, 5u, 36u, 0u, 0u, false);
    assert(t.hsync == ((2200u << 16) | 44u));
    assert(t.vper == 1125u * 2200u);
    assert(t.vpw == 5u * 2200u);
    assert(t.dhctl == (((192u + 1920u - 1u) << 16) | 192u));
    assert(t.dvs == 41u * 2200u + 192u);
    assert(t.dve == 1121u * 2200u - 1u - 88u);
    assert(t.pol == 0u);
    assert(t.cfg2 == (1u << 4));
    assert(t.fetch == 0u); // vbp+vsw = 41 >= 24

    // Wide bus halves horizontal active/sync/bp
    const DpoIntfTiming tw = computeDpoIntfTiming(1920u, 88u, 44u, 148u, 1080u, 4u, 5u, 36u, 1u, 1u, true);
    assert(tw.hsync == ((1100u << 16) | 22u));
    assert(tw.pol == 3u);
    assert(tw.cfg2 == ((1u << 4) | 1u));

    // Short vbp+vsw triggers programmable fetch
    const DpoIntfTiming ts = computeDpoIntfTiming(1920u, 88u, 44u, 148u, 1080u, 10u, 5u, 10u, 0u, 0u, false);
    assert(ts.fetch != 0u);
}

static void testMsaAndLinkBudget() {
    // Verify widebus + HBR3 NVID x3 scaling
    uint32_t mvid = 0u, nvid = 0u;
    computeDpMvidNvid(11u, 200u, kRateHbr3, true, &mvid, &nvid);
    // factor = 0x8000 / 200 = 163; mvid = 11*5*163*2 = 17930; nvid = 200*163*3 = 97800
    assert(mvid == 17930u && nvid == 97800u);

    // 1080p60 (148.5 MHz @ 24bpp = 3.564 Gbps) fits HBR 2-lane (4.32 Gbps) & HBR3 2-lane (12.96 Gbps), not RBR 2-lane (2.59 Gbps)
    assert(!dpModeFitsLink(148500u, kRateRbr, 2u, 24u));
    assert(dpModeFitsLink(148500u, kRateHbr, 2u, 24u));
    assert(dpModeFitsLink(148500u, kRateHbr3, 2u, 24u));
    // 4K60 (594 MHz @ 24bpp = 14.256 Gbps) fits HBR2 4-lane (17.28 Gbps), not HBR2 2-lane (8.64 Gbps)
    assert(!dpModeFitsLink(594000u, kRateHbr2, 2u, 24u));
    assert(dpModeFitsLink(594000u, kRateHbr2, 4u, 24u));
}

static void testDpAudioHelpersAndAudioReach() {
    // 1. ACR register values verified against msm_drm.ko `dp_catalog_audio_config_acr`
    assert(dpAudioAcrReg(0) == 0x80004100u); // RBR
    assert(dpAudioAcrReg(1) == 0x80004110u); // HBR
    assert(dpAudioAcrReg(2) == 0x80004120u); // HBR2
    assert(dpAudioAcrReg(3) == 0x80004130u); // HBR3
    assert(dpAudioAcrReg(9) == 0x80004130u); // clamped

    // 2. Safe-to-exit levels (stock 2L = 8, 4L = 5, 1L = 14)
    assert(dpAudioSafeToExitLevel(4u) == 5u);
    assert(dpAudioSafeToExitLevel(2u) == 8u);
    assert(dpAudioSafeToExitLevel(1u) == 14u);

    // 3. SDP config bits
    const uint32_t sdpNoIsrc = dpAudioSdpCfgVal(0u, false);
    const uint32_t sdpIsrc   = dpAudioSdpCfgVal(0u, true);
    assert((sdpNoIsrc & (1u << 6)) == 0u && (sdpNoIsrc & (1u << 20)) != 0u);
    assert((sdpIsrc & (1u << 6)) != 0u);

    // 4. EDID monitor name sanitizer
    char nm[32] = {};
    dpAudioSanitizeName("DELL D2421H  ", nm, sizeof(nm));
    assert(std::strcmp(nm, "DELL D2421H") == 0);
    dpAudioSanitizeName("AAA", nm, sizeof(nm));
    assert(std::strcmp(nm, "DisplayPort") == 0);
    dpAudioSanitizeName("", nm, sizeof(nm));
    assert(std::strcmp(nm, "DisplayPort") == 0);

    // 5. AudioReach DISPLAY_PORT_RX_0 packet builders
    uint8_t pkt[512] = {};
    const ArFormat fmt = { 48000u, 16u, 2u };
    const uint32_t nBeOpen  = ar_open_dp_device(pkt, sizeof(pkt), 0x2004u, 1u);
    assert(nBeOpen > 24u && nBeOpen <= 512u);
    const uint32_t nBeCfg   = ar_config_dp_device(pkt, sizeof(pkt), 0x2004u, 2u, &fmt, 0u, 0u, 0u);
    assert(nBeCfg > 24u && nBeCfg <= 512u);
    const uint32_t nFeOpen  = ar_open_dp_stream(pkt, sizeof(pkt), 0x2004u, 3u);
    assert(nFeOpen > 24u && nFeOpen <= 512u);
    const uint32_t nFeCfg   = ar_config_dp_stream(pkt, sizeof(pkt), 0x2004u, 4u, &fmt);
    assert(nFeCfg > 24u && nFeCfg <= 512u);
    const uint32_t nFeShmem = ar_config_dp_shmem(pkt, sizeof(pkt), 0x2004u, 5u, &fmt);
    assert(nFeShmem > 24u && nFeShmem <= 512u);
    const uint32_t nWr      = ar_write_dp(pkt, sizeof(pkt), 0x2004u, 16u, 0x120010000ULL, 0x99u, 1920u);
    assert(nWr == 68u);
}

int main() {
    testWas4783Arbitration();
    testQmpComCoexistence();
    testPllAndSwingTables();
    testAuxAndDpcd();
    testRealCapturedDellD2421hEdid();
    testPixel0MndAndTu();
    testLinkTrainingAndFallback();
    testDpoIntfTiming();
    testMsaAndLinkBudget();
    testDpAudioHelpersAndAudioReach();
    std::printf("dp_host_test: ALL PASS (10/10 suites)\n");
    return 0;
}
