// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real-source Mac host unit tests (ASan+UBSan) for Opd2515StylusProto.h.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "Opd2515StylusProto.h"
#include "../tools/tablet/OPDPenBridge/PenPressure.h"

using namespace opd2515_stylus;

static void wr16(uint8_t *p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xffu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xffu);
}

static void wr16s(uint8_t *p, int16_t v) {
    wr16(p, static_cast<uint16_t>(v));
}

static void finalizeHeader(std::vector<uint8_t> &buf, uint8_t mask, uint16_t fidx,
                           uint8_t flags9 = 0, uint8_t customLen = 0) {
    const uint16_t flen = static_cast<uint16_t>(buf.size());
    buf[0] = 0x80u;
    buf[1] = 0x05u;
    buf[2] = mask;
    buf[3] = 0x02u;
    wr16(&buf[4], fidx);
    wr16(&buf[6], flen);
    buf[8] = 0x00u;
    buf[9] = flags9;
    buf[10] = 0x00u;
    buf[11] = customLen;
    uint32_t sum = 0;
    for (int i = 0; i < 12; ++i) sum += buf[i];
    wr16(&buf[12], static_cast<uint16_t>(sum & 0xffffu));
    wr16(&buf[flen - 2], fidx);
}

static void testIsqrt() {
    assert(isqrt32(0) == 0);
    assert(isqrt32(1) == 1);
    assert(isqrt32(3 * 3 + 4 * 4) == 5);
    assert(isqrt32(300 * 300 + 400 * 400) == 500);
    assert(isqrt32(32767u * 32767u + 32767u * 32767u) == 46339u);
}

static void testFrameLayoutsMatchLiveCaptures() {
    // 1. mask=0x78 (bits 3,4,5,6), custom=0 -> 14 + 320 + 320 + 160 + 32 + 2 = 848
    {
        std::vector<uint8_t> f(848, 0);
        size_t infoOff = 14 + 320 + 320 + 160;
        f[infoOff + 0x06] = 1; // tipValid
        f[infoOff + 0x07] = 1; // ringValid
        f[infoOff + 0x16] = 3; // OPPO Pencil 3
        finalizeHeader(f, 0x78, 0x0002, 0x00, 0x00);
        assert(rd16(&f[12]) == 0x0154u); // matches live Boot #179 capture!
        ParsedFrame pf{};
        assert(parseType05Frame(f.data(), f.size(), pf));
        assert(pf.hasTip && pf.tipIsIq && pf.hasRing && pf.ringIsIq);
        assert(pf.hasInfo && pf.tipValid == 1 && pf.ringValid == 1 && pf.penType == 3);
        assert(pf.uplink == nullptr);

        // Corrupt checksum / trailing frame index -> rejected
        f[12] ^= 1u;
        assert(!parseType05Frame(f.data(), f.size(), pf));
        f[12] ^= 1u;
        f[846] ^= 1u;
        assert(!parseType05Frame(f.data(), f.size(), pf));
    }

    // 2. mask=0xf0 (bits 4,5,6,7), comp_len=0, custom=0x4c -> 778
    {
        std::vector<uint8_t> f(778, 0);
        // comp block at 14 + 320 + 320 = 654, comp_len = 0
        size_t infoOff = 14 + 320 + 320 + 14;
        f[infoOff + 0x06] = 1;
        f[infoOff + 0x16] = 3;
        finalizeHeader(f, 0xf0, 0x0001, 0x00, 0x4c);
        assert(rd16(&f[12]) == 0x01d1u); // matches live Boot #179 capture!
        ParsedFrame pf{};
        assert(parseType05Frame(f.data(), f.size(), pf));
        assert(pf.hasInfo && pf.tipValid == 1 && pf.penType == 3);
    }

    // 3. mask=0xf0, comp_len=456, custom=0x4c -> 1234
    {
        std::vector<uint8_t> f(1234, 0);
        wr16(&f[14 + 320 + 320 + 12], 456);
        size_t infoOff = 14 + 320 + 320 + 14 + 456;
        f[infoOff + 0x06] = 1;
        f[infoOff + 0x02] = 1; // side key
        finalizeHeader(f, 0xf0, 0x0007, 0x00, 0x4c);
        assert(rd16(&f[12]) == 0x02a0u); // matches live Boot #179 capture!
        ParsedFrame pf{};
        assert(parseType05Frame(f.data(), f.size(), pf));
        assert(pf.hasInfo && pf.sideKeys == 1 && pf.compLen == 456);
    }

    // 4. Optional uplink block (flags9 bit 4)
    {
        std::vector<uint8_t> f(848 + 1 + 27, 0);
        size_t ulOff = 14 + 320 + 320 + 160 + 32;
        f[ulOff] = 27;
        f[ulOff + 1] = 0x05;
        f[ulOff + 2] = 0x0f;
        finalizeHeader(f, 0x78, 0x0010, 0x10, 0x00);
        ParsedFrame pf{};
        assert(parseType05Frame(f.data(), f.size(), pf));
        assert(pf.uplink != nullptr && pf.uplinkLen == 27 && pf.uplink[0] == 0x05);
    }
}

