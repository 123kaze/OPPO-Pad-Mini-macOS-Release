// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515) Stage 5B/5C: macOS 27.3 IOHIDDevice Touch Screen,
// Absolute Pointer, and Virtual HID Keyboard + Consumer Control.
//
// - Touch instance (kDevTouch): 5-contact Digitizer / Touch Screen (UsagePage 0x0d, Usage 0x04)
//   paired with GopFramebuffer's IOMFBUUID via "displayUUID".
// - Mouse instance (kDevMouse, default active touch mode=mouse): Generic Desktop Absolute Pointer
//   (UsagePage 0x01, Usage 0x02, Abs X 0..1679, Y 0..2519) for cursor + click + drag.
// - Keyboard instance (kDevKeyboard, Stage 5C): Standard USB HID Boot Keyboard (UsagePage 0x01,
//   Usage 0x06, Report ID 3) + Consumer Control (UsagePage 0x0c, Usage 0x01, Report ID 4) using
//   seeded ANSI VID/PID 0x0627:0x0001 so macOS skips Keyboard Setup Assistant. Driven via USB-C
//   serial `kbd ...` commands and `scripts/usb_console.py --kbd`.

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSKext.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include "Opd2515TouchProto.h"
#include "Opd2515TouchGesture.h"
#include "Opd2515KbdProto.h"
#include "Opd2515Sensors.h"
#include "Opd2515StylusProto.h"

extern kmod_info_t g_kernel_kmod_info;

extern "C" {
extern void opd2515_buttons_set_display_rotation(uint32_t rot, int dynamicVol);
extern void opd2515_gov_wake_on_input(uint64_t nowAbs);
volatile uint64_t opd2515_ui_touch_abs      = 0;
volatile uint64_t opd2515_ui_hid_abs        = 0;
volatile uint64_t opd2515_last_hid_inject_us = 0;
extern kern_return_t OSKextLoadKextWithIdentifier(const char *);
extern void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
extern void sm8845_usbcon_register_cmd(int (*fn)(const char *line));
extern volatile uint32_t opd2515_touch_seq;
extern volatile uint32_t opd2515_touch_count;
extern volatile int32_t  opd2515_touch_x[10];
extern volatile int32_t  opd2515_touch_y[10];
extern volatile int32_t  opd2515_touch_id[10];
extern volatile int32_t  opd2515_touch_w[10];
extern volatile uint8_t  opd2515_touch_ew[10];
extern volatile uint8_t  opd2515_touch_eh[10];
extern volatile uint32_t opd2515_touch_cancel_mask;
extern volatile uint32_t opd2515_touch_rotation;
extern volatile uint64_t opd2515_touch_capture_abs;
void opd2515_touch_set_sink(void (*sink)(void *), void *ctx);
void opd2515_touch_hid_tick(void);
void opd2515_touch_hid_static_init(void) __asm__("__GLOBAL__sub_I_Opd2515TouchHid.cpp");
}

namespace {

constexpr uint8_t  kTouchReportId  = opd2515_touch::kTouchReportId;
constexpr uint8_t  kMaxContacts    = opd2515_touch::kMaxContacts;
constexpr uint32_t kTouchReportLen = opd2515_touch::kTouchReportLen; // 44 bytes

constexpr uint8_t  kMouseReportId  = 0x02;
constexpr uint32_t kMouseReportLen = 7; // [id=2, buttons, x_lo, x_hi, y_lo, y_hi, wheel]

constexpr uint8_t  kKbdReportId       = 0x03;
constexpr uint32_t kKbdReportLen      = 9; // [id=3, mods, reserved, k0..k5]
constexpr uint8_t  kConsumerReportId  = 0x04;
constexpr uint32_t kConsumerReportLen = 3; // [id=4, usage_lo, usage_hi]

constexpr uint32_t kTrackpadReportLen = opd2515_touch::kTrackpadReportLen; // 8 bytes
constexpr uint8_t  kStylusReportId    = opd2515_stylus::kStylusReportId;   // 8
constexpr uint32_t kStylusReportLen   = opd2515_stylus::kStylusReportLen;  // 10 bytes

enum DeviceKind : uint8_t {
    kDevTouch    = 0,
    kDevMouse    = 1,
    kDevKeyboard = 2,
    kDevTrackpad = 3,
    kDevControl  = 4,
    kDevStylus   = 5,
};

// 5-contact Digitizer / Touch Screen (1680x2520 logical, 12.1 x 18.2 cm physical for 8.8" BOE XN254)
// with per-finger Width/Height (0x48/0x49) and top-level RelativeScanTime (0x56, 100 us ticks).
__attribute__((section("__DATA_CONST,__const")))
const uint8_t kTouchDescriptor[] = {
    0x05, 0x0d,             // Usage Page (Digitizers)
    0x09, 0x04,             // Usage (Touch Screen)
    0xa1, 0x01,             // Collection (Application)
    0x85, kTouchReportId,   //   Report ID (1)
    OPD2515_FINGER_SLOT_DESC
    OPD2515_FINGER_SLOT_DESC
    OPD2515_FINGER_SLOT_DESC
    OPD2515_FINGER_SLOT_DESC
    OPD2515_FINGER_SLOT_DESC
    0x05, 0x0d,             //   Usage Page (Digitizers)
    0x09, 0x56,             //   Usage (Relative Scan Time)
    0x66, 0x01, 0x10,       //   Unit (Seconds)
    0x55, 0x0c,             //   Unit Exponent (-4 => 100 us ticks)
    0x15, 0x00,             //   Logical Minimum (0)
    0x27, 0xff, 0xff, 0x00, 0x00, // Logical Maximum (65535)
    0x75, 0x10, 0x95, 0x01, 0x81, 0x02, // 16-bit Input
    0x65, 0x00, 0x55, 0x00, //   Reset Unit / Exponent
    0x09, 0x54,             //   Usage (Contact Count)
    0x15, 0x00, 0x25, kMaxContacts,
    0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
    0x09, 0x55,             //   Usage (Contact Count Maximum)
    0xb1, 0x02,             //   Feature (Data, Var, Abs)
    0xc0,                   // End Collection
};

// Generic Desktop / Mouse with Absolute X (0..1679) & Y (0..2519) + 3 Buttons.
__attribute__((section("__DATA_CONST,__const")))
const uint8_t kAbsMouseDescriptor[] = {
    0x05, 0x01,             // Usage Page (Generic Desktop)
    0x09, 0x02,             // Usage (Mouse)
    0xa1, 0x01,             // Collection (Application)
    0x85, kMouseReportId,   //   Report ID (2)
    0x09, 0x01,             //   Usage (Pointer)
    0xa1, 0x00,             //   Collection (Physical)
    0x05, 0x09,             //     Usage Page (Button)
    0x19, 0x01,             //     Usage Minimum (Button 1)
    0x29, 0x03,             //     Usage Maximum (Button 3)
    0x15, 0x00,             //     Logical Minimum (0)
    0x25, 0x01,             //     Logical Maximum (1)
    0x95, 0x03,             //     Report Count (3)
    0x75, 0x01,             //     Report Size (1)
    0x81, 0x02,             //     Input (Data, Var, Abs)
    0x95, 0x01,             //     Report Count (1)
    0x75, 0x05,             //     Report Size (5)
    0x81, 0x03,             //     Input (Const, Var, Abs)
    0x05, 0x01,             //     Usage Page (Generic Desktop)
    0x09, 0x30,             //     Usage (X)
    0x15, 0x00,             //     Logical Minimum (0)
    0x26, 0x8f, 0x06,       //     Logical Maximum (1679)
    0x75, 0x10,             //     Report Size (16)
    0x95, 0x01,             //     Report Count (1)
    0x81, 0x02,             //     Input (Data, Var, Abs)
    0x09, 0x31,             //     Usage (Y)
    0x15, 0x00,             //     Logical Minimum (0)
    0x26, 0xd7, 0x09,       //     Logical Maximum (2519)
    0x75, 0x10,             //     Report Size (16)
    0x95, 0x01,             //     Report Count (1)
    0x81, 0x02,             //     Input (Data, Var, Abs)
    0x09, 0x38,             //     Usage (Wheel)
    0x15, 0x81,             //     Logical Minimum (-127)
    0x25, 0x7f,             //     Logical Maximum (127)
    0x75, 0x08,             //     Report Size (8)
    0x95, 0x01,             //     Report Count (1)
    0x81, 0x06,             //     Input (Data, Var, Rel)
    0xc0,                   //   End Collection (Physical)
    0xc0,                   // End Collection (Application)
};

// Standard USB HID Boot Keyboard (Report ID 3) + Consumer Control (Report ID 4).
__attribute__((section("__DATA_CONST,__const")))
const uint8_t kKeyboardDescriptor[] = {
    // Collection 1: Generic Desktop / Keyboard
    0x05, 0x01,             // Usage Page (Generic Desktop)
    0x09, 0x06,             // Usage (Keyboard)
    0xa1, 0x01,             // Collection (Application)
    0x85, kKbdReportId,     //   Report ID (3)
    0x05, 0x07,             //   Usage Page (Keyboard/Keypad)
    0x19, 0xe0,             //   Usage Minimum (Left Control)
    0x29, 0xe7,             //   Usage Maximum (Right GUI)
    0x15, 0x00,             //   Logical Minimum (0)
    0x25, 0x01,             //   Logical Maximum (1)
    0x75, 0x01,             //   Report Size (1)
    0x95, 0x08,             //   Report Count (8)
    0x81, 0x02,             //   Input (Data, Var, Abs) - Modifiers
    0x95, 0x01,             //   Report Count (1)
    0x75, 0x08,             //   Report Size (8)
    0x81, 0x01,             //   Input (Const) - Reserved
    0x95, 0x05,             //   Report Count (5)
    0x75, 0x01,             //   Report Size (1)
    0x05, 0x08,             //   Usage Page (LEDs)
    0x19, 0x01,             //   Usage Minimum (Num Lock)
    0x29, 0x05,             //   Usage Maximum (Kana)
    0x91, 0x02,             //   Output (Data, Var, Abs) - LEDs
    0x95, 0x01,             //   Report Count (1)
    0x75, 0x03,             //   Report Size (3)
    0x91, 0x01,             //   Output (Const) - LED padding
    0x95, 0x06,             //   Report Count (6)
    0x75, 0x08,             //   Report Size (8)
    0x15, 0x00,             //   Logical Minimum (0)
    0x26, 0xff, 0x00,       //   Logical Maximum (255)
    0x05, 0x07,             //   Usage Page (Keyboard/Keypad)
    0x19, 0x00,             //   Usage Minimum (0)
    0x2a, 0xff, 0x00,       //   Usage Maximum (255)
    0x81, 0x00,             //   Input (Data, Array) - 6 Keycodes
    0xc0,                   // End Collection

    // Collection 2: Consumer Control
    0x05, 0x0c,             // Usage Page (Consumer)
    0x09, 0x01,             // Usage (Consumer Control)
    0xa1, 0x01,             // Collection (Application)
    0x85, kConsumerReportId,//   Report ID (4)
    0x15, 0x00,             //   Logical Minimum (0)
    0x26, 0xff, 0x03,       //   Logical Maximum (0x03FF)
    0x19, 0x00,             //   Usage Minimum (0)
    0x2a, 0xff, 0x03,       //   Usage Maximum (0x03FF)
    0x75, 0x10,             //   Report Size (16)
    0x95, 0x01,             //   Report Count (1)
    0x81, 0x00,             //   Input (Data, Array)
    0xc0,                   // End Collection
};

// Virtual Relative Trackpad (Report ID 5): 3 buttons, signed 16-bit Rel X/Y,
// signed 8-bit vertical Wheel (0x01/0x38) and horizontal AC Pan (0x0c/0x0238).
__attribute__((section("__DATA_CONST,__const")))
const uint8_t kRelTrackpadDescriptor[] = {
    OPD2515_REL_TRACKPAD_DESC
};

// Dedicated Vendor-Defined Control HID (VID 0x27c6, PID 0x9969, UsagePage 0xFF00,
// Feature Report ID 6 = TouchControlPacket v2 + Report ID 7 = KbdInjectPacket v1).
// Allows non-root macOS apps to read/write touch config & inject 6KRO keys with zero TCC prompts.
__attribute__((section("__DATA_CONST,__const")))
const uint8_t kVendorCtrlDescriptor[] = {
    OPD2515_VENDOR_CTRL_WITH_KBD_DESC
};

// Native Digitizer / Pen (UsagePage 0x0d, Usage 0x02 / 0x20 Stylus, Report ID 8, 10 bytes)
// for OPPO Pencil 3 via Goodix GT9966 HBP type=0x05 + BLE live pressure.
__attribute__((section("__DATA_CONST,__const")))
const uint8_t kStylusDescriptor[] = {
    OPD2515_STYLUS_HID_DESCRIPTOR
};

// Exact same deterministic container UUID published by GopFramebuffer/NativeLegacyDisplay.cpp ("IOMFBUUID").
void computeDisplayUuid(char out[37]) {
    uint64_t seed = 0;
    if (IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
        OSData *id = OSDynamicCast(OSData, chosen->getProperty("unique-chip-id"));
        if (id && id->getLength() >= sizeof(seed)) {
            memcpy(&seed, id->getBytesNoCopy(), sizeof(seed));
        }
        chosen->release();
    }
    static const char label[] = "builtin-display-container";
    uint64_t h = 0xcbf29ce484222325ULL;
    uint8_t u[16] = {};
    for (unsigned i = 0; i < 8; ++i) {
        h = (h ^ ((seed >> (8 * i)) & 0xffu)) * 0x100000001b3ULL;
    }
    for (unsigned half = 0; half < 2; ++half) {
        for (const char *c = label; *c; ++c) {
            h = (h ^ static_cast<uint8_t>(*c)) * 0x100000001b3ULL;
        }
        h = (h ^ half) * 0x100000001b3ULL;
        for (unsigned i = 0; i < 8; ++i) {
            u[half * 8 + i] = static_cast<uint8_t>(h >> (8 * i));
        }
    }
    u[6] = static_cast<uint8_t>((u[6] & 0x0fu) | 0x50u);
    u[8] = static_cast<uint8_t>((u[8] & 0x3fu) | 0x80u);
    snprintf(out, 37, "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
             u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7],
             u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
}

IORegistryEntry *findEventDriver(IORegistryEntry *parent, unsigned depth) {
    if (!parent || !depth) return nullptr;
    OSIterator *it = parent->getChildIterator(gIOServicePlane);
    if (!it) return nullptr;
    IORegistryEntry *found = nullptr;
    while (OSObject *child = it->getNextObject()) {
        IORegistryEntry *entry = OSDynamicCast(IORegistryEntry, child);
        if (!entry) continue;
        if (entry->metaCast("IOHIDEventDriver") || entry->metaCast("IOHIDEventService")) {
            found = entry;
            break;
        }
        if ((found = findEventDriver(entry, depth - 1)) != nullptr) break;
    }
    it->release();
    return found;
}

static char gDisplayUuid[37] = {};
static char gMatchedDriverName[64] = "(none)";
static volatile uint32_t gActiveMode = 2; // default 2=mouse (overridden by boot-arg touchmode=1); 1=touch, 3=both, 4=trackpad
static volatile uint32_t gModeSeq = 1;    // increments on every mode change (4f toggle, serial, HID setReport)
static volatile uint32_t gActionSeq = 0;  // increments on system gesture actions forwarded to userland (ShowDesktop/Launchpad)
static volatile uint32_t gSmartZoomed = 0;
static volatile uint32_t gMetaReady = 0;
static volatile uint32_t gMouseSpawning = 0;
static volatile uint32_t gDriverMatched = 0;
static opd2515_touch::GestureConfig gActiveCfg = opd2515_touch::defaultGestureConfig();
static volatile uint32_t gCfgSeq = 0;     // seqlock-style version for lock-free config sync into gGesture
static volatile uint32_t gCtrlGetCount = 0;
static volatile uint32_t gCtrlSetCount = 0;

// Virtual Keyboard Report ID 7 injection telemetry & atomic 2D physical sensor direct-touch rect
static volatile uint32_t gKbdInjectSetCnt  = 0;
static volatile uint32_t gKbdInjectDropCnt = 0;
static volatile uint32_t gKbdInjectErrCnt  = 0;
static volatile uint32_t gKbdWdogReleases  = 0;
static volatile uint32_t gKbdActiveMods    = 0;
static volatile uint64_t gKbdActiveKeysPacked  = 0;
static volatile uint64_t gKbdDirectRectPacked  = 0;
static volatile uint64_t gKbdDirectRect2Packed = 0;

// Forward declarations for async keyboard / mode notifications via kbdWorkerThread
static bool kbdEnqueue(uint8_t type, uint8_t mods, uint16_t usage);
static bool kbdEnqueue6(uint8_t mods, const uint8_t keys[opd2515_kbd::kKbdMaxKeys]);
static void applyModeChangeInternal(uint32_t mode, const char *source);
static IOReturn handleKbdInjectSetReport(IOMemoryDescriptor *report);

bool hasExpectedDisplayProps(IORegistryEntry *driver, uint32_t expectedUsage = 0x04u) {
    OSObject *pageObj = driver->copyProperty("PrimaryUsagePage");
    OSObject *usageObj = driver->copyProperty("PrimaryUsage");
    OSObject *uuidObj = driver->copyProperty("displayUUID");
    OSNumber *page = OSDynamicCast(OSNumber, pageObj);
    OSNumber *usage = OSDynamicCast(OSNumber, usageObj);
    OSString *uuid = OSDynamicCast(OSString, uuidObj);
    bool ok = page && usage && uuid &&
              page->unsigned32BitValue() == 0x0du &&
              usage->unsigned32BitValue() == expectedUsage &&
              strcmp(uuid->getCStringNoCopy(), gDisplayUuid) == 0;
    OSSafeReleaseNULL(uuidObj);
    OSSafeReleaseNULL(usageObj);
    OSSafeReleaseNULL(pageObj);
    return ok;
}

void propagateDisplayProps(IORegistryEntry *driver, uint32_t expectedUsage = 0x04u) {
    if (!driver) return;
    driver->setProperty("Built-In", kOSBooleanTrue);
    driver->setProperty("DisplayIntegrated", kOSBooleanTrue);
    driver->setProperty("displayUUID", gDisplayUuid);
    driver->setProperty("PrimaryUsagePage", static_cast<unsigned long long>(0x0d), 32);
    driver->setProperty("PrimaryUsage", static_cast<unsigned long long>(expectedUsage), 32);
    if (IORegistryEntry *iface = driver->getParentEntry(gIOServicePlane)) {
        iface->setProperty("Built-In", kOSBooleanTrue);
        iface->setProperty("DisplayIntegrated", kOSBooleanTrue);
        iface->setProperty("displayUUID", gDisplayUuid);
        iface->setProperty("PrimaryUsagePage", static_cast<unsigned long long>(0x0d), 32);
        iface->setProperty("PrimaryUsage", static_cast<unsigned long long>(expectedUsage), 32);
    }
}

struct DisplayGuardCtx {
    IORegistryEntry *dev;
    uint32_t usage;
    const char *label;
    bool setMatched;
};

static DisplayGuardCtx gTouchGuardCtx  = { nullptr, 0x04u, "touch",  true  };
static DisplayGuardCtx gStylusGuardCtx = { nullptr, 0x02u, "stylus", false };

// Idempotent guard: only writes displayUUID / PrimaryUsagePage(0x0d, usage) if missing or overwritten!
// Never spams setProperty (avoids IOKit matching storms during boot).
void eventDriverGuardThread(void *ctx, wait_result_t) {
    DisplayGuardCtx *g = static_cast<DisplayGuardCtx *>(ctx);
    if (!g || !g->dev) return;
    bool announced = false;
    unsigned stopAt = 120000;
    for (unsigned ms = 0; ms < stopAt; ms += 100) {
        if (IORegistryEntry *drv = findEventDriver(g->dev, 4)) {
            if (g->setMatched) __atomic_store_n(&gDriverMatched, 1u, __ATOMIC_RELEASE);
            if (!hasExpectedDisplayProps(drv, g->usage)) {
                propagateDisplayProps(drv, g->usage);
                if (g->setMatched) {
                    strlcpy(gMatchedDriverName, drv->getMetaClass()->getClassName(), sizeof(gMatchedDriverName));
                }
                if (!announced) {
                    announced = true;
                    IOLog("OPD2515-HID(%s): matched %s '%s' at +%u ms (PU=0x%x displayUUID=%s)\n",
                          g->label, drv->getMetaClass()->getClassName(), drv->getName(), ms, g->usage, gDisplayUuid);
                }
            }
            IOService *svc = OSDynamicCast(IOService, drv);
            if (stopAt == 120000 && svc && (svc->getState() & kIOServiceRegisteredState) && ms + 5000 < stopAt) {
                stopAt = ms + 5000;
            }
        }
        IOSleep(100);
    }
}

void dumpEntryTree(IORegistryEntry *entry, unsigned depth) {
    if (!entry || depth > 4) return;
    OSObject *bi = entry->copyProperty("Built-In");
    OSObject *di = entry->copyProperty("DisplayIntegrated");
    OSObject *uu = entry->copyProperty("displayUUID");
    OSObject *pp = entry->copyProperty("PrimaryUsagePage");
    OSObject *pu = entry->copyProperty("PrimaryUsage");
    OSNumber *ppn = OSDynamicCast(OSNumber, pp);
    OSNumber *pun = OSDynamicCast(OSNumber, pu);
    OSString *uus = OSDynamicCast(OSString, uu);
    sm8845_usbcon_printf("  %*s%s [%s] BI=%d DI=%d PP=0x%x PU=0x%x uuid=%s\r\n",
                         static_cast<int>(depth * 2), "",
                         entry->getName(),
                         entry->getMetaClass()->getClassName(),
                         bi == kOSBooleanTrue ? 1 : 0,
                         di == kOSBooleanTrue ? 1 : 0,
                         ppn ? ppn->unsigned32BitValue() : 0u,
                         pun ? pun->unsigned32BitValue() : 0u,
                         uus ? uus->getCStringNoCopy() : "-");
    OSSafeReleaseNULL(pu);
    OSSafeReleaseNULL(pp);
    OSSafeReleaseNULL(uu);
    OSSafeReleaseNULL(di);
    OSSafeReleaseNULL(bi);

    if (OSIterator *it = entry->getChildIterator(gIOServicePlane)) {
        while (OSObject *child = it->getNextObject()) {
            if (IORegistryEntry *next = OSDynamicCast(IORegistryEntry, child)) {
                dumpEntryTree(next, depth + 1);
            }
        }
        it->release();
    }
}

} // namespace

