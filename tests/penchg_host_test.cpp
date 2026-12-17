// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C host unit test for Opd2515PenChgProto.h (MT5806 magnetic wireless pen charger).
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "../board/opd2515/package/Opd2515PenChgProto.h"

using namespace opd2515_penchg;

static void testLiveOppoPencil3Mac(void) {
    // Live stock Android capture from OPD2515 with OPPO Pencil 3:
    //   [mt5806]:pen_match_step=0 [0x48,0xc1,0x24,0x14,0x04,0xbd]
    //   [mt5806]:pen_match_step=0 [0x48,0xb6,0x63,0x76,0x01,0xea]
    //   [mt5806]:pen_match_step=0 [0x48,0xb7,0x50,0xe8,0x9c,0xdb]
    //   -> pencil_addr=c08706196e35, pencil_id=4
    const uint8_t pC1[9] = {0x48, 0xc1, 0x24, 0x14, 0x04, 0xbd, 0, 0, 0};
    const uint8_t pB6[9] = {0x48, 0xb6, 0x63, 0x76, 0x01, 0xea, 0, 0, 0};
    const uint8_t pB7[9] = {0x48, 0xb7, 0x50, 0xe8, 0x9c, 0xdb, 0, 0, 0};

    PenChgState st{};
    st.enabled = true;
    smOnInitDone(st);
    smOnAttach(st, 1000ULL);
    assert(st.attached && !st.present && st.chargeAllow);

    assert(smOnRxPacket(st, pC1) == kPktMacCheck);
    assert(smOnRxPacket(st, pB6) == kPktMacHalf);
    assert(smOnRxPacket(st, pB7) == kPktMacReady);
    assert(st.present);
    assert(st.penId == 4u);
    assert(st.bleMac == 0xc08706196e35ULL);
    assert(!st.macTimerActive);
    assert(st.macOkCount == 1u);

    char buf[18];
    formatBleMac(st.bleMac, buf);
    assert(strcmp(buf, "c0:87:06:19:6e:35") == 0);
    assert(strcmp(penIdName(st.penId), "OPPO Pencil 3") == 0);

    // Order-independent (b7 before b6)
    PenChgState st2{};
    st2.enabled = true;
    smOnInitDone(st2);
    smOnAttach(st2, 2000ULL);
    assert(smOnRxPacket(st2, pC1) == kPktMacCheck);
    assert(smOnRxPacket(st2, pB7) == kPktMacHalf);
    assert(smOnRxPacket(st2, pB6) == kPktMacReady);
    assert(st2.bleMac == 0xc08706196e35ULL);
}

static void testInvalidMac(void) {
    const uint8_t pC1Bad[9] = {0x48, 0xc1, 0x24, 0x15, 0x04, 0, 0, 0, 0}; // chkB6 wrong
    const uint8_t pB6[9]    = {0x48, 0xb6, 0x63, 0x76, 0x01, 0, 0, 0, 0};
    const uint8_t pB7[9]    = {0x48, 0xb7, 0x50, 0xe8, 0x9c, 0, 0, 0, 0};

    PenChgState st{};
    st.enabled = true;
    smOnInitDone(st);
    smOnAttach(st, 100ULL);
    assert(smOnRxPacket(st, pC1Bad) == kPktMacCheck);
    assert(smOnRxPacket(st, pB6) == kPktMacHalf);
    assert(smOnRxPacket(st, pB7) == kPktMacInvalid);
    assert(!st.present);
    assert(!st.chargeAllow);
    assert(st.stopReason == kStopMacInvalid);
    assert(st.macBadCount == 1u);
    assert(computeGpioOut(st).offState == 1u);

    // Zero MAC rejected even with matching 0 XOR
    const uint8_t pC1Zero[9] = {0x48, 0xc1, 0x00, 0x00, 0x04, 0, 0, 0, 0};
    const uint8_t pB6Zero[9] = {0x48, 0xb6, 0x00, 0x00, 0x00, 0, 0, 0, 0};
    const uint8_t pB7Zero[9] = {0x48, 0xb7, 0x00, 0x00, 0x00, 0, 0, 0, 0};
    PenChgState stZ{};
    stZ.enabled = true;
    smOnInitDone(stZ);
    smOnAttach(stZ, 100ULL);
    smOnRxPacket(stZ, pC1Zero);
    smOnRxPacket(stZ, pB6Zero);
    assert(smOnRxPacket(stZ, pB7Zero) == kPktMacInvalid);
}

static void testQMtpCrc(void) {
    // Stock OPD2515: q=388 (0x0184), f=1136 (0x0470), q_var=0, f_var=2, crc=53579 (0xd14b)
    uint8_t raw[10] = {0x84, 0x01, 0x70, 0x04, 0x00, 0x00, 0x02, 0x00, 0x4b, 0xd1};
    QMtpCali q{};
    parseQMtpCali(raw, q);
    assert(q.qCnt == 388u);
    assert(q.fWidth == 1136u);
    assert(q.qVar == 0u);
    assert(q.fVar == 2u);
    assert(q.crc == 53579u);
    assert(q.crcOk);

    raw[0] ^= 0x01u;
    parseQMtpCali(raw, q);
    assert(!q.crcOk);
}

