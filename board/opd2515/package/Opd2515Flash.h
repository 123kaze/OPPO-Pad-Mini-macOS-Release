// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): A5.1 PM8550 MVFlash 4-CH Rear Flash / Torch Driver API.
#ifndef OPD2515_FLASH_H
#define OPD2515_FLASH_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Probe PM8550@1 led-controller@ee00 (PPID 0x1ee) read-only, register `flash` serial command,
// HwMon provider, and reset emergency-off hook. Always starts OFF at boot.
void opd2515_flash_init(void);

// Set rear torch brightness level (0=OFF, 1=50mA, 2=100mA, 3=175mA, 4=250mA).
// Returns 0 on success, negative errno on refusal/error.
int  opd2515_flash_set_torch_level(uint32_t level);

// Set rear torch current directly in mA (0=OFF, 10..250mA) with optional watchdog timeout (sec; 0=default 180s).
int  opd2515_flash_set_torch_ma(uint32_t ma, uint32_t timeout_sec);

// Query current state for sysctl & HwMon.
uint32_t opd2515_flash_get_torch_level(void);
uint32_t opd2515_flash_get_torch_ma(void);
void     opd2515_flash_format_status(char *buf, uint32_t buf_len);

// Display sleep notification: forces torch OFF immediately when screen turns off.
void opd2515_flash_set_screen_off(int off);

// Lockless emergency shutoff invoked on reboot/shutdown/panic.
void opd2515_flash_emergency_off(void);

#ifdef __cplusplus
}
#endif

#endif // OPD2515_FLASH_H
