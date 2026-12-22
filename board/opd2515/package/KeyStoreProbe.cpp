// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): AppleKeyStoreState probe (aks=1, offline-key-events=1).
// Software-only device state and key wrapping keyed from /chosen/unique-chip-id.
#include <IOKit/IOService.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>

extern kmod_info_t g_kernel_kmod_info;
extern "C" void native_keyevents_static_init(void) __asm__("__GLOBAL__sub_I_NativeKeyStoreEvents.cpp");
extern "C" IOService *native_keyevents_allocate(void);

extern "C" {
// Board built-in kernel boot arguments (fallback behind explicit loader CommandLine via
// 0035-opd2515-builtin-boot-args.patch and kperf-static-if-builtin-args.patch).
// Keeps the loader command line well under 1023 bytes while letting Apple ID, FairPlay/Anisette,
// APNs, IDS/iMessage, Bluetooth, AirDrop, Continuity, and AirPlay daemons read kern.hv_vmm_present
// as 0 (AMFI/WindowServer keep /defaults/vmm-present = 1). Explicit `vmm-hide=...` on the command
// line overrides this list.
char PE_builtin_boot_args[] =
    "vmm-hide=bluetoothd,BlueTool,sharingd,rapportd,wifip2pd,"
    "adid,fairplayd,fairplaydeviceidentityd,akd,apsd,identityservicesd,imagent,"
    "corebrightnessd,AirPlayXPCHelper,AirPlayUIAgent,ControlCenter,"
    "useractivityd,UniversalControl,AirPlay+Receiver,ContinuityCaptureAgent,"
    "SidecarRelay,SidecarDisplayAgent,avconferenced,callservicesd,chronod,"
    "iPhone+Mirroring";

volatile uint32_t native_keyevents_stage;
volatile uint32_t native_keyevents_refused_opens;
volatile int native_keyevents_status = -1;
volatile uint64_t native_keyevents_service;
volatile uint32_t native_aks_opens;
volatile uint32_t native_aks_calls;

void native_keyevents_open_refused(void) {
    native_keyevents_refused_opens = native_keyevents_refused_opens + 1;
}

bool native_aks_state_enabled(void) {
    static int cached = -1;
    if (cached < 0) {
        unsigned value = 0;
        cached = PE_parse_boot_argn("aks", &value, sizeof(value)) && value == 1;
    }
    return cached == 1;
}

uint32_t native_aks_lock_state(void) {
    static int cached = -1;
    if (cached < 0) {
        unsigned value = 0;
        if (!PE_parse_boot_argn("aks-sls", &value, sizeof(value)) || value > 7) value = 0;
        cached = (int)value;
    }
    return (uint32_t)cached;
}

size_t native_aks_device_id(uint8_t *out, size_t capacity) {
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    OSData *id = chosen ? OSDynamicCast(OSData, chosen->getProperty("unique-chip-id")) : nullptr;
    size_t n = 0;
    if (id && id->getLength() >= 8 && id->getLength() <= capacity) {
        const uint8_t *bytes = static_cast<const uint8_t *>(id->getBytesNoCopy());
        bool nonzero = false;
        for (unsigned i = 0; i < id->getLength(); ++i) {
            out[i] = bytes[i];
            nonzero |= (bytes[i] != 0);
        }
        if (nonzero) n = id->getLength();
    }
    if (chosen) chosen->release();
    return n;
}

void native_aks_opened(void) {
    native_aks_opens = native_aks_opens + 1;
}

void native_aks_call(uint32_t selector, int32_t result) {
    (void)selector;
    (void)result;
    native_aks_calls = native_aks_calls + 1;
}

void native_keystore_probe(void) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("offline-key-events", &enabled, sizeof(enabled)) || enabled != 1 ||
        native_keyevents_stage) {
        return;
    }
    native_keyevents_stage = 1;
    native_keyevents_status = kIOReturnNotPermitted;
    if (!native_aks_state_enabled()) {
        IOLog("OPD2515-AKS: aks=1 not set, skipping\n");
        return;
    }
    const OSSymbol *name = OSSymbol::withCString("AppleKeyStore");
    bool absent = name && !OSMetaClass::getMetaClassWithName(name);
    OSSafeReleaseNULL(name);
    if (!absent) {
        IOLog("OPD2515-AKS: AppleKeyStore class already present\n");
        return;
    }
    IOService *provider = IOService::getResourceService();
    if (!provider) return;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return;
    native_keyevents_static_init();
    native_keyevents_status = OSMetaClass::postModLoad(handle);
    if (native_keyevents_status) {
        IOLog("OPD2515-AKS: postModLoad failed (%d)\n", native_keyevents_status);
        return;
    }
    native_keyevents_stage = 2;
    IOService *service = native_keyevents_allocate();
    bool initialized = service && service->init();
    bool attached = initialized && service->attach(provider);
    bool started = attached && service->start(provider);
    if (!started) {
        if (attached) service->detach(provider);
        OSSafeReleaseNULL(service);
        native_keyevents_status = kIOReturnError;
        IOLog("OPD2515-AKS: start failed\n");
        return;
    }
    native_keyevents_service = (uintptr_t)service;
    native_keyevents_status = kIOReturnSuccess;
    native_keyevents_stage = 3;
    IOLog("OPD2515-AKS: AppleKeyStore registered (aks=1, lock_state=%u)\n", native_aks_lock_state());
}
}