class Opd2515TouchHid : public IOHIDDevice {
    OSDeclareDefaultStructors(Opd2515TouchHid)

    IOWorkLoop *inputLoop = nullptr;
    IOCommandGate *gate = nullptr;
    IOBufferMemoryDescriptor *inputReport = nullptr;
    DeviceKind kind = kDevTouch;
    bool gateAdded = false;
    bool stopping = false;
    bool reporting = false;
    uint32_t reportsSent = 0;
    uint32_t reportErrors = 0;
    IOReturn lastRc = kIOReturnSuccess;
    int32_t lastMouseX = 840;
    int32_t lastMouseY = 1260;
    uint8_t lastTpButtons = 0;
    uint8_t lastStylusFlags = 0;
    opd2515_touch::TouchSlotState slotState = {};

    const char *kindName() const {
        switch (kind) {
            case kDevMouse:    return "mouse";
            case kDevKeyboard: return "kbd";
            case kDevTrackpad: return "trackpad";
            case kDevControl:  return "ctrl";
            case kDevStylus:   return "stylus";
            default:           return "touch";
        }
    }

    static IOReturn submitAction(OSObject *owner, void *bytes, void *length, void *, void *) {
        Opd2515TouchHid *self = OSDynamicCast(Opd2515TouchHid, owner);
        if (!self) return kIOReturnBadArgument;
        uintptr_t len = reinterpret_cast<uintptr_t>(length);
        bool lenOk = false;
        if (self->kind == kDevMouse)         lenOk = (len == kMouseReportLen);
        else if (self->kind == kDevKeyboard) lenOk = (len == kKbdReportLen || len == kConsumerReportLen);
        else if (self->kind == kDevTrackpad) lenOk = (len == kTrackpadReportLen);
        else if (self->kind == kDevStylus)   lenOk = (len == kStylusReportLen);
        else                                 lenOk = (len == kTouchReportLen);
        if (self->stopping || self->reporting) return kIOReturnNotReady;
        if (!self->inputReport || !lenOk) return kIOReturnBadArgument;
        self->reporting = true;
        self->inputReport->setLength(len);
        IOReturn rc = (self->inputReport->writeBytes(0, bytes, len) == len)
            ? self->handleReport(self->inputReport, kIOHIDReportTypeInput, 0)
            : kIOReturnNoSpace;
        self->reporting = false;
        self->lastRc = rc;
        if (rc == kIOReturnSuccess) {
            self->reportsSent++;
            if (self->reportsSent == 1 || self->reportsSent == 10 || (self->reportsSent % 200u) == 0) {
                IOLog("OPD2515-HID(%s): handleReport ok (sent=%u err=%u)\n",
                      self->kindName(), self->reportsSent, self->reportErrors);
            }
        } else {
            self->reportErrors++;
            if (self->reportErrors <= 5) {
                IOLog("OPD2515-HID(%s): handleReport failed rc=0x%x (sent=%u err=%u)\n",
                      self->kindName(), rc, self->reportsSent, self->reportErrors);
            }
        }
        return rc;
    }

public:
    using IOHIDDevice::getReport;
    using IOHIDDevice::setReport;

    void setDeviceKind(DeviceKind k) { kind = k; }
    DeviceKind getDeviceKind() const { return kind; }
    uint32_t getSent() const { return reportsSent; }
    uint32_t getErrors() const { return reportErrors; }
    IOReturn getLastRc() const { return lastRc; }
    uint8_t getLastTpButtons() const { return __atomic_load_n(&lastTpButtons, __ATOMIC_ACQUIRE); }
    uint8_t getLastStylusFlags() const { return __atomic_load_n(&lastStylusFlags, __ATOMIC_ACQUIRE); }

    void sendTouchFrame(uint32_t count, const int32_t *xs, const int32_t *ys, const int32_t *ids,
                        const int32_t *ws = nullptr, uint64_t captureAbs = 0ULL,
                        const uint8_t *ew = nullptr, const uint8_t *eh = nullptr,
                        uint32_t cancelMask = 0u) {
        if (!gate || stopping || kind != kDevTouch) return;
        const uint64_t stampAbs = (captureAbs != 0ULL) ? captureAbs : mach_absolute_time();
        uint64_t ns = 0ULL;
        absolutetime_to_nanoseconds(stampAbs, &ns);
        uint16_t scanTime100us = static_cast<uint16_t>((ns / 100000ULL) & 0xffffu);
        uint8_t report[kTouchReportLen] = {};
        if (!opd2515_touch::encodeTouchReportEx(slotState, count, xs, ys, ids, ws,
                                                ew, eh, cancelMask, scanTime100us, report)) {
            return;
        }
        const uint64_t now = mach_absolute_time();
        __atomic_store_n(&opd2515_ui_hid_abs, now, __ATOMIC_RELEASE);
        __atomic_store_n(&opd2515_last_hid_inject_us, ns / 1000ULL, __ATOMIC_RELEASE);
        opd2515_gov_wake_on_input(now);
        gate->runAction(&Opd2515TouchHid::submitAction, report, reinterpret_cast<void *>(uintptr_t(kTouchReportLen)));
    }

    void sendTouchCancelFrame(uint64_t captureAbs = 0ULL) {
        if (!gate || stopping || kind != kDevTouch) return;
        const uint64_t stampAbs = (captureAbs != 0ULL) ? captureAbs : mach_absolute_time();
        uint64_t ns = 0ULL;
        absolutetime_to_nanoseconds(stampAbs, &ns);
        uint16_t scanTime100us = static_cast<uint16_t>((ns / 100000ULL) & 0xffffu);
        uint8_t report[kTouchReportLen] = {};
        if (!opd2515_touch::encodeTouchCancelReport(slotState, scanTime100us, report)) {
            return;
        }
        gate->runAction(&Opd2515TouchHid::submitAction, report, reinterpret_cast<void *>(uintptr_t(kTouchReportLen)));
    }

    void sendMouseReport(uint8_t buttons, int32_t x, int32_t y, int8_t wheel = 0) {
        if (!gate || stopping || kind != kDevMouse) return;
        if (x < 0) x = 0; else if (x > 1679) x = 1679;
        if (y < 0) y = 0; else if (y > 2519) y = 2519;
        lastMouseX = x;
        lastMouseY = y;
        uint8_t report[kMouseReportLen] = {
            kMouseReportId,
            static_cast<uint8_t>(buttons & 0x07u),
            static_cast<uint8_t>(x & 0xff),
            static_cast<uint8_t>((x >> 8) & 0xff),
            static_cast<uint8_t>(y & 0xff),
            static_cast<uint8_t>((y >> 8) & 0xff),
            static_cast<uint8_t>(wheel),
        };
        uint64_t now = mach_absolute_time(), ns = 0ULL;
        absolutetime_to_nanoseconds(now, &ns);
        __atomic_store_n(&opd2515_ui_hid_abs, now, __ATOMIC_RELEASE);
        __atomic_store_n(&opd2515_last_hid_inject_us, ns / 1000ULL, __ATOMIC_RELEASE);
        gate->runAction(&Opd2515TouchHid::submitAction, report, reinterpret_cast<void *>(uintptr_t(kMouseReportLen)));
    }

    void sendTrackpadReport(uint8_t buttons, int16_t dx, int16_t dy, int8_t scrollV, int8_t scrollH) {
        if (!gate || stopping || kind != kDevTrackpad) return;
        const uint8_t masked = static_cast<uint8_t>(buttons & 0x07u);
        uint8_t report[kTrackpadReportLen] = {};
        opd2515_touch::encodeTrackpadReport(masked, dx, dy, scrollV, scrollH, report);
        __atomic_store_n(&lastTpButtons, masked, __ATOMIC_RELEASE);
        uint64_t now = mach_absolute_time(), ns = 0ULL;
        absolutetime_to_nanoseconds(now, &ns);
        __atomic_store_n(&opd2515_ui_hid_abs, now, __ATOMIC_RELEASE);
        __atomic_store_n(&opd2515_last_hid_inject_us, ns / 1000ULL, __ATOMIC_RELEASE);
        gate->runAction(&Opd2515TouchHid::submitAction, report, reinterpret_cast<void *>(uintptr_t(kTrackpadReportLen)));
    }

    void sendMouseFrame(bool pressed, int32_t x, int32_t y) {
        if (!pressed) {
            sendMouseReport(0u, lastMouseX, lastMouseY, 0);
        } else {
            sendMouseReport(1u, x, y, 0);
        }
    }

    void sendKeyReport(uint8_t mods, uint8_t usage) {
        if (!gate || stopping || kind != kDevKeyboard) return;
        uint8_t report[kKbdReportLen] = {
            kKbdReportId, mods, 0, usage, 0, 0, 0, 0, 0
        };
        gate->runAction(&Opd2515TouchHid::submitAction, report, reinterpret_cast<void *>(uintptr_t(kKbdReportLen)));
        __atomic_store_n(&opd2515_ui_hid_abs, mach_absolute_time(), __ATOMIC_RELEASE);
    }

    void sendKeyReport6(uint8_t mods, const uint8_t keys[opd2515_kbd::kKbdMaxKeys]) {
        if (!gate || stopping || kind != kDevKeyboard) return;
        uint8_t report[kKbdReportLen] = {
            kKbdReportId, mods, 0,
            static_cast<uint8_t>(keys ? keys[0] : 0u), static_cast<uint8_t>(keys ? keys[1] : 0u), static_cast<uint8_t>(keys ? keys[2] : 0u),
            static_cast<uint8_t>(keys ? keys[3] : 0u), static_cast<uint8_t>(keys ? keys[4] : 0u), static_cast<uint8_t>(keys ? keys[5] : 0u)
        };
        uint64_t now = mach_absolute_time(), ns = 0ULL;
        absolutetime_to_nanoseconds(now, &ns);
        __atomic_store_n(&opd2515_ui_hid_abs, now, __ATOMIC_RELEASE);
        __atomic_store_n(&opd2515_last_hid_inject_us, ns / 1000ULL, __ATOMIC_RELEASE);
        gate->runAction(&Opd2515TouchHid::submitAction, report, reinterpret_cast<void *>(uintptr_t(kKbdReportLen)));
    }

    void sendConsumerReport(uint16_t usage) {
        if (!gate || stopping || kind != kDevKeyboard) return;
        uint8_t report[kConsumerReportLen] = {
            kConsumerReportId,
            static_cast<uint8_t>(usage & 0xffu),
            static_cast<uint8_t>((usage >> 8) & 0xffu),
        };
        gate->runAction(&Opd2515TouchHid::submitAction, report, reinterpret_cast<void *>(uintptr_t(kConsumerReportLen)));
    }

    void sendStylusReport(const uint8_t report[kStylusReportLen], uint64_t captureAbs = 0ULL) {
        if (!gate || stopping || kind != kDevStylus || !report) return;
        const uint64_t now = mach_absolute_time();
        uint64_t ns = 0ULL;
        absolutetime_to_nanoseconds(captureAbs ? captureAbs : now, &ns);
        __atomic_store_n(&opd2515_ui_hid_abs, now, __ATOMIC_RELEASE);
        __atomic_store_n(&opd2515_last_hid_inject_us, ns / 1000ULL, __ATOMIC_RELEASE);
        uint8_t buf[kStylusReportLen];
        memcpy(buf, report, kStylusReportLen);
        __atomic_store_n(&lastStylusFlags, buf[1], __ATOMIC_RELEASE);
        gate->runAction(&Opd2515TouchHid::submitAction, buf, reinterpret_cast<void *>(uintptr_t(kStylusReportLen)));
    }

    IOWorkLoop *getWorkLoop() const override { return inputLoop; }
    OSString *newTransportString() const override {
        return OSString::withCString(kind == kDevKeyboard ? "USB" : "SPI");
    }
    OSString *newManufacturerString() const override {
        return OSString::withCString(kind == kDevKeyboard ? "OPD2515" : "Goodix");
    }
    OSString *newProductString() const override {
        if (kind == kDevKeyboard) return OSString::withCString("OPD2515 Virtual Keyboard");
        if (kind == kDevMouse)    return OSString::withCString("OPD2515 GT9966 AbsPointer");
        if (kind == kDevTrackpad) return OSString::withCString("OPD2515 GT9966 VirtualTrackpad");
        if (kind == kDevControl)  return OSString::withCString("OPD2515 Touch Control");
        if (kind == kDevStylus)   return OSString::withCString("OPD2515 GT9966 Stylus");
        return OSString::withCString("OPD2515 GT9966 TouchScreen");
    }
    OSNumber *newVendorIDNumber() const override {
        // 0x0627:0x0001 (country 0) is pre-seeded as ANSI in com.apple.keyboardtype.plist,
        // preventing macOS Keyboard Setup Assistant from popping up.
        return OSNumber::withNumber(kind == kDevKeyboard ? 0x0627u : 0x27c6u, 32);
    }
    OSNumber *newProductIDNumber() const override {
        if (kind == kDevKeyboard) return OSNumber::withNumber(0x0001u, 32);
        if (kind == kDevTrackpad) return OSNumber::withNumber(0x9968u, 32);
        if (kind == kDevControl)  return OSNumber::withNumber(0x9969u, 32);
        if (kind == kDevStylus)   return OSNumber::withNumber(0x996au, 32);
        return OSNumber::withNumber(kind == kDevMouse ? 0x9967u : 0x9966u, 32);
    }

    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override {
        if (!out) return kIOReturnBadArgument;
        if (kind == kDevKeyboard) {
            *out = IOBufferMemoryDescriptor::withBytes(kKeyboardDescriptor, sizeof(kKeyboardDescriptor), kIODirectionNone);
        } else if (kind == kDevMouse) {
            *out = IOBufferMemoryDescriptor::withBytes(kAbsMouseDescriptor, sizeof(kAbsMouseDescriptor), kIODirectionNone);
        } else if (kind == kDevTrackpad) {
            *out = IOBufferMemoryDescriptor::withBytes(kRelTrackpadDescriptor, sizeof(kRelTrackpadDescriptor), kIODirectionNone);
        } else if (kind == kDevControl) {
            *out = IOBufferMemoryDescriptor::withBytes(kVendorCtrlDescriptor, sizeof(kVendorCtrlDescriptor), kIODirectionNone);
        } else if (kind == kDevStylus) {
            *out = IOBufferMemoryDescriptor::withBytes(kStylusDescriptor, sizeof(kStylusDescriptor), kIODirectionNone);
        } else {
            *out = IOBufferMemoryDescriptor::withBytes(kTouchDescriptor, sizeof(kTouchDescriptor), kIODirectionNone);
        }
        return *out ? kIOReturnSuccess : kIOReturnNoMemory;
    }

