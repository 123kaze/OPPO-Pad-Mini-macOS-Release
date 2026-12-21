// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): Public C hooks for Fast Charging driver
// (Phase C0-S1 read-only probe + Phase C1 Fixed PD + future S2 SuperVOOC 67W / PPS 55W).
#ifndef OPD2515_FASTCHG_H
#define OPD2515_FASTCHG_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Register reset hook and initialize static state (strictly zero boot-time MMIO/I2C writes).
void opd2515_fastchg_init(void);

// Handle `s6 chg ...` subcommands. Returns 1 if handled, 0 otherwise.
int opd2515_fastchg_handle_s6_cmd(const char *arg);

// Synchronous emergency restore called on reboot/shutdown/panic.
void opd2515_fastchg_emergency_restore(void);

// Shared mutex-protected WAS4783@0x42 I2C arbiter (TLMM GPIO 52/53).
// FastChg exclusively owns 0x04/0x05 mask 0x98 (USB/VOOC D+/D-);
// DisplayPort AUX exclusively owns 0x04/0x05 mask 0x60 (SBU1/SBU2, OPD2515 0x6548 flipped).
int opd2515_was4783_read_regs(uint8_t *r00, uint8_t *r04, uint8_t *r05,
                              uint8_t *r06, uint8_t *r07);
int opd2515_was4783_set_dp_aux(int enable, int reverseOrient, uint8_t *outSt1);

// Bridge hooks exposed by Opd2515Battery.cpp (SOCCP PMIC_RTR_SOCCP_APPS).
int  opd2515_battery_soccp_get_ro(uint32_t prop);
int  opd2515_battery_soccp_set(uint32_t prop, int32_t val);
int  opd2515_battery_req_pdo_ro(void);
int  opd2515_battery_get_soccp_last(uint32_t prop, int32_t *outVal, int32_t *outRes);
void opd2515_battery_get_soccp_seqs(uint32_t *outGetSeq, uint32_t *outSetSeq,
                                    int32_t *outSetRes, uint32_t *outSetLen,
                                    uint32_t *outPdoSeq);
void opd2515_battery_get_raw_status(int32_t *outBatStatus, int32_t *outRawUsbType,
                                    uint32_t *outValidMask);
int  opd2515_battery_get_pdo_cache(uint32_t outPdos[7], uint32_t *outCount,
                                   uint32_t *outVmax, uint32_t *outImax);
void opd2515_battery_set_fastchg_info(uint32_t active, uint32_t vbusMv, uint32_t ibusMa);
uint32_t opd2515_battery_get_chg_limit_paused(void);
int  opd2515_battery_get_soccp_temp(int32_t *outCentiC);

#ifdef __cplusplus
}
#endif

#endif // OPD2515_FASTCHG_H
