// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): A5.2–A5.4 Front (SC820CS) & Rear (SC1320CS) Camera Driver API.
#ifndef OPD2515_CAMERA_H
#define OPD2515_CAMERA_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Register `cam` serial command, HwMon provider, and reset emergency power-off hook.
// 100% lazy/OFF at boot (zero camera MMIO/rail/clock writes during boot).
void opd2515_camera_init(void);

// Display sleep hook: ensures camera rails & streaming are shut down on sleep.
void opd2515_camera_set_screen_off(int off);

// Lockless emergency power-off called on reboot/shutdown/panic.
void opd2515_camera_emergency_off(void);

#ifdef __cplusplus
}
#endif

#endif // OPD2515_CAMERA_H