    IOReturn getReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) override {
        if (!report || type != kIOHIDReportTypeFeature) return kIOReturnUnsupported;
        uint8_t id = static_cast<uint8_t>(options & 0xffu);
        if (kind == kDevTouch && id == kTouchReportId) {
            uint8_t feat[2] = { kTouchReportId, kMaxContacts };
            return report->writeBytes(0, feat, sizeof(feat)) == sizeof(feat) ? kIOReturnSuccess : kIOReturnNoSpace;
        }
        if ((kind == kDevControl || kind == kDevTrackpad) && id == opd2515_touch::kTouchCtrlReportId) {
            uint8_t pkt[opd2515_touch::kTouchCtrlReportLen] = {};
            uint32_t mode = __atomic_load_n(&gActiveMode, __ATOMIC_ACQUIRE);
            uint32_t seq  = __atomic_load_n(&gModeSeq, __ATOMIC_ACQUIRE);
            opd2515_touch::GestureConfig cfg = gActiveCfg;
            uint32_t oseq = 0u;
            int32_t imuO = opd2515_sensors_get_orient(&oseq);
            cfg.imuValid  = (imuO >= 0 && imuO <= 3);
            cfg.imuOrient = cfg.imuValid ? static_cast<uint8_t>(imuO) : 0u;
            opd2515_touch::encodeTouchControlReport(
                mode, seq, cfg,
                opd2515_touch::kCtrlApplyMode | opd2515_touch::kCtrlApplyConfig | opd2515_touch::kCtrlApplyRotation,
                pkt);
            const IOByteCount cap = report->getLength();
            if (cap >= sizeof(pkt)) {
                if (report->writeBytes(0, pkt, sizeof(pkt)) != sizeof(pkt)) return kIOReturnNoSpace;
                __atomic_fetch_add(&gCtrlGetCount, 1u, __ATOMIC_RELAXED);
                return kIOReturnSuccess;
            }
            if (cap == sizeof(pkt) - 1u) {
                if (report->writeBytes(0, pkt + 1, sizeof(pkt) - 1u) != sizeof(pkt) - 1u) return kIOReturnNoSpace;
                __atomic_fetch_add(&gCtrlGetCount, 1u, __ATOMIC_RELAXED);
                return kIOReturnSuccess;
            }
            return kIOReturnNoSpace;
        }
        if (kind == kDevControl && id == opd2515_kbd::kKbdInjectReportId) {
            uint8_t pkt[opd2515_kbd::kKbdInjectReportLen] = {};
            uint8_t keys[opd2515_kbd::kKbdMaxKeys] = {};
            uint8_t mods = static_cast<uint8_t>(__atomic_load_n(&gKbdActiveMods, __ATOMIC_ACQUIRE) & 0xffu);
            opd2515_kbd::unpackKeys6(__atomic_load_n(&gKbdActiveKeysPacked, __ATOMIC_ACQUIRE), keys);
            opd2515_kbd::encodeKbdSetKeyState(mods, keys, opd2515_kbd::kKbdMaxKeys, pkt);
            const IOByteCount cap = report->getLength();
            if (cap >= sizeof(pkt)) {
                return report->writeBytes(0, pkt, sizeof(pkt)) == sizeof(pkt) ? kIOReturnSuccess : kIOReturnNoSpace;
            }
            if (cap == sizeof(pkt) - 1u) {
                return report->writeBytes(0, pkt + 1, sizeof(pkt) - 1u) == sizeof(pkt) - 1u ? kIOReturnSuccess : kIOReturnNoSpace;
            }
            return kIOReturnNoSpace;
        }
        return kIOReturnUnsupported;
    }

    IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) override {
        if (kind == kDevKeyboard && type == kIOHIDReportTypeOutput) return kIOReturnSuccess;
        if ((kind == kDevControl || kind == kDevTrackpad) && type == kIOHIDReportTypeFeature && report) {
            uint8_t id = static_cast<uint8_t>(options & 0xffu);
            if (kind == kDevControl && id == opd2515_kbd::kKbdInjectReportId) {
                return handleKbdInjectSetReport(report);
            }
            if (id != opd2515_touch::kTouchCtrlReportId) return kIOReturnUnsupported;
            uint8_t pkt[opd2515_touch::kTouchCtrlReportLen] = {};
            const IOByteCount len = report->getLength();
            if (len >= sizeof(pkt)) {
                if (report->readBytes(0, pkt, sizeof(pkt)) != sizeof(pkt)) return kIOReturnBadArgument;
            } else if (len == sizeof(pkt) - 1u) {
                pkt[0] = opd2515_touch::kTouchCtrlReportId;
                if (report->readBytes(0, pkt + 1, sizeof(pkt) - 1u) != sizeof(pkt) - 1u) return kIOReturnBadArgument;
            } else {
                return kIOReturnBadArgument;
            }
            opd2515_touch::TouchControlDecoded dec = {};
            if (!opd2515_touch::decodeTouchControlReport(pkt, gActiveCfg, dec)) {
                return kIOReturnBadArgument;
            }
            if ((dec.applyMask & (opd2515_touch::kCtrlApplyConfig | opd2515_touch::kCtrlApplyRotation)) != 0u) {
                gActiveCfg = dec.cfg;
                __atomic_add_fetch(&gCfgSeq, 1u, __ATOMIC_RELEASE);
                if ((dec.applyMask & opd2515_touch::kCtrlApplyRotation) != 0u) {
                    setProperty("Opd2515DisplayRotation", static_cast<unsigned long long>(dec.cfg.displayRotation & 3u), 32);
                    __atomic_store_n(&opd2515_touch_rotation, dec.cfg.displayRotation & 3u, __ATOMIC_RELEASE);
                    opd2515_buttons_set_display_rotation(dec.cfg.displayRotation, dec.cfg.dynamicVolumeKeys ? 1 : 0);
                }
            }
            if ((dec.applyMask & opd2515_touch::kCtrlApplyMode) != 0u) {
                applyModeChangeInternal(dec.mode, "hid");
            }
            __atomic_fetch_add(&gCtrlSetCount, 1u, __ATOMIC_RELAXED);
            return kIOReturnSuccess;
        }
        return kIOReturnUnsupported;
    }

    void publishModeProps(uint32_t mode, uint32_t seq) {
        if ((kind != kDevTrackpad && kind != kDevControl) || stopping) return;
        setProperty("Opd2515TouchMode", static_cast<unsigned long long>(mode), 32);
        setProperty("Opd2515TouchModeSeq", static_cast<unsigned long long>(seq), 32);
        messageClients(kIOMessageServicePropertyChange);
    }

    void publishGestureActionProp(uint32_t action, uint32_t seq) {
        if (kind != kDevControl || stopping) return;
        setProperty("Opd2515GestureAction", static_cast<unsigned long long>(action), 32);
        setProperty("Opd2515GestureActionSeq", static_cast<unsigned long long>(seq), 32);
        messageClients(kIOMessageServicePropertyChange);
    }

    void publishOrientProps(int32_t orient, uint32_t seq) {
        if (kind != kDevControl || stopping) return;
        setProperty("Opd2515Orient", static_cast<unsigned long long>(static_cast<uint32_t>(orient)), 32);
        setProperty("Opd2515OrientSeq", static_cast<unsigned long long>(seq), 32);
        messageClients(kIOMessageServicePropertyChange);
    }

    bool start(IOService *provider) override {
        inputLoop = IOWorkLoop::workLoop();
        if (!inputLoop) return false;
        gate = IOCommandGate::commandGate(this);
        if (!gate || inputLoop->addEventSource(gate) != kIOReturnSuccess) return false;
        gateAdded = true;
        uint32_t cap = kTouchReportLen;
        if (kind == kDevMouse)    cap = kMouseReportLen;
        if (kind == kDevKeyboard) cap = kKbdReportLen;
        if (kind == kDevTrackpad) cap = kTrackpadReportLen;
        if (kind == kDevStylus)   cap = kStylusReportLen;
        inputReport = IOBufferMemoryDescriptor::withCapacity(cap, kIODirectionNone);
        if (!inputReport) return false;

        setProperty("HIDDefaultBehavior", kOSBooleanTrue);
        if (kind == kDevTouch || kind == kDevStylus) {
            if (gDisplayUuid[0] == '\0') computeDisplayUuid(gDisplayUuid);
            setProperty("Built-In", kOSBooleanTrue);
            setProperty("DisplayIntegrated", kOSBooleanTrue);
            setProperty("DigitizerCollectionDispatch", kOSBooleanTrue);
            setProperty("displayUUID", gDisplayUuid);
        } else if (kind == kDevTrackpad) {
            // Expose standard PreferencePanesSupport bit-19 (0x80000) matching tags so native
            // macOS System Settings -> Trackpad unlocks cleanly without faking AppleMultitouchDevice.
            setProperty("ApplePreferenceIdentifier", "com.apple.AppleMultitouchTrackpad");
            setProperty("ApplePreferenceCapability", static_cast<unsigned long long>(2), 32);
            setProperty("TrackpadMomentumScroll", kOSBooleanTrue);
            setProperty("Opd2515TouchMode", static_cast<unsigned long long>(__atomic_load_n(&gActiveMode, __ATOMIC_ACQUIRE)), 32);
            setProperty("Opd2515TouchModeSeq", static_cast<unsigned long long>(__atomic_load_n(&gModeSeq, __ATOMIC_ACQUIRE)), 32);
        } else if (kind == kDevControl) {
            setProperty("Opd2515TouchMode", static_cast<unsigned long long>(__atomic_load_n(&gActiveMode, __ATOMIC_ACQUIRE)), 32);
            setProperty("Opd2515TouchModeSeq", static_cast<unsigned long long>(__atomic_load_n(&gModeSeq, __ATOMIC_ACQUIRE)), 32);
            uint32_t oseq = 0u;
            int32_t curO = opd2515_sensors_get_orient(&oseq);
            setProperty("Opd2515Orient", static_cast<unsigned long long>(static_cast<uint32_t>(curO)), 32);
            setProperty("Opd2515OrientSeq", static_cast<unsigned long long>(oseq), 32);
            setProperty("Opd2515DisplayRotation", static_cast<unsigned long long>(gActiveCfg.displayRotation & 3u), 32);
        } else if (kind == kDevKeyboard) {
            setProperty("CountryCode", static_cast<unsigned long long>(0), 32);
        }

        if (!IOHIDDevice::start(provider)) return false;

        if (kind == kDevTouch || kind == kDevStylus) {
            DisplayGuardCtx *gctx = (kind == kDevStylus) ? &gStylusGuardCtx : &gTouchGuardCtx;
            gctx->dev = this;
            thread_t guard = nullptr;
            if (kernel_thread_start(eventDriverGuardThread, gctx, &guard) == KERN_SUCCESS) {
                thread_deallocate(guard);
            }
            if (kind == kDevStylus) {
                IOLog("OPD2515-HID: Opd2515TouchHid(stylus) started (26880x40320 Pen/Stylus, displayUUID=%s)\n", gDisplayUuid);
            } else {
                IOLog("OPD2515-HID: Opd2515TouchHid(touch) started (1680x2520, displayUUID=%s)\n", gDisplayUuid);
            }
        } else if (kind == kDevMouse) {
            IOLog("OPD2515-HID: Opd2515TouchHid(mouse) started (1680x2520 AbsPointer)\n");
        } else if (kind == kDevTrackpad) {
            IOLog("OPD2515-HID: Opd2515TouchHid(trackpad) started (Rel X/Y + Wheel + AC Pan)\n");
        } else if (kind == kDevControl) {
            IOLog("OPD2515-HID: Opd2515TouchHid(ctrl) started (VID 0x27c6 PID 0x9969 Vendor 0xFF00 Feature ID 6+7)\n");
        } else {
            IOLog("OPD2515-HID: Opd2515TouchHid(kbd) started (VID 0x0627 PID 0x0001 ANSI Keyboard + Consumer)\n");
        }
        return true;
    }

    void stop(IOService *provider) override {
        if (gateAdded) {
            gate->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
                static_cast<Opd2515TouchHid *>(owner)->stopping = true;
                return kIOReturnSuccess;
            });
        }
        IOHIDDevice::stop(provider);
    }

    void free() override {
        if (gateAdded) inputLoop->removeEventSource(gate);
        OSSafeReleaseNULL(inputReport);
        OSSafeReleaseNULL(gate);
        OSSafeReleaseNULL(inputLoop);
        IOHIDDevice::free();
    }
};

OSDefineMetaClassAndStructors(Opd2515TouchHid, IOHIDDevice)

