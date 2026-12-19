// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C host unit tests (ASan + UBSan) for Opd2515TelemetryProto.h.
#include "Opd2515TelemetryProto.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

static int gFails = 0;

#define CHECK(cond, msg)                                                       \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg); \
            gFails++;                                                          \
        }                                                                      \
    } while (0)

static void test_abi_layout() {
    CHECK(OPD_TELEMETRY_ABI_VERSION == 1u, "abi version == 1");
    CHECK(sizeof(Opd2515CoreTelemetryV1) == 296u, "core struct size == 296");
    CHECK(sizeof(Opd2515CoreTelemetryV1) % 8u == 0u, "core struct 8-byte aligned size");
    CHECK(offsetof(Opd2515CoreTelemetryV1, uptimeMs) == 8u, "uptimeMs offset");
    CHECK(offsetof(Opd2515CoreTelemetryV1, tsensDeciC) == 40u, "tsensDeciC offset");
    CHECK(offsetof(Opd2515CoreTelemetryV1, idleMode) == 140u, "idleMode offset");
    CHECK(offsetof(Opd2515CoreTelemetryV1, gpuUp) == 152u, "gpuUp offset");
    CHECK(offsetof(Opd2515CoreTelemetryV1, dpuDirectLive) == 168u, "dpuDirectLive offset");
    CHECK(offsetof(Opd2515CoreTelemetryV1, batValid) == 208u, "batValid offset");
    CHECK(offsetof(Opd2515CoreTelemetryV1, accelMmS2) == 240u, "accelMmS2 offset");
    CHECK(offsetof(Opd2515CoreTelemetryV1, smmuErrCount) == 256u, "smmuErrCount offset");
    CHECK(offsetof(Opd2515CoreTelemetryV1, smmuCbFsr) == 268u, "smmuCbFsr offset");
    CHECK(sizeof(Opd2515SubsysEntryV1) == 392u, "subsys entry size == 392");
    CHECK(sizeof(Opd2515SubsysSnapshotV1) == 24u + 32u * 392u, "snapshot size");
    CHECK(opd_smmu_led_cb_number(0) == 0 && opd_smmu_led_cb_number(6) == 79, "smmu led map");
}

static void test_smmu_fsr_rules() {
    CHECK(opd_smmu_fsr_is_clean(0u), "0 is clean");
    CHECK(opd_smmu_fsr_is_clean(0x400u), "0x400 is clean");
    CHECK(!opd_smmu_fsr_is_clean(0x40000002u), "TF is not clean");
    CHECK(!opd_smmu_fsr_is_present(OPD_SMMU_FSR_UNAVAILABLE), "0xFFFFFFFF not present");
    CHECK(!opd_smmu_fsr_is_fault(OPD_SMMU_FSR_UNAVAILABLE), "unavailable not fault");
    CHECK(!opd_smmu_fsr_is_fault(0u), "0 not fault");
    CHECK(!opd_smmu_fsr_is_fault(0x400u), "0x400 not fault");
    CHECK(opd_smmu_fsr_is_fault(0x2u), "0x2 is fault");
    CHECK(opd_smmu_cb_fsr_is_fault(0, 0x400u), "CB0 0x400 is fault");
    CHECK(!opd_smmu_cb_fsr_is_fault(0, 0u), "CB0 0 is clean");
    CHECK(!opd_smmu_cb_fsr_is_fault(3, 0x400u), "CB3 0x400 is clean");
    CHECK(!opd_smmu_cb_fsr_is_fault(78, 0x400u), "CB78 0x400 is clean");
    CHECK(opd_smmu_cb_fsr_is_fault(78, 0x402u), "CB78 0x402 is fault");
}

static void test_tsens_zone_summary() {
    int16_t raw[OPD_TSENS_SENSOR_COUNT];
    for (uint32_t i = 0; i < OPD_TSENS_SENSOR_COUNT; i++) {
        raw[i] = OPD_TSENS_INVALID_DECI_C;
    }
    Opd2515TsensZones z = {};
    opd_tsens_zone_summary(raw, &z);
    CHECK(z.validCount == 0u && z.hotIdx == 0xFFu && z.maxDeciC == OPD_TSENS_INVALID_DECI_C, "all invalid");

    raw[0]  = 410; // perf-llc
    raw[10] = 520; // perf-cpu
    raw[24] = 685; // prime-cpu
    raw[30] = 390; // nsp
    raw[37] = 610; // gpu
    raw[41] = 365; // ddr
    raw[44] = 430; // mdm
    raw[48] = 450; // video
    raw[42] = 9999; // out-of-range invalid (> 160C)

    opd_tsens_zone_summary(raw, &z);
    CHECK(z.validCount == 8u, "valid count == 8");
    CHECK(z.perfDeciC == 520, "perf max");
    CHECK(z.primeDeciC == 685, "prime max");
    CHECK(z.cpuDeciC == 685, "cpu max");
    CHECK(z.nspDeciC == 390, "nsp max");
    CHECK(z.gpuDeciC == 610, "gpu max");
    CHECK(z.ddrDeciC == 365, "ddr");
    CHECK(z.mdmDeciC == 450, "mdm/cam/video max");
    CHECK(z.maxDeciC == 685 && z.hotIdx == 24u, "overall max & hotIdx");
}

