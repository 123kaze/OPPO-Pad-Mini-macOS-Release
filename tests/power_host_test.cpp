// Real-source Mac host C++17 unit test (ASan+UBSan) for Stage 7A/7B.1/P2
// Directly #includes production header board/opd2515/package/Opd2515PowerProto.h.

#include <cassert>
#include <cstdio>
#include <cstring>

#include "../board/opd2515/package/Opd2515PowerProto.h"

using namespace opd2515_power;

static void testTsensV2() {
    // Verify OPD2515 SM8845P exact 49-sensor topology (live.dts)
    uint32_t total = 0;
    for (uint32_t c = 0; c < kTsensCtrlCount; ++c) {
        total += kTsensCtrls[c].numSensors;
        assert(kTsensCtrls[c].numSensors <= kTsensMaxSensors);
    }
    assert(total == kTsensTotalSensors && total == 49u);
    assert(kTsensCtrls[0].tmPhys == 0x0c229000ULL && kTsensCtrls[0].numSensors == 5u);
    assert(kTsensCtrls[4].tmPhys == 0x0c22d000ULL && kTsensCtrls[4].numSensors == 5u);
    assert(kTsensCtrls[5].tmPhys == 0x0c22e000ULL && kTsensCtrls[5].numSensors == 8u);
    assert(kTsensCtrls[6].tmPhys == 0x0c22f000ULL && kTsensCtrls[6].numSensors == 8u);

    // 12-bit signed decidegrees decoding
    assert(tsensDecodeDeciC(365u) == 365);          // +36.5 C
    assert(tsensDecodeDeciC(977u) == 977);          // +97.7 C
    assert(tsensDecodeDeciC(0xff6u) == -10);        // -1.0 C
    assert(tsensDecodeDeciC(0xfe7u) == -25);        // -2.5 C

    // 3-read TRDY / consensus resolution
    bool ok = false;
    assert(tsensResolveReads(kTsensTrdyBit | 412u, 0u, 0u, &ok) == 412 && ok);
    assert(tsensResolveReads(400u, kTsensTrdyBit | 405u, 0u, &ok) == 405 && ok);
    assert(tsensResolveReads(388u, 388u, 390u, &ok) == 388 && ok);
    assert(tsensResolveReads(380u, 391u, 391u, &ok) == 391 && ok);
    assert(tsensResolveReads(100u, 200u, 300u, &ok) == kTsensInvalidDeciC && !ok);
    // Out-of-range sanity reject (> 150.0 C)
    assert(tsensResolveReads(kTsensTrdyBit | 1800u, 0u, 0u, &ok) == kTsensInvalidDeciC && !ok);

    // Group summarization (verifying DDR is at tsens6[0], not tsens5)
    int32_t grid[kTsensCtrlCount][kTsensMaxSensors];
    for (uint32_t c = 0; c < kTsensCtrlCount; ++c)
        for (uint32_t i = 0; i < kTsensMaxSensors; ++i)
            grid[c][i] = kTsensInvalidDeciC;

    grid[1][5] = 977; // Perf cpu-0-2-1 = 97.7 C
    grid[3][1] = 965; // Prime cpu-1-0-1 = 96.5 C
    grid[4][4] = 822; // NSP = 82.2 C
    grid[5][7] = 787; // GPU gpuss-7 = 78.7 C
    grid[6][0] = 907; // DDR = 90.7 C
    grid[6][7] = 820; // Video = 82.0 C

    TsensSummary sum = {};
    tsensSummarize(grid, &sum);
    assert(sum.validCount == 6u);
    assert(sum.perfMaxDeciC == 977);
    assert(sum.primeMaxDeciC == 965);
    assert(sum.nspMaxDeciC == 822);
    assert(sum.gpuMaxDeciC == 787);
    assert(sum.ddrDeciC == 907);
    assert(sum.mdmMaxDeciC == 820);
    assert(sum.overallMaxDeciC == 977);
    assert(sum.hotCtrl == 1u && sum.hotSensor == 5u);
}

static void testScmiPerf() {
    uint32_t hdr = scmiBuildHeader(kScmiProtoPerf, kScmiMsgDescLevels, 0x123u);
    assert((hdr & 0xffu) == kScmiMsgDescLevels);
    assert(((hdr >> 10) & 0xffu) == kScmiProtoPerf);
    assert(scmiHeaderToken(hdr) == 0x123u);
    assert(scmiReplyWordCount(4u + 12u * 4u) == 12u);
    assert(scmiReplyWordCount(2u) == 0u);
    assert(scmiReplyWordCount(400u) == kScmiMaxPayloadWords);

    // DOMAIN_ATTRIBUTES reply
    uint32_t domOut[9] = { 0u, (1u << 25), 0u, 3321600u, 23u, 0x30706470u, 0u, 0u, 0u };
    ScmiPerfDomainAttr da = {};
    assert(scmiParseDomainAttr(domOut, 9u, &da));
    assert(da.indexingMode == 1u);
    assert(da.sustainedKhz == 3321600u && da.sustainedLevel == 23u);
    assert(strcmp(da.name, "pdp0") == 0);

    // DESCRIBE_LEVELS v4 reply (2 levels returned, 22 remaining, indexingMode=1 -> level in e[4], khz in e[3])
    uint32_t lvlOut[12] = {
        0u,                          // status = SUCCESS
        (22u << 16) | 2u,            // left=22, got=2
        10u, 100u, 0u, 384000u, 0u,  // entry 0: khz=384000, idx=0
        20u, 200u, 0u, 3321600u, 23u // entry 1: khz=3321600, idx=23
    };
    ScmiPerfLevel lvls[kScmiMaxLevels] = {};
    uint32_t count = 0u;
    ScmiDescribeLevelsBatch batch = {};
    assert(scmiParseDescribeLevels(lvlOut, 12u, 0x40000u, 1u, lvls, &count, kScmiMaxLevels, &batch));
    assert(batch.numReturned == 2u && batch.numRemaining == 22u && batch.parsed == 2u);
    assert(count == 2u);
    assert(lvls[0].level == 0u && lvls[0].khz == 384000u);
    assert(lvls[1].level == 23u && lvls[1].khz == 3321600u);
    assert(scmiLookupLevelKhz(lvls, count, 23u) == 3321600u);
    assert(scmiLookupLevelKhz(lvls, count, 99u) == 0u);

    // DESCRIBE_FASTCHANNEL reply
    uint32_t fcOut[10] = { 0u, 3u, 1000u, 0x19980118u, 0u, 4u, 0x19980104u, 0u, 0xfu, 0u };
    ScmiFastChannelInfo fc = {};
    assert(scmiParseFastChannel(fcOut, 10u, &fc));
    assert(fc.chanAddr == 0x19980118ULL && fc.chanSize == 4u);
    assert(fc.dbAddr == 0x19980104ULL && fc.dbSet == 0xfULL);
}

static void testBatteryAndFbPerf() {
    // Discharging: rawIbatUa = +428000 -> ibatMa = -428, dischg=1, powerMw = 1713
    Opd2515BatteryTelemetry bt = {};
    computeBatteryPower(4003000, 428000, &bt);
    assert(bt.vbatMv == 4003 && bt.ibatMa == -428 && bt.dischg == 1u && bt.powerMw == 1713);

    // Charging: rawIbatUa = -1486000 -> ibatMa = +1486, dischg=0, powerMw = 0 (never polluted!)
    computeBatteryPower(4047000, -1486000, &bt);
    assert(bt.vbatMv == 4047 && bt.ibatMa == 1486 && bt.dischg == 0u && bt.powerMw == 0);

    // fb perf O(1) histogram percentiles
    uint32_t hist[kFbDtBins] = {};
    // 98 frames at 8.33 ms (bin 33 = 8250..8500 us), 2 frames at 16.5 ms (bin 66)
    for (int i = 0; i < 98; ++i) hist[fbDtToBin(8333u)]++;
    for (int i = 0; i < 2; ++i)  hist[fbDtToBin(16500u)]++;
    uint32_t p50 = fbHistPercentileUs(hist, kFbDtBins, kFbDtBucketUs, 50u);
    uint32_t p99 = fbHistPercentileUs(hist, kFbDtBins, kFbDtBucketUs, 99u);
    assert(p50 == 8375u);  // bin 33 midpoint
    assert(p99 == 16625u); // bin 66 midpoint
    assert(fbFpsTenths(1800u, 15000ULL) == 1200u); // 120.0 fps
}