static void testChargeFullAndRecharge(void) {
    PenChgState st{};
    st.enabled = true;
    smOnInitDone(st);
    smOnAttach(st, 1000ULL);
    smOnSsp(st);
    const uint8_t pC1[9] = {0x48, 0xc1, 0x24, 0x14, 0x04, 0, 0, 0, 0};
    const uint8_t pB6[9] = {0x48, 0xb6, 0x63, 0x76, 0x01, 0, 0, 0, 0};
    const uint8_t pB7[9] = {0x48, 0xb7, 0x50, 0xe8, 0x9c, 0, 0, 0, 0};
    smOnRxPacket(st, pC1);
    smOnRxPacket(st, pB6);
    smOnRxPacket(st, pB7);
    assert(computeGpioOut(st).offState == 0u);

    const uint8_t pFull[9] = {0x28, 0x17, 100u, 0, 0, 0, 0, 0, 0};
    assert(smOnRxPacket(st, pFull) == kPktChargeFull);
    assert(!st.chargeAllow && st.stopReason == kStopSocFull);
    assert(computeGpioOut(st).offState == 1u);

    assert(!smSetRxSoc(st, 81u, 50000ULL));
    assert(!st.chargeAllow);
    assert(smSetRxSoc(st, 80u, 60000ULL));
    assert(st.chargeAllow && st.stopReason == kStopNone && st.chargeTimerActive);
    assert(computeGpioOut(st).offState == 0u);

    // Non-100 charge stop does NOT auto-recharge
    const uint8_t pStop[9] = {0x28, 0x17, 50u, 0, 0, 0, 0, 0, 0};
    assert(smOnRxPacket(st, pStop) == kPktChargeStop);
    assert(st.stopReason == kStopRxRequest);
    assert(!smSetRxSoc(st, 50u, 70000ULL));
    assert(!st.chargeAllow);
}

static void testEptAndTimers(void) {
    // Non-fatal EPT (e.g. normal remove d[1]=0x01 from live capture)
    PenChgState st{};
    st.enabled = true;
    smOnInitDone(st);
    smOnAttach(st, 0ULL);
    const uint8_t eptNormal[4] = {0x00, 0x01, 0x00, 0x00};
    assert(smOnEpt(st, eptNormal) == 0u);
    assert(st.chargeAllow);
    assert(!smOnRemove(st));

    // Fatal EPT (FOD = d[1] & 0x20)
    smOnAttach(st, 100ULL);
    const uint8_t eptFod[4] = {0x00, 0x20, 0x00, 0x00};
    assert(smOnEpt(st, eptFod) == kEptFod);
    assert(!st.chargeAllow && st.stopReason == kStopEptFault);
    assert(computeGpioOut(st).offState == 1u);
    assert(computeGpioOut(st).scanMode == 1u); // forced fast scan on fatal EPT
    assert(smOnRemove(st)); // MUST request power-cycle
    assert(st.chargeAllow && st.stopReason == kStopNone && !st.needPowerCycleOnRem);

    // 5s MAC timeout
    PenChgState stT{};
    stT.enabled = true;
    smOnInitDone(stT);
    smOnAttach(stT, 1000ULL);
    smOnSsp(stT);
    assert(!smTick(stT, 5999ULL));
    assert(smTick(stT, 6000ULL));
    assert(stT.stopReason == kStopMacTimeout && !stT.chargeAllow);

    // 120-min charge timeout
    PenChgState stM{};
    stM.enabled = true;
    smOnInitDone(stM);
    smOnAttach(stM, 0ULL);
    smOnSsp(stM);
    stM.present = true;
    stM.macTimerActive = false;
    assert(!smTick(stM, kMaxChargeMs - 1ULL));
    assert(smTick(stM, kMaxChargeMs));
    assert(stM.stopReason == kStopTimeExpired && !stM.chargeAllow);

    // Disabled / user override / screen off
    PenChgState stG{};
    assert(computeGpioOut(stG).swEn == 0u && computeGpioOut(stG).offState == 1u);
    stG.enabled = true;
    smOnInitDone(stG);
    stG.screenOn = false;
    assert(computeGpioOut(stG).scanMode == 0u && computeGpioOut(stG).offState == 0u);
    stG.userTxDisable = true;
    assert(computeGpioOut(stG).offState == 1u);
}

int main(void) {
    testLiveOppoPencil3Mac();
    testInvalidMac();
    testQMtpCrc();
    testChargeFullAndRecharge();
    testEptAndTimers();
    printf("penchg_host_test: ALL PASS\n");
    return 0;
}
