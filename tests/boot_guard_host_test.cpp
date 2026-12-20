// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C Mac host ASan+UBSan unit test for shared production Opd2515BootGuardProto.h.

#include <cassert>
#include <cstdio>

#include "../board/opd2515/package/Opd2515BootGuardProto.h"

using namespace opd2515_bootguard;

namespace {

void testPackClassifyAndForeignGuard() {
    assert(bgClassify(0u) == kBgCellEmpty);
    assert(bgClassify(0x12345678u) == kBgCellForeign);
    assert(bgClassify(0xffffffffu) == kBgCellForeign);

    BgRecord r = { kBgSlotNext, true, false, 1u };
    const uint32_t raw = bgPack(r);
    assert(bgClassify(raw) == kBgCellValid);

    BgRecord out = {};
    assert(bgUnpack(raw, &out));
    assert(out.slot == kBgSlotNext);
    assert(out.pending);
    assert(!out.fallbackTripped);
    assert(out.failCount == 1u);

    // Corrupting any single bit in any byte must fail checksum and classify as Foreign!
    for (unsigned bit = 0u; bit < 32u; ++bit) {
        assert(bgClassify(raw ^ (1u << bit)) == kBgCellForeign);
    }

    // Foreign cell must NEVER be overwritten by boot decision, launch, or confirm.
    const uint32_t foreign = 0xdeadbeefu;
    BgBootDecision bd = bgEvaluateOnBoot(foreign, false, 2u);
    assert(bd.foreignBlocked && !bd.shouldWrite && !bd.useFallback);
    uint32_t tmp = 0u;
    assert(!bgComputeOnLaunch(foreign, false, false, 0u, &tmp));
    assert(!bgComputeOnLaunch(foreign, true, false, 0u, &tmp));
    assert(!bgComputeConfirmHealthy(foreign, &tmp));
}

void testMultiBootCrashLoopAndFallback() {
    // Initial empty SDAM cell, default = macos-next, fallback = macos-stable, max_failures = 2.
    uint32_t cell = 0u;

    // Boot #1: UniXNU evaluates empty cell -> tries macos-next, arms pending=1 fails=0.
    BgBootDecision d1 = bgEvaluateOnBoot(cell, false, 2u);
    assert(!d1.useFallback && !d1.trippedNow && !d1.shouldWrite && d1.failCount == 0u);
    assert(bgComputeOnLaunch(cell, false, d1.useFallback, d1.failCount, &cell));
    BgRecord r1 = {};
    assert(bgUnpack(cell, &r1) && r1.slot == kBgSlotNext && r1.pending && !r1.fallbackTripped && r1.failCount == 0u);

    // Boot #1 crashes before WindowServer! cell still has pending=1, failCount=0.
    // Boot #2: UniXNU sees pending=1 -> increments failCount to 1 (< 2), retries macos-next.
    BgBootDecision d2 = bgEvaluateOnBoot(cell, false, 2u);
    assert(!d2.useFallback && !d2.trippedNow && !d2.shouldWrite && d2.failCount == 1u);
    assert(bgComputeOnLaunch(cell, false, d2.useFallback, d2.failCount, &cell));
    BgRecord r2 = {};
    assert(bgUnpack(cell, &r2) && r2.slot == kBgSlotNext && r2.pending && !r2.fallbackTripped && r2.failCount == 1u);

    // Boot #2 ALSO crashes before WindowServer!
    // Boot #3: UniXNU sees pending=1, failCount=1 -> newFails=2 >= max_failures(2) -> TRIPS FALLBACK!
    BgBootDecision d3 = bgEvaluateOnBoot(cell, false, 2u);
    assert(d3.useFallback && d3.trippedNow && d3.shouldWrite && d3.failCount == 2u);
    cell = d3.newRaw;
    BgRecord r3 = {};
    assert(bgUnpack(cell, &r3) && r3.slot == kBgSlotStable && !r3.pending && r3.fallbackTripped && r3.failCount == 2u);

    // Boot #3 launches stable -> pending stays 0, tripped stays 1.
    assert(bgComputeOnLaunch(cell, true, d3.useFallback, d3.failCount, &cell));
    assert(bgUnpack(cell, &r3) && r3.slot == kBgSlotStable && !r3.pending && r3.fallbackTripped && r3.failCount == 2u);

    // Boot #4: unattended reboot still stays on stable fallback!
    BgBootDecision d4 = bgEvaluateOnBoot(cell, false, 2u);
    assert(d4.useFallback && !d4.trippedNow && d4.failCount == 2u);

    // User manually picks macos-next in menu after fixing it -> resets fails=0, arms pending=1.
    assert(bgComputeOnLaunch(cell, false, d4.useFallback, d4.failCount, &cell));
    BgRecord r4 = {};
    assert(bgUnpack(cell, &r4) && r4.slot == kBgSlotNext && r4.pending && !r4.fallbackTripped && r4.failCount == 0u);

    // macos-next boots cleanly and WindowServer confirms healthy!
    uint32_t healthy = 0u;
    assert(bgComputeConfirmHealthy(cell, &healthy));
    cell = healthy;
    BgRecord rh = {};
    assert(bgUnpack(cell, &rh) && rh.slot == kBgSlotNext && !rh.pending && !rh.fallbackTripped && rh.failCount == 0u);

    // Confirming again is a no-op (avoids redundant SPMI writes).
    assert(!bgComputeConfirmHealthy(cell, &healthy));

    // Subsequent normal boot stays on macos-next with 0 failures.
    BgBootDecision d5 = bgEvaluateOnBoot(cell, false, 2u);
    assert(!d5.useFallback && !d5.trippedNow && d5.failCount == 0u);
}

void testWatchdogStateMachine() {
    // Timeout clamping
    assert(bgClampTimeout(0u) == 0u);
    assert(bgClampTimeout(5u) == kBgMinTimeoutS);
    assert(bgClampTimeout(120u) == 120u);
    assert(bgClampTimeout(9999u) == kBgMaxTimeoutS);

    // Unarmed (empty cell) -> never reboots even past timeout, confirms passive Done after 3 WS ticks.
    BgWatchdogState passive = {};
    bgWatchdogInit(passive, 0u, 120u);
    assert(!passive.armed);
    assert(bgWatchdogStep(passive, false, 500u) == kBgWdogContinue);
    assert(bgWatchdogStep(passive, true, 502u) == kBgWdogContinue);
    assert(bgWatchdogStep(passive, true, 504u) == kBgWdogContinue);
    assert(bgWatchdogStep(passive, true, 506u) == kBgWdogDone);

    // Armed (next pending=1) -> flapping WS must NOT falsely confirm; timeout triggers reboot.
    const uint32_t armedCell = bgPack({ kBgSlotNext, true, false, 0u });
    BgWatchdogState wd = {};
    bgWatchdogInit(wd, armedCell, 60u);
    assert(wd.armed && wd.timeoutSec == 60u);
    assert(bgWatchdogStep(wd, true, 10u) == kBgWdogContinue);
    assert(bgWatchdogStep(wd, true, 12u) == kBgWdogContinue);
    // WindowServer crashes on tick 3 -> counter resets to 0!
    assert(bgWatchdogStep(wd, false, 14u) == kBgWdogContinue);
    assert(wd.wsStableCnt == 0u && !wd.confirmed);
    assert(bgWatchdogStep(wd, false, 59u) == kBgWdogContinue);
    assert(bgWatchdogStep(wd, false, 60u) == kBgWdogReboot);

    // Armed + stable WS for 3 ticks -> returns kBgWdogConfirm!
    BgWatchdogState wdOk = {};
    bgWatchdogInit(wdOk, armedCell, 120u);
    assert(bgWatchdogStep(wdOk, true, 20u) == kBgWdogContinue);
    assert(bgWatchdogStep(wdOk, true, 22u) == kBgWdogContinue);
    assert(bgWatchdogStep(wdOk, true, 24u) == kBgWdogConfirm);
    assert(wdOk.confirmed);
    assert(bgWatchdogStep(wdOk, false, 200u) == kBgWdogDone);

    // Armed with timeout=0 (reboot disabled) -> never triggers reboot even at 999s, still confirms when WS lives.
    BgWatchdogState wdNoReboot = {};
    bgWatchdogInit(wdNoReboot, armedCell, 0u);
    assert(wdNoReboot.armed && wdNoReboot.timeoutSec == 0u);
    assert(bgWatchdogStep(wdNoReboot, false, 999u) == kBgWdogContinue);
    assert(bgWatchdogStep(wdNoReboot, true, 1001u) == kBgWdogContinue);
    assert(bgWatchdogStep(wdNoReboot, true, 1003u) == kBgWdogContinue);
    assert(bgWatchdogStep(wdNoReboot, true, 1005u) == kBgWdogConfirm);
}

} // namespace

int main() {
    testPackClassifyAndForeignGuard();
    testMultiBootCrashLoopAndFallback();
    testWatchdogStateMachine();
    std::printf("PASS: boot_guard_host_test (3/3 suites: cell-guard, crash-loop fallback, WS watchdog + ASan/UBSan)\n");
    return 0;
}