static void testThermalProtectionAndShellGears() {
    // 1. Shell gear hysteresis (8.8" OPD2515)
    int32_t g = -1;
    g = shellGearStep(g, 320); // 32.0 C -> gear 2 (<39 C, uncapped)
    assert(g == 2 && shellGearPressure(g) == 0u && kShellCpuCap100Khz[1][g] == 0u);
    g = shellGearStep(g, 355); // 35.5 C (normal 33.5 C battery + 2 C bias) -> gear 4, still uncapped for 3.80 GHz boost!
    assert(g == 4 && shellGearPressure(g) == 0u && kShellCpuCap100Khz[1][g] == 0u);
    g = shellGearStep(g, 395); // 39.5 C -> gear 6, gentle cap begins
    assert(g == 6 && shellGearPressure(g) == 0u && kShellCpuCap100Khz[1][g] == 28416u);
    g = shellGearStep(g, 415); // 41.5 C -> gear 8 (Moderate pressure=1)
    assert(g == 8 && shellGearPressure(g) == 1u && kShellCpuCap100Khz[1][g] == 18624u);
    // Hysteresis: dropping to 40.5 C stays at gear 8 (leave[8] = 40.0 C -> wait leave[8]=410? check!)
    g = shellGearStep(g, 412);
    assert(g == 8);
    g = shellGearStep(g, 455); // 45.5 C -> gear 10 (Heavy pressure=2)
    assert(g == 10 && shellGearPressure(g) == 2u);
    g = shellGearStep(g, 515); // 51.5 C -> gear 13 (Trapping pressure=3)
    assert(g == 13 && shellGearPressure(g) == 3u);
    g = shellGearStep(g, 240); // cooled to 24.0 C -> gear -1
    assert(g == -1 && shellGearPressure(g) == 0u);

    // 2. Die pressure hysteresis (75/88/98 C, 5 C hyst)
    uint8_t dp = 0;
    dp = diePressureStep(740, dp); assert(dp == 0u);
    dp = diePressureStep(760, dp); assert(dp == 1u);
    dp = diePressureStep(710, dp); assert(dp == 1u); // still >= 70.0 C
    dp = diePressureStep(690, dp); assert(dp == 0u); // below 70.0 C
    dp = diePressureStep(890, dp); assert(dp == 2u);
    dp = diePressureStep(840, dp); assert(dp == 2u); // still >= 83.0 C
    dp = diePressureStep(820, dp); assert(dp == 1u); // below 83.0 C
    dp = diePressureStep(990, dp); assert(dp == 3u);
    dp = diePressureStep(940, dp); assert(dp == 3u); // still >= 93.0 C

    // 3. 12 ms predictive thermal ceiling + step trips (8 x 12 ms = 96 ms look-ahead window)
    ThermalDomainCap tc = {};
    tc.init(20u, 11u); // topSustained=20, ceilFloor=11 (~1996 MHz)
    // Cool at 60 C: ceiling stays at topSustained=20
    for (int i = 0; i < 8; ++i) tc.step20ms(600, (i % 8) == 0, static_cast<uint64_t>(i) * 12ULL);
    assert(tc.effectiveCeiling() == 20u);
    // Fast rise from 60 C -> 82 C over ~100 ms: pred = 82 + 22 = 104 C >= 90 C -> pceil drops immediately to 11!
    tc.step20ms(820, false, 96ULL);
    assert(tc.pceilIdx == 11u && tc.effectiveCeiling() == 11u);
    // Cool back to 70 C: pceil recovers smoothly +1 level per 100 ms (NOT instant jump!)
    tc.step20ms(700, false, 200ULL);
    assert(tc.pceilIdx == 12u);
    tc.step20ms(700, false, 212ULL); // only 12 ms elapsed -> no climb yet
    assert(tc.pceilIdx == 12u);
    tc.step20ms(700, false, 300ULL); // +100 ms -> +1 level
    assert(tc.pceilIdx == 13u);
    // Hard step trips: 112 C -> <= top-14 = 6; 114 C -> 0
    tc.step20ms(1120, false, 312ULL);
    assert(tc.capIdx <= 6u);
    tc.step20ms(1140, false, 324ULL);
    assert(tc.capIdx == 0u && tc.effectiveCeiling() == 0u);

    // 4. Hard emergency shutdown guard: transient spikes MUST NOT trigger, sustained MUST trigger
    ThermalShutdownTracker sd = {};
    sd.init();
    for (int i = 0; i < 7; ++i) assert(sd.stepDie(1210) == 0u); // 7 ticks = 84 ms -> not yet
    assert(sd.stepDie(1180) == 0u);                             // dropped -> resets counter!
    for (int i = 0; i < 7; ++i) assert(sd.stepDie(1200) == 0u);
    assert(sd.stepDie(1200) == 1u);                             // 8th consecutive tick (96 ms) -> latched die shutdown!

    ThermalShutdownTracker sdBat = {};
    sdBat.init();
    assert(sdBat.stepBattery(7000, true) == 0u);                // 1st reading -> not yet
    assert(sdBat.stepBattery(6900, true) == 0u);                // cooled -> reset
    assert(sdBat.stepBattery(7050, true) == 0u);
    assert(sdBat.stepBattery(7050, true) == 2u);                // 2nd consecutive -> latched bat shutdown!
}

static void testCpuGovernorAndBoost() {
    // OPD2515 Prime domain (dom1): 25 levels (0..20 sustained up to 3436.8 MHz, 21..24 boost up to 3801.6 MHz)
    static constexpr uint32_t kPrimeKhz[25] = {
        384000, 556800, 768000, 960000, 1113600, 1267200, 1497600, 1651200, 1804800, 1996800,
        2150400, 2323200, 2496000, 2668800, 2841600, 2995200, 3148800, 3244800, 3321600, 3379200,
        3436800, 3532800, 3648000, 3724800, 3801600
    };
    ScmiPerfLevel lvls[25] = {};
    for (uint32_t i = 0; i < 25u; ++i) { lvls[i].level = i; lvls[i].khz = kPrimeKhz[i]; }

    CpuGovConfig cfg = {};
    cfg.headroomPct       = 125u;
    cfg.uiFloorIdx        = scmiLevelAtLeastKhz(lvls, 25u, 1651200u); // idx 7
    cfg.yieldFloorIdx     = scmiLevelAtLeastKhz(lvls, 25u, 1996800u); // idx 9
    cfg.topSustainedIdx   = 20u; // 3436.8 MHz
    cfg.maxBoostIdx       = 24u; // 3801.6 MHz
    cfg.allowBoost        = true;
    cfg.boostMaxTempDeciC = 750; // < 75.0 C

    CpuGovDomainState st = {};
    st.curIdx = 7u; // UEFI initial 1651.2 MHz

    // 1. Idle drops to 384 MHz (idx 0) after 7 consecutive quiet 12 ms ticks (84 ms >= 80 ms)
    for (int t = 0; t < 6; ++t) {
        assert(cpuGovStep(lvls, 25u, cfg, st, 20u, 450, 20u, 20u, 0u, false, false) == 7u);
    }
    assert(cpuGovStep(lvls, 25u, cfg, st, 20u, 450, 20u, 20u, 0u, false, false) == 0u);

    // 2. UI touch/swap immediately raises to UI Floor (1651.2 MHz = idx 7)
    assert(cpuGovStep(lvls, 25u, cfg, st, 50u, 450, 20u, 20u, 0u, true, false) == 7u);

    // 3. Heavy burst (>95% busy) while cool (55 C) unlocks Prime 3.80 GHz Boost (idx 24)!
    assert(cpuGovStep(lvls, 25u, cfg, st, 980u, 550, 20u, 20u, 0u, false, false) == 24u);
    assert(st.boostTicks == 1u);

    // 4. Temp rises to 76 C (>= 75 C boost cap): smoothly drops immediately back to sustained 3436.8 MHz (idx 20)!
    assert(cpuGovStep(lvls, 25u, cfg, st, 980u, 760, 20u, 20u, 0u, false, false) == 20u);

    // 5. Slew-rate guard above 80 C: from idx 5 -> max +2 levels (idx 7) per tick
    st.curIdx = 5u;
    assert(cpuGovStep(lvls, 25u, cfg, st, 980u, 820, 20u, 20u, 0u, false, false) == 7u);

    // 6. Responsive 145% headroom: 75% busy at UI floor ramps UP instead of trapping at floor
    cfg.headroomPct = 145u;
    cfg.uiFloorIdx  = scmiLevelAtLeastKhz(lvls, 25u, 2188000u); // idx 11 (2323.2 MHz)
    st.curIdx       = cfg.uiFloorIdx;
    assert(cpuGovStep(lvls, 25u, cfg, st, 750u, 550, 20u, 20u, 0u, true, false) > cfg.uiFloorIdx);

    // 7. Cold-launch / HEIC-decode burst from 384 MHz idle (no touch): 78% busy snaps to >= UI floor in 1 tick
    st.curIdx = 0u;
    assert(cpuGovStep(lvls, 25u, cfg, st, 780u, 500, 20u, 20u, 0u, false, false) >= cfg.uiFloorIdx);

    // 8. Cool single-core launch burst (89% busy) unlocks Prime 3.80 GHz immediately
    assert(cpuGovStep(lvls, 25u, cfg, st, 890u, 550, 20u, 20u, 0u, false, false) == 24u);

    // 9. UI floor yields to yieldFloorIdx at pressure=1 and exits completely at pressure=2
    cfg.uiFloorIdx    = scmiLevelAtLeastKhz(lvls, 25u, 1651200u); // idx 7
    cfg.yieldFloorIdx = scmiLevelAtLeastKhz(lvls, 25u, 1267200u); // idx 5
    st.curIdx = 0u;
    assert(cpuGovStep(lvls, 25u, cfg, st, 50u, 500, 20u, 20u, 1u, true, false) == 5u);
    st.curIdx = 0u;
    assert(cpuGovStep(lvls, 25u, cfg, st, 50u, 500, 20u, 20u, 2u, true, false) == 0u);

    // 10. Phase 4 T-4.3 non-touch smooth ramp (`nonTouchSmooth=true`):
    //     - Touch/HID (`uiActive=true`) stays 100% unchanged (immediate UI floor & 3.80 GHz boost).
    //     - Non-touch (`uiActive=false`) suppresses 1-tick 2x jump / uiFloor / 3.80 GHz turbo,
    //       uses 125% headroom, and caps upward climb to +2 OPP/tick while still reaching topSustained.
    CpuGovConfig smCfg = cfg;
    smCfg.headroomPct = 145u;
    smCfg.nonTouchSmooth = true;
    smCfg.nonTouchHeadroomPct = 125u;
    smCfg.nonTouchMaxUpStep = 2u;
    smCfg.allowBoost = true;

    // Touch active: still snaps to UI floor from 384 MHz idle and still unlocks 3.80 GHz boost at 89% busy!
    st.curIdx = 0u;
    assert(cpuGovStep(lvls, 25u, smCfg, st, 50u, 500, 20u, 20u, 0u, true, false) == smCfg.uiFloorIdx);
    assert(cpuGovStep(lvls, 25u, smCfg, st, 890u, 550, 20u, 20u, 0u, true, false) == 24u);

    // Non-touch: single 78% tick from 384 MHz (idx 0) climbs <= +2 levels (does NOT snap to uiFloor idx 7!)
    st.curIdx = 0u;
    uint32_t s1 = cpuGovStep(lvls, 25u, smCfg, st, 780u, 500, 20u, 20u, 0u, false, false);
    assert(s1 <= 2u && s1 < smCfg.uiFloorIdx);

    // Non-touch: sustained 95% load smoothly climbs to topSustainedIdx (20), NEVER jumping to boost (24)
    for (int t = 0; t < 20; ++t) {
        uint32_t prev = st.curIdx;
        uint32_t nxt = cpuGovStep(lvls, 25u, smCfg, st, 950u, 550, 20u, 20u, 0u, false, false);
        assert(nxt <= prev + 2u);
        assert(nxt <= 20u);
    }
    assert(st.curIdx == 20u);
}

