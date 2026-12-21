// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdbool.h>
#include <stdint.h>

static inline uint32_t opdPenScalePressure(uint16_t raw, bool isPro) {
    // Pencil 3 uses 12-bit reports. Pro samples in issue #20 exceed 4095;
    // preserve the raw values in the existing 14-bit HID range pending calibration.
    uint32_t scaled = isPro ? (uint32_t)raw : ((uint32_t)raw << 2);
    return scaled > 16383u ? 16383u : scaled;
}
