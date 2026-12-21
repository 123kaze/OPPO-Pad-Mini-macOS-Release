// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): Kernel Unified Hardware Telemetry & Subsystem Registry API.
#ifndef OPD2515_HWMON_H
#define OPD2515_HWMON_H

#include "Opd2515TelemetryProto.h"

#ifdef __cplusplus
extern "C" {
#endif

// Initialize HwMon registry, register built-in 13 drivers, and expose `hw.opd2515.*` sysctls.
void opd2515_hwmon_init(void);

// Register (or update in-place by `prov->id`) a read-only subsystem telemetry provider.
// Safe to call before or after opd2515_hwmon_init(). Returns slot [0..31] or -1.
int opd2515_hwmon_register(const Opd2515HwMonProvider *prov);

// Sample the core telemetry block into caller-provided `out` (do NOT put large structs on stack).
// If `forceTsens` is non-zero, bypasses the 500 ms TSENS cache throttle.
void opd2515_hwmon_sample_core(Opd2515CoreTelemetryV1 *out, int forceTsens);

// Dump concise `[sys] health:` summary + per-subsystem table to USB-C serial console.
void opd2515_hwmon_dump_health(void);

// Dump single-line `[opd-id]` build/boot identity fingerprint to USB-C serial console.
void opd2515_hwmon_dump_build_id(void);

#ifdef __cplusplus
}
#endif

#endif // OPD2515_HWMON_H