static void testGpuDcvs() {
    // Adreno 829 17 OPPs (1-indexed: opp 1=195 MHz, opp 5=589 MHz, opp 17=1225 MHz)
    static constexpr uint32_t kOppMhz[18] = {
        0, 195, 301, 403, 500, 589, 646, 714, 732, 795, 826, 891, 925, 975, 1025, 1075, 1150, 1225
    };
    GpuDcvsState g = {};
    g.init(5u, 17u, 5u); // start at 589 MHz, UI floor 589 MHz

    // 1. Idle for >= 80 ms (5 x 16 ms ticks) -> drops to 195 MHz (opp=1)
    for (int i = 0; i < 4; ++i) {
        assert(gpuDcvsStep(kOppMhz, g, 0ULL, 16000000ULL, false, false, 450, false, 0u, i * 16ULL) == 5u);
    }
    assert(gpuDcvsStep(kOppMhz, g, 0ULL, 16000000ULL, false, false, 450, false, 0u, 80ULL) == 1u);

    // 2. UI touch/fast-swap immediately restores UI floor (opp=5, 589 MHz) at pressure < 2,
    //    and yields UI floor at pressure >= 2 when idle
    assert(gpuDcvsStep(kOppMhz, g, 0ULL, 16000000ULL, false, true, 450, false, 1u, 96ULL) == 5u);
    assert(gpuDcvsStep(kOppMhz, g, 0ULL, 16000000ULL, false, true, 450, false, 2u, 112ULL) == 1u);

    // 3. Heavy GPU load (90% busy) jumps straight to max 1225 MHz (opp=17)
    assert(gpuDcvsStep(kOppMhz, g, 14400000ULL, 16000000ULL, true, true, 500, false, 0u, 112ULL) == 17u);

    // 4. Thermal pressure level 2 caps GPU <= 646 MHz (opp=6)
    assert(gpuDcvsStep(kOppMhz, g, 14400000ULL, 16000000ULL, true, true, 500, false, 2u, 128ULL) == 6u);

    // 5. GPU die >= 115 C forces opp=1 (195 MHz)
    assert(gpuDcvsStep(kOppMhz, g, 14400000ULL, 16000000ULL, true, true, 1150, true, 0u, 228ULL) == 1u);

    // 6. Configurable non-touch target utilization (75% vs 50%): 38% busy at 1075 MHz
    //    needMhz@50% = 817 MHz -> opp 10 (826 MHz), while needMhz@75% = 545 MHz -> steps down after hold
    GpuDcvsState g50 = {}, g75 = {};
    g50.init(5u, 17u, 5u);
    g75.init(5u, 17u, 5u);
    // At 589 MHz & 50% busy: needMhz@50%=589 (1.1x=647 -> ramps to opp 7/714), needMhz@75%=392 (no ramp!)
    uint32_t o50 = gpuDcvsStep(kOppMhz, g50, 8000000ULL, 16000000ULL, true, false, 500, false, 0u, 100ULL, 50u);
    uint32_t o75 = gpuDcvsStep(kOppMhz, g75, 8000000ULL, 16000000ULL, true, false, 500, false, 0u, 100ULL, 75u);
    assert(o50 > 5u && o75 == 5u);

    // 7. Non-touch anti-sawtooth: single 16 ms 90% busy tick without uiActive climbs <= +2 OPPs (not 17!),
    //    while sustained fullRunMs >= 50 ms (>=95% for 4 ticks) still unlocks max OPP 17!
    GpuDcvsState gSaw = {};
    gSaw.init(5u, 17u, 5u);
    uint32_t s1 = gpuDcvsStep(kOppMhz, gSaw, 14400000ULL, 16000000ULL, true, false, 500, false, 0u, 100ULL, 75u);
    assert(s1 == 7u); // +2 OPPs max instead of jumping straight to 17
    for (int i = 0; i < 4; ++i) {
        s1 = gpuDcvsStep(kOppMhz, gSaw, 15500000ULL, 16000000ULL, true, false, 500, false, 0u, 116ULL + i * 16ULL, 75u);
    }
    assert(s1 == 17u); // sustained >=95% for >=50 ms unlocks max OPP 17
}

static void testDdrBcmVoting() {
    // Verified OPD2515 cmd_db.txt values:
    //   MC0@0x50000: unit=4700000, width=16, buswidth=4
    //   SH0@0x50004: unit=4800000, width=64, buswidth=16
    uint32_t rel = rpmhBcmVoteWord(0u, 4700000u, 16u, 4u, false);
    assert(rel == (1u << 30)); // commit=1, valid=0

    // Display lit floor: 2500000 kB/s IB-only on MC0 -> floor(2500000 * 4 * 1000 / 4700000) = 2127
    uint32_t mcFloor = rpmhBcmVoteWord(2500000u, 4700000u, 16u, 4u, false);
    assert((mcFloor & (3u << 29)) == (3u << 29));
    assert(((mcFloor >> 14) & 0x3fffu) == 0u);    // AB = 0
    assert((mcFloor & 0x3fffu) == 2127u);         // IB = 2127

    // Active 120Hz / burst: 16500000 kB/s AB=IB on MC0 & SH0
    uint32_t mcHi = rpmhBcmVoteWord(16500000u, 4700000u, 16u, 4u, true);
    uint32_t shHi = rpmhBcmVoteWord(16500000u, 4800000u, 64u, 16u, true);
    assert((mcHi & 0x3fffu) == 14042u && ((mcHi >> 14) & 0x3fffu) == 14042u);
    assert((shHi & 0x3fffu) == 13750u && ((shHi >> 14) & 0x3fffu) == 13750u);
}

static void testChgSuspendGuardrails() {
    uint32_t clamped = 0u;
    assert(chgSuspendValidate(0u, 80u, 30u, &clamped) == -1); // invalid telemetry rejected
    assert(chgSuspendValidate(1u, 19u, 30u, &clamped) == -2); // SOC < 20% hard rejected
    assert(chgSuspendValidate(1u, 20u, 0u, &clamped) == 0 && clamped == 1u);
    assert(chgSuspendValidate(1u, 65u, 45u, &clamped) == 0 && clamped == 45u);
    assert(chgSuspendValidate(1u, 65u, 999u, &clamped) == 0 && clamped == 120u);

    uint8_t pkt[24] = {};
    buildSoccpPropSetPkt(pkt, kSoccpPropInputSuspend, 0);
    auto rd32 = [&](unsigned off) -> uint32_t {
        return static_cast<uint32_t>(pkt[off]) |
               (static_cast<uint32_t>(pkt[off + 1]) << 8) |
               (static_cast<uint32_t>(pkt[off + 2]) << 16) |
               (static_cast<uint32_t>(pkt[off + 3]) << 24);
    };
    assert(rd32(0) == 0x800au && rd32(4) == 1u && rd32(8) == 0x300u);
    assert(rd32(12) == 0u && rd32(16) == 5u && rd32(20) == 0u);

    buildSoccpPropSetPkt(pkt, kSoccpPropInputSuspend, -1);
    assert(rd32(8) == 0x300u && rd32(16) == 5u && rd32(20) == 0xffffffffu);
}