namespace {

volatile uint32_t gHidStarted = 0;
volatile uint32_t gKbdCmdRegistered = 0;
Opd2515TouchHid *volatile gTouchDev    = nullptr;
Opd2515TouchHid *volatile gMouseDev    = nullptr;
Opd2515TouchHid *volatile gKbdDev      = nullptr;
Opd2515TouchHid *volatile gTrackpadDev = nullptr;
Opd2515TouchHid *volatile gCtrlDev     = nullptr;
Opd2515TouchHid *volatile gStylusDev   = nullptr;
static volatile uint64_t gStylusActiveAbs      = 0ULL;
static volatile uint32_t gStylusCancelledTouch = 0u;
static volatile uint32_t gStylusPalmDrops      = 0u;
static volatile uint32_t gTpOrphanReleases     = 0u;
static volatile uint32_t gStylusTipDownCnt     = 0u;
static volatile uint32_t gStylusTipUpCnt       = 0u;
static volatile uint32_t gStylusPrevFlags      = 0u;
static volatile uint32_t gStylusMirrorActive   = 0u;
static volatile uint32_t gStylusPenClickMode   = 1u; // 0=native stylus only, 1=mirror tip to touch (default: matches Apple Pencil tap-to-click), 2=mirror tip to touch in trackpad mode
static volatile uint32_t gStylusPenPalmMode    = 2u; // 0=off, 1=tipDown only (+150ms tail), 2=inRange (+150ms tail)
static constexpr uint64_t kStylusPalmRejectNs  = 150000000ULL; // 150 ms tail rejection
static opd2515_touch::TouchGestureEngine gGesture = {};
static opd2515_kbd::KbdTouchSplitState gKbdTouchSplit = {};
static uint32_t gAppliedCfgSeq = 0;
static volatile uint32_t gGestureNeedsTick = 0;

// Lock-protected MPSC ring buffer for asynchronous HID keyboard / consumer events
// (enqueued from usbcon, touch gestures, or Report ID 7 setReport; drained by kbdWorkerThread).
struct KbdEvent {
    uint8_t  type;  // 0=key tap, 1=consumer tap, 2=consumer level, 3=wake, 4=mode prop, 5=gesture action, 6=6KRO live state, 7=clear all
    uint8_t  mods;
    uint16_t usage;
    uint8_t  keys[opd2515_kbd::kKbdMaxKeys];
    uint64_t enqueueAbs;
};
constexpr uint32_t kKbdRingMask = 255u; // 256 slots
static KbdEvent gKbdRing[kKbdRingMask + 1u];
constexpr uint32_t kFastKbdRingMask = 63u; // 64 priority slots for real-time 6KRO (zero HoL blocking!)
static KbdEvent gFastKbdRing[kFastKbdRingMask + 1u];
static IOSimpleLock *gKbdRingLock = nullptr;
static volatile uint32_t gKbdHead = 0;
static volatile uint32_t gKbdTail = 0;
static volatile uint32_t gFastKbdHead = 0;
static volatile uint32_t gFastKbdTail = 0;
static uint32_t gKbdWakeEvent = 0;
static opd2515_touch::TouchPerfRing gKbdWakePerf = {};
static uint32_t gKbdWakeScratch[opd2515_touch::TouchPerfRing::kCap] = {};
static volatile uint32_t gKbdDropped = 0;
static volatile uint32_t gKeepaliveSec = 45u; // silent IOPMrootDomain::reportUserInput() keepalive (0=off)
static volatile uint32_t gKeepaliveCount = 0;
static volatile uint32_t gWakeCount = 0;
static opd2515_kbd::KbdWatchdogState gKbdWdog = {};

static uint64_t hidNowMs64() {
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

void reportPmUserActivity(const char *reason = "Opd2515UserActivity") {
    if (IOPMrootDomain *pm = IOService::getPMRootDomain()) {
        IOService *src = __atomic_load_n(&gKbdDev, __ATOMIC_ACQUIRE);
        if (!src) src = __atomic_load_n(&gTouchDev, __ATOMIC_ACQUIRE);
        if (src) pm->requestUserActive(src, reason);
    }
}

static bool kbdEnqueueEvent(const KbdEvent &evIn) {
    KbdEvent ev = evIn;
    ev.enqueueAbs = mach_absolute_time();
    const bool fast = (ev.type == 6u || ev.type == 7u);
    if (gKbdRingLock) IOSimpleLockLock(gKbdRingLock);
    if (fast) {
        uint32_t head = __atomic_load_n(&gFastKbdHead, __ATOMIC_RELAXED);
        uint32_t tail = __atomic_load_n(&gFastKbdTail, __ATOMIC_ACQUIRE);
        if ((head - tail) >= kFastKbdRingMask) {
            if (gKbdRingLock) IOSimpleLockUnlock(gKbdRingLock);
            __atomic_fetch_add(&gKbdDropped, 1u, __ATOMIC_RELAXED);
            return false;
        }
        gFastKbdRing[head & kFastKbdRingMask] = ev;
        __atomic_store_n(&gFastKbdHead, head + 1u, __ATOMIC_RELEASE);
    } else {
        uint32_t head = __atomic_load_n(&gKbdHead, __ATOMIC_RELAXED);
        uint32_t tail = __atomic_load_n(&gKbdTail, __ATOMIC_ACQUIRE);
        if ((head - tail) >= kKbdRingMask) {
            if (gKbdRingLock) IOSimpleLockUnlock(gKbdRingLock);
            __atomic_fetch_add(&gKbdDropped, 1u, __ATOMIC_RELAXED);
            return false;
        }
        gKbdRing[head & kKbdRingMask] = ev;
        __atomic_store_n(&gKbdHead, head + 1u, __ATOMIC_RELEASE);
    }
    if (gKbdRingLock) IOSimpleLockUnlock(gKbdRingLock);
    thread_wakeup(&gKbdWakeEvent);
    return true;
}

static bool kbdEnqueue(uint8_t type, uint8_t mods, uint16_t usage) {
    KbdEvent ev = {};
    ev.type = type;
    ev.mods = mods;
    ev.usage = usage;
    return kbdEnqueueEvent(ev);
}

static bool kbdEnqueue6(uint8_t mods, const uint8_t keys[opd2515_kbd::kKbdMaxKeys]) {
    KbdEvent ev = {};
    ev.type = 6u;
    ev.mods = mods;
    if (keys) memcpy(ev.keys, keys, opd2515_kbd::kKbdMaxKeys);
    return kbdEnqueueEvent(ev);
}

__attribute__((noinline))
static IOReturn handleKbdInjectSetReport(IOMemoryDescriptor *report) {
    uint8_t pkt[opd2515_kbd::kKbdInjectReportLen] = {};
    const IOByteCount len = report->getLength();
    if (len >= sizeof(pkt)) {
        if (report->readBytes(0, pkt, sizeof(pkt)) != sizeof(pkt)) {
            __atomic_fetch_add(&gKbdInjectErrCnt, 1u, __ATOMIC_RELAXED);
            return kIOReturnBadArgument;
        }
    } else if (len == sizeof(pkt) - 1u) {
        pkt[0] = opd2515_kbd::kKbdInjectReportId;
        if (report->readBytes(0, pkt + 1, sizeof(pkt) - 1u) != sizeof(pkt) - 1u) {
            __atomic_fetch_add(&gKbdInjectErrCnt, 1u, __ATOMIC_RELAXED);
            return kIOReturnBadArgument;
        }
    } else {
        __atomic_fetch_add(&gKbdInjectErrCnt, 1u, __ATOMIC_RELAXED);
        return kIOReturnBadArgument;
    }

    opd2515_kbd::KbdInjectDecoded dec = {};
    if (!opd2515_kbd::decodeKbdInjectReport(pkt, dec)) {
        __atomic_fetch_add(&gKbdInjectErrCnt, 1u, __ATOMIC_RELAXED);
        return kIOReturnBadArgument;
    }

    __atomic_fetch_add(&gKbdInjectSetCnt, 1u, __ATOMIC_RELAXED);
    switch (dec.op) {
        case opd2515_kbd::kKbdOpSetKeyState:
            if (!kbdEnqueue6(dec.mods, dec.keys)) {
                __atomic_fetch_add(&gKbdInjectDropCnt, 1u, __ATOMIC_RELAXED);
                return kIOReturnNoResources;
            }
            return kIOReturnSuccess;
        case opd2515_kbd::kKbdOpConsumerTap:
            if (!kbdEnqueue(1u, 0u, dec.consumerUsage)) {
                __atomic_fetch_add(&gKbdInjectDropCnt, 1u, __ATOMIC_RELAXED);
                return kIOReturnNoResources;
            }
            return kIOReturnSuccess;
        case opd2515_kbd::kKbdOpClearAll:
            if (!kbdEnqueue(7u, 0u, 0u)) {
                __atomic_fetch_add(&gKbdInjectDropCnt, 1u, __ATOMIC_RELAXED);
                return kIOReturnNoResources;
            }
            return kIOReturnSuccess;
        case opd2515_kbd::kKbdOpSetDirectRect: {
            const uint64_t packed = opd2515_kbd::packDirectRect(dec.rect);
            if (dec.rectFlags & opd2515_kbd::kKbdRectFlagSecondary) {
                __atomic_store_n(&gKbdDirectRect2Packed, packed, __ATOMIC_RELEASE);
            } else {
                __atomic_store_n(&gKbdDirectRectPacked, packed, __ATOMIC_RELEASE);
                if (packed == 0ULL) {
                    __atomic_store_n(&gKbdDirectRect2Packed, 0ULL, __ATOMIC_RELEASE);
                }
            }
            return kIOReturnSuccess;
        }
        default:
            __atomic_fetch_add(&gKbdInjectErrCnt, 1u, __ATOMIC_RELAXED);
            return kIOReturnBadArgument;
    }
}

static void checkKbdStuckKeyWatchdog(Opd2515TouchHid *k) {
    if (!gKbdWdog.hasActiveInput) return;
    if (opd2515_kbd::kbdWatchdogCheckTimeout(gKbdWdog, hidNowMs64())) {
        uint8_t zero[opd2515_kbd::kKbdMaxKeys] = {};
        if (k) k->sendKeyReport6(0u, zero);
        __atomic_store_n(&gKbdDirectRectPacked, 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&gKbdDirectRect2Packed, 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&gKbdActiveMods, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gKbdActiveKeysPacked, 0ULL, __ATOMIC_RELEASE);
        const uint32_t rel = __atomic_add_fetch(&gKbdWdogReleases, 1u, __ATOMIC_RELAXED);
        IOLog("OPD2515-HID(kbd): watchdog released stuck keys + cleared directRect (releases=%u)\n", rel);
        sm8845_usbcon_printf("[kbd] watchdog released stuck keys + cleared rect (releases=%u)\r\n", rel);
    }
}

void kbdWorkerThread(void *, wait_result_t) {
    uint64_t lastKeepaliveAbs = mach_absolute_time();
    uint64_t lastKbdPmMs = 0;
    opd2515_kbd::initKbdWatchdog(gKbdWdog);
    opd2515_touch::initTouchPerfRing(gKbdWakePerf);
    for (;;) {
        KbdEvent ev = {};
        bool haveEv = false;
        // Priority-drain lock-free real-time 6KRO fast ring FIRST (zero HoL blocking!)
        uint32_t ftail = __atomic_load_n(&gFastKbdTail, __ATOMIC_RELAXED);
        uint32_t fhead = __atomic_load_n(&gFastKbdHead, __ATOMIC_ACQUIRE);
        if (ftail != fhead) {
            ev = gFastKbdRing[ftail & kFastKbdRingMask];
            __atomic_store_n(&gFastKbdTail, ftail + 1u, __ATOMIC_RELEASE);
            haveEv = true;
        } else {
            uint32_t tail = __atomic_load_n(&gKbdTail, __ATOMIC_RELAXED);
            uint32_t head = __atomic_load_n(&gKbdHead, __ATOMIC_ACQUIRE);
            if (tail != head) {
                ev = gKbdRing[tail & kKbdRingMask];
                __atomic_store_n(&gKbdTail, tail + 1u, __ATOMIC_RELEASE);
                haveEv = true;
            }
        }
        if (!haveEv) {
            checkKbdStuckKeyWatchdog(__atomic_load_n(&gKbdDev, __ATOMIC_ACQUIRE));
            const uint32_t kaSec = __atomic_load_n(&gKeepaliveSec, __ATOMIC_ACQUIRE);
            if (kaSec > 0 && __atomic_load_n(&gDriverMatched, __ATOMIC_ACQUIRE)) {
                uint64_t now = mach_absolute_time(), dtNs = 0;
                if (now > lastKeepaliveAbs) {
                    absolutetime_to_nanoseconds(now - lastKeepaliveAbs, &dtNs);
                    if (dtNs >= static_cast<uint64_t>(kaSec) * 1000000000ULL) {
                        lastKeepaliveAbs = now;
                        reportPmUserActivity();
                        __atomic_fetch_add(&gKeepaliveCount, 1u, __ATOMIC_RELAXED);
                    }
                }
            }
            // Event-driven sleep: wakes in ~15-50 us on thread_wakeup(&gKbdWakeEvent),
            // 200 ms max timeout for stuck-key watchdog / PM keepalive.
            uint64_t waitAbs = 0ULL;
            nanoseconds_to_absolutetime(200000000ULL, &waitAbs);
            assert_wait_deadline(&gKbdWakeEvent, THREAD_UNINT, mach_absolute_time() + waitAbs);
            if (__atomic_load_n(&gFastKbdTail, __ATOMIC_RELAXED) == __atomic_load_n(&gFastKbdHead, __ATOMIC_ACQUIRE) &&
                __atomic_load_n(&gKbdTail, __ATOMIC_RELAXED) == __atomic_load_n(&gKbdHead, __ATOMIC_ACQUIRE)) {
                thread_block(THREAD_CONTINUE_NULL);
            } else {
                clear_wait(current_thread(), THREAD_AWAKENED);
            }
            continue;
        }
        if ((ev.type == 6u || ev.type == 7u) && ev.enqueueAbs != 0ULL) {
            uint64_t nowAbs = mach_absolute_time(), wakeNs = 0ULL;
            if (nowAbs > ev.enqueueAbs) {
                absolutetime_to_nanoseconds(nowAbs - ev.enqueueAbs, &wakeNs);
                opd2515_touch::recordTouchPerfSample(gKbdWakePerf, static_cast<uint32_t>(wakeNs / 1000ULL));
            }
        }

        Opd2515TouchHid *k = __atomic_load_n(&gKbdDev, __ATOMIC_ACQUIRE);
        if (!k) continue;
        checkKbdStuckKeyWatchdog(k);
        if (ev.type == 0) {
            k->sendKeyReport(ev.mods, static_cast<uint8_t>(ev.usage & 0xffu));
            IOSleep(12);
            k->sendKeyReport(0, 0);
            IOSleep(10);
        } else if (ev.type == 1) {
            k->sendConsumerReport(ev.usage);
            IOSleep(18);
            k->sendConsumerReport(0);
            IOSleep(12);
        } else if (ev.type == 2) {
            // type == 2: explicit consumer press/release level for physical buttons
            k->sendConsumerReport(ev.usage);
        } else if (ev.type == 3) {
            // type == 3: full macOS Display Sleep wake (PM user activity + benign F19 tap + 1px AbsPointer nudge)
            reportPmUserActivity();
            k->sendKeyReport(0, 0x6eu); // F19: non-modifier real key, zero HUD/text side effects
            IOSleep(15);
            k->sendKeyReport(0, 0);
            if (Opd2515TouchHid *m = __atomic_load_n(&gMouseDev, __ATOMIC_ACQUIRE)) {
                m->sendMouseFrame(false, 841, 1260);
                IOSleep(12);
                m->sendMouseFrame(false, 840, 1260);
            }
            lastKeepaliveAbs = mach_absolute_time();
            __atomic_fetch_add(&gWakeCount, 1u, __ATOMIC_RELAXED);
        } else if (ev.type == 4) {
            // type == 4: publish updated Opd2515TouchMode/Seq to IORegistry & notify user-space UI
            uint32_t seq = __atomic_load_n(&gModeSeq, __ATOMIC_ACQUIRE);
            if (Opd2515TouchHid *tp = __atomic_load_n(&gTrackpadDev, __ATOMIC_ACQUIRE)) {
                tp->publishModeProps(ev.mods, seq);
            }
            if (Opd2515TouchHid *ctrl = __atomic_load_n(&gCtrlDev, __ATOMIC_ACQUIRE)) {
                ctrl->publishModeProps(ev.mods, seq);
            }
        } else if (ev.type == 5) {
            // type == 5: forward system gesture action (Notification Center / Show Desktop / Launchpad)
            const uint32_t act = ev.mods;
            const uint32_t aseq = __atomic_add_fetch(&gActionSeq, 1u, __ATOMIC_ACQ_REL);
            if (Opd2515TouchHid *ctrl = __atomic_load_n(&gCtrlDev, __ATOMIC_ACQUIRE)) {
                ctrl->publishGestureActionProp(act, aseq);
            }
            if (act == opd2515_touch::kGestKeyNotifCenter) {
                // Direct-touch brief tap on logical top-right macOS menu bar clock (mapped to physical sensor px/py!)
                if (Opd2515TouchHid *t = __atomic_load_n(&gTouchDev, __ATOMIC_ACQUIRE)) {
                    int32_t logMaxX = opd2515_touch::kPanelMaxX, logMaxY = opd2515_touch::kPanelMaxY;
                    const uint8_t rot = gActiveCfg.displayRotation & 3u;
                    opd2515_touch::logicalBoundsForRotation(rot, logMaxX, logMaxY);
                    int32_t px = 1580, py = 34;
                    opd2515_touch::logicalToPhysPx(logMaxX - 99, 34, rot, px, py);
                    int32_t x[1] = { px }, y[1] = { py }, id[1] = { 0 };
                    t->sendTouchFrame(1, x, y, id);
                    IOSleep(32);
                    t->sendTouchFrame(0, x, y, id);
                }
            } else if (act == opd2515_touch::kGestKeyShowDesktop &&
                       __atomic_load_n(&gCtrlSetCount, __ATOMIC_RELAXED) == 0u) {
                // Fallback when OPDTouchControl userland daemon is not running: F11 Show Desktop
                k->sendKeyReport(0, 0x44u);
                IOSleep(14);
                k->sendKeyReport(0, 0);
            }
        } else if (ev.type == 6) {
            // type == 6: real-time 6KRO live state from Feature Report ID 7 (zero blocking sleep!)
            const uint64_t nowMs = hidNowMs64();
            k->sendKeyReport6(ev.mods, ev.keys);
            opd2515_kbd::kbdWatchdogOnKeyState(gKbdWdog, ev.mods, ev.keys, nowMs);
            __atomic_store_n(&gKbdActiveMods, gKbdWdog.activeMods, __ATOMIC_RELEASE);
            __atomic_store_n(&gKbdActiveKeysPacked, opd2515_kbd::packKeys6(gKbdWdog.activeKeys), __ATOMIC_RELEASE);
            if (gKbdWdog.hasActiveInput && (lastKbdPmMs == 0 || (nowMs - lastKbdPmMs) >= 2000ULL)) {
                lastKbdPmMs = nowMs;
                reportPmUserActivity("Opd2515VirtualKbd");
            }
        } else if (ev.type == 7) {
            // type == 7: immediate release all keys/mods
            uint8_t zero[opd2515_kbd::kKbdMaxKeys] = {};
            k->sendKeyReport6(0u, zero);
            opd2515_kbd::kbdWatchdogOnClear(gKbdWdog);
            __atomic_store_n(&gKbdActiveMods, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&gKbdActiveKeysPacked, 0ULL, __ATOMIC_RELEASE);
        } else if (ev.type == 8) {
            // type == 8: publish IMU orientation change to IORegistry & wake OPDTouchControl via interest notification
            uint32_t oseq = 0u;
            int32_t curO = opd2515_sensors_get_orient(&oseq);
            if (Opd2515TouchHid *ctrl = __atomic_load_n(&gCtrlDev, __ATOMIC_ACQUIRE)) {
                ctrl->publishOrientProps(curO, oseq);
            }
        }
    }
}

bool asciiToHid(char ch, uint8_t &mods, uint8_t &usage) {
    constexpr uint8_t kShift = 0x02u;
    mods = 0; usage = 0;
    if (ch >= 'a' && ch <= 'z') { usage = static_cast<uint8_t>(0x04 + (ch - 'a')); return true; }
    if (ch >= 'A' && ch <= 'Z') { mods = kShift; usage = static_cast<uint8_t>(0x04 + (ch - 'A')); return true; }
    if (ch >= '1' && ch <= '9') { usage = static_cast<uint8_t>(0x1e + (ch - '1')); return true; }
    if (ch == '0') { usage = 0x27; return true; }
    switch (ch) {
        case '\r': case '\n': usage = 0x28; return true;
        case '\t': usage = 0x2b; return true;
        case ' ':  usage = 0x2c; return true;
        case '-':  usage = 0x2d; return true;
        case '_':  mods = kShift; usage = 0x2d; return true;
        case '=':  usage = 0x2e; return true;
        case '+':  mods = kShift; usage = 0x2e; return true;
        case '[':  usage = 0x2f; return true;
        case '{':  mods = kShift; usage = 0x2f; return true;
        case ']':  usage = 0x30; return true;
        case '}':  mods = kShift; usage = 0x30; return true;
        case '\\': usage = 0x31; return true;
        case '|':  mods = kShift; usage = 0x31; return true;
        case ';':  usage = 0x33; return true;
        case ':':  mods = kShift; usage = 0x33; return true;
        case '\'': usage = 0x34; return true;
        case '"':  mods = kShift; usage = 0x34; return true;
        case '`':  usage = 0x35; return true;
        case '~':  mods = kShift; usage = 0x35; return true;
        case ',':  usage = 0x36; return true;
        case '<':  mods = kShift; usage = 0x36; return true;
        case '.':  usage = 0x37; return true;
        case '>':  mods = kShift; usage = 0x37; return true;
        case '/':  usage = 0x38; return true;
        case '?':  mods = kShift; usage = 0x38; return true;
        case '!':  mods = kShift; usage = 0x1e; return true;
        case '@':  mods = kShift; usage = 0x1f; return true;
        case '#':  mods = kShift; usage = 0x20; return true;
        case '$':  mods = kShift; usage = 0x21; return true;
        case '%':  mods = kShift; usage = 0x22; return true;
        case '^':  mods = kShift; usage = 0x23; return true;
        case '&':  mods = kShift; usage = 0x24; return true;
        case '*':  mods = kShift; usage = 0x25; return true;
        case '(':  mods = kShift; usage = 0x26; return true;
        case ')':  mods = kShift; usage = 0x27; return true;
        default:   return false;
    }
}

bool tokEq(const char *s, size_t n, const char *lit) {
    size_t i = 0;
    for (; i < n && lit[i]; ++i) {
        char a = s[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (a != lit[i]) return false;
    }
    return i == n && lit[i] == '\0';
}

bool parseHexU32(const char *s, uint32_t &out) {
    while (*s == ' ') ++s;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    uint32_t v = 0;
    bool any = false;
    while (*s && *s != ' ') {
        char c = *s++;
        uint32_t d;
        if (c >= '0' && c <= '9')      d = static_cast<uint32_t>(c - '0');
        else if (c >= 'a' && c <= 'f') d = static_cast<uint32_t>(10 + c - 'a');
        else if (c >= 'A' && c <= 'F') d = static_cast<uint32_t>(10 + c - 'A');
        else return false;
        v = (v << 4) | d;
        any = true;
    }
    if (!any) return false;
    out = v;
    return true;
}

bool parseKeyCombo(const char *spec, uint8_t &mods, uint8_t &usage) {
    mods = 0; usage = 0;
    while (*spec == ' ') ++spec;
    const char *p = spec;
    while (*p && *p != ' ') {
        const char *start = p;
        while (*p && *p != '+' && *p != '-' && *p != ' ') ++p;
        size_t len = static_cast<size_t>(p - start);
        if (len > 0) {
            if (tokEq(start, len, "ctrl") || tokEq(start, len, "control"))      mods |= 0x01u;
            else if (tokEq(start, len, "shift"))                                mods |= 0x02u;
            else if (tokEq(start, len, "opt") || tokEq(start, len, "alt"))      mods |= 0x04u;
            else if (tokEq(start, len, "cmd") || tokEq(start, len, "gui") || tokEq(start, len, "meta") || tokEq(start, len, "super")) mods |= 0x08u;
            else if (tokEq(start, len, "enter") || tokEq(start, len, "return")) usage = 0x28u;
            else if (tokEq(start, len, "esc") || tokEq(start, len, "escape"))   usage = 0x29u;
            else if (tokEq(start, len, "bs") || tokEq(start, len, "backspace")) usage = 0x2au;
            else if (tokEq(start, len, "tab"))                                  usage = 0x2bu;
            else if (tokEq(start, len, "space"))                                usage = 0x2cu;
            else if (tokEq(start, len, "caps") || tokEq(start, len, "capslock"))usage = 0x39u;
            else if (tokEq(start, len, "f1"))   usage = 0x3au;
            else if (tokEq(start, len, "f2"))   usage = 0x3bu;
            else if (tokEq(start, len, "f3"))   usage = 0x3cu;
            else if (tokEq(start, len, "f4"))   usage = 0x3du;
            else if (tokEq(start, len, "f5"))   usage = 0x3eu;
            else if (tokEq(start, len, "f6"))   usage = 0x3fu;
            else if (tokEq(start, len, "f7"))   usage = 0x40u;
            else if (tokEq(start, len, "f8"))   usage = 0x41u;
            else if (tokEq(start, len, "f9"))   usage = 0x42u;
            else if (tokEq(start, len, "f10"))  usage = 0x43u;
            else if (tokEq(start, len, "f11"))  usage = 0x44u;
            else if (tokEq(start, len, "f12"))  usage = 0x45u;
            else if (tokEq(start, len, "home")) usage = 0x4au;
            else if (tokEq(start, len, "pgup")) usage = 0x4bu;
            else if (tokEq(start, len, "del") || tokEq(start, len, "delete"))   usage = 0x4cu;
            else if (tokEq(start, len, "end"))  usage = 0x4du;
            else if (tokEq(start, len, "pgdn")) usage = 0x4eu;
            else if (tokEq(start, len, "right"))usage = 0x4fu;
            else if (tokEq(start, len, "left")) usage = 0x50u;
            else if (tokEq(start, len, "down")) usage = 0x51u;
            else if (tokEq(start, len, "up"))   usage = 0x52u;
            else if (len == 1) {
                uint8_t m2 = 0, u2 = 0;
                if (!asciiToHid(start[0], m2, u2)) return false;
                mods |= m2;
                usage = u2;
            } else {
                return false;
            }
        }
        if (*p == '+' || *p == '-') ++p;
    }
    return (mods != 0 || usage != 0);
}

int opd2515KbdUsbconCmd(const char *line) {
    if (strncmp(line, "kbd", 3) != 0 || (line[3] != '\0' && line[3] != ' ')) return 0;
    const char *arg = line + 3;
    while (*arg == ' ') ++arg;

    if (*arg == '\0' || strcmp(arg, "status") == 0) {
        Opd2515TouchHid *k = __atomic_load_n(&gKbdDev, __ATOMIC_ACQUIRE);
        uint32_t queued = __atomic_load_n(&gKbdHead, __ATOMIC_ACQUIRE) - __atomic_load_n(&gKbdTail, __ATOMIC_ACQUIRE);
        sm8845_usbcon_printf("\r\n[kbd] dev=%u(sent=%u err=%u rc=0x%x) queued=%u drop=%u\r\n",
                             k ? 1u : 0u, k ? k->getSent() : 0u, k ? k->getErrors() : 0u,
                             k ? static_cast<unsigned>(k->getLastRc()) : 0u,
                             queued, __atomic_load_n(&gKbdDropped, __ATOMIC_RELAXED));
        return 1;
    }
    if (strcmp(arg, "help") == 0) {
        sm8845_usbcon_printf(
            "\r\n[kbd] commands:\r\n"
            "  kbd status                 - show virtual HID keyboard status\r\n"
            "  kbd inject status          - show Report ID 7 6KRO inject, watchdog & directRect status\r\n"
            "  kbd clear                  - immediately release all held keys/mods and clear directRect\r\n"
            "  kbd toggle                 - trigger virtual keyboard toggle action to userland\r\n"
            "  kbd type <text>            - type printable ASCII string\r\n"
            "  kbd enter [text]           - type optional string then press Return\r\n"
            "  kbd key <combo>            - e.g. enter, esc, tab, bs, up/down/left/right, cmd+space, ctrl+c, cmd+q\r\n"
            "  kbd raw <mods_hex> <u_hex> - send raw HID modifier + usage byte\r\n"
            "  kbd cons <usage_hex>       - send Consumer usage (6f=br+, 70=br-, e9=vol+, ea=vol-, e2=mute, 30=pwr)\r\n"
            "  kbd wake                   - send full macOS display wake (PM reportUserInput + F19 + 1px nudge)\r\n"
            "  kbd keepalive [0|sec]      - get/set silent PM keepalive interval in seconds (default 45, 0=off)\r\n");
        return 1;
    }
    if (strcmp(arg, "inject status") == 0 || strcmp(arg, "inject") == 0) {
        uint8_t ak[opd2515_kbd::kKbdMaxKeys] = {};
        opd2515_kbd::unpackKeys6(__atomic_load_n(&gKbdActiveKeysPacked, __ATOMIC_ACQUIRE), ak);
        opd2515_kbd::KbdDirectRect r = opd2515_kbd::unpackDirectRect(__atomic_load_n(&gKbdDirectRectPacked, __ATOMIC_ACQUIRE));
        sm8845_usbcon_printf(
            "\r\n[kbd] inject: setCnt=%u dropCnt=%u errCnt=%u activeMods=0x%02x activeKeys=%02x,%02x,%02x,%02x,%02x,%02x wdogReleases=%u rect=[%u,%u,%u,%u] directHits=%u/%u\r\n",
            __atomic_load_n(&gKbdInjectSetCnt, __ATOMIC_RELAXED),
            __atomic_load_n(&gKbdInjectDropCnt, __ATOMIC_RELAXED),
            __atomic_load_n(&gKbdInjectErrCnt, __ATOMIC_RELAXED),
            __atomic_load_n(&gKbdActiveMods, __ATOMIC_ACQUIRE),
            ak[0], ak[1], ak[2], ak[3], ak[4], ak[5],
            __atomic_load_n(&gKbdWdogReleases, __ATOMIC_RELAXED),
            r.x0, r.y0, r.x1, r.y1,
            gKbdTouchSplit.directRoutedContacts, gKbdTouchSplit.directRoutedFrames);
        return 1;
    }
    if (strcmp(arg, "clear") == 0) {
        __atomic_store_n(&gKbdDirectRectPacked, 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&gKbdDirectRect2Packed, 0ULL, __ATOMIC_RELEASE);
        kbdEnqueue(7u, 0u, 0u);
        sm8845_usbcon_printf("\r\n[kbd] cleared all keys and directRect\r\n");
        return 1;
    }
    if (strcmp(arg, "toggle") == 0) {
        kbdEnqueue(5u, static_cast<uint8_t>(opd2515_touch::kGestKeyToggleKeyboard), 0u);
        sm8845_usbcon_printf("\r\n[kbd] queued virtual keyboard toggle action\r\n");
        return 1;
    }
    if (strncmp(arg, "type ", 5) == 0) {
        const char *s = arg + 5;
        uint32_t n = 0;
        for (; *s; ++s) {
            uint8_t m = 0, u = 0;
            if (asciiToHid(*s, m, u) && kbdEnqueue(0, m, u)) ++n;
        }
        sm8845_usbcon_printf("\r\n[kbd] queued %u keystrokes\r\n", n);
        return 1;
    }
    if (strcmp(arg, "enter") == 0 || strncmp(arg, "enter ", 6) == 0) {
        uint32_t n = 0;
        if (arg[5] == ' ') {
            for (const char *s = arg + 6; *s; ++s) {
                uint8_t m = 0, u = 0;
                if (asciiToHid(*s, m, u) && kbdEnqueue(0, m, u)) ++n;
            }
        }
        if (kbdEnqueue(0, 0, 0x28u)) ++n;
        sm8845_usbcon_printf("\r\n[kbd] queued %u keystrokes (+Enter)\r\n", n);
        return 1;
    }
    if (strncmp(arg, "key ", 4) == 0) {
        uint8_t m = 0, u = 0;
        if (!parseKeyCombo(arg + 4, m, u)) {
            sm8845_usbcon_printf("\r\n[kbd] unknown key spec '%s'\r\n", arg + 4);
            return 1;
        }
        kbdEnqueue(0, m, u);
        sm8845_usbcon_printf("\r\n[kbd] key mods=0x%02x usage=0x%02x\r\n", m, u);
        return 1;
    }
    if (strncmp(arg, "raw ", 4) == 0) {
        const char *p = arg + 4;
        while (*p == ' ') ++p;
        const char *sp = strchr(p, ' ');
        uint32_t m = 0, u = 0;
        if (!sp || !parseHexU32(p, m) || !parseHexU32(sp + 1, u) || m > 0xffu || u > 0xffu) {
            sm8845_usbcon_printf("\r\n[kbd] usage: kbd raw <mods_hex> <usage_hex>\r\n");
            return 1;
        }
        kbdEnqueue(0, static_cast<uint8_t>(m), static_cast<uint16_t>(u));
        return 1;
    }
    if (strncmp(arg, "cons ", 5) == 0) {
        uint32_t u = 0;
        if (!parseHexU32(arg + 5, u) || u > 0x03ffu) {
            sm8845_usbcon_printf("\r\n[kbd] usage: kbd cons <usage_hex 0..3ff>\r\n");
            return 1;
        }
        kbdEnqueue(1, 0, static_cast<uint16_t>(u));
        sm8845_usbcon_printf("\r\n[kbd] consumer usage=0x%04x\r\n", u);
        return 1;
    }
    if (strcmp(arg, "wake") == 0) {
        kbdEnqueue(3, 0, 0);
        sm8845_usbcon_printf("\r\n[kbd] full display wake pulse queued (PM + F19 + 1px nudge)\r\n");
        return 1;
    }
    if (strcmp(arg, "keepalive") == 0 || strncmp(arg, "keepalive ", 10) == 0) {
        if (arg[9] == ' ') {
            const char *p = arg + 10;
            while (*p == ' ') ++p;
            uint32_t v = 0;
            while (*p >= '0' && *p <= '9') { v = v * 10u + static_cast<uint32_t>(*p++ - '0'); }
            if (v > 3600u) v = 3600u;
            __atomic_store_n(&gKeepaliveSec, v, __ATOMIC_RELEASE);
        }
        sm8845_usbcon_printf("\r\n[kbd] keepalive=%us (ticks=%u wakes=%u)\r\n",
                             __atomic_load_n(&gKeepaliveSec, __ATOMIC_ACQUIRE),
                             __atomic_load_n(&gKeepaliveCount, __ATOMIC_RELAXED),
                             __atomic_load_n(&gWakeCount, __ATOMIC_RELAXED));
        return 1;
    }
    sm8845_usbcon_printf("\r\n[kbd] unknown subcommand; try 'kbd help'\r\n");
    return 1;
}

static uint32_t hidNowMs() {
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return static_cast<uint32_t>(ns / 1000000ULL);
}

// Reset gesture state AND release any latched virtual-trackpad button.
// macOS IOHIDPointerEventTranslator bitwise-ORs button masks across all pointer senders,
// so wiping gGesture.heldButtons/pulseButton without sending buttons=0 leaves left-click stuck.
static void resetGestureAndReleaseTrackpad() {
    const bool hadBtn = (gGesture.heldButtons != 0u || gGesture.pulseButton != 0u);
    opd2515_touch::resetGestureSession(gGesture);
    opd2515_kbd::resetKbdTouchSplitContacts(gKbdTouchSplit);
    __atomic_store_n(&gGestureNeedsTick, 0u, __ATOMIC_RELEASE);
    if (Opd2515TouchHid *tp = __atomic_load_n(&gTrackpadDev, __ATOMIC_ACQUIRE)) {
        if (hadBtn || tp->getLastTpButtons() != 0u) {
            tp->sendTrackpadReport(0u, 0, 0, 0, 0);
            __atomic_fetch_add(&gTpOrphanReleases, 1u, __ATOMIC_RELAXED);
        }
    }
}

static void applyModeChangeInternal(uint32_t mode, const char *source) {
    if (mode < 1u || mode > 4u) mode = 1u;
    const uint32_t prev = __atomic_exchange_n(&gActiveMode, mode, __ATOMIC_ACQ_REL);
    const uint32_t seq  = __atomic_add_fetch(&gModeSeq, 1u, __ATOMIC_ACQ_REL);
    resetGestureAndReleaseTrackpad();
    if (Opd2515TouchHid *t = __atomic_load_n(&gTouchDev, __ATOMIC_ACQUIRE)) {
        t->sendTouchFrame(0, nullptr, nullptr, nullptr, nullptr);
    }
    kbdEnqueue(4, static_cast<uint8_t>(mode & 0xffu), 0);
    if (prev != mode) {
        const char *mname = (mode == opd2515_touch::kModeTrackpad) ? "trackpad"
                          : (mode == opd2515_touch::kModeTouch ? "touch"
                          : (mode == opd2515_touch::kModeMouse ? "mouse" : "both"));
        IOLog("OPD2515-HID: mode %u -> %u (%s) via %s seq=%u\n", prev, mode, mname, source, seq);
        sm8845_usbcon_printf("[touch] hot-switch mode=%s via=%s seq=%u\r\n", mname, source, seq);
    }
}

static void applyGestureOutput(const opd2515_touch::GestureOutput &go) {
    if (go.emitTrackpad) {
        if (Opd2515TouchHid *tp = __atomic_load_n(&gTrackpadDev, __ATOMIC_ACQUIRE)) {
            tp->sendTrackpadReport(go.buttons, go.relX, go.relY, go.scrollV, go.scrollH);
        }
    }
    switch (go.keyAction) {
        case opd2515_touch::kGestKeyMissionControl:
            kbdEnqueue(0, 0x01u, 0x52u); // Ctrl + Up
            break;
        case opd2515_touch::kGestKeyAppExpose:
            kbdEnqueue(0, 0x01u, 0x51u); // Ctrl + Down
            break;
        case opd2515_touch::kGestKeySpaceLeft:
            kbdEnqueue(0, 0x01u, 0x50u); // Ctrl + Left
            break;
        case opd2515_touch::kGestKeySpaceRight:
            kbdEnqueue(0, 0x01u, 0x4fu); // Ctrl + Right
            break;
        case opd2515_touch::kGestKeyDockToggle:
            kbdEnqueue(0, 0x0cu, 0x07u); // Cmd + Opt + D
            break;
        case opd2515_touch::kGestKeyLookup:
            kbdEnqueue(0, 0x09u, 0x07u); // Ctrl + Cmd + D (Look Up)
            break;
        case opd2515_touch::kGestKeyZoomIn:
            kbdEnqueue(0, 0x08u, 0x2eu); // Cmd + =
            break;
        case opd2515_touch::kGestKeyZoomOut:
            kbdEnqueue(0, 0x08u, 0x2du); // Cmd + -
            break;
        case opd2515_touch::kGestKeyNavBack:
            kbdEnqueue(0, 0x08u, 0x2fu); // Cmd + [
            break;
        case opd2515_touch::kGestKeyNavForward:
            kbdEnqueue(0, 0x08u, 0x30u); // Cmd + ]
            break;
        case opd2515_touch::kGestKeyNotifCenter:
        case opd2515_touch::kGestKeyShowDesktop:
        case opd2515_touch::kGestKeyLaunchpad:
        case opd2515_touch::kGestKeyToggleKeyboard:
        case opd2515_touch::kGestKeyControlCenter:
            kbdEnqueue(5, static_cast<uint8_t>(go.keyAction), 0);
            break;
        case opd2515_touch::kGestKeySwitchAppNext:
            kbdEnqueue(0, 0x08u, 0x2bu); // Cmd + Tab
            break;
        case opd2515_touch::kGestKeySwitchAppPrev:
            kbdEnqueue(0, 0x0au, 0x2bu); // Shift + Cmd + Tab
            break;
        case opd2515_touch::kGestKeyScreenshot:
            kbdEnqueue(0, 0x0au, 0x21u); // Shift + Cmd + 4
            break;
        case opd2515_touch::kGestKeyUndo:
            kbdEnqueue(0, 0x08u, 0x1du); // Cmd + Z
            break;
        case opd2515_touch::kGestKeyRedo:
            kbdEnqueue(0, 0x0au, 0x1du); // Shift + Cmd + Z
            break;
        case opd2515_touch::kGestKeyCopy:
            kbdEnqueue(0, 0x08u, 0x06u); // Cmd + C
            break;
        case opd2515_touch::kGestKeyPaste:
            kbdEnqueue(0, 0x08u, 0x19u); // Cmd + V
            break;
        case opd2515_touch::kGestKeySmartZoom: {
            // Toggle Smart Zoom cleanly (Esc dismisses any tap-1 context menu if Right Click was enabled)
            if (gGesture.cfg.enableTwoFingerRightClick) {
                kbdEnqueue(0, 0x00u, 0x29u); // Esc
            }
            uint32_t z = __atomic_exchange_n(&gSmartZoomed, __atomic_load_n(&gSmartZoomed, __ATOMIC_RELAXED) ? 0u : 1u, __ATOMIC_ACQ_REL);
            if (z == 0u) {
                kbdEnqueue(0, 0x08u, 0x2eu); // Cmd + =
                kbdEnqueue(0, 0x08u, 0x2eu); // Cmd + =
            } else {
                kbdEnqueue(0, 0x08u, 0x27u); // Cmd + 0 (reset zoom)
            }
            break;
        }
        case opd2515_touch::kGestKeyToggleMode: {
            uint32_t cur = __atomic_load_n(&gActiveMode, __ATOMIC_ACQUIRE);
            uint32_t nxt = (cur == opd2515_touch::kModeTrackpad)
                               ? opd2515_touch::kModeTouch
                               : opd2515_touch::kModeTrackpad;
            applyModeChangeInternal(nxt, gGesture.cfg.fourFingerSingleTapToggle ? "4f-tap" : "4f-dbltap");
            break;
        }
        default:
            break;
    }
    __atomic_store_n(&gGestureNeedsTick, opd2515_touch::gestureNeedsTick(gGesture) ? 1u : 0u, __ATOMIC_RELEASE);
}

static void syncGestureConfigIfNeeded() {
    uint32_t seq = __atomic_load_n(&gCfgSeq, __ATOMIC_ACQUIRE);
    if (seq != gAppliedCfgSeq) {
        gGesture.cfg = gActiveCfg;
        gAppliedCfgSeq = seq;
    }
}

static void dispatchTouchFrameInternal(uint32_t count, const int32_t *xs, const int32_t *ys,
                                       const int32_t *ids, const int32_t *ws, uint32_t nowMs,
                                       uint64_t captureAbs = 0ULL,
                                       const uint8_t *ew = nullptr, const uint8_t *eh = nullptr,
                                       uint32_t cancelMask = 0u) {
    const uint32_t mode = __atomic_load_n(&gActiveMode, __ATOMIC_ACQUIRE);
    if (!__atomic_load_n(&gDriverMatched, __ATOMIC_ACQUIRE)) return;
    syncGestureConfigIfNeeded();

    if (mode == opd2515_touch::kModeTrackpad) {
        const opd2515_kbd::KbdDirectRect rect1 = opd2515_kbd::unpackDirectRect(
            __atomic_load_n(&gKbdDirectRectPacked, __ATOMIC_ACQUIRE));
        const opd2515_kbd::KbdDirectRect rect2 = opd2515_kbd::unpackDirectRect(
            __atomic_load_n(&gKbdDirectRect2Packed, __ATOMIC_ACQUIRE));
        const opd2515_kbd::KbdTouchSplitResult split = opd2515_kbd::splitTrackpadTouchesForDirectRects(
            gKbdTouchSplit, rect1, rect2, count, xs, ys, ids, ws);
        if (split.emitDirectTouch || cancelMask != 0u) {
            if (Opd2515TouchHid *t = __atomic_load_n(&gTouchDev, __ATOMIC_ACQUIRE)) {
                t->sendTouchFrame(split.directCount, split.directXs, split.directYs, split.directIds,
                                  split.directWs, captureAbs, nullptr, nullptr, cancelMask);
            }
        }
        if (split.emitTrackpadFrame) {
            opd2515_touch::GestureOutput go = opd2515_touch::processGestureFrame(
                gGesture, mode, split.tpCount, split.tpXs, split.tpYs, split.tpIds, nowMs);
            applyGestureOutput(go);
        }
    } else if (mode == opd2515_touch::kModeTouch) {
        opd2515_touch::GestureOutput go = opd2515_touch::processGestureFrame(
            gGesture, mode, count, xs, ys, ids, nowMs);
        if (Opd2515TouchHid *t = __atomic_load_n(&gTouchDev, __ATOMIC_ACQUIRE)) {
            if (go.cancelDirectTouch) {
                t->sendTouchCancelFrame(captureAbs);
            } else if (go.suppressDirectTouch) {
                if (cancelMask != 0u) {
                    t->sendTouchFrame(0, nullptr, nullptr, nullptr, nullptr, captureAbs, nullptr, nullptr, cancelMask);
                } else {
                    t->sendTouchFrame(0, nullptr, nullptr, nullptr, nullptr, captureAbs);
                }
            } else if (go.edgeDropMask != 0u) {
                // Per-contact bezel isolation: omit only the isolated edge slot(s) while passing center fingers!
                int32_t fxs[kMaxContacts] = {}, fys[kMaxContacts] = {}, fids[kMaxContacts] = {}, fws[kMaxContacts] = {};
                uint8_t few[kMaxContacts] = {}, feh[kMaxContacts] = {};
                uint32_t fn = 0u;
                const uint32_t n = count > kMaxContacts ? kMaxContacts : count;
                for (uint32_t i = 0; i < n; ++i) {
                    uint32_t sl = static_cast<uint32_t>((ids && ids[i] >= 0) ? ids[i] : static_cast<int32_t>(i)) % kMaxContacts;
                    if ((go.edgeDropMask & (1u << sl)) != 0u) continue;
                    fxs[fn] = xs[i]; fys[fn] = ys[i]; fids[fn] = ids ? ids[i] : static_cast<int32_t>(i);
                    fws[fn] = ws ? ws[i] : 0;
                    few[fn] = ew ? ew[i] : 0u; feh[fn] = eh ? eh[i] : 0u;
                    fn++;
                }
                t->sendTouchFrame(fn, fxs, fys, fids, fws, captureAbs, few, feh, cancelMask | go.edgeDropMask);
            } else {
                t->sendTouchFrame(count, xs, ys, ids, ws, captureAbs, ew, eh, cancelMask);
            }
        }
        applyGestureOutput(go);
    } else {
        if ((mode & 1u) != 0) {
            if (Opd2515TouchHid *t = __atomic_load_n(&gTouchDev, __ATOMIC_ACQUIRE)) {
                t->sendTouchFrame(count, xs, ys, ids, ws, captureAbs, ew, eh, cancelMask);
            }
        }
        if ((mode & 2u) != 0) {
            if (Opd2515TouchHid *m = __atomic_load_n(&gMouseDev, __ATOMIC_ACQUIRE)) {
                if (count > 0) m->sendMouseFrame(true, xs[0], ys[0]);
                else           m->sendMouseFrame(false, 0, 0);
            }
        }
    }
}

void dispatchTouchSink(void *) {
    uint32_t count = 0;
    uint32_t cancelMask = 0u;
    uint64_t captureAbs = 0ULL;
    int32_t xs[kMaxContacts] = {}, ys[kMaxContacts] = {}, ids[kMaxContacts] = {}, ws[kMaxContacts] = {};
    uint8_t ew[kMaxContacts] = {}, eh[kMaxContacts] = {};
    for (unsigned tries = 0; tries < 4; ++tries) {
        uint32_t s1 = __atomic_load_n(&opd2515_touch_seq, __ATOMIC_ACQUIRE);
        if (s1 & 1u) continue;
        uint32_t n = __atomic_load_n(&opd2515_touch_count, __ATOMIC_RELAXED);
        captureAbs = opd2515_touch_capture_abs;
        cancelMask = __atomic_load_n(&opd2515_touch_cancel_mask, __ATOMIC_RELAXED);
        if (n > kMaxContacts) n = kMaxContacts;
        for (uint32_t i = 0; i < n; ++i) {
            xs[i]  = opd2515_touch_x[i];
            ys[i]  = opd2515_touch_y[i];
            ids[i] = opd2515_touch_id[i];
            ws[i]  = opd2515_touch_w[i];
            ew[i]  = opd2515_touch_ew[i];
            eh[i]  = opd2515_touch_eh[i];
        }
        __asm__ volatile("dmb ish" ::: "memory");
        uint32_t s2 = __atomic_load_n(&opd2515_touch_seq, __ATOMIC_ACQUIRE);
        if (s1 == s2) {
            count = n;
            break;
        }
    }

    // Pen-priority palm rejection: suppress/cancel concurrent finger contacts while stylus
    // is active (controlled by gStylusPenPalmMode) or within 150 ms after lift.
    const uint32_t palmMode = __atomic_load_n(&gStylusPenPalmMode, __ATOMIC_ACQUIRE);
    const uint64_t penAbs = (palmMode != 0u) ? __atomic_load_n(&gStylusActiveAbs, __ATOMIC_ACQUIRE) : 0ULL;
    if (penAbs != 0ULL) {
        const uint64_t nowPen = mach_absolute_time();
        uint64_t dtPenNs = 0ULL;
        if (nowPen >= penAbs) absolutetime_to_nanoseconds(nowPen - penAbs, &dtPenNs);
        if (nowPen < penAbs || dtPenNs < kStylusPalmRejectNs) {
            if (__atomic_exchange_n(&gStylusCancelledTouch, 1u, __ATOMIC_ACQ_REL) == 0u) {
                if (Opd2515TouchHid *t = __atomic_load_n(&gTouchDev, __ATOMIC_ACQUIRE)) {
                    t->sendTouchCancelFrame(captureAbs);
                }
                resetGestureAndReleaseTrackpad();
            }
            if (count > 0) __atomic_fetch_add(&gStylusPalmDrops, 1u, __ATOMIC_RELAXED);
            return;
        }
        __atomic_store_n(&gStylusCancelledTouch, 0u, __ATOMIC_RELEASE);
    }

    dispatchTouchFrameInternal(count, xs, ys, ids, ws, hidNowMs(), captureAbs, ew, eh, cancelMask);
    if (count > 0) {
        uint64_t now = mach_absolute_time(), dtNs = 0, nowNs = 0;
        absolutetime_to_nanoseconds(now, &nowNs);
        __atomic_store_n(&opd2515_ui_touch_abs, now, __ATOMIC_RELEASE);
        __atomic_store_n(&opd2515_last_hid_inject_us, nowNs / 1000ULL, __ATOMIC_RELEASE);
        opd2515_gov_wake_on_input(now);
        static uint64_t lastTouchPmAbs = 0;
        if (!lastTouchPmAbs || (now > lastTouchPmAbs && (absolutetime_to_nanoseconds(now - lastTouchPmAbs, &dtNs), dtNs >= 2000000000ULL))) {
            lastTouchPmAbs = now;
            reportPmUserActivity();
        }
    }
}

Opd2515TouchHid *spawnDevice(DeviceKind kind) {
    OSDictionary *match = IOService::serviceMatching("IOHIDResource");
    IOService *res = match ? IOService::waitForMatchingService(match, 10000000000ULL) : nullptr;
    OSSafeReleaseNULL(match);
    if (!res) {
        IOLog("OPD2515-HID: IOHIDResource not found\n");
        return nullptr;
    }
    Opd2515TouchHid *dev = new Opd2515TouchHid;
    if (dev) dev->setDeviceKind(kind);
    bool ok = dev && dev->init() && dev->attach(res) && dev->start(res);
    if (!ok) {
        IOLog("OPD2515-HID: Opd2515TouchHid(kind=%u) start failed\n", static_cast<unsigned>(kind));
        if (dev) {
            dev->detach(res);
            dev->release();
            dev = nullptr;
        }
    }
    res->release();
    return dev;
}

void hidStartThread(void *, wait_result_t) {
    kern_return_t kr = OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
    IOLog("OPD2515-HID: load IOHIDFamily -> 0x%x\n", kr);
    if (kr != KERN_SUCCESS) return;

    const OSSymbol *sym = OSSymbol::withCString("IOHIDDevice");
    const OSMetaClass *meta = sym ? OSMetaClass::getMetaClassWithName(sym) : nullptr;
    uint32_t devSize = meta ? meta->getClassSize() : 0;
    OSSafeReleaseNULL(sym);
    if (devSize != 208u) {
        IOLog("OPD2515-HID: unexpected IOHIDDevice size %u (want 208)\n", devSize);
        return;
    }

    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return;
    opd2515_touch_hid_static_init();
    if (OSMetaClass::postModLoad(handle) != KERN_SUCCESS) {
        IOLog("OPD2515-HID: postModLoad failed\n");
        return;
    }
    __atomic_store_n(&gMetaReady, 1u, __ATOMIC_RELEASE);
    if (!gKbdRingLock) gKbdRingLock = IOSimpleLockAlloc();
    opd2515_touch::initGestureEngine(gGesture);
    opd2515_kbd::initKbdTouchSplitState(gKbdTouchSplit);
    gActiveCfg = gGesture.cfg;
    gAppliedCfgSeq = __atomic_load_n(&gCfgSeq, __ATOMIC_ACQUIRE);

    uint32_t bootMode = 0;
    if (PE_parse_boot_argn("touchmode", &bootMode, sizeof(bootMode)) &&
        bootMode >= 1u && bootMode <= 4u) {
        __atomic_store_n(&gActiveMode, bootMode, __ATOMIC_RELEASE);
        IOLog("OPD2515-HID: boot-arg touchmode=%u active\n", bootMode);
    }

    if (Opd2515TouchHid *dev = spawnDevice(kDevTouch)) {
        __atomic_store_n(&gTouchDev, dev, __ATOMIC_RELEASE);
    }
    if (Opd2515TouchHid *mdev = spawnDevice(kDevMouse)) {
        __atomic_store_n(&gMouseDev, mdev, __ATOMIC_RELEASE);
    }
    if (Opd2515TouchHid *tpdev = spawnDevice(kDevTrackpad)) {
        __atomic_store_n(&gTrackpadDev, tpdev, __ATOMIC_RELEASE);
    }
    if (Opd2515TouchHid *cdev = spawnDevice(kDevControl)) {
        __atomic_store_n(&gCtrlDev, cdev, __ATOMIC_RELEASE);
    }
    if (Opd2515TouchHid *kdev = spawnDevice(kDevKeyboard)) {
        __atomic_store_n(&gKbdDev, kdev, __ATOMIC_RELEASE);
    }
    if (Opd2515TouchHid *sdev = spawnDevice(kDevStylus)) {
        __atomic_store_n(&gStylusDev, sdev, __ATOMIC_RELEASE);
    }
    thread_t kth = nullptr;
    if (kernel_thread_start(kbdWorkerThread, nullptr, &kth) == KERN_SUCCESS) {
        thread_deallocate(kth);
    }
    opd2515_sensors_set_orient_cb([](int32_t orient, uint32_t seq) {
        kbdEnqueue(8u, static_cast<uint8_t>(orient & 0xff), static_cast<uint16_t>(seq & 0xffffu));
    });
    opd2515_touch_set_sink(dispatchTouchSink, nullptr);
}

void spawnMouseThread(void *, wait_result_t) {
    if (!__atomic_load_n(&gMetaReady, __ATOMIC_ACQUIRE)) {
        sm8845_usbcon_printf("[hid] MetaClass not ready yet\r\n");
        __atomic_store_n(&gMouseSpawning, 0u, __ATOMIC_RELEASE);
        return;
    }
    if (!__atomic_load_n(&gMouseDev, __ATOMIC_ACQUIRE)) {
        if (Opd2515TouchHid *m = spawnDevice(kDevMouse)) {
            __atomic_store_n(&gMouseDev, m, __ATOMIC_RELEASE);
            sm8845_usbcon_printf("[hid] AbsPointer(mouse) device started!\r\n");
        } else {
            sm8845_usbcon_printf("[hid] AbsPointer(mouse) start FAILED\r\n");
        }
    }
    __atomic_store_n(&gMouseSpawning, 0u, __ATOMIC_RELEASE);
}

// Ordered pointer action queue (docs/13 Module 2: move, tap w/ hover, dblclick, rclick, drag, scroll)
enum PtrOp : uint8_t {
    kPtrMove     = 1,
    kPtrTap      = 2,
    kPtrDblClick = 3,
    kPtrRClick   = 4,
    kPtrDrag     = 5,
    kPtrScroll   = 6,
    kPtrDrag2    = 7,
    kPtrPinch    = 8,
    kPtrHold     = 9,
    kPtrSimGest  = 10,
    kPtrFrame    = 11,
    kPtrMulti    = 12,
};

struct PtrAction {
    uint8_t op;
    int32_t x1, y1, x2, y2;
    int32_t dy;
    uint32_t steps;
    uint32_t durMs;
};

struct PtrMultiSlot {
    uint8_t n;       // 0..kMaxContacts
    uint8_t flags;   // bit 0: 0=hid direct, 1=gest recognizer; bit 1: keepDown (kPtrMulti)
    uint8_t ids[kMaxContacts];
    int16_t x0[kMaxContacts], y0[kMaxContacts];
    int16_t x1[kMaxContacts], y1[kMaxContacts];
};

constexpr uint32_t kPtrQueueCap = 32u;
static PtrAction gPtrQ[kPtrQueueCap] = {};
static PtrMultiSlot gPtrMulti[kPtrQueueCap] = {};
static PtrMultiSlot gExecMulti = {};
static volatile uint32_t gPtrHead = 0u, gPtrTail = 0u, gPtrRunning = 0u;

static uint64_t hidNowUs() {
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000ULL;
}

__attribute__((noinline))
static void execSimGesture(int32_t kind) {
    // Feed synthetic finger frames straight through dispatchTouchFrameInternal() so real
    // production gesture & trackpad HID paths are exercised end-to-end on hardware!
    int32_t ids[4] = { 0, 1, 2, 3 };
    int32_t xs[4] = {}, ys[4] = {};
    if (kind == 1) {
        // Trackpad 1-finger relative move (+120,+40) then 1-finger tap (left click)
        xs[0] = 600; ys[0] = 1000;
        for (int i = 0; i <= 12; ++i) {
            xs[0] = 600 + i * 12; ys[0] = 1000 + i * 4;
            dispatchTouchFrameInternal(1, xs, ys, ids, nullptr, hidNowMs());
            IOSleep(8);
        }
        dispatchTouchFrameInternal(0, nullptr, nullptr, nullptr, nullptr, hidNowMs());
        IOSleep(80);
        // Tap
        xs[0] = 700; ys[0] = 1000;
        dispatchTouchFrameInternal(1, xs, ys, ids, nullptr, hidNowMs());
        IOSleep(40);
        dispatchTouchFrameInternal(0, nullptr, nullptr, nullptr, nullptr, hidNowMs());
        IOSleep(40);
        opd2515_touch_hid_tick();
    } else if (kind == 2) {
        // Trackpad 2-finger tap -> right click
        xs[0] = 600; xs[1] = 740; ys[0] = 1000; ys[1] = 1000;
        dispatchTouchFrameInternal(2, xs, ys, ids, nullptr, hidNowMs());
        IOSleep(50);
        dispatchTouchFrameInternal(0, nullptr, nullptr, nullptr, nullptr, hidNowMs());
        IOSleep(40);
        opd2515_touch_hid_tick();
    } else if (kind == 3) {
        // Trackpad 2-finger brisk swipe up -> vertical scroll + inertia ticks
        for (int i = 0; i <= 10; ++i) {
            xs[0] = 660; xs[1] = 800;
            ys[0] = 1500 - i * 32; ys[1] = 1500 - i * 32;
            dispatchTouchFrameInternal(2, xs, ys, ids, nullptr, hidNowMs());
            IOSleep(8);
        }
        dispatchTouchFrameInternal(0, nullptr, nullptr, nullptr, nullptr, hidNowMs());
        for (int k = 0; k < 25; ++k) {
            IOSleep(8);
            opd2515_touch_hid_tick();
        }
    } else if (kind == 4) {
        // 3-finger swipe up -> Mission Control (Ctrl+Up)
        for (int i = 0; i <= 10; ++i) {
            xs[0] = 560; xs[1] = 700; xs[2] = 840;
            ys[0] = ys[1] = ys[2] = 1400 - i * 24;
            dispatchTouchFrameInternal(3, xs, ys, ids, nullptr, hidNowMs());
            IOSleep(8);
        }
        dispatchTouchFrameInternal(0, nullptr, nullptr, nullptr, nullptr, hidNowMs());
    } else if (kind == 5) {
        // 4-finger double-tap -> hot-switch touch <-> trackpad (never steals 3-finger gestures)
        xs[0] = 480; xs[1] = 640; xs[2] = 800; xs[3] = 960;
        ys[0] = ys[1] = ys[2] = ys[3] = 1200;
        for (int c = 0; c < 2; ++c) {
            dispatchTouchFrameInternal(4, xs, ys, ids, nullptr, hidNowMs());
            IOSleep(50);
            dispatchTouchFrameInternal(0, nullptr, nullptr, nullptr, nullptr, hidNowMs());
            if (c == 0) IOSleep(110);
        }
    } else if (kind == 6) {
        // Trackpad double-tap-and-hold drag (+150 px)
        xs[0] = 700; ys[0] = 1000;
        dispatchTouchFrameInternal(1, xs, ys, ids, nullptr, hidNowMs());
        IOSleep(40);
        dispatchTouchFrameInternal(0, nullptr, nullptr, nullptr, nullptr, hidNowMs());
        IOSleep(80);
        for (int i = 0; i <= 12; ++i) {
            xs[0] = 700 + i * 14; ys[0] = 1000;
            dispatchTouchFrameInternal(1, xs, ys, ids, nullptr, hidNowMs());
            IOSleep(8);
        }
        dispatchTouchFrameInternal(0, nullptr, nullptr, nullptr, nullptr, hidNowMs());
    }
}

__attribute__((noinline))
static void execOnePtrAction(const PtrAction &a) {
    Opd2515TouchHid *m = __atomic_load_n(&gMouseDev, __ATOMIC_ACQUIRE);
    Opd2515TouchHid *t = __atomic_load_n(&gTouchDev, __ATOMIC_ACQUIRE);
    const uint32_t mode = __atomic_load_n(&gActiveMode, __ATOMIC_ACQUIRE);
    const char *opName = "op";

    if (a.op == kPtrMove) {
        opName = "move";
        if (m) m->sendMouseReport(0u, a.x1, a.y1, 0);
    } else if (a.op == kPtrTap || a.op == kPtrRClick || a.op == kPtrDblClick) {
        const uint8_t btn = (a.op == kPtrRClick) ? 0x02u : 0x01u;
        const int clicks = (a.op == kPtrDblClick) ? 2 : 1;
        opName = (a.op == kPtrRClick) ? "rclick" : (a.op == kPtrDblClick ? "dblclick" : "tap");
        int32_t xs[1] = { a.x1 }, ys[1] = { a.y1 }, ids[1] = { 0 };
        // Note: in kModeTrackpad, feed synthetic tap/drag through dispatchTouchFrameInternal so
        // 2D direct-touch keyboard rect routing is exercised 1:1 with real GT9966 hardware!
        if (mode == opd2515_touch::kModeTrackpad && btn == 1u) {
            for (int c = 0; c < clicks; ++c) {
                dispatchTouchFrameInternal(1, xs, ys, ids, nullptr, hidNowMs());
                IOSleep(60);
                dispatchTouchFrameInternal(0, nullptr, nullptr, nullptr, nullptr, hidNowMs());
                if (c + 1 < clicks) IOSleep(70);
            }
        } else {
            if (m && (mode & 2u)) {
                m->sendMouseReport(0u, a.x1, a.y1, 0); // 18ms hover before click prevents AppKit/SwiftUI drag mis-trigger
                IOSleep(18);
            }
            for (int c = 0; c < clicks; ++c) {
                if (t && (mode & 1u) && btn == 1u) t->sendTouchFrame(1, xs, ys, ids);
                if (m && (mode & 2u))              m->sendMouseReport(btn, a.x1, a.y1, 0);
                IOSleep(60);
                if (t && (mode & 1u) && btn == 1u) t->sendTouchFrame(0, xs, ys, ids);
                if (m && (mode & 2u))              m->sendMouseReport(0u, a.x1, a.y1, 0);
                if (c + 1 < clicks) IOSleep(70);
            }
        }
    } else if (a.op == kPtrDrag) {
        opName = "drag";
        const uint32_t dur = (a.durMs < 16u) ? 200u : (a.durMs > 5000u ? 5000u : a.durMs);
        const uint32_t steps = (dur / 8u > 1u) ? (dur / 8u) : 2u; // ~120 Hz interpolation
        int32_t xs[1] = { a.x1 }, ys[1] = { a.y1 }, ids[1] = { 0 };
        if (m && (mode & 2u)) {
            m->sendMouseReport(0u, a.x1, a.y1, 0);
            IOSleep(16);
            m->sendMouseReport(1u, a.x1, a.y1, 0);
        }
        if (t && (mode & 1u)) t->sendTouchFrame(1, xs, ys, ids);
        for (uint32_t s = 1u; s <= steps; ++s) {
            IOSleep(8);
            xs[0] = a.x1 + static_cast<int32_t>((static_cast<int64_t>(a.x2 - a.x1) * s) / steps);
            ys[0] = a.y1 + static_cast<int32_t>((static_cast<int64_t>(a.y2 - a.y1) * s) / steps);
            if (t && (mode & 1u)) t->sendTouchFrame(1, xs, ys, ids);
            if (m && (mode & 2u)) m->sendMouseReport(1u, xs[0], ys[0], 0);
        }
        IOSleep(16);
        if (t && (mode & 1u)) t->sendTouchFrame(0, xs, ys, ids);
        if (m && (mode & 2u)) m->sendMouseReport(0u, a.x2, a.y2, 0);
    } else if (a.op == kPtrDrag2 || a.op == kPtrPinch) {
        opName = (a.op == kPtrPinch) ? "pinch" : "drag2";
        const uint32_t dur = (a.durMs < 32u) ? 280u : (a.durMs > 5000u ? 5000u : a.durMs);
        const uint32_t steps = (dur / 8u > 1u) ? (dur / 8u) : 4u;
        int32_t ids[2] = { 0, 1 };
        int32_t xs[2] = {}, ys[2] = {};
        if (t) {
            for (uint32_t s = 0u; s <= steps; ++s) {
                if (a.op == kPtrDrag2) {
                    int32_t cx = a.x1 + static_cast<int32_t>((static_cast<int64_t>(a.x2 - a.x1) * s) / steps);
                    int32_t cy = a.y1 + static_cast<int32_t>((static_cast<int64_t>(a.y2 - a.y1) * s) / steps);
                    xs[0] = cx - 90; ys[0] = cy;
                    xs[1] = cx + 90; ys[1] = cy;
                } else {
                    int32_t r = a.x2 + static_cast<int32_t>((static_cast<int64_t>(a.y2 - a.x2) * s) / steps);
                    xs[0] = a.x1 - r; ys[0] = a.y1;
                    xs[1] = a.x1 + r; ys[1] = a.y1;
                }
                t->sendTouchFrame(2, xs, ys, ids);
                IOSleep(8);
            }
            IOSleep(16);
            t->sendTouchFrame(0, xs, ys, ids);
        }
    } else if (a.op == kPtrHold) {
        opName = "hold";
        const uint32_t dur = (a.durMs < 32u) ? 400u : (a.durMs > 5000u ? 5000u : a.durMs);
        int32_t xs[1] = { a.x1 }, ys[1] = { a.y1 }, ids[1] = { 0 };
        if (t) {
            t->sendTouchFrame(1, xs, ys, ids);
            IOSleep(dur);
            t->sendTouchFrame(0, xs, ys, ids);
        }
    } else if (a.op == kPtrSimGest) {
        opName = "simgest";
        execSimGesture(a.x1);
    } else if (a.op == kPtrScroll) {
        opName = "scroll";
        const uint32_t steps = (a.steps < 1u) ? 10u : (a.steps > 240u ? 240u : a.steps);
        const uint32_t dur   = (a.durMs < 16u) ? (steps * 8u) : (a.durMs > 10000u ? 10000u : a.durMs);
        uint32_t stepMs = dur / steps;
        if (stepMs < 4u) stepMs = 4u;
        int8_t dy = (a.dy < -127) ? -127 : (a.dy > 127 ? 127 : static_cast<int8_t>(a.dy));
        if (m) {
            m->sendMouseReport(0u, a.x1, a.y1, 0);
            IOSleep(16);
            for (uint32_t s = 0u; s < steps; ++s) {
                m->sendMouseReport(0u, a.x1, a.y1, dy);
                IOSleep(stepMs);
            }
        }
    }
    sm8845_usbcon_printf("[hid] %s (%d,%d) done ts_us=%llu\r\n", opName, a.x1, a.y1, (unsigned long long)hidNowUs());
}

__attribute__((noinline))
static void execMultiPtrAction(uint8_t op, uint32_t durMs) {
    Opd2515TouchHid *t = __atomic_load_n(&gTouchDev, __ATOMIC_ACQUIRE);
    const bool useGest = (gExecMulti.flags & 1u) != 0u;
    const bool keepDown = (gExecMulti.flags & 2u) != 0u;
    const uint8_t n = (gExecMulti.n > kMaxContacts) ? kMaxContacts : gExecMulti.n;
    int32_t xs[kMaxContacts] = {};
    int32_t ys[kMaxContacts] = {};
    int32_t ids[kMaxContacts] = {};
    for (uint8_t i = 0u; i < n; ++i) {
        ids[i] = gExecMulti.ids[i];
        xs[i] = gExecMulti.x0[i];
        ys[i] = gExecMulti.y0[i];
    }

    auto emit = [&](uint8_t cnt) {
        if (useGest) {
            dispatchTouchFrameInternal(cnt, cnt ? xs : nullptr, cnt ? ys : nullptr, cnt ? ids : nullptr, nullptr, hidNowMs());
        } else if (t) {
            t->sendTouchFrame(cnt, xs, ys, ids);
        }
    };

    if (op == kPtrFrame) {
        emit(n);
        sm8845_usbcon_printf("[hid] frame (%u,%u) done ts_us=%llu\r\n",
                             static_cast<unsigned>(n), static_cast<unsigned>(gExecMulti.flags),
                             (unsigned long long)hidNowUs());
        return;
    }

    // kPtrMulti: ~120 Hz linear interpolation across 1..kMaxContacts simultaneous fingers.
    const uint32_t dur = (durMs < 8u) ? 240u : (durMs > 5000u ? 5000u : durMs);
    const uint32_t steps = (dur / 8u > 1u) ? (dur / 8u) : 1u;
    if (n > 0u) {
        for (uint32_t s = 0u; s <= steps; ++s) {
            for (uint8_t i = 0u; i < n; ++i) {
                xs[i] = gExecMulti.x0[i] + static_cast<int32_t>((static_cast<int64_t>(gExecMulti.x1[i] - gExecMulti.x0[i]) * s) / steps);
                ys[i] = gExecMulti.y0[i] + static_cast<int32_t>((static_cast<int64_t>(gExecMulti.y1[i] - gExecMulti.y0[i]) * s) / steps);
            }
            emit(n);
            if (s < steps) IOSleep(8);
        }
        if (!keepDown) {
            IOSleep(16);
            emit(0u);
        }
    }
    sm8845_usbcon_printf("[hid] multi (%u,%u) done ts_us=%llu\r\n",
                         static_cast<unsigned>(n), static_cast<unsigned>(gExecMulti.flags),
                         (unsigned long long)hidNowUs());
}

static void ptrQueueWorker(void *, wait_result_t) {
    for (;;) {
        uint32_t h = __atomic_load_n(&gPtrHead, __ATOMIC_ACQUIRE);
        uint32_t t = __atomic_load_n(&gPtrTail, __ATOMIC_ACQUIRE);
        if (h == t) {
            __atomic_store_n(&gPtrRunning, 0u, __ATOMIC_RELEASE);
            // Re-check after clearing running to avoid missed wakeup race
            if (__atomic_load_n(&gPtrHead, __ATOMIC_ACQUIRE) != __atomic_load_n(&gPtrTail, __ATOMIC_ACQUIRE) &&
                __atomic_exchange_n(&gPtrRunning, 1u, __ATOMIC_ACQ_REL) == 0u) {
                continue;
            }
            break;
        }
        const uint32_t slot = h % kPtrQueueCap;
        PtrAction a = gPtrQ[slot];
        if (a.op == kPtrFrame || a.op == kPtrMulti) {
            gExecMulti = gPtrMulti[slot];
        }
        __atomic_store_n(&gPtrHead, h + 1u, __ATOMIC_RELEASE);
        if (a.op == kPtrFrame || a.op == kPtrMulti) {
            execMultiPtrAction(a.op, a.durMs);
        } else {
            execOnePtrAction(a);
        }
    }
    thread_terminate(current_thread());
}

static void ptrEnqueueMulti(const PtrAction &a, const PtrMultiSlot *ms) {
    uint32_t t = __atomic_load_n(&gPtrTail, __ATOMIC_ACQUIRE);
    uint32_t h = __atomic_load_n(&gPtrHead, __ATOMIC_ACQUIRE);
    if (t - h >= kPtrQueueCap) {
        sm8845_usbcon_printf("[hid] ptr queue full\r\n");
        return;
    }
    const uint32_t slot = t % kPtrQueueCap;
    gPtrQ[slot] = a;
    if (ms) {
        gPtrMulti[slot] = *ms;
    }
    __atomic_store_n(&gPtrTail, t + 1u, __ATOMIC_RELEASE);
    if (__atomic_exchange_n(&gPtrRunning, 1u, __ATOMIC_ACQ_REL) == 0u) {
        thread_t th = nullptr;
        if (kernel_thread_start(ptrQueueWorker, nullptr, &th) == KERN_SUCCESS) {
            thread_deallocate(th);
        } else {
            __atomic_store_n(&gPtrRunning, 0u, __ATOMIC_RELEASE);
        }
    }
}

static void ptrEnqueue(const PtrAction &a) {
    ptrEnqueueMulti(a, nullptr);
}

} // namespace

extern "C" {

void opd2515_touch_hid_start(void) {
    if (__atomic_exchange_n(&gKbdCmdRegistered, 1u, __ATOMIC_ACQ_REL) == 0) {
        sm8845_usbcon_register_cmd(opd2515KbdUsbconCmd);
    }
    if (__atomic_exchange_n(&gHidStarted, 1u, __ATOMIC_ACQ_REL) != 0) return;
    thread_t th = nullptr;
    if (kernel_thread_start(hidStartThread, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    }
}

void opd2515_kbd_send_wake(void) {
    if (!__atomic_load_n(&gKbdDev, __ATOMIC_ACQUIRE)) return;
    kbdEnqueue(3, 0, 0);
}

void opd2515_touch_hid_set_mode(uint32_t mode) {
    if (mode < 1 || mode > 4) mode = 1;
    applyModeChangeInternal(mode, "serial");
    if ((mode & 2u) != 0 && !__atomic_load_n(&gMouseDev, __ATOMIC_ACQUIRE)) {
        if (__atomic_exchange_n(&gMouseSpawning, 1u, __ATOMIC_ACQ_REL) == 0) {
            thread_t th = nullptr;
            if (kernel_thread_start(spawnMouseThread, nullptr, &th) == KERN_SUCCESS) {
                thread_deallocate(th);
            } else {
                __atomic_store_n(&gMouseSpawning, 0u, __ATOMIC_RELEASE);
            }
        }
    }
}

void opd2515_touch_hid_tick(void) {
    if (__atomic_load_n(&gGestureNeedsTick, __ATOMIC_ACQUIRE) == 0u) return;
    if (!__atomic_load_n(&gDriverMatched, __ATOMIC_ACQUIRE)) return;
    syncGestureConfigIfNeeded();
    opd2515_touch::GestureOutput go = opd2515_touch::processGestureTick(gGesture, hidNowMs());
    applyGestureOutput(go);
}

void opd2515_touch_hid_get_kbd_perf(uint32_t *p50Us, uint32_t *p95Us, uint32_t *cnt) {
    uint32_t p50 = 0, p95 = 0, p99 = 0;
    opd2515_touch::computeTouchPerfPercentiles(gKbdWakePerf, gKbdWakeScratch, p50, p95, p99);
    if (p50Us) *p50Us = p50;
    if (p95Us) *p95Us = p95;
    if (cnt)   *cnt   = gKbdWakePerf.count;
}

void opd2515_touch_hid_print_gesture_status(void) {
    syncGestureConfigIfNeeded();
    const auto &st = gGesture.stats;
    const auto &c  = gGesture.cfg;
    sm8845_usbcon_printf(
        "[gesture] mode=%u seq=%u frames=%u rel=%u taps=%u rclicks=%u drags=%u 3fdrag=%u lu=%u pinch=%u nav=%u 4f=%u notif=%u 5p=%u sz=%u\r\n",
        __atomic_load_n(&gActiveMode, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gModeSeq, __ATOMIC_ACQUIRE),
        st.frames, st.relReports, st.taps, st.rclicks, st.drags,
        st.threeDrags, st.lookups, st.pinchSteps, st.navSwipes,
        st.fourSwipes, st.notifSwipes, st.fivePinches, st.smartZooms);
    sm8845_usbcon_printf(
        "[gesture] scroll=%u inertia=%u 3f=%u dock=%u toggles=%u edgeDrop=%u pauseRst=%u | ctrlGet=%u ctrlSet=%u\r\n",
        st.scrollSteps, st.inertiaTicks, st.threeSwipes, st.dockSwipes,
        st.modeToggles, st.edgeDrops, st.pauseResets,
        __atomic_load_n(&gCtrlGetCount, __ATOMIC_RELAXED),
        __atomic_load_n(&gCtrlSetCount, __ATOMIC_RELAXED));
    sm8845_usbcon_printf(
        "[gesture] cfg: gain=%d/%d step=%d edge=%d nat=%d tap=%d rclk=%d drag=%d dlock=%d corner=%u inert=%d 3fdrag=%d lu=%d pinch=%d\r\n",
        c.gainNum, c.gainDen, c.scrollStepPx, c.edgeMarginPx,
        c.naturalScroll ? 1 : 0, c.enableTapToClick ? 1 : 0,
        c.enableTwoFingerRightClick ? 1 : 0, c.enableTapDrag ? 1 : 0,
        c.enableDragLock ? 1 : 0, static_cast<unsigned>(c.cornerSecondaryClick),
        c.enableInertiaScroll ? 1 : 0, c.enableThreeFingerDrag ? 1 : 0,
        c.enableThreeFingerLookup ? 1 : 0, c.enableTwoFingerPinch ? 1 : 0);
    sm8845_usbcon_printf(
        "[gesture] cfg2: nav=%d 3fv=%d 3fh=%d 4fv=%d 4fh=%d notif=%d desk=%d sz=%d 4ft=%d 4f1=%d edgeEn=%d rot=%u autoRot=%d lock=%d\r\n",
        c.enableSwipeNav ? 1 : 0, c.enableThreeFingerVert ? 1 : 0,
        c.enableThreeFingerHoriz ? 1 : 0, c.enableFourFingerVert ? 1 : 0,
        c.enableFourFingerHoriz ? 1 : 0, c.enableRightEdgeNotif ? 1 : 0,
        c.enableShowDesktopPinch ? 1 : 0, c.enableSmartZoom ? 1 : 0,
        c.enableFourFingerToggle ? 1 : 0, c.fourFingerSingleTapToggle ? 1 : 0,
        c.enableEdgeFilter ? 1 : 0, static_cast<unsigned>((c.displayRotation & 3u) * 90u),
        c.autoRotateEnable ? 1 : 0, c.rotationLocked ? 1 : 0);
}

void opd2515_touch_hid_sim_gesture(uint32_t kind) {
    PtrAction a = { kPtrSimGest, static_cast<int32_t>(kind), 0, 0, 0, 0, 0, 0 };
    ptrEnqueue(a);
}

uint32_t opd2515_touch_hid_get_mode(void) {
    return __atomic_load_n(&gActiveMode, __ATOMIC_ACQUIRE);
}

void opd2515_touch_hid_print_status(void) {
    Opd2515TouchHid *t = __atomic_load_n(&gTouchDev, __ATOMIC_ACQUIRE);
    Opd2515TouchHid *m = __atomic_load_n(&gMouseDev, __ATOMIC_ACQUIRE);
    Opd2515TouchHid *tp = __atomic_load_n(&gTrackpadDev, __ATOMIC_ACQUIRE);
    Opd2515TouchHid *k = __atomic_load_n(&gKbdDev, __ATOMIC_ACQUIRE);
    Opd2515TouchHid *s = __atomic_load_n(&gStylusDev, __ATOMIC_ACQUIRE);
    const char *drvName = gMatchedDriverName;
    if (t) {
        if (IORegistryEntry *liveDrv = findEventDriver(t, 4)) {
            strlcpy(gMatchedDriverName, liveDrv->getMetaClass()->getClassName(), sizeof(gMatchedDriverName));
            drvName = gMatchedDriverName;
        } else if (__atomic_load_n(&gDriverMatched, __ATOMIC_ACQUIRE)) {
            drvName = "(detached)";
        }
    }
    sm8845_usbcon_printf(
        "[hid] touchDev=%u(sent=%u err=%u rc=0x%x drv=%s) mouseDev=%u(sent=%u err=%u) tpDev=%u(sent=%u err=%u rc=0x%x btn=%u rel=%u) kbdDev=%u(sent=%u err=%u) stylusDev=%u(sent=%u err=%u rc=0x%x fl=0x%x tip=%u/%u palmDrop=%u pclk=%u ppalm=%u) uuid=%s\r\n",
        t ? 1u : 0u, t ? t->getSent() : 0u, t ? t->getErrors() : 0u, t ? static_cast<unsigned>(t->getLastRc()) : 0u,
        drvName,
        m ? 1u : 0u, m ? m->getSent() : 0u, m ? m->getErrors() : 0u,
        tp ? 1u : 0u, tp ? tp->getSent() : 0u, tp ? tp->getErrors() : 0u, tp ? static_cast<unsigned>(tp->getLastRc()) : 0u,
        tp ? static_cast<unsigned>(tp->getLastTpButtons()) : 0u,
        __atomic_load_n(&gTpOrphanReleases, __ATOMIC_RELAXED),
        k ? 1u : 0u, k ? k->getSent() : 0u, k ? k->getErrors() : 0u,
        s ? 1u : 0u, s ? s->getSent() : 0u, s ? s->getErrors() : 0u, s ? static_cast<unsigned>(s->getLastRc()) : 0u,
        s ? static_cast<unsigned>(s->getLastStylusFlags()) : 0u,
        __atomic_load_n(&gStylusTipDownCnt, __ATOMIC_RELAXED),
        __atomic_load_n(&gStylusTipUpCnt, __ATOMIC_RELAXED),
        __atomic_load_n(&gStylusPalmDrops, __ATOMIC_RELAXED),
        __atomic_load_n(&gStylusPenClickMode, __ATOMIC_RELAXED),
        __atomic_load_n(&gStylusPenPalmMode, __ATOMIC_RELAXED),
        gDisplayUuid[0] ? gDisplayUuid : "-");
}

void opd2515_touch_hid_dump_ioreg(void) {
    Opd2515TouchHid *t = __atomic_load_n(&gTouchDev, __ATOMIC_ACQUIRE);
    Opd2515TouchHid *m = __atomic_load_n(&gMouseDev, __ATOMIC_ACQUIRE);
    Opd2515TouchHid *tp = __atomic_load_n(&gTrackpadDev, __ATOMIC_ACQUIRE);
    Opd2515TouchHid *k = __atomic_load_n(&gKbdDev, __ATOMIC_ACQUIRE);
    Opd2515TouchHid *s = __atomic_load_n(&gStylusDev, __ATOMIC_ACQUIRE);
    sm8845_usbcon_printf("\r\n[hid] === IORegistry Subtree ===\r\n");
    if (t) dumpEntryTree(t, 0);
    else   sm8845_usbcon_printf("  (touchDev not started)\r\n");
    if (m) dumpEntryTree(m, 0);
    if (tp) dumpEntryTree(tp, 0);
    if (k) dumpEntryTree(k, 0);
    if (s) dumpEntryTree(s, 0);
}

void opd2515_touch_hid_sync_uuid(void) {
    Opd2515TouchHid *t = __atomic_load_n(&gTouchDev, __ATOMIC_ACQUIRE);
    if (!t) {
        sm8845_usbcon_printf("\r\n[hid] touchDev not started\r\n");
        return;
    }
    if (IORegistryEntry *drv = findEventDriver(t, 4)) {
        propagateDisplayProps(drv);
        strlcpy(gMatchedDriverName, drv->getMetaClass()->getClassName(), sizeof(gMatchedDriverName));
        sm8845_usbcon_printf("\r\n[hid] synced displayUUID=%s to %s\r\n", gDisplayUuid, gMatchedDriverName);
    } else {
        sm8845_usbcon_printf("\r\n[hid] no event driver under touchDev yet\r\n");
    }
}

void opd2515_touch_hid_inject_tap(int32_t x, int32_t y) {
    PtrAction a = { kPtrTap, x, y, 0, 0, 0, 0, 0 };
    ptrEnqueue(a);
}

void opd2515_touch_hid_inject_move(int32_t x, int32_t y) {
    PtrAction a = { kPtrMove, x, y, 0, 0, 0, 0, 0 };
    ptrEnqueue(a);
}

void opd2515_touch_hid_inject_dblclick(int32_t x, int32_t y) {
    PtrAction a = { kPtrDblClick, x, y, 0, 0, 0, 0, 0 };
    ptrEnqueue(a);
}

void opd2515_touch_hid_inject_rclick(int32_t x, int32_t y) {
    PtrAction a = { kPtrRClick, x, y, 0, 0, 0, 0, 0 };
    ptrEnqueue(a);
}

void opd2515_touch_hid_inject_drag(int32_t x1, int32_t y1, int32_t x2, int32_t y2, uint32_t durMs) {
    PtrAction a = { kPtrDrag, x1, y1, x2, y2, 0, 0, durMs };
    ptrEnqueue(a);
}

void opd2515_touch_hid_inject_drag2(int32_t x1, int32_t y1, int32_t x2, int32_t y2, uint32_t durMs) {
    PtrAction a = { kPtrDrag2, x1, y1, x2, y2, 0, 0, durMs };
    ptrEnqueue(a);
}

void opd2515_touch_hid_inject_pinch(int32_t cx, int32_t cy, int32_t r1, int32_t r2, uint32_t durMs) {
    PtrAction a = { kPtrPinch, cx, cy, r1, r2, 0, 0, durMs };
    ptrEnqueue(a);
}

void opd2515_touch_hid_inject_hold(int32_t x, int32_t y, uint32_t durMs) {
    PtrAction a = { kPtrHold, x, y, 0, 0, 0, 0, durMs };
    ptrEnqueue(a);
}

void opd2515_touch_hid_inject_scroll(int32_t x, int32_t y, int32_t dy, uint32_t steps, uint32_t durMs) {
    PtrAction a = { kPtrScroll, x, y, 0, 0, dy, steps, durMs };
    ptrEnqueue(a);
}

static inline int16_t clampPanelCoord(int32_t v, int32_t hi) {
    if (v < 0) return 0;
    if (v > hi) return static_cast<int16_t>(hi);
    return static_cast<int16_t>(v);
}

void opd2515_touch_hid_inject_frame(uint32_t flags, uint32_t n, const int32_t *ids, const int32_t *xs, const int32_t *ys) {
    if (n > kMaxContacts) n = kMaxContacts;
    PtrMultiSlot ms = {};
    ms.n = static_cast<uint8_t>(n);
    ms.flags = static_cast<uint8_t>(flags & 1u);
    for (uint32_t i = 0u; i < n; ++i) {
        int32_t id = ids ? ids[i] : static_cast<int32_t>(i);
        ms.ids[i] = static_cast<uint8_t>((id < 0 || id > 9) ? static_cast<int32_t>(i) : id);
        ms.x0[i] = clampPanelCoord(xs ? xs[i] : 0, opd2515_touch::kPanelMaxX);
        ms.y0[i] = clampPanelCoord(ys ? ys[i] : 0, opd2515_touch::kPanelMaxY);
    }
    PtrAction a = { kPtrFrame, static_cast<int32_t>(n), static_cast<int32_t>(ms.flags), 0, 0, 0, 0, 0 };
    ptrEnqueueMulti(a, &ms);
}

void opd2515_touch_hid_inject_multi(uint32_t flags, uint32_t durMs, uint32_t n,
                                    const int32_t *ids,
                                    const int32_t *x0, const int32_t *y0,
                                    const int32_t *x1, const int32_t *y1) {
    if (n == 0u) return;
    if (n > kMaxContacts) n = kMaxContacts;
    PtrMultiSlot ms = {};
    ms.n = static_cast<uint8_t>(n);
    ms.flags = static_cast<uint8_t>(flags & 3u);
    for (uint32_t i = 0u; i < n; ++i) {
        int32_t id = ids ? ids[i] : static_cast<int32_t>(i);
        ms.ids[i] = static_cast<uint8_t>((id < 0 || id > 9) ? static_cast<int32_t>(i) : id);
        ms.x0[i] = clampPanelCoord(x0 ? x0[i] : 0, opd2515_touch::kPanelMaxX);
        ms.y0[i] = clampPanelCoord(y0 ? y0[i] : 0, opd2515_touch::kPanelMaxY);
        ms.x1[i] = clampPanelCoord(x1 ? x1[i] : 0, opd2515_touch::kPanelMaxX);
        ms.y1[i] = clampPanelCoord(y1 ? y1[i] : 0, opd2515_touch::kPanelMaxY);
    }
    PtrAction a = { kPtrMulti, static_cast<int32_t>(n), static_cast<int32_t>(ms.flags), 0, 0, 0, 0, durMs };
    ptrEnqueueMulti(a, &ms);
}

void opd2515_hid_consumer_set(uint16_t usage) {
    kbdEnqueue(2, 0, usage);
}

void opd2515_hid_key_tap(uint8_t mods, uint8_t usage) {
    kbdEnqueue(0, mods, static_cast<uint16_t>(usage));
}

void opd2515_kbd_set_keepalive(uint32_t sec) {
    if (sec > 3600u) sec = 3600u;
    __atomic_store_n(&gKeepaliveSec, sec, __ATOMIC_RELEASE);
}

uint32_t opd2515_kbd_get_keepalive(void) {
    return __atomic_load_n(&gKeepaliveSec, __ATOMIC_ACQUIRE);
}

void opd2515_touch_post_lock_action(void) {
    kbdEnqueue(5u, static_cast<uint8_t>(opd2515_touch::kGestKeyLockScreen), 0u);
}

int opd2515_touch_ctrl_active(void) {
    return __atomic_load_n(&gCtrlSetCount, __ATOMIC_RELAXED) > 0u ? 1 : 0;
}

__attribute__((visibility("hidden")))
void opd2515_touch_hid_set_pen_click(uint32_t mode) {
    if (mode > 2u) mode = 0u;
    __atomic_store_n(&gStylusPenClickMode, mode, __ATOMIC_RELEASE);
    if (mode == 0u && __atomic_exchange_n(&gStylusMirrorActive, 0u, __ATOMIC_ACQ_REL) != 0u) {
        if (Opd2515TouchHid *t = __atomic_load_n(&gTouchDev, __ATOMIC_ACQUIRE)) {
            t->sendTouchFrame(0, nullptr, nullptr, nullptr, nullptr);
        }
    }
}

__attribute__((visibility("hidden")))
uint32_t opd2515_touch_hid_get_pen_click(void) {
    return __atomic_load_n(&gStylusPenClickMode, __ATOMIC_ACQUIRE);
}

__attribute__((visibility("hidden")))
void opd2515_touch_hid_set_pen_palm(uint32_t mode) {
    if (mode > 2u) mode = 2u;
    __atomic_store_n(&gStylusPenPalmMode, mode, __ATOMIC_RELEASE);
    if (mode == 0u) {
        __atomic_store_n(&gStylusActiveAbs, 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&gStylusCancelledTouch, 0u, __ATOMIC_RELEASE);
    }
}

__attribute__((visibility("hidden")))
uint32_t opd2515_touch_hid_get_pen_palm(void) {
    return __atomic_load_n(&gStylusPenPalmMode, __ATOMIC_ACQUIRE);
}

__attribute__((visibility("hidden")))
void opd2515_touch_hid_stylus(uint8_t flags, uint16_t x, uint16_t y,
                              uint16_t pressure, int8_t tiltX, int8_t tiltY,
                              uint64_t captureAbs) {
    const uint8_t curFlags = static_cast<uint8_t>(flags & 0x1fu);
    const bool inRange = (curFlags & opd2515_stylus::kFlagInRange) != 0u;
    const bool tipDown = inRange && ((curFlags & opd2515_stylus::kFlagTipSwitch) != 0u);
    const uint8_t prevFlags = static_cast<uint8_t>(__atomic_exchange_n(&gStylusPrevFlags, curFlags, __ATOMIC_ACQ_REL) & 0x1fu);
    const bool prevTipDown = ((prevFlags & opd2515_stylus::kFlagInRange) != 0u) &&
                             ((prevFlags & opd2515_stylus::kFlagTipSwitch) != 0u);

    if (tipDown && !prevTipDown) {
        __atomic_fetch_add(&gStylusTipDownCnt, 1u, __ATOMIC_RELAXED);
    } else if (!tipDown && prevTipDown) {
        __atomic_fetch_add(&gStylusTipUpCnt, 1u, __ATOMIC_RELAXED);
    }

    const uint32_t palmMode = __atomic_load_n(&gStylusPenPalmMode, __ATOMIC_ACQUIRE);
    const bool shouldRejectPalm = (palmMode == 2u) ? inRange : (palmMode == 1u ? tipDown : false);
    if (shouldRejectPalm) {
        const uint64_t now = mach_absolute_time();
        __atomic_store_n(&gStylusActiveAbs, now, __ATOMIC_RELEASE);
        if (__atomic_exchange_n(&gStylusCancelledTouch, 1u, __ATOMIC_ACQ_REL) == 0u) {
            if (Opd2515TouchHid *t = __atomic_load_n(&gTouchDev, __ATOMIC_ACQUIRE)) {
                t->sendTouchCancelFrame(captureAbs);
            }
            resetGestureAndReleaseTrackpad();
        }
    }
    if (inRange) {
        const uint64_t now = mach_absolute_time();
        __atomic_store_n(&opd2515_ui_touch_abs, now, __ATOMIC_RELEASE);
        opd2515_gov_wake_on_input(now);
        static uint64_t lastPenPmAbs = 0ULL;
        uint64_t dtNs = 0ULL;
        if (!lastPenPmAbs || (now > lastPenPmAbs && (absolutetime_to_nanoseconds(now - lastPenPmAbs, &dtNs), dtNs >= 2000000000ULL))) {
            lastPenPmAbs = now;
            reportPmUserActivity("Opd2515Stylus");
        }
    }
    Opd2515TouchHid *s = __atomic_load_n(&gStylusDev, __ATOMIC_ACQUIRE);
    if (s) {
        // Strictly separate TipSwitch 1->0 from InRange 1->0 at the same (x, y)
        // when proximity drops abruptly while touching.
        if (!inRange && prevTipDown) {
            const uint8_t upFlags = static_cast<uint8_t>((prevFlags & ~opd2515_stylus::kFlagTipSwitch) | opd2515_stylus::kFlagInRange);
            const uint8_t upRep[kStylusReportLen] = {
                kStylusReportId,
                upFlags,
                static_cast<uint8_t>(x & 0xffu),
                static_cast<uint8_t>((x >> 8) & 0xffu),
                static_cast<uint8_t>(y & 0xffu),
                static_cast<uint8_t>((y >> 8) & 0xffu),
                0u, 0u,
                static_cast<uint8_t>(tiltX),
                static_cast<uint8_t>(tiltY),
            };
            s->sendStylusReport(upRep, captureAbs);
        }
        const uint16_t press = tipDown ? (pressure > opd2515_stylus::kStylusMaxPress ? opd2515_stylus::kStylusMaxPress : pressure) : 0u;
        const uint8_t report[kStylusReportLen] = {
            kStylusReportId,
            curFlags,
            static_cast<uint8_t>(x & 0xffu),
            static_cast<uint8_t>((x >> 8) & 0xffu),
            static_cast<uint8_t>(y & 0xffu),
            static_cast<uint8_t>((y >> 8) & 0xffu),
            static_cast<uint8_t>(press & 0xffu),
            static_cast<uint8_t>((press >> 8) & 0xffu),
            static_cast<uint8_t>(tiltX),
            static_cast<uint8_t>(tiltY),
        };
        s->sendStylusReport(report, captureAbs);
    }

    // Optional hot-toggle: mirror stylus tip contact onto direct-touch TouchScreen (same displayUUID coords)
    const uint32_t clkMode = __atomic_load_n(&gStylusPenClickMode, __ATOMIC_ACQUIRE);
    const uint32_t touchMode = __atomic_load_n(&gActiveMode, __ATOMIC_ACQUIRE);
    const bool wantMirror = tipDown && (clkMode == 1u || (clkMode == 2u && touchMode == opd2515_touch::kModeTrackpad));
    if (Opd2515TouchHid *t = __atomic_load_n(&gTouchDev, __ATOMIC_ACQUIRE)) {
        if (wantMirror) {
            int32_t tx = static_cast<int32_t>(x >> 4);
            int32_t ty = static_cast<int32_t>(y >> 4);
            int32_t tid = 0;
            int32_t tw = 160;
            if (tx > 1679) tx = 1679;
            if (ty > 2519) ty = 2519;
            __atomic_store_n(&gStylusMirrorActive, 1u, __ATOMIC_RELEASE);
            t->sendTouchFrame(1u, &tx, &ty, &tid, &tw, captureAbs);
        } else if (__atomic_exchange_n(&gStylusMirrorActive, 0u, __ATOMIC_ACQ_REL) != 0u) {
            t->sendTouchFrame(0u, nullptr, nullptr, nullptr, nullptr, captureAbs);
        }
    }
}

} // extern "C"