static void test_charge_limit_validation() {
    uint8_t en = 9, pct = 9;
    CHECK(opd_charge_limit_validate(0, &en, &pct) == 1 && en == 0u && pct == 80u, "0 disables");
    CHECK(opd_charge_limit_validate(60, &en, &pct) == 1 && en == 1u && pct == 60u, "60 enables");
    CHECK(opd_charge_limit_validate(80, &en, &pct) == 1 && en == 1u && pct == 80u, "80 enables");
    CHECK(opd_charge_limit_validate(95, &en, &pct) == 1 && en == 1u && pct == 95u, "95 enables");
    CHECK(opd_charge_limit_validate(-1, &en, &pct) == 0, "-1 rejected");
    CHECK(opd_charge_limit_validate(1, &en, &pct) == 0, "1 rejected");
    CHECK(opd_charge_limit_validate(59, &en, &pct) == 0, "59 rejected");
    CHECK(opd_charge_limit_validate(96, &en, &pct) == 0, "96 rejected");
    CHECK(opd_charge_limit_validate(100, &en, &pct) == 0, "100 rejected");
}

static void test_psci_residency() {
    uint8_t w = 0, c4 = 0, cl5 = 0, ss3 = 0;
    opd_psci_residency_pct(0, 0, 0, 0, 0, &w, &c4, &cl5, &ss3);
    CHECK(w == 0 && c4 == 0 && cl5 == 0 && ss3 == 0, "zero denom");
    opd_psci_residency_pct(250, 500, 0, 0, 1000, &w, &c4, &cl5, &ss3);
    CHECK(w == 25 && c4 == 50 && cl5 == 0 && ss3 == 0, "25/50/0/0");
    opd_psci_residency_pct(300, 700, 0, 0, 500, &w, &c4, &cl5, &ss3);
    CHECK(w == 30 && c4 == 70, "denom clamps to sum when sum > window");
}

static uint32_t gMockFsr = 0x400u;
static void sample_ok(void *ctx, Opd2515SubsysEntryV1 *out) {
    const char *tag = static_cast<const char *>(ctx);
    opd_str_copy_z(out->summary, sizeof(out->summary), tag);
    out->smmuFsr = gMockFsr;
    opd_subsys_add_kv(out, "k1", "v1", "MHz");
    opd_subsys_add_kv(out, "k2", "v2", "");
}

static void sample_buggy(void *, Opd2515SubsysEntryV1 *out) {
    out->kvCount = 99; // should be clamped to OPD_SUBSYS_MAX_KV
    std::memset(out->summary, 'A', sizeof(out->summary)); // missing NUL
}