static void testAdrenoPhase4HfiAndAbq() {
    // 1. HFI v5 4-word ACK vs 3-word ACK error extraction
    assert(hfiAckErrorCode(3u, 0u, 0xdeadbeefu) == 0u);
    assert(hfiAckErrorCode(3u, 3u, 0u) == 3u);
    assert(hfiAckErrorCode(4u, 0xffffffffu, 0u) == 0u);  // v5 SET_VALUE ret=-1, err=0 -> OK
    assert(hfiAckErrorCode(4u, 0u, 6u) == 6u);           // v5 err=EINVAL

    // 2. T-4.1a HFI_H2F_MSG_ACD (69 dwords = 276 B) from OPD2515 17-OPP live.dts table
    static constexpr uint32_t kAcd17[17] = {
        0xc82f5ffdu, 0xc82f5ffdu, 0xc8295ffdu, 0xc8295ffdu, 0xc02b5ffdu,
        0x882f5ffdu, 0x882f5ffdu, 0x882e5ffdu, 0x882d5ffdu, 0x882c5ffdu,
        0xa82b5ffdu, 0xa82b5ffdu, 0x882b5ffdu, 0xa82a5ffdu, 0x882a5ffdu,
        0xa8295ffdu, 0x88295ffdu,
    };
    uint32_t msg[kHfiMsgAcdWords];
    for (uint32_t i = 0; i < kHfiMsgAcdWords; ++i) msg[i] = 0x55555555u;
    const uint32_t n = buildAdrenoAcdTableMsg(msg, kAcd17, 17u);
    assert(n == 17u);
    assert(msg[0] == 0u);
    assert(msg[1] == 1u);          // version = 1
    assert(msg[2] == 0x0003fffeu); // bits 1..17 set, bit 0 clear
    assert(msg[3] == 1u);          // stride = 1
    assert(msg[4] == 17u);         // num_levels = 17
    for (uint32_t i = 0; i < 17u; ++i) assert(msg[5u + i] == kAcd17[i]);
    for (uint32_t i = 17u; i < 64u; ++i) assert(msg[5u + i] == 0u);

    // 3. T-4.1c GMU Quantized AB (msm_kgsl.ko adreno_gmu_bus_ab_quantize 0x3ad4 exact vectors)
    assert(adrenoGmuBusAbQuantize(0xffffu) == 0xffff0000u);       // NO_CHANGE
    assert(adrenoGmuBusAbQuantize(0u) == 0x00000100u);            // explicit 0 AB (bit 8 = 1)
    assert(adrenoGmuBusAbQuantize(1u) == 0x00010100u);            // tiny non-zero clamps up to q=1
    assert(adrenoGmuBusAbQuantize(74687u) == 0xfffe0100u);        // >= max_ab_mbps clamps to 0xfffe
    // OPD2515 OPP 1 (IB=2,136,718 -> ab=534 -> q=0x01d4), OPP 5 (6,074,218 -> 1518 -> q=0x0533), OPP 17 (18,671,875 -> 4667 -> q=0x0fff)
    assert(adrenoGmuBwVoteWord(1u, 2136718u, false, true) == ((0x01d4u << 16) | 0x100u | 1u));
    assert(adrenoGmuBwVoteWord(3u, 6074218u, false, true) == ((0x0533u << 16) | 0x100u | 3u));
    assert(adrenoGmuBwVoteWord(7u, 18671875u, false, true) == ((0x0fffu << 16) | 0x100u | 7u));
    // minBw=true -> bwIdx=0, q=0, AB_VALID=1; abqEnable=false -> raw bwIdx only
    assert(adrenoGmuBwVoteWord(3u, 6074218u, true, true) == 0x00000100u);
    assert(adrenoGmuBwVoteWord(3u, 6074218u, false, false) == 3u);
    assert(adrenoGmuBwVoteWord(3u, 6074218u, true, false) == 0u);

    // 4. T-4.2 safe lit-120Hz ddrAutoStep() leaky-bucket hysteresis
    DdrAutoConfig dcfg{};
    DdrAutoState dst{};
    // First idle tick enters safe 4.8 GB/s floor immediately
    uint32_t vote = ddrAutoStep(dcfg, dst, false, 150u, 50u, 0u);
    assert(vote == 4800000u);
    dst.state = 0;
    // Brief single-tick daemon burst (3 ticks < 8) must NOT upshift to 16.5 GB/s
    for (int i = 0; i < 3; ++i) {
        assert(ddrAutoStep(dcfg, dst, false, 900u, 0u, 0u) == 0u);
    }
    // Quiet tick clears upStreak
    assert(ddrAutoStep(dcfg, dst, false, 100u, 0u, 0u) == 0u && dst.upStreak == 0u);
    // Touch/UI immediately boosts to 16.5 GB/s on tick 1
    assert(ddrAutoStep(dcfg, dst, true, 50u, 0u, 0u) == 16500000u);
    dst.state = 1;
    // Sustained idle with periodic 1-tick background spikes still converges down to 4.8 GB/s!
    uint32_t downVote = 0u;
    for (int i = 0; i < 60; ++i) {
        bool spike = (i % 15 == 7); // 1-tick daemon hiccup every ~180ms
        uint32_t v = ddrAutoStep(dcfg, dst, false, spike ? 850u : 120u, 0u, 0u);
        if (v != 0u) { downVote = v; dst.state = 0; break; }
    }
    assert(downVote == 4800000u && dst.state == 0);
    // Sustained GPU busy >= 35% for 8 ticks upshifts to 16.5 GB/s
    uint32_t gpuUp = 0u;
    for (int i = 0; i < 8; ++i) {
        gpuUp = ddrAutoStep(dcfg, dst, false, 100u, 0u, 60u);
    }
    assert(gpuUp == 16500000u);
}

