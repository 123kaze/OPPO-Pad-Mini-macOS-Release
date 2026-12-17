// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): Public C hooks for MT5806 (0x2b)
// magnetic wireless pen charger driver (A4.3).
#ifndef OPD2515_PENCHG_H
#define OPD2515_PENCHG_H

#ifdef __cplusplus
extern "C" {
#endif

// Register reset hook and check boot-arg `opd-penchg` (default OFF at boot).
void opd2515_penchg_init(void);

// Handle `s6 pen ...` subcommands. Returns 1 if handled, 0 otherwise.
int opd2515_penchg_handle_s6_cmd(const char *arg);

// Notify charger of display on/off state (toggles scan_mode_gpio fast/slow).
void opd2515_penchg_set_screen_on(int on);

// Lockless emergency power-off called on reboot/shutdown/panic.
void opd2515_penchg_emergency_restore(void);

#ifdef __cplusplus
}
#endif

#endif // OPD2515_PENCHG_H
