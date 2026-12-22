// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C Mac-host ASan+UBSan unit test suite for Opd2515OrientProto.h
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <vector>

#include "Opd2515OrientProto.h"

using namespace opd2515_orient;

static int gFails = 0;

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
        gFails++; \
    } \
} while (0)

static void testSmmuGuard() {
    const uint32_t forbidden[] = { 0, 3, 7, 8, 78, 79, 80, 127 };
    for (uint32_t b : forbidden) {
        CHECK(isForbiddenSmmuBank(b), "forbidden CB must be blocked");
    }
    for (uint32_t b = 9; b <= 77; ++b) {
        CHECK(!isForbiddenSmmuBank(b), "CB9..77 must be allowed");
    }
    CHECK(!isValidFastRpcSmrStart(0, 128), "SMR 0 blocked");
    CHECK(!isValidFastRpcSmrStart(13, 128), "SMR 13 blocked");
    CHECK(isValidFastRpcSmrStart(14, 128), "SMR 14 allowed");
    CHECK(!isValidFastRpcSmrStart(127, 128), "SMR 127 out of pair bounds");
}

static void testPathMappingAndArchive() {
    char vpath[128];
    bool isDir = false;

    CHECK(!mapDspPathToVirtual(nullptr, "/mnt/vendor/persist/../etc/passwd", vpath, sizeof(vpath), &isDir),
          "traversal must be rejected");
    CHECK(mapDspPathToVirtual(nullptr, "/vendor/etc/sensors/sns_reg_config", vpath, sizeof(vpath), &isDir),
          "sns_reg_config maps");
    CHECK(!isDir && std::strcmp(vpath, "sensors/sns_reg.conf") == 0, "sns_reg.conf exact");

    CHECK(mapDspPathToVirtual(nullptr, "/mnt/vendor/persist/sensors/registry/registry/icm456xx_0_platform.config",
                              vpath, sizeof(vpath), &isDir), "registry file maps");
    CHECK(!isDir && std::strcmp(vpath, "sensors/registry/icm456xx_0_platform.config") == 0, "registry path exact");

    CHECK(mapDspPathToVirtual(nullptr, "/mnt/vendor/persist/sensors/registry/sns_reg_version",
                              vpath, sizeof(vpath), &isDir), "regroot file maps");
    CHECK(!isDir && std::strcmp(vpath, "sensors/regroot/sns_reg_version") == 0, "regroot path exact");

    CHECK(mapDspPathToVirtual(nullptr, "/sys/devices/soc0/soc_id", vpath, sizeof(vpath), &isDir), "soc_id maps");
    CHECK(!isDir && std::strcmp(vpath, "socinfo/soc_id") == 0, "socinfo path exact");

    CHECK(mapDspPathToVirtual(nullptr, "/mnt/vendor/persist/sensors/registry/registry/", vpath, sizeof(vpath), &isDir),
          "registry dir maps");
    CHECK(isDir, "registry dir marked isDir");

    // If local packed archive exists, verify live binary lookup against real OPD2515 archive
    std::ifstream ifs("inputs/sensors-registry/sensors_registry.bin", std::ios::binary);
    if (ifs.good()) {
        std::vector<uint8_t> blob((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        const uint8_t *data = nullptr;
        uint32_t sz = 0;
        CHECK(lookupSensorRegFile(blob.data(), blob.size(), "sensors/sns_reg.conf", &data, &sz) && sz > 100,
              "archive contains sns_reg.conf");
        CHECK(lookupSensorRegFile(blob.data(), blob.size(), "sensors/regroot/sns_reg_version", &data, &sz) && sz == 9,
              "archive contains sns_reg_version");
        CHECK(lookupSensorRegFile(blob.data(), blob.size(), "sensors/registry/icm456xx_0_platform.orient", &data, &sz) && sz > 50,
              "archive contains icm456xx_0_platform.orient");
        CHECK(lookupSensorRegFile(blob.data(), blob.size(), "sensors/registry/sns_device_orient_platform.config", &data, &sz) && sz > 50,
              "archive contains sns_device_orient_platform.config");
        CHECK(lookupSensorRegFile(blob.data(), blob.size(), "socinfo/soc_id", &data, &sz) && sz == 4 &&
              std::memcmp(data, "727\n", 4) == 0, "archive contains soc_id=727");
        CHECK(!lookupSensorRegFile(blob.data(), blob.size(), "sensors/registry/does_not_exist", &data, &sz),
              "missing file returns false");
    }
}

static void testFastRpcEncDec() {
    uint32_t a = 0x12345678u;
    const char *s = "apps_std";
    const void *ptrs[3] = { &a, nullptr, s };
    uint32_t sizes[3]   = { 4u, 0u, 9u };
    uint8_t buf[128];
    uint32_t encLen = frpcEnc(buf, sizeof(buf), ptrs, sizes, 3u);
    CHECK(encLen > 20u, "frpcEnc non-zero");

    const uint8_t *outP[8] = {};
    uint32_t outS[8] = {};
    uint32_t got = frpcDec(buf, encLen, 3u, outP, outS);
    CHECK(got == 3u, "frpcDec got 3 buffers");
    CHECK(outS[0] == 4u && rdLe32(outP[0]) == 0x12345678u, "buf0 round-trip");
    CHECK(outS[1] == 0u, "buf1 zero-len round-trip");
    CHECK(outS[2] == 9u && std::strcmp(reinterpret_cast<const char *>(outP[2]), "apps_std") == 0, "buf2 round-trip");
}

static void testQrtrAndServloc() {
    uint8_t rtx[52];
    CHECK(buildQrtrResumeTx(5u, 0x1au, 0x42d1u, rtx) == 52u, "RESUME_TX 52B");
    QrtrHdr h = {};
    CHECK(decodeQrtrHdr(rtx, sizeof(rtx), h), "decode RESUME_TX hdr");
    CHECK(h.type == kQrtrTypeResume && h.srcNode == 1u && h.srcPort == 0x42d1u &&
          h.dstNode == 5u && h.dstPort == 0x1au && h.size == 20u, "RESUME_TX fields");
    CHECK(rdLe32(rtx + 32) == kQrtrTypeResume && rdLe32(rtx + 36) == 1u && rdLe32(rtx + 40) == 0x42d1u,
          "RESUME_TX ctrl matches stock OPD2515");

    uint8_t resp[256];
    uint32_t n = buildServlocDomainListResp(0x1234u, 0u, resp, sizeof(resp));
    CHECK(n > 60u, "SERVLOC resp built");
    CHECK(resp[0] == kQmiFlagResp && rdLe16(resp + 1) == 0x1234u && rdLe16(resp + 3) == kServlocGetDomainList,
          "SERVLOC QMI header");
    bool foundSensorPd = false;
    for (uint32_t i = 0; i + 18u <= n; ++i) {
        if (std::memcmp(resp + i, "msm/adsp/sensor_pd", 18) == 0) {
            foundSensorPd = true;
            break;
        }
    }
    CHECK(foundSensorPd, "SERVLOC lists msm/adsp/sensor_pd");
}

static void testSnsQmiAndProtobuf() {
    // IEEE-754 integer helpers
    CHECK(floatBitsFromUint(10u) == 0x41200000u, "10.0f bits");
    CHECK(floatBitsFromUint(5u)  == 0x40a00000u, "5.0f bits");
    CHECK(floatBitsToMilli(0x411ce80au) >= 9800 && floatBitsToMilli(0x411ce80au) <= 9810, "9.80665f -> ~9807");
    CHECK(floatBitsToMilli(0xc11ce80au) <= -9800 && floatBitsToMilli(0xc11ce80au) >= -9810, "-9.80665f -> ~-9807");
    CHECK(floatBitsToMilli(0x3f800000u) == 1000, "1.0f -> 1000");
    CHECK(floatBitsToMilli(0x40800000u) == 4000, "4.0f -> 4000");
    CHECK(floatBitsToMilli(0x7fc00000u) == 0, "NaN safe -> 0");

    // Request builders
    uint8_t qmi[200];
    uint32_t n1 = buildSnsSuidQuery(7u, "accel", qmi, sizeof(qmi));
    CHECK(n1 > 40u && qmi[0] == kQmiFlagReq && rdLe16(qmi + 3) == kSnsMsgControl, "SUID query valid");
    uint32_t n2 = buildSnsStreamReq(8u, 0x1122334455667788ULL, 0x99aabbccddeeff00ULL, 10u, qmi, sizeof(qmi));
    CHECK(n2 > 40u && rdLe16(qmi + 1) == 8u, "Stream req valid");
    uint32_t n3 = buildSnsOnChangeReq(9u, 1u, 2u, qmi, sizeof(qmi));
    CHECK(n3 > 35u, "OnChange req valid");
    uint32_t n4 = buildSnsDisableReq(10u, 1u, 2u, qmi, sizeof(qmi));
    CHECK(n4 > 35u, "Disable req valid");

    // Synthetic QMI IND (0x0022 LARGE) carrying a packed measurement (ax=0.35, ay=0.02, az=9.84)
    uint8_t measPay[32];
    uint32_t mp = 0;
    measPay[mp++] = 0x0au; measPay[mp++] = 12u; // f1 packed 3 floats
    wrLe32(measPay + mp, 0x3eb33333u); mp += 4; // 0.35f
    wrLe32(measPay + mp, 0x3ca3d70au); mp += 4; // 0.02f
    wrLe32(measPay + mp, 0x411d70a4u); mp += 4; // 9.84f
    measPay[mp++] = 0x10u; measPay[mp++] = 3u;  // f2 accuracy=3

    uint8_t evBuf[64];
    uint32_t ep = 0;
    evBuf[ep++] = 0x0du; wrLe32(evBuf + ep, kSnsEventMeasurement); ep += 4;
    evBuf[ep++] = 0x11u; wrLe64(evBuf + ep, 123456789ULL); ep += 8;
    evBuf[ep++] = 0x1au; evBuf[ep++] = (uint8_t)mp;
    memcpy(evBuf + ep, measPay, mp); ep += mp;

    uint8_t pb[128];
    uint32_t pp = 0;
    pb[pp++] = 0x0au; pb[pp++] = 18u;
    pb[pp++] = 0x09u; wrLe64(pb + pp, 0xdeadbeef12345678ULL); pp += 8;
    pb[pp++] = 0x11u; wrLe64(pb + pp, 0xcafebabe87654321ULL); pp += 8;
    pb[pp++] = 0x12u; pb[pp++] = (uint8_t)ep;
    memcpy(pb + pp, evBuf, ep); pp += ep;

    uint8_t ind[200];
    uint32_t ip = 0;
    ind[ip++] = kQmiFlagInd;
    wrLe16(ind + ip, 42u); ip += 2;
    wrLe16(ind + ip, kSnsMsgIndLarge); ip += 2;
    wrLe16(ind + ip, (uint16_t)(11u + 5u + pp)); ip += 2;
    // TLV 0x01 client_id
    ind[ip++] = 0x01u; wrLe16(ind + ip, 8u); ip += 2; wrLe64(ind + ip, 1ULL); ip += 8;
    // TLV 0x02 pb
    ind[ip++] = 0x02u; wrLe16(ind + ip, (uint16_t)(2u + pp)); ip += 2;
    wrLe16(ind + ip, (uint16_t)pp); ip += 2;
    memcpy(ind + ip, pb, pp); ip += pp;

    uint64_t lo = 0, hi = 0;
    SnsIndEvent evs[4];
    uint32_t nEv = parseSnsQmiIndication(ind, ip, &lo, &hi, evs, 4u);
    CHECK(nEv == 1u, "parsed 1 measurement event");
    CHECK(lo == 0xdeadbeef12345678ULL && hi == 0xcafebabe87654321ULL, "SUID matched");
    CHECK(evs[0].isMeas && evs[0].meas.count == 3u && evs[0].meas.accuracy == 3u, "3 floats + acc=3");
    CHECK(evs[0].meas.milli[0] >= 340 && evs[0].meas.milli[0] <= 360, "ax ~ 0.35");
    CHECK(evs[0].meas.milli[1] >= 15 && evs[0].meas.milli[1] <= 25, "ay ~ 0.02");
    CHECK(evs[0].meas.milli[2] >= 9830 && evs[0].meas.milli[2] <= 9850, "az ~ 9.84");
}

static void testOrientDebounceStateMachine() {
    OrientFilterState st;
    orientFilterInit(st);

    // 1. Flat on table -> never commits an orientation
    for (uint64_t t = 0; t <= 1000; t += 100) {
        CHECK(!orientFilterUpdateAccel(st, 350, 20, 9840, t), "flat holds");
    }
    CHECK(st.currentOrient == -1 && st.rejectedFlat > 0, "flat deadzone rejected");

    // 2. Portrait upright (+Y = 9807) -> commits 0 after >= 350ms dwell
    bool changed = false;
    for (uint64_t t = 1100; t <= 1600; t += 100) {
        if (orientFilterUpdateAccel(st, 0, 9807, 0, t)) changed = true;
    }
    CHECK(changed && st.currentOrient == 0 && st.seq == 1u, "portrait 0 committed");

    // 3. 45-degree diagonal wiggle (35 deg to 55 deg) -> MUST NOT oscillate!
    for (int i = 0; i < 20; ++i) {
        uint64_t t = 2000 + (uint64_t)i * 100;
        // Alternate ~40 deg (x=6300, y=7500) and ~50 deg (x=7500, y=6300)
        int32_t ax = (i & 1) ? 7500 : 6300;
        int32_t ay = (i & 1) ? 6300 : 7500;
        CHECK(!orientFilterUpdateAccel(st, ax, ay, 0, t), "45 deg diagonal hysteresis blocks flip");
    }
    CHECK(st.currentOrient == 0 && st.seq == 1u, "still portrait after diagonal wiggle");

    // Default OPD2515 hardware config bridges Android CCW sensor frame to macOS CW CGDisplayRotation.
    CHECK(st.cfg.swapLr == 1u, "OPD2515 default swapLr=1 (Android CCW <-> macOS CW)");

    // 4. Clean 90 deg CCW rotation (+X = +9807, physical right edge up) -> commits macOS 270 deg (q=3)
    changed = false;
    for (uint64_t t = 5000; t <= 5800; t += 100) {
        if (orientFilterUpdateAccel(st, 9807, 0, 0, t)) changed = true;
    }
    CHECK(changed && st.currentOrient == 3 && st.seq == 2u, "landscape +X -> macOS 270 committed");

    // 5. Lay flat on desk -> MUST KEEP 270 deg (no snap back to portrait!)
    for (uint64_t t = 6000; t <= 7000; t += 100) {
        CHECK(!orientFilterUpdateAccel(st, 100, 100, 9800, t), "flat keeps 270 deg");
    }
    CHECK(st.currentOrient == 3 && st.seq == 2u, "flat preserved 270 deg");

    // 6. Violent shake (18000 mm/s^2) / freefall (1000 mm/s^2) -> MUST NOT flip
    for (uint64_t t = 7100; t <= 7600; t += 100) {
        CHECK(!orientFilterUpdateAccel(st, 0, -18000, 0, t), "shake rejected");
    }
    for (uint64_t t = 7700; t <= 8200; t += 100) {
        CHECK(!orientFilterUpdateAccel(st, 0, -1000, 0, t), "freefall rejected");
    }
    CHECK(st.currentOrient == 3 && st.rejectedShake > 0, "shake/freefall ignored");

    // 7. 180 deg (-Y = -9807) and 90 deg CW (-X = -9807, physical left edge up -> macOS 90 deg q=1)
    changed = false;
    for (uint64_t t = 9000; t <= 10000; t += 100) {
        if (orientFilterUpdateAccel(st, 0, -9807, 0, t)) changed = true;
    }
    CHECK(changed && st.currentOrient == 2, "180 deg committed");

    changed = false;
    for (uint64_t t = 11000; t <= 12000; t += 100) {
        if (orientFilterUpdateAccel(st, -9807, 0, 0, t)) changed = true;
    }
    CHECK(changed && st.currentOrient == 1, "landscape -X -> macOS 90 committed");

    // 8. device_orient 0-based QSH mapping with OPD2515 default swapLr=1 (Android CCW -> macOS CW)
    CHECK(mapDeviceOrientMilli(0, false, st.cfg.swapLr) == 0, "DO 0 -> macOS 0 deg");
    CHECK(mapDeviceOrientMilli(1000, false, st.cfg.swapLr) == 3, "DO 1 (90 CCW) -> macOS 270 deg");
    CHECK(mapDeviceOrientMilli(2000, false, st.cfg.swapLr) == 2, "DO 2 (180) -> macOS 180 deg");
    CHECK(mapDeviceOrientMilli(3000, false, st.cfg.swapLr) == 1, "DO 3 (90 CW) -> macOS 90 deg");
    CHECK(mapDeviceOrientMilli(4000, false, st.cfg.swapLr) == -1, "DO 4 = UNKNOWN/FLAT -> -1");
    // Explicit swapLr=0 identity mode
    CHECK(mapDeviceOrientMilli(1000, false, 0) == 1, "swapLr=0 identity 1 -> 1");
    CHECK(mapDeviceOrientMilli(3000, false, 0) == 3, "swapLr=0 identity 3 -> 3");
    // Legacy 1-based compatibility
    CHECK(mapDeviceOrientMilli(0, true, 0) == -1, "legacy 1-based 0 = unknown");
    CHECK(mapDeviceOrientMilli(1000, true, 0) == 0, "legacy 1-based 1 = 0 deg");
    CHECK(mapDeviceOrientMilli(2000, true, 0) == 1, "legacy 1-based 2 = 90 deg");
    CHECK(mapDeviceOrientMilli(3000, true, 0) == 2, "legacy 1-based 3 = 180 deg");
    CHECK(mapDeviceOrientMilli(4000, true, 0) == 3, "legacy 1-based 4 = 270 deg");
    CHECK(mapDeviceOrientMilli(2000, true, 1) == 3, "swapLr flips 90 <-> 270");
}

static void testWiseRgbLux() {
    // tcs3720 sample: CCT 4750 K, R/G/B/C counts, lux 350 at index 9, flag at index 15.
    const uint32_t vals[16] = {4750u, 25298u, 14179u, 9036u, 44976u, 0u, 0u, 0u, 0u, 350u,
                               0u, 2u, 0u, 0u, 8u, 131072u};
    uint8_t pay[80];
    uint32_t n = 0;
    pay[n++] = 0x0au; pay[n++] = 64u;
    for (uint32_t v : vals) { wrLe32(pay + n, floatBitsFromUint(v)); n += 4u; }
    SnsParsedMeas m;
    parseSnsMeasPayload(pay, n, m);
    CHECK(m.count == 16u, "wise_rgb keeps all 16 values");
    int32_t mlux = -1;
    CHECK(wiseRgbMilliLux(m, &mlux) && mlux == 350000, "lux comes from index 9, not CCT");

    pay[1] = 12u;
    parseSnsMeasPayload(pay, 14u, m);
    mlux = -1;
    CHECK(!wiseRgbMilliLux(m, &mlux) && mlux == -1, "short event has no lux");
}

int main() {
    testSmmuGuard();
    testPathMappingAndArchive();
    testFastRpcEncDec();
    testQrtrAndServloc();
    testSnsQmiAndProtobuf();
    testOrientDebounceStateMachine();
    testWiseRgbLux();
    if (gFails == 0) {
        std::printf("orient_host_test: ALL 7 SUITES PASS\n");
        return 0;
    }
    std::fprintf(stderr, "orient_host_test: %d FAILURES\n", gFails);
    return 1;
}