static void testWave1ThermalProfiles() {
    // 1. Verify Balanced / Perf / Legacy presets
    const auto &bal = thermalPolicyParams(kThermalProfileBalanced);
    const auto &prf = thermalPolicyParams(kThermalProfilePerf);
    const auto &leg = thermalPolicyParams(kThermalProfileLegacy);
    assert(bal.gpuDecoupleDie && bal.gpuPassiveDeciC == 860 && bal.gpuCoolDeciC == 810);
    assert(bal.dieSoftDeciC == 800 && bal.dieHotDeciC == 920 && bal.mcHotCapKhz[0] == 2800000u && bal.mcHotCapKhz[1] == 2500000u);
    assert(prf.gpuDecoupleDie && prf.gpuPassiveDeciC == 980 && prf.gpuCoolDeciC == 930 && prf.shellOffsetDeciC == -20);
    assert(prf.dieSoftDeciC == 840 && prf.dieHotDeciC == 950 && prf.mcHotCapKhz[0] == 0u && prf.mcHotCapKhz[1] == 0u);
    assert(!leg.gpuDecoupleDie && leg.dieSoftDeciC == 750 && leg.mcHotCapKhz[0] == 2500000u && leg.mcHotCapKhz[1] == 2400000u);

    // 2. Profile diePressure hysteresis: Balanced stays p=0 at 85 C (no 75 C cliff!)
    uint8_t dp = 0u;
    dp = diePressureStepProfile(850, dp, bal); assert(dp == 0u);
    dp = diePressureStepProfile(880, dp, bal); assert(dp == 1u);
    dp = diePressureStepProfile(840, dp, bal); assert(dp == 1u); // >= 83 C hyst
    dp = diePressureStepProfile(820, dp, bal); assert(dp == 0u); // < 83 C
    dp = diePressureStepProfile(920, 0u, prf); assert(dp == 0u); // Perf stays p=0 at 92 C
    dp = diePressureStepProfile(940, 0u, prf); assert(dp == 1u);

    // 3. CPU ThermalDomainCap with Balanced (80/86/92 C) vs Legacy (75/85/90 C):
    //    At steady 79 C, Balanced stays fully uncapped (topSustained=20), while Legacy drops!
    ThermalDomainCap tcBal = {}, tcLeg = {};
    tcBal.init(20u, 11u);
    tcLeg.init(20u, 11u);
    for (int i = 0; i < 8; ++i) {
        tcBal.step20ms(790, (i % 8) == 0, static_cast<uint64_t>(i) * 12ULL,
                       bal.dieSoftDeciC, bal.dieCoolDeciC, bal.dieHotDeciC);
        tcLeg.step20ms(790, (i % 8) == 0, static_cast<uint64_t>(i) * 12ULL,
                       leg.dieSoftDeciC, leg.dieCoolDeciC, leg.dieHotDeciC);
    }
    assert(tcBal.effectiveCeiling() == 20u);
    assert(tcLeg.effectiveCeiling() < 20u);
    // Safety net preserved in Perf: 114 C hard floor still forces capIdx=0
    ThermalDomainCap tcSafe = {};
    tcSafe.init(20u, 11u);
    tcSafe.step20ms(1140, true, 100ULL, prf.dieSoftDeciC, prf.dieCoolDeciC, prf.dieHotDeciC);
    assert(tcSafe.effectiveCeiling() == 0u);

    // 4. GPU DCVS decoupling: NO 75 C / 795 MHz sawtooth; smooth 1-OPP glide in deadband
    static constexpr uint32_t kOppMhz[18] = {
        0, 195, 301, 403, 500, 589, 646, 714, 732, 795, 826, 891, 925, 975, 1025, 1075, 1150, 1225
    };
    GpuDcvsState g = {};
    g.init(17u, 17u, 5u);
    // At 83 C GPU die with shellPressure=0 (Balanced decoupled), GPU holds 1225 MHz (OPP 17)
    uint32_t opp = gpuDcvsStep(kOppMhz, g, 15500000ULL, 16000000ULL, true, false, 830, true,
                               0u, 100ULL, 85u, bal.gpuPassiveDeciC, bal.gpuCoolDeciC, bal.gpuShellCapMhz);
    assert(opp == 17u);
    // At 86 C GPU die (Balanced passive trip): steps down smoothly 1 OPP per 100ms (17 -> 16 -> 15)
    opp = gpuDcvsStep(kOppMhz, g, 15500000ULL, 16000000ULL, true, false, 860, true,
                      0u, 200ULL, 85u, bal.gpuPassiveDeciC, bal.gpuCoolDeciC, bal.gpuShellCapMhz);
    assert(opp == 16u);
    opp = gpuDcvsStep(kOppMhz, g, 15500000ULL, 16000000ULL, true, false, 865, true,
                      0u, 300ULL, 85u, bal.gpuPassiveDeciC, bal.gpuCoolDeciC, bal.gpuShellCapMhz);
    assert(opp == 15u);
    // Inside 81..86 C deadband (83.5 C): holds steady at OPP 15 with ZERO sawtooth oscillation!
    for (uint64_t t = 400ULL; t <= 5000ULL; t += 100ULL) {
        opp = gpuDcvsStep(kOppMhz, g, 15500000ULL, 16000000ULL, true, false, 835, true,
                          0u, t, 85u, bal.gpuPassiveDeciC, bal.gpuCoolDeciC, bal.gpuShellCapMhz);
        assert(opp == 15u);
    }
    // 5. Runtime profile switch Balanced -> Perf inside 93..98 C deadband MUST reset thermalCapOpp
    uint32_t gpuGen = 0u;
    assert(!gpuDcvsSyncProfileGen(g, gpuGen, 0u));
    assert(g.thermalCapOpp == 15u);
    assert(gpuDcvsSyncProfileGen(g, gpuGen, 1u)); // switched to Perf!
    assert(g.thermalCapOpp == 17u && gpuGen == 1u);
    // At 95.0 C (inside Perf 93..98 C deadband), GPU immediately runs uncapped OPP 17 instead of trapping at OPP 15
    opp = gpuDcvsStep(kOppMhz, g, 15500000ULL, 16000000ULL, true, false, 950, true,
                      0u, 5100ULL, 85u, prf.gpuPassiveDeciC, prf.gpuCoolDeciC, prf.gpuShellCapMhz);
    assert(opp == 17u);

    // 6. Stage 2 shellPressure=1 caps Balanced to 826 MHz (OPP 10) vs Perf to 891 MHz (OPP 11)
    GpuDcvsState gB = {}, gP = {};
    gB.init(17u, 17u, 5u);
    gP.init(17u, 17u, 5u);
    assert(gpuDcvsStep(kOppMhz, gB, 15500000ULL, 16000000ULL, true, false, 700, false,
                       1u, 100ULL, 85u, bal.gpuPassiveDeciC, bal.gpuCoolDeciC, bal.gpuShellCapMhz) == 10u);
    assert(gpuDcvsStep(kOppMhz, gP, 15500000ULL, 16000000ULL, true, false, 700, false,
                       1u, 100ULL, 85u, prf.gpuPassiveDeciC, prf.gpuCoolDeciC, prf.gpuShellCapMhz) == 11u);
}

static void testWave1CpuOnlyDdrAuto() {
    DdrCpuAutoConfig cfg{};
    DdrAutoState st{};

    // 1. Lazy idle: emits ZERO unsolicited RPMh votes at idle (bit-for-bit identical to ddr=0)
    for (int i = 0; i < 50; ++i) {
        assert(ddrAutoStepCpuOnly(cfg, st, 200u, 50u, 400u, 0u) == 0u);
    }
    assert(st.state == -1);

    // 2. 120 Hz heavy full-screen Metal (opd-bench-120hz: GPU 75%, WS ~65% -> sumBusy 1100):
    //    MUST NOT upshift (zero +462.9 mW docs/33 T-4.2 regression!)
    for (int i = 0; i < 100; ++i) {
        assert(ddrAutoStepCpuOnly(cfg, st, 650u, 100u, 1100u, 75u) == 0u);
    }
    assert(st.state == -1);

    // 3. WorkBuddy / 120 Hz heavy Metal (GPU 65%, 1 core hot 920, sumBusy 2800 < 3200): defers to GMU!
    for (int i = 0; i < 100; ++i) {
        assert(ddrAutoStepCpuOnly(cfg, st, 920u, 150u, 2800u, 65u) == 0u);
    }
    assert(st.state == -1);

    // 4. Wave 4 T4.2: Brief single-core lit-idle daemon burst (9 ticks = 108 ms < 10 ticks = 120 ms)
    //    or sub-900 permille busy at GPU=0: ignored! Eliminates false idle DDR upshifts.
    for (int i = 0; i < 9; ++i) {
        assert(ddrAutoStepCpuOnly(cfg, st, 920u, 0u, 920u, 0u, false) == 0u);
    }
    assert(ddrAutoStepCpuOnly(cfg, st, 150u, 0u, 200u, 0u, false) == 0u && st.upStreak == 0u);
    for (int i = 0; i < 20; ++i) {
        assert(ddrAutoStepCpuOnly(cfg, st, 880u, 0u, 880u, 0u, false) == 0u);
    }

    // 4b. Touch/fast-swap single-core UI spike (uiActive=true): strictly blocked from DDR upshift!
    for (int i = 0; i < 50; ++i) {
        assert(ddrAutoStepCpuOnly(cfg, st, 950u, 0u, 950u, 0u, true) == 0u);
    }
    assert(st.state == -1);

    // 5. Sustained single-core CPU memory sweep (GPU=0%, !uiActive, busiestPerf=920 for 10 ticks = 120 ms):
    //    upshifts cleanly to 16.5 GB/s!
    uint32_t up = 0u;
    for (int i = 0; i < 9; ++i) {
        assert(ddrAutoStepCpuOnly(cfg, st, 920u, 0u, 920u, 0u, false) == 0u);
    }
    up = ddrAutoStepCpuOnly(cfg, st, 920u, 0u, 920u, 0u, false);
    assert(up == 16500000u);
    st.state = 1;

    // 5b. Multi-core pure CPU sweep (GPU=0%, sumBusy=2200 >= 1800) still upshifts fast in 5 ticks (60 ms)!
    DdrAutoState stMc = {};
    uint32_t mcUp = 0u;
    for (int i = 0; i < 4; ++i) {
        assert(ddrAutoStepCpuOnly(cfg, stMc, 800u, 600u, 2200u, 0u, false) == 0u);
    }
    mcUp = ddrAutoStepCpuOnly(cfg, stMc, 800u, 600u, 2200u, 0u, false);
    assert(mcUp == 16500000u);

    // 6. Quiet cooldown (with periodic 1-tick spikes) converges down to safe lit floor 4.8 GB/s
    uint32_t dn = 0u;
    for (int i = 0; i < 60; ++i) {
        bool spike = (i % 15 == 7);
        uint32_t v = ddrAutoStepCpuOnly(cfg, st, spike ? 900u : 150u, 0u, spike ? 900u : 200u, 0u);
        if (v != 0u) { dn = v; st.state = 0; break; }
    }
    assert(dn == 4800000u && st.state == 0);

    // 7. True CPU+GPU dual-burn (GPU 90% + 8-core CPU sumBusy 6500 >= 3200): upshifts to 16.5 GB/s!
    uint32_t dualUp = 0u;
    for (int i = 0; i < 5; ++i) {
        dualUp = ddrAutoStepCpuOnly(cfg, st, 950u, 950u, 6500u, 90u);
    }
    assert(dualUp == 16500000u);

    // 7b. Wave 4B P0 UFS DMA read interconnect guard: ufsActive=true triggers 0-tick upshift
    //     even when CPU is idle and GPU/UI are active, then cleanly decays back to 4.8G after 40 ticks (480 ms)!
    DdrAutoState stUfs = { 0, 0u, 0u };
    assert(ddrAutoStepCpuOnly(cfg, stUfs, 50u, 0u, 80u, 70u, true, true) == 16500000u);
    stUfs.state = 1;
    // Sustained UFS activity holds state=1 with downStreak=0
    assert(ddrAutoStepCpuOnly(cfg, stUfs, 50u, 0u, 80u, 70u, true, true) == 0u && stUfs.downStreak == 0u);
    // Once UFS burst stops, decays back to 4.8 GB/s in exactly downStreakTicks (40 ticks = 480 ms)
    for (uint32_t i = 0; i + 1u < cfg.downStreakTicks; ++i) {
        assert(ddrAutoStepCpuOnly(cfg, stUfs, 50u, 0u, 80u, 0u, false, false) == 0u);
    }
    assert(ddrAutoStepCpuOnly(cfg, stUfs, 50u, 0u, 80u, 0u, false, false) == 4800000u);

    // 7c. K4.2 (docs/36): Active real touch/keyboard input holds state=1 (no mid-burst
    //     16.5 <-> 4.8 GB/s thrashing), never upshifts unsolicited from state=0, and cleanly
    //     downshifts back to 4.8 GB/s in 40 ticks (480 ms) once input stops (0 idle power cost!).
    DdrAutoState stIn = { 0, 0u, 0u };
    for (int i = 0; i < 20; ++i) {
        assert(ddrAutoStepCpuOnly(cfg, stIn, 200u, 100u, 400u, 0u, true, false, true) == 0u);
    }
    assert(stIn.state == 0);
    stIn.state = 1;
    for (int i = 0; i < 60; ++i) {
        assert(ddrAutoStepCpuOnly(cfg, stIn, 200u, 100u, 400u, 0u, true, false, true) == 0u);
        assert(stIn.downStreak == 0u);
    }
    for (uint32_t i = 0; i + 1u < cfg.downStreakTicks; ++i) {
        assert(ddrAutoStepCpuOnly(cfg, stIn, 200u, 100u, 400u, 0u, false, false, false) == 0u);
    }
    assert(ddrAutoStepCpuOnly(cfg, stIn, 200u, 100u, 400u, 0u, false, false, false) == 4800000u);

    // 8. State sync after redundant auto=1 or manual 16.5G vote prevents permanent 16.5G pinning
    DdrAutoState stSync = { -1, 0u, 0u };
    ddrAutoSyncState(cfg, stSync, 16500000u);
    assert(stSync.state == 1);
    uint32_t syncDn = 0u;
    for (int i = 0; i < 45; ++i) {
        uint32_t v = ddrAutoStepCpuOnly(cfg, stSync, 100u, 50u, 200u, 0u);
        if (v != 0u) { syncDn = v; break; }
    }
    assert(syncDn == 4800000u);
    // Sync at 0 kbps preserves lazy idle state=-1
    DdrAutoState stIdle = { -1, 0u, 0u };
    ddrAutoSyncState(cfg, stIdle, 0u);
    assert(stIdle.state == -1);

    // 9. Wave 2 T2.1 one-hot BCM mask encoding & continuous ACV reconciliation
    assert(cfg.acvPerfMask == 4u && cfg.upSumBusyPermille == 3200u);
    assert(rpmhBcmMaskVoteWord(cfg.acvPerfMask, true)  == 0x60000004u);
    assert(rpmhBcmMaskVoteWord(0x8u, true)  == 0x60000008u);
    assert(rpmhBcmMaskVoteWord(0x4u, true)  == 0x60000004u);
    assert(rpmhBcmMaskVoteWord(0x8u, false) == 0x40000000u);
    assert(rpmhBcmMaskVoteWord(0x0u, true)  == 0x40000000u);
    assert(ddrAcvDesiredMask(1, 4u) == 4u);
    assert(ddrAcvDesiredMask(1, 0u) == 0u); // hot-disable `ddr acv auto 0` while state==1
    assert(ddrAcvDesiredMask(1, 8u) == 8u); // live mask switch 4 -> 8 while state==1
    assert(ddrAcvDesiredMask(0, 4u) == 0u); // released at 4.8G low floor
    assert(ddrAcvDesiredMask(-1, 4u) == 0u); // released at unvoted idle
}

