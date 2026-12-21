// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): Public C hooks for USB-C Host (xHCI) / UCSI / AltMode.
#ifndef OPD2515_USB_H
#define OPD2515_USB_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*OpdPmicGlinkStateCb)(void *ctx, int up);
typedef void (*OpdPmicGlinkRxCb)(void *ctx, const uint8_t *data, uint32_t len);

// PMIC-GLINK ("PMIC_RTR_SOCCP_APPS") owner-mux hooks exported by Opd2515Battery.cpp.
// Returns 0 on success, 1 if registered and channel is already up, < 0 on error.
int opd2515_pmic_glink_register_owner(uint32_t owner, OpdPmicGlinkStateCb onState,
                                      OpdPmicGlinkRxCb onRx, void *ctx);

// Thread/workloop context only (acquires gClientLock inside opd2515_glink_send).
int opd2515_pmic_glink_send(const void *data, uint32_t len);
int opd2515_pmic_glink_is_up(void);

// Initialize USB-C driver (zero boot-time MMIO/SPMI/GLINK writes).
void opd2515_usb_init(void);

// Interlock queries for Opd2515FastChg & Opd2515Battery.
int opd2515_usb_is_host_active(void);
int opd2515_usb_is_own_bus(void);
int opd2515_usb_is_ufp_or_dp_active(void);
int opd2515_usb_is_ss_host_active(void);

// BATTMGR (owner=0x800a) notification & SOCCP reply hooks called by Opd2515Battery.cpp.
void opd2515_usb_on_battmgr_notif(uint32_t code);
void opd2515_usb_on_battmgr_soccp(uint32_t op, uint32_t prop, int32_t val, int32_t res);

// Programmatic host enter/leave (called from serial CLI / sysctl / UCSI OTG).
int  opd2515_usb_enter_host(uint32_t returnSec, int enableSs);
void opd2515_usb_leave_host(const char *reason);

// User-facing OTG mode & status hooks (exported via kern.opd2515.usb_* sysctls).
// mode: 0=off, 1=USB 2.0 OTG + guarded 5V VBUS, 2=USB 3.x OTG + guarded 5V VBUS.
int      opd2515_usb_get_otg_mode(void);
int      opd2515_usb_set_otg_mode(int mode);
uint32_t opd2515_usb_get_idle_timeout_sec(void);
int      opd2515_usb_set_idle_timeout_sec(uint32_t sec);
uint32_t opd2515_usb_get_vbus_ma(void);
int      opd2515_usb_set_vbus_ma(uint32_t ma);
void     opd2515_usb_format_status(char *buf, uint32_t bufSize);

// Late-registered AppleUSBXHCI subclass hooks (Opd2515XhciHost.cpp).
int      opd2515_xhci_enter(void);
void     opd2515_xhci_leave(void);
void     opd2515_xhci_devon(void);
void     opd2515_xhci_dump_status(void);
uint32_t opd2515_xhci_get_dev_count(void);

// XNU patch 0032 hooks (bsd/dev/sm8845_usbcon.c & iokit/Kernel/IOServicePM.cpp).
int  sm8845_usbcon_suspend_for_host(void);
int  sm8845_usbcon_resume_from_host(void);
int  sm8845_usbcon_is_configured(void);
void opd2515_pm_set_usb_host_active(int active);

#ifdef __cplusplus
}
#endif

#endif // OPD2515_USB_H