static void test_registry_32_slots() {
    Opd2515HwMonRegistry reg = {};
    CHECK(opd_hwmon_reg_upsert(&reg, nullptr) == -1, "null provider rejected");
    Opd2515HwMonProvider bad = {};
    CHECK(opd_hwmon_reg_upsert(&reg, &bad) == -1, "empty provider rejected");

    static char ids[40][16];
    for (int i = 0; i < 32; i++) {
        std::snprintf(ids[i], sizeof(ids[i]), "dev_%02d", i);
        Opd2515HwMonProvider p = {
            ids[i], "Device", OPD_SUBSYS_CAT_BUS,
            (i == 3) ? static_cast<int8_t>(78) : static_cast<int8_t>(-1),
            const_cast<char *>("ok"), (i == 5) ? sample_buggy : sample_ok
        };
        CHECK(opd_hwmon_reg_upsert(&reg, &p) == i, "insert slot");
    }
    // 33rd fails
    Opd2515HwMonProvider extra = { "overflow", "X", 0, -1, const_cast<char *>("x"), sample_ok };
    CHECK(opd_hwmon_reg_upsert(&reg, &extra) == -1, "33rd rejected");

    // Overwrite existing id succeeds in-place
    Opd2515HwMonProvider upd = { "dev_03", "Wi-Fi", OPD_SUBSYS_CAT_WIRELESS, 78, const_cast<char *>("updated"), sample_ok };
    CHECK(opd_hwmon_reg_upsert(&reg, &upd) == 3, "overwrite in place");
    CHECK(reg.count == 32u, "count stays 32");

    Opd2515SubsysSnapshotV1 snap = {};
    gMockFsr = 0x400u;
    opd_hwmon_reg_snapshot(&reg, 12345u, &snap);
    CHECK(snap.count == 32u && snap.faultMask == 0u, "clean snapshot");
    CHECK(std::strcmp(snap.entries[3].name, "Wi-Fi") == 0, "updated name");
    CHECK(std::strcmp(snap.entries[3].summary, "updated") == 0, "updated summary");
    CHECK(snap.entries[3].kvCount == 2u, "kvCount == 2");
    CHECK(snap.entries[5].kvCount == OPD_SUBSYS_MAX_KV, "buggy kvCount clamped");
    CHECK(snap.entries[5].summary[OPD_SUBSYS_SUMMARY_LEN - 1u] == '\0', "buggy summary NUL-terminated");

    // Inject SMMU fault on CB78 -> elevates dev_03 to FAULT and latches faultUptimeMs
    gMockFsr = 0x402u;
    opd_hwmon_reg_snapshot(&reg, 20000u, &snap);
    CHECK(snap.faultMask == (1u << 3), "faultMask bit 3 set");
    CHECK(snap.entries[3].health == OPD_SUBSYS_HEALTH_FAULT, "health elevated");
    CHECK(snap.entries[3].faultUptimeMs == 20000u, "fault uptime latched");

    // Next sample preserves original faultUptimeMs
    opd_hwmon_reg_snapshot(&reg, 25000u, &snap);
    CHECK(snap.entries[3].faultUptimeMs == 20000u, "fault uptime preserved");

    // Recover -> clears
    gMockFsr = 0x400u;
    opd_hwmon_reg_snapshot(&reg, 30000u, &snap);
    CHECK(snap.faultMask == 0u && snap.entries[3].faultUptimeMs == 0u, "fault cleared");
}

static void test_klog_ring_helpers() {
    uint64_t start = 999ull, dropped = 999ull;
    uint32_t len = 999u;
    constexpr uint32_t kCap = 512u * 1024u;

    // Empty ring
    opd_klog_ring_window(0ull, kCap, 0u, &start, &len);
    CHECK(start == 0ull && len == 0u, "klog empty window");

    // Zero cap
    opd_klog_ring_window(100ull, 0u, 50u, &start, &len);
    CHECK(start == 100ull && len == 0u, "klog zero cap window");

    // Partial ring, full vs capped tail
    opd_klog_ring_window(10000ull, kCap, 0u, &start, &len);
    CHECK(start == 0ull && len == 10000u, "klog partial full");
    opd_klog_ring_window(10000ull, kCap, 4096u, &start, &len);
    CHECK(start == 5904ull && len == 4096u, "klog partial tail");

    // Wrapped ring (including > 4 GiB monotonic total)
    const uint64_t big = 0x100001234ull;
    opd_klog_ring_window(big, kCap, 0u, &start, &len);
    CHECK(start == big - kCap && len == kCap, "klog wrapped >4GiB full");
    opd_klog_ring_window(big, kCap, 8192u, &start, &len);
    CHECK(start == big - 8192u && len == 8192u, "klog wrapped >4GiB tail");

    // Delta: no advance / regression
    opd_klog_ring_delta(500ull, 500ull, kCap, &start, &len, &dropped);
    CHECK(len == 0u && dropped == 0ull && start == 500ull, "klog delta equal");
    opd_klog_ring_delta(600ull, 500ull, kCap, &start, &len, &dropped);
    CHECK(len == 0u && dropped == 0ull && start == 500ull, "klog delta backwards");

    // Delta: normal incremental without drop
    opd_klog_ring_delta(1000ull, 3500ull, kCap, &start, &len, &dropped);
    CHECK(start == 1000ull && len == 2500u && dropped == 0ull, "klog delta incremental");

    // Delta: overflow/wrap drops oldest gap
    opd_klog_ring_delta(1000ull, 1000ull + kCap + 12345ull, kCap, &start, &len, &dropped);
    CHECK(dropped == 12345ull && len == kCap && start == 1000ull + 12345ull, "klog delta wrapped drop");
}

int main() {
    test_abi_layout();
    test_smmu_fsr_rules();
    test_tsens_zone_summary();
    test_charge_limit_validation();
    test_psci_residency();
    test_registry_32_slots();
    test_klog_ring_helpers();
    if (gFails == 0) {
        std::printf("PASS: telemetry_host_test (7/7 suites)\n");
        return 0;
    }
    std::fprintf(stderr, "FAIL: telemetry_host_test (%d failures)\n", gFails);
    return 1;
}