static void testWave3AThermalNtcRoDecoders() {
    assert(isAllowedThermalNtcPpid(kSpmiPpidAdcSdam0));
    assert(isAllowedThermalNtcPpid(kSpmiPpidAdcSdam1));
    assert(isAllowedThermalNtcPpid(kSpmiPpidPm8550Alarm));
    assert(isAllowedThermalNtcPpid(kSpmiPpidPm8550veDAlarm));
    assert(isAllowedThermalNtcPpid(kSpmiPpidPm8550veFAlarm));
    assert(isAllowedThermalNtcPpid(kSpmiPpidPm8550veGAlarm));
    assert(isAllowedThermalNtcPpid(kSpmiPpidPm7550baAlarm));
    assert(isAllowedThermalNtcPpid(kSpmiPpidPm8550veIAlarm));
    assert(!isAllowedThermalNtcPpid(0x071u)); // RTC SDAM not in thermal NTC whitelist
    assert(!isAllowedThermalNtcPpid(0x013u)); // PON not in thermal NTC whitelist
    assert(!isAllowedThermalNtcPpid(0x38au)); // BT_EN not in thermal NTC whitelist

    uint8_t sdam[256] = {};
    sdam[0x04] = 0x2eu; // SDAM perph type
    sdam[0x05] = 0x01u;
    sdam[0x44] = 0x04u; // 4 * 32 = 128 B
    sdam[0x45] = 0x01u; // HS ready
    sdam[0x46] = 0x02u;
    sdam[0x4f] = 0x01u; // SID 1 (PM8550)
    sdam[0x50] = 0x00u;
    sdam[0x54] = 0x48u; // board_ntc_usr (0x148)
    sdam[0x55] = 0xc8u; // 200 us settle
    sdam[0x5c] = 0x34u; sdam[0x5d] = 0x12u; // chData[0] = 0x1234
    sdam[0x5e] = 0x78u; sdam[0x5f] = 0x56u; // chData[1] = 0x5678
    sdam[0xe5] = 0x00u; // CONV_REQ idle
    Adc5Gen3SdamSnapshot snap = {};
    decodeAdc5Gen3SdamRo(sdam, snap);
    assert(snap.perphType == 0x2eu && snap.perphSubtype == 0x01u);
    assert(snap.sdamSizeBytes == 128u);
    assert(snap.hs == 0x01u && snap.status1 == 0x02u);
    assert(snap.sid == 0x01u && snap.chSel == 0x48u && snap.delayCtl == 0xc8u);
    assert(snap.chData[0] == 0x1234u && snap.chData[1] == 0x5678u && snap.chData[2] == 0u);
    assert(snap.nonZeroPayloadBytes == 10u);

    assert(decodePmicTempAlarmStage(0x00u) == 0u);
    assert(decodePmicTempAlarmStage(0x81u) == 1u);
    assert(decodePmicTempAlarmStage(0xfau) == 2u);
    assert(decodePmicTempAlarmStage(0xffu) == 3u);
}

