// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): Public C hooks for DisplayPort Alt-Mode driver (A1.4).
#ifndef OPD2515_DP_H
#define OPD2515_DP_H

#include <stdbool.h>
#include <stdint.h>

#define OPD2515_DP_LINK_MODES 32u

struct Opd2515DpMode {
    uint32_t pclkKhz;
    uint32_t vrefreshMhz;
    uint16_t hdisplay, hfp, hsync, hbp;
    uint16_t vdisplay, vfp, vsync, vbp;
    uint8_t  hsyncNeg, vsyncNeg, preferred, interlaced;
};

struct Opd2515DpLink {
    uint32_t up, seq, hpd, wideBus, lanes, rateKhz, maxPclkKhz;
    uint32_t nModes, chosen;
    struct Opd2515DpMode modes[OPD2515_DP_LINK_MODES];
    uint32_t edidLen;
    uint8_t  edid[256];
};

typedef int  (*opd2515_dpo_prep_t)(void *ctx, const struct Opd2515DpLink *l,
                                   uint64_t *pages, uint32_t maxPages, uint32_t *outCount);
typedef void (*opd2515_dpo_plug_t)(void *ctx, int on);

#ifdef __cplusplus
extern "C" {
#endif

// Initialize DisplayPort driver (strictly zero boot-time MMIO/I2C writes; default OFF).
void opd2515_dp_init(void);

// AltMode PAN (SVID 0xff01) dispatch called by Opd2515Usb.cpp on every DP notification.
// orient: 0=NONE, 1=NORMAL(CC1), 2=REVERSE(CC2).
// mode:   0=USB_ONLY, 1=DP_ONLY(4L), 2=USB_DP(2L).
void opd2515_dp_on_altmode(uint8_t portIndex, uint8_t orient, uint8_t mux,
                           uint8_t pin, uint8_t mode, int hpdHigh, int hpdIrq);

// Interlock query for Opd2515FastChg & Opd2515Usb.
int opd2515_dp_is_active(void);
int opd2515_dp_wants_4lane(void);

// Runtime hot-toggle (exported via kern.opd2515.dp_enable & `dp enable` CLI).
// mode: 0=OFF, 1=S1 (AUX/EDID), 2=S2a (Link Training + DP TPG),
//       3=S2b (DPU13 RAM 8-bar pattern), 4=S3 (Native macOS 27.3 dual display).
int  opd2515_dp_get_enable_mode(void);
int  opd2515_dp_set_enable_mode(int mode);
void opd2515_dp_set_screen_off(int off);
void opd2515_dp_format_status(char *buf, uint32_t bufSize);

// Link contract between Opd2515Dp.cpp <-> Opd2515DpuProbe.cpp <-> NativeLegacyDisplay.cpp
bool opd2515_dp_get_link(struct Opd2515DpLink *out);
int  opd2515_dp_set_mode(uint32_t index);
void opd2515_dp_stream(bool on);

// DPU 13.0 second display pipeline (Opd2515DpuProbe.cpp)
uint32_t opd2515_dpout_max_width(void);
void     opd2515_dpout_start(void);
int      opd2515_dpout_register(void *ctx, opd2515_dpo_prep_t prep, opd2515_dpo_plug_t plug);
int      opd2515_dpout_set_mode(uint32_t index);
void     opd2515_dpout_set_want(uint32_t wantMode); // 0=off, 2=RAM color-bars, 1=macOS desktop
int      opd2515_dpout_is_hw_on(void);
uint32_t opd2515_dpout_map_slot(unsigned slot, const uint64_t *pages, unsigned count);
bool     opd2515_dpout_flip(uint32_t iova, uint32_t stride,
                            uint32_t srcX, uint32_t srcY, uint32_t srcW, uint32_t srcH,
                            uint32_t dstX, uint32_t dstY, uint32_t dstW, uint32_t dstH);
bool     opd2515_dpout_flushed(void);
uint32_t opd2515_dpout_boot_iova(void);

#ifdef __cplusplus
}
#endif

#endif // OPD2515_DP_H