static void testCentroidTiltAndFilter() {
    std::vector<uint8_t> f(848, 0);
    // Add +12/-10 DC IQ offset to all channels to verify baseline rejection
    for (uint32_t i = 0; i < 80; ++i) {
        wr16s(&f[14 + i * 4], 12);
        wr16s(&f[14 + i * 4 + 2], -10);
        wr16s(&f[14 + 320 + i * 4], 8);
        wr16s(&f[14 + 320 + i * 4 + 2], -6);
    }
    // Tip peak centered halfway between TX 15 and 16, RX 23 and 24 (exact center of 32x48)
    wr16s(&f[14 + 14 * 4], 100);
    wr16s(&f[14 + 15 * 4], 300); wr16s(&f[14 + 15 * 4 + 2], 400); // amp ~500
    wr16s(&f[14 + 16 * 4], 300); wr16s(&f[14 + 16 * 4 + 2], 400);
    wr16s(&f[14 + 17 * 4], 100);

    wr16s(&f[14 + (32 + 23) * 4], 400);
    wr16s(&f[14 + (32 + 24) * 4], 400);

    // Ring peak shifted +1 TX, -1 RX -> tiltX ~ +30, tiltY ~ -30
    wr16s(&f[14 + 320 + 16 * 4], 250);
    wr16s(&f[14 + 320 + 17 * 4], 250);
    wr16s(&f[14 + 320 + (32 + 22) * 4], 250);
    wr16s(&f[14 + 320 + (32 + 23) * 4], 250);

    size_t infoOff = 14 + 320 + 320 + 160;
    f[infoOff + 0x06] = 1;
    f[infoOff + 0x07] = 1;
    f[infoOff + 0x16] = 3;
    finalizeHeader(f, 0x78, 0x0042);

    ParsedFrame pf{};
    assert(parseType05Frame(f.data(), f.size(), pf));
    int32_t scratch[48] = {};
    StylusSample s{};
    decodeStylusSample(pf, 4000, scratch, s);
    assert(s.valid && s.inRange && s.tipDown);
    assert(s.pressure == 4000);
    assert(s.x > 13000 && s.x < 13900); // ~13439
    assert(s.y > 19800 && s.y < 20500); // ~20159
    assert(s.tiltX >= 25 && s.tiltX <= 35);
    assert(s.tiltY <= -25 && s.tiltY >= -35);

    // Encode HID report (10 bytes, Report ID 8)
    uint8_t rep[kStylusReportLen] = {};
    encodeStylusReport(s, rep);
    assert(rep[0] == kStylusReportId);
    assert((rep[1] & (kFlagInRange | kFlagTipSwitch)) == (kFlagInRange | kFlagTipSwitch));
    assert(rd16(rep + 2) == s.x && rd16(rep + 4) == s.y && rd16(rep + 6) == 4000);
    assert(static_cast<int8_t>(rep[8]) == s.tiltX && static_cast<int8_t>(rep[9]) == s.tiltY);

    // Filter + 3-frame lift hysteresis
    StylusFilter flt{};
    StylusSample out{};
    assert(filterStylusSample(flt, s, out) && out.inRange && out.x == s.x);
    StylusSample empty{};
    assert(!filterStylusSample(flt, empty, out)); // miss 1
    assert(!filterStylusSample(flt, empty, out)); // miss 2
    assert(filterStylusSample(flt, empty, out) && !out.inRange && !out.tipDown && out.x == s.x && out.y == s.y); // miss 3 -> lift keeps last (x,y)
    assert(!filterStylusSample(flt, empty, out)); // stays idle

    // Hover (pressure=0 -> inRange=1, tipDown=0)
    decodeStylusSample(pf, 0, scratch, s);
    assert(s.valid && s.inRange && !s.tipDown);

    // Descriptor compiles cleanly
    static const uint8_t desc[] = { OPD2515_STYLUS_HID_DESCRIPTOR };
    assert(sizeof(desc) > 60 && desc[0] == 0x05 && desc[1] == 0x0d && desc[3] == 0x02);
}

static void testBlePressureScaling() {
    // Issue #20: actual Pro samples above 4095 must retain distinct pressure values.
    assert(opdPenScalePressure(0, true) == 0);
    assert(opdPenScalePressure(1696, true) == 1696);
    assert(opdPenScalePressure(4347, true) < opdPenScalePressure(7063, true));
    assert(opdPenScalePressure(7063, true) < opdPenScalePressure(9353, true));
    assert(opdPenScalePressure(9353, true) == 9353);
    assert(opdPenScalePressure(16383, true) == 16383);
    assert(opdPenScalePressure(65535, true) == 16383);

    // Preserve the existing Pencil 3 / unknown-model range and clamp.
    assert(opdPenScalePressure(0, false) == 0);
    assert(opdPenScalePressure(1, false) == 4);
    assert(opdPenScalePressure(1696, false) == 6784);
    assert(opdPenScalePressure(4095, false) == 16380);
    assert(opdPenScalePressure(4096, false) == 16383);
    assert(opdPenScalePressure(65535, false) == 16383);
}

int main() {
    testBlePressureScaling();
    testIsqrt();
    testFrameLayoutsMatchLiveCaptures();
    testCentroidTiltAndFilter();
    std::printf("  PASS: stylus_host_test (GT9966 type=0x05 848/778/1234B live vectors + IQ centroid + tilt + filter + HID ID 8 ASan+UBSan 100%% OK)\n");
    return 0;
}