static void testWave3BAdc5Gen3Ntc() {
    // 1. Strict adc-sdam0 write offset whitelist (NEVER allows header 0x40..0x44 or TM regs)
    assert(isAllowedAdc5Sdam0WriteOff(0x4bu));
    assert(isAllowedAdc5Sdam0WriteOff(0x4eu));
    for (uint8_t off = 0x4fu; off <= 0x55u; ++off) assert(isAllowedAdc5Sdam0WriteOff(off));
    assert(isAllowedAdc5Sdam0WriteOff(0xe5u));
    assert(!isAllowedAdc5Sdam0WriteOff(0x40u));
    assert(!isAllowedAdc5Sdam0WriteOff(0x44u));
    assert(!isAllowedAdc5Sdam0WriteOff(0x45u));
    assert(!isAllowedAdc5Sdam0WriteOff(0x4cu));
    assert(!isAllowedAdc5Sdam0WriteOff(0x56u));
    assert(!isAllowedAdc5Sdam0WriteOff(0x5cu));

    // 2. Immediate PBS config builder (RMW preserves reserved bits)
    const uint8_t cur[7] = { 0x00u, 0x00u, 0x00u, 0xc3u, 0x78u, 0x00u, 0xf0u };
    Adc5Gen3ImmediateCfg cfg = {};
    buildAdc5Gen3ImmediateCfg(kAdc5ChBoardNtc, cur, cfg);
    assert(cfg.regs[0] == 0x01u); // SID 1
    assert(cfg.regs[1] == 0x80u); // EN_CTL=1, slot 0
    assert(cfg.regs[2] == 0x01u); // immediate timer
    assert(cfg.regs[3] == 0xdbu); // (0xc3 & 0xc3) | 0x18
    assert(cfg.regs[4] == 0xf8u); // (0x78 & 0x78) | 0x80
    assert(cfg.regs[5] == 0x48u); // board_ntc_usr
    assert(cfg.regs[6] == 0xf2u); // (0xf0 & 0xf0) | 0x02

    // 3. Exact live OPD2515 Stock Android Q10 verification vectors (thermal_and_iio_live.txt)
    struct Vec { uint16_t raw; int32_t wantQ10; int32_t wantDeciC; };
    static constexpr Vec kVecs[] = {
        { 0x2000u,  25600,  250 }, // R = 100k exact -> 25.0 C
        { 0x1c71u,  30513,  298 }, // board_ntc_usr live
        { 0x1c02u,  31128,  304 }, // oled_ntc_usr live
        { 0x1b70u,  31939,  312 }, // sys-therm-0 live
        { 0x19d8u,  34257,  335 }, // sys-therm-3 live
        { 0x1b4cu,  32143,  314 }, // wlan_ntc_usr live
        { 0x1a09u,  33972,  332 }, // sys-therm-8 live
        { 0x3e88u, -40960, -400 }, // unpopulated open circuit (-40.0 C)
    };
    for (unsigned i = 0u; i < sizeof(kVecs) / sizeof(kVecs[0]); ++i) {
        int32_t q10 = 0, deci = 0;
        assert(scaleVadc7ThermQ10(kVecs[i].raw, q10));
        assert(q10 == kVecs[i].wantQ10);
        assert(scaleVadc7ThermDeciC(kVecs[i].raw, deci));
        assert(deci == kVecs[i].wantDeciC);
    }
    int32_t dummy = 0;
    assert(!scaleVadc7ThermQ10(0x4000u, dummy));
    assert(!scaleVadc7ThermQ10(0x8000u, dummy));
    assert(!scaleVadc7ThermDeciC(0xffffu, dummy));

    // 4. Stage 2 chassis shell selection & fallback to bat + 2.0 C
    bool usedNtc = false;
    assert(selectChassisShellTempDeciC(true, true, 298, true, 304, true, 2960, &usedNtc) == 304 && usedNtc);
    assert(selectChassisShellTempDeciC(true, true, 362, true, 339, true, 3500, &usedNtc) == 362 && usedNtc);
    // Open-circuit (-40 C) rejected -> falls back to other valid NTC or battery + 2.0 C
    assert(selectChassisShellTempDeciC(true, true, -400, true, 304, true, 2960, &usedNtc) == 304 && usedNtc);
    assert(selectChassisShellTempDeciC(true, true, -400, false, 0, true, 2960, &usedNtc) == 316 && !usedNtc);
    // Disabled via runtime hot-switch -> battery + 2.0 C
    assert(selectChassisShellTempDeciC(false, true, 362, true, 339, true, 3500, &usedNtc) == 370 && !usedNtc);
}

static void testWave3BAlorLlccEncoding() {
    // Verified byte-for-byte against OPD2515 msm_kgsl.ko gen8_start & llcc-qcom.ko alor_data + llcc_v6_reg_offset
    assert(gen8GbifScacheCntl1(kAlorLlccGpuScid) == 0x09249249u);
    assert(gen8GbifScacheCntl0(kAlorLlccGpuScid) == 0x02492500u);
    assert(llccV6Attr3Cap(kAlorLlccCpussMaxCapKb, 4u) == 0x4800u);
    assert(llccV6Attr3Cap(kAlorLlccGpuMaxCapKb, 4u) == 0x4800u);
    assert(llccV6Attr3Cap(kAlorLlccHtwMaxCapKb, 4u) == 0x0400u);
    assert(llccV6Attr3Cap(4608u, 0u) == 0u);

    // Wave 4 T4.1: Exact TRP_ATTR1 (0x41010) & per-SCID global flag sign-off for CPUSS / GPU / GPUHTW
    assert(llccV6Attr1(1u, false) == 0x00001000u); // CPUSS fixed_size=0
    assert(llccV6Attr1(1u, true)  == 0x00001100u); // GPU & GPUHTW fixed_size=1
    assert(kAlorLlccCpussSpec.scid == 1u && kAlorLlccCpussSpec.maxCapKb == 4608u);
    assert(kAlorLlccCpussSpec.resWays == 0u && kAlorLlccCpussSpec.bonusWays == 0x00ffffffu);
    assert(kAlorLlccCpussSpec.attr1 == 0x00001000u);
    assert(kAlorLlccCpussSpec.writeScidEn && !kAlorLlccCpussSpec.writeScidCacheableEn && kAlorLlccCpussSpec.staleEn);
    assert(kAlorLlccCpussSpec.mruUncapEn && kAlorLlccCpussSpec.victPrio);

    assert(kAlorLlccGpuSpec.scid == 9u && kAlorLlccGpuSpec.attr1 == 0x00001100u);
    assert(!kAlorLlccGpuSpec.writeScidEn && kAlorLlccGpuSpec.writeScidCacheableEn && !kAlorLlccGpuSpec.staleEn);

    assert(kAlorLlccHtwSpec.scid == 11u && kAlorLlccHtwSpec.maxCapKb == 256u && kAlorLlccHtwSpec.attr1 == 0x00001100u);
    assert(!kAlorLlccHtwSpec.writeScidEn && !kAlorLlccHtwSpec.writeScidCacheableEn && !kAlorLlccHtwSpec.staleEn);
}

static void testWave3BGen8BwDcvs() {
    // 1. Exact 11-level DT bus table + gpubw_mon cur_ab rounding (66.76 GB/s -> 63,700 MB/s -> q=0xda5c)
    assert(kAlorBusTableDdrCount == 11u);
    assert(kAlorBusTableDdr[6] == 10687500u && kAlorBusTableDdr[10] == 18671875u);
    // 2086 beats/us * 32 B = 66,752 MB/s decimal; (2086 * 32 * 1e6) >> 20 = 63,659 -> rounded up to 63,700
    const uint64_t beats16ms = 2086ULL * 16000ULL;
    assert(adrenoGbifBwMbps(beats16ms, 16000000ULL) == 66752u);
    assert(adrenoGbifCurAbMbps(beats16ms, 16000000ULL) == 63700u);
    const uint32_t voteW = adrenoGmuBwVoteWord(10u, 18671875u, false, true, 18671875u, 63700u);
    assert((voteW & 0x1ffu) == 0x10au); // bwIdx=10 + AB_VALID=1
    assert((voteW >> 16) == 0xda56u);   // (63700 * 65536000) / (4 * 18671875) = 55894 = 0xda56

    // 2. Disabled mode is strict pass-through (zero behavioral change)
    GpuBwDcvsState st = {};
    st.init();
    uint32_t gxCap = 0u, bwIdx = 0u, abMbps = 0u;
    gpuBwDcvsStep(st, 7u, 10u, 17u, 99u, 60000u, 25u, 57200u, false, false, false, 10u, gxCap, bwIdx, abMbps);
    assert(gxCap == 17u && bwIdx == 7u && abMbps == 0u && st.lastBwMbps == 60000u);

    // 3. Memory-bound gpu_bw_30s (busy=99%, bw=60 GB/s, !uiActive) -> after 6 ticks caps GX=10 (826 MHz), pins bwIdx=10!
    for (int t = 0; t < 6; ++t) {
        gpuBwDcvsStep(st, 7u, 10u, 17u, 99u, 60000u, 25u, 57200u, false, false, true, 10u, gxCap, bwIdx, abMbps);
    }
    assert(gxCap == 10u && bwIdx == 10u && abMbps == 57200u && st.capEntries == 1u);

    // 4. Closed-loop BW regression guard: single-tick jitter spike does NOT ratchet/abort;
    //    3 consecutive ticks >8% drop (60000 -> 54000) steps GX cap back UP!
    gpuBwDcvsStep(st, 7u, 10u, 17u, 99u, 65000u, 25u, 62000u, false, false, true, 10u, gxCap, bwIdx, abMbps);
    gpuBwDcvsStep(st, 7u, 10u, 17u, 99u, 59500u, 25u, 56700u, false, false, true, 10u, gxCap, bwIdx, abMbps);
    assert(gxCap == 10u && st.bwGuardAborts == 0u); // no ratchet, stays locked at 826 MHz!
    gpuBwDcvsStep(st, 7u, 10u, 17u, 99u, 54000u, 20u, 51500u, false, false, true, 10u, gxCap, bwIdx, abMbps);
    assert(gxCap == 10u && st.bwGuardAborts == 0u); // 1/3 ticks debounced
    gpuBwDcvsStep(st, 7u, 10u, 17u, 99u, 54000u, 20u, 51500u, false, false, true, 10u, gxCap, bwIdx, abMbps);
    assert(gxCap == 10u && st.bwGuardAborts == 0u); // 2/3 ticks debounced
    gpuBwDcvsStep(st, 7u, 10u, 17u, 99u, 54000u, 20u, 51500u, false, false, true, 10u, gxCap, bwIdx, abMbps);
    assert(gxCap == 11u && st.bwGuardAborts == 1u && bwIdx == 10u); // 3/3 ticks triggers guard!

    // 4b. Step-down re-probe recovery (BLOCK 5 fix): after 125 consecutive stable high-BW ticks (~2.0s)
    //     without dipping, gxCap steps cleanly back down toward floorOpp (11 -> 10) instead of ratcheting forever.
    for (int t = 0; t < 124; ++t) {
        gpuBwDcvsStep(st, 7u, 10u, 17u, 99u, 60000u, 25u, 57200u, false, false, true, 10u, gxCap, bwIdx, abMbps);
    }
    assert(gxCap == 11u);
    gpuBwDcvsStep(st, 7u, 10u, 17u, 99u, 60000u, 25u, 57200u, false, false, true, 10u, gxCap, bwIdx, abMbps);
    assert(gxCap == 10u && bwIdx == 10u);

    // 5. uiActive (120 Hz Metal / touch) IMMEDIATELY clears GX cap (zero UI impact)
    gpuBwDcvsStep(st, 7u, 10u, 17u, 99u, 60000u, 25u, 57200u, true, false, true, 10u, gxCap, bwIdx, abMbps);
    assert(gxCap == 17u);

    // 6. Compute-bound gpu_alu_180s (busy=99%, bw=2 GB/s) -> NEVER enters memory-bound cap
    st.init();
    for (int t = 0; t < 20; ++t) {
        gpuBwDcvsStep(st, 10u, 10u, 17u, 99u, 2000u, 1u, 1900u, false, false, true, 10u, gxCap, bwIdx, abMbps);
    }
    assert(gxCap == 17u && bwIdx == 10u && st.capEntries == 0u);
}

