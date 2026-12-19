// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): Public C hooks for B5 Deep Sleep (LPM) telemetry & coordination.
#ifndef OPD2515_LPM_H
#define OPD2515_LPM_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Register `lpm` serial console commands (zero boot-time MMIO reads or writes).
void opd2515_lpm_init(void);

// Global sleep-window hint used to back off periodic kernel timers (govThread, Buttons).
void opd2515_lpm_set_sleeping(int sleeping);
int  opd2515_lpm_is_sleeping(void);

// Extended PSCI idle counters exported by 0014-opd2515-psci-cpu-idle.patch (ABI-additive).
void opd2515_psci_idle_get_ext(uint64_t *cl5_denied, uint64_t *ss3_denied,
                               uint64_t *c4_fallback, uint32_t *idle_mask,
                               uint32_t *cl0_mask, uint32_t *cl1_mask);

#ifdef __cplusplus
}
#endif

#endif // OPD2515_LPM_H