static void testWave4BBgCapPolicy() {
    BgCapConfig cfg = {};
    BgCapState st = {};
    st.init();

    // 1. Pure BG on Perf cluster requires enterTicks=2 consecutive ticks (24 ms)
    assert(bgCapStep(cfg, st, kQosMaskBg, true, false) == 0u && !st.active);
    assert(bgCapStep(cfg, st, kQosMaskBg, true, false) == cfg.capKhz && st.active && st.capTicks == 1u);
    assert(bgCapStep(cfg, st, kQosMaskBg, true, false) == cfg.capKhz && st.capTicks == 2u);

    // 2. Instant 0-tick release when ANY FG/IN/DF/RT/other-KERNEL work arrives (even alongside BG)
    assert(bgCapStep(cfg, st, kQosMaskBg | kQosMaskFg, true, false) == 0u && !st.active);
    // Re-enter cleanly once FG clears
    assert(bgCapStep(cfg, st, kQosMaskBg, true, false) == 0u && !st.active);
    assert(bgCapStep(cfg, st, kQosMaskBg, true, false) == cfg.capKhz && st.active);

    // 3. Instant 0-tick release on uiActive (touch / HID / 120 Hz fast-swap)
    assert(bgCapStep(cfg, st, kQosMaskBg, true, true) == 0u && !st.active);
    assert(bgCapStep(cfg, st, kQosMaskBg, true, false) == 0u && !st.active);
    assert(bgCapStep(cfg, st, kQosMaskBg, true, false) == cfg.capKhz && st.active);

    // 4. Default includeUtility=false releases immediately on UTILITY; includeUtility=true caps UT
    assert(bgCapStep(cfg, st, kQosMaskBg | kQosMaskUt, true, false) == 0u && !st.active);
    cfg.includeUtility = true;
    assert(bgCapStep(cfg, st, kQosMaskUt, true, false) == 0u && !st.active);
    assert(bgCapStep(cfg, st, kQosMaskUt, true, false) == cfg.capKhz && st.active);
    cfg.includeUtility = false;

    // 5. Idle decay clears cap cleanly after idleExitTicks=2 ticks (24 ms)
    assert(bgCapStep(cfg, st, 0u, true, false) == cfg.capKhz && st.active);
    assert(bgCapStep(cfg, st, 0u, true, false) == 0u && !st.active);

    // 6. Hot-toggle off (`freq bgcap off`) releases immediately
    assert(bgCapStep(cfg, st, kQosMaskBg, true, false) == 0u);
    assert(bgCapStep(cfg, st, kQosMaskBg, true, false) == cfg.capKhz && st.active);
    assert(bgCapStep(cfg, st, kQosMaskBg, false, false) == 0u && !st.active);
}

static void testGov12msTickTimingContracts() {
    // Independent wall-time contracts for the 12 ms governor tick (`govThreadMain` 12 ms sleep,
    // aligned with `isBase100ms` every 8 ticks = 96 ms and shell refresh every 400 ticks = 4.8 s):
    //   1. CPU governor downshift quiet hold >= 80 ms (7 x 12 ms = 84 ms, must NOT drop at 48 ms).
    //   2. Predictive thermal ceiling look-ahead window ~100 ms (8 x 12 ms = 96 ms, must NOT evict at 60 ms).
    //   3. Die overtemp hard-shutdown debounce ~100 ms (8 x 12 ms = 96 ms, must NOT latch at 60 ms).
    static constexpr uint64_t kTickMs = 12ULL;

    // 1. CPU governor quiet hold >= 80 ms at 12 ms tick
    static constexpr uint32_t kPerfKhz[8] = {
        384000, 556800, 768000, 960000, 1152000, 1324800, 1497600, 1651200
    };
    ScmiPerfLevel lvls[8] = {};
    for (uint32_t i = 0; i < 8u; ++i) { lvls[i].level = i; lvls[i].khz = kPerfKhz[i]; }
    CpuGovConfig cfg = {};
    cfg.headroomPct       = 145u;
    cfg.uiFloorIdx        = 7u;
    cfg.yieldFloorIdx     = 5u;
    cfg.topSustainedIdx   = 7u;
    cfg.maxBoostIdx       = 7u;
    cfg.allowBoost        = false;
    cfg.boostMaxTempDeciC = 860;
    CpuGovDomainState st = {};
    st.curIdx = 7u;

    // Quiet ticks 1..6 (12..72 ms < 80 ms): MUST hold current OPP
    for (uint32_t tick = 1u; tick <= 6u; ++tick) {
        const uint32_t idx = cpuGovStep(lvls, 8u, cfg, st, 20u, 450, 7u, 7u, 0u, false, false);
        assert(idx == 7u && (tick * kTickMs) < 80ULL);
    }
    // Tick 7 (84 ms >= 80 ms): MUST drop to 384 MHz (idx 0)
    assert(cpuGovStep(lvls, 8u, cfg, st, 20u, 450, 7u, 7u, 0u, false, false) == 0u);

    // 2. Predictive thermal ceiling ~100 ms look-ahead window at 12 ms tick
    ThermalDomainCap tc = {};
    tc.init(20u, 11u);
    uint64_t nowMs = 0ULL;
    for (uint32_t i = 0u; i < 8u; ++i) {
        tc.step20ms(600, (i % 8u) == 0u, nowMs);
        nowMs += kTickMs;
    }
    assert(tc.effectiveCeiling() == 20u);
    // Step +16 C (60 -> 76 C) and hold 76 C across the 96 ms (8-tick) look-ahead window:
    // 60 C MUST remain in history for ticks 1..8 (pred = 76 + 16 = 92 C -> pceil stays 11),
    // and once the 8-tick window expires on tick 9 (96 ms later), pceil MUST begin recovering (+1 -> 12).
    for (uint32_t i = 1u; i <= 8u; ++i) {
        tc.step20ms(760, false, nowMs);
        assert(tc.pceilIdx == 11u);
        nowMs += kTickMs;
    }
    tc.step20ms(760, false, nowMs);
    assert(tc.pceilIdx == 12u);

    // 3. Hard die shutdown ~100 ms debounce at 12 ms tick
    ThermalShutdownTracker sd = {};
    sd.init();
    for (uint32_t tick = 1u; tick <= 7u; ++tick) {
        assert(sd.stepDie(1200) == 0u && (tick * kTickMs) < 96ULL);
    }
    assert(sd.stepDie(1200) == 1u); // 8th consecutive 12 ms tick (96 ms) -> latched
}

int main() {
    ScmiPerfLevel opp[4] = {};
    opp[0].khz = 384000; opp[1].khz = 900000; opp[2].khz = 1200000; opp[3].khz = 3200000;
    assert(screenOffCeiling(opp,4,3,true)==2 && screenOffCeiling(opp,4,1,true)==1);
    assert(screenOffCeiling(opp,4,3,false)==3 && screenOffCeiling(opp,4,0,true)==0);
    testTsensV2();
    testScmiPerf();
    testBatteryAndFbPerf();
    testThermalProtectionAndShellGears();
    testCpuGovernorAndBoost();
    testGov12msTickTimingContracts();
    testGpuDcvs();
    testDdrBcmVoting();
    testChgSuspendGuardrails();
    testAdrenoPhase4HfiAndAbq();
    testWave1ThermalProfiles();
    testWave1CpuOnlyDdrAuto();
    testWave3AThermalNtcRoDecoders();
    testWave3BAdc5Gen3Ntc();
    testWave3BAlorLlccEncoding();
    testWave3BGen8BwDcvs();
    testWave4BBgCapPolicy();
    std::printf("  PASS: power_host_test (TSENS-v2 + SCMI 0x13 + Thermal 7A.3 + Wave1 T1.1/T1.2 + Wave3A/3B NTC/LLCC/BW-DCVS + Wave4B AMP/BgCap + CPU Gov 7B.2 + Smooth T-4.3 + GPU DCVS/ACD/ABQ + DDR BCM 7B.4 + P3 ChgSusp ASan+UBSan 100%% OK)\n");
    return 0;
}
