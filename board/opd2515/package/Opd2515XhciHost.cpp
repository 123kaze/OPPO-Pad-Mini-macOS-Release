// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): Phase A1.2 macOS AppleUSBXHCI Host Subclass & Nub.
//
// Adapts the UniXNU-iceland / UniXNU-sheng late-registered AppleUSBXHCI pattern for macOS 27.3
// (26C5035r, kernelcache d1003b51). Programmatically publishes Opd2515UsbHostNub with the first
// 32 KiB xHCI window at 0x0a600000 and 3 interrupt sources backed by GIC SPI 133 (INTID 165)
// plus an adaptive 4 ms / 20 ms thread_call poll for interrupters 1 (I/O) and 2 (isochronous).
//
// Build rule: compiled with __mod_init_func stripped; static init runs lazily on first host entry
// via OSMetaClass::preModLoad / postModLoad after loading com.apple.driver.usb.AppleUSBXHCI.
#include "OriginalUsbXhciABI.h"
#include "Opd2515Usb.h"

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOInterrupts.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <mach/kmod.h>
#include <stdint.h>
#include <string.h>

extern "C" {
boolean_t ml_set_interrupts_enabled(boolean_t enable);
int ml_io_increase_timeouts_phys(vm_offset_t ioaddr_base, unsigned int size,
                                 uint32_t read_timeout_us, uint32_t write_timeout_us);
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                           uint32_t *readback, uint64_t *router);
IOReturn armcpu_spi_mask(uint32_t intid, bool masked);
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
void opd2515_xhci_static_init(void) __asm__("__GLOBAL__sub_I_Opd2515XhciHost.cpp");
}

extern kmod_info_t g_kernel_kmod_info;

namespace {

constexpr uint64_t kXhciBasePhys = 0x0a600000ULL;
constexpr uint32_t kXhciWinSize  = 0x00008000u;
constexpr uint32_t kUsbCoreIntid = 165u; // GIC SPI 133 + 32, level-high

volatile uint32_t gIrqs = 0u, gSecCalls = 0u, gPolls = 0u, gServing = 0u;
volatile uint32_t gToldSelf = 0u, gToldState = 0u, gCreateCalls = 0u, gCreateRc = 0u;
volatile uint32_t gHostStopped = 0u, gHostFreed = 0u, gLeaving = 0u;
bool gIoTimeoutRaised = false;
uint32_t gDevIds[8] = {};
uint32_t gDevN = 0u, gSeenIrqs = 0u;
uint64_t gEnterAt = 0u, gBusyUntil = 0u, gHoldAbs = 0u;
IOMemoryMap *gRegsMap = nullptr;
volatile uint8_t *gRtVa = nullptr;

// Gunyah EL2 ISV=1 non-writeback 32-bit MMIO helpers.
__attribute__((noinline))
uint32_t ld32(volatile uint32_t *a) {
    uint32_t v = 0u;
    __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
    return v;
}

__attribute__((noinline))
void st32(volatile uint32_t *a, uint32_t v) {
    __asm__ volatile("str %w0, [%1]" :: "r"(v), "r"(a) : "memory");
}

static inline void barrier() {
    __asm__ volatile("dsb sy" ::: "memory");
}

} // namespace

class Opd2515UsbHostNub : public IOService {
    OSDeclareDefaultStructors(Opd2515UsbHostNub)

    struct Source {
        IOInterruptAction action;
        OSObject         *target;
        void             *refcon;
        volatile bool     enabled;
    };
    static constexpr int kSources = 3;
    Source fSrc[kSources] = {};

    static void primary(void *);
    void applyMask() {
        const bool wantUnmask = fSrc[0].enabled && (fSrc[0].action != nullptr);
        (void)armcpu_spi_mask(kUsbCoreIntid, !wantUnmask);
    }

public:
    void secondary();
    bool hasSecondary() const { return fSrc[1].action != nullptr || fSrc[2].action != nullptr; }

    IOReturn getInterruptType(int source, int *type) override {
        if (source < 0 || source >= kSources || !type) return kIOReturnNoInterrupt;
        *type = (source == 0) ? kIOInterruptTypeLevel : kIOInterruptTypeEdge;
        return kIOReturnSuccess;
    }

    IOReturn registerInterrupt(int source, OSObject *owner, IOInterruptAction handler, void *context) override;

    IOReturn unregisterInterrupt(int source) override {
        if (source < 0 || source >= kSources) return kIOReturnNoInterrupt;
        fSrc[source].enabled = false;
        if (source == 0) applyMask();
        __asm__ volatile("dmb ish" ::: "memory");
        fSrc[source].action = nullptr;
        fSrc[source].target = nullptr;
        fSrc[source].refcon = nullptr;
        __asm__ volatile("dmb ish" ::: "memory");
        for (uint32_t spin = 0u; source != 0 && spin < 5000000u && __atomic_load_n(&gServing, __ATOMIC_ACQUIRE); ++spin) {
            __asm__ volatile("yield" ::: "memory");
        }
        return kIOReturnSuccess;
    }

    IOReturn enableInterrupt(int source) override {
        if (source < 0 || source >= kSources) return kIOReturnNoInterrupt;
        fSrc[source].enabled = true;
        if (source == 0) applyMask();
        return kIOReturnSuccess;
    }

    IOReturn disableInterrupt(int source) override {
        if (source < 0 || source >= kSources) return kIOReturnNoInterrupt;
        fSrc[source].enabled = false;
        if (source == 0) applyMask();
        return kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(Opd2515UsbHostNub, IOService)

namespace {

Opd2515UsbHostNub *volatile gActiveNub = nullptr;
bool gLineAttached = false;
thread_call_t gPollCall = nullptr;

void armPollMs(uint32_t ms) {
    if (!gPollCall) return;
    uint64_t deadline = 0u;
    clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
    thread_call_enter_delayed(gPollCall, deadline);
}

void pollSecondary(thread_call_param_t, thread_call_param_t) {
    Opd2515UsbHostNub *self = gActiveNub;
    if (!self || !self->hasSecondary()) return;
    gPolls = gPolls + 1u;

    const uint32_t irqs = gIrqs;
    bool busy = (irqs != gSeenIrqs);
    gSeenIrqs = irqs;
    if (gRtVa) {
        const uint32_t iman1 = ld32(reinterpret_cast<volatile uint32_t *>(gRtVa + 0x40u));
        const uint32_t iman2 = ld32(reinterpret_cast<volatile uint32_t *>(gRtVa + 0x60u));
        if ((iman1 | iman2) & 1u) busy = true;
    }

    const boolean_t was = ml_set_interrupts_enabled(FALSE);
    self->secondary();
    ml_set_interrupts_enabled(was);

    const uint64_t now = mach_absolute_time();
    if (busy) gBusyUntil = now + gHoldAbs;
    armPollMs((now < gBusyUntil) ? 4u : 20u);
}

} // namespace

void Opd2515UsbHostNub::secondary() {
    if (__atomic_exchange_n(&gServing, 1u, __ATOMIC_ACQUIRE)) return;
    for (int s = 1; s < kSources; ++s) {
        const IOInterruptAction action = fSrc[s].action;
        OSObject *const target = fSrc[s].target;
        void *const refcon = fSrc[s].refcon;
        if (fSrc[s].enabled && action) {
            gSecCalls = gSecCalls + 1u;
            action(target, refcon, this, s);
        }
    }
    __atomic_store_n(&gServing, 0u, __ATOMIC_RELEASE);
}

void Opd2515UsbHostNub::primary(void *) {
    Opd2515UsbHostNub *self = gActiveNub;
    gIrqs = gIrqs + 1u;
    if (self && self->fSrc[0].enabled && self->fSrc[0].action) {
        self->fSrc[0].action(self->fSrc[0].target, self->fSrc[0].refcon, self, 0);
        self->secondary();
    } else {
        (void)armcpu_spi_mask(kUsbCoreIntid, true);
    }
}

IOReturn Opd2515UsbHostNub::registerInterrupt(int source, OSObject *owner, IOInterruptAction handler, void *context) {
    if (source < 0 || source >= kSources || !handler) return kIOReturnNoInterrupt;
    Source &src = fSrc[source];
    if (src.action) return kIOReturnNoResources;
    src.target = owner;
    src.refcon = context;
    src.enabled = false;
    __asm__ volatile("dmb ish" ::: "memory");
    src.action = handler;
    if (source != 0) {
        if (!gPollCall) gPollCall = thread_call_allocate(pollSecondary, nullptr);
        armPollMs(4u);
        return kIOReturnSuccess;
    }
    if (!gLineAttached) {
        uint32_t rb = 0u;
        uint64_t rt = 0u;
        if (armcpu_spi_attach(kUsbCoreIntid, false, primary, nullptr, &rb, &rt) != kIOReturnSuccess) {
            src.action = nullptr;
            return kIOReturnNoResources;
        }
        gLineAttached = true;
    }
    applyMask();
    return kIOReturnSuccess;
}

class Opd2515XhciHost : public AppleUSBXHCI {
    OSDeclareDefaultStructors(Opd2515XhciHost)

public:
    uint32_t XHCI_DESIRED_POWER() override { return 3u; }

    // DWC3 write-64-hi-lo-quirk: read lo then hi; write hi then lo (essential for DRAM > 4 GiB).
    uint64_t XHCI_READ64(void *base, uint32_t offset) override {
        volatile uint32_t *at = reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(base) + offset);
        const uint64_t lo = ld32(at);
        return lo | (static_cast<uint64_t>(ld32(at + 1)) << 32);
    }

    void XHCI_WRITE64(void *base, uint32_t offset, uint64_t value) override {
        volatile uint32_t *at = reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(base) + offset);
        st32(at + 1, static_cast<uint32_t>(value >> 32));
        barrier();
        st32(at, static_cast<uint32_t>(value));
        barrier();
    }

    IOReturn powerStateDidChangeTo(IOPMPowerFlags caps, unsigned long state, IOService *who) override {
        if (who == this) {
            gToldSelf = gToldSelf + 1u;
            gToldState = static_cast<uint32_t>(state);
        }
        return AppleUSBXHCI::powerStateDidChangeTo(caps, state, who);
    }

    void stop(IOService *provider) override {
        AppleUSBXHCI::stop(provider);
        __atomic_store_n(&gHostStopped, 1u, __ATOMIC_RELEASE);
    }

    void free() override {
        __atomic_store_n(&gHostFreed, 1u, __ATOMIC_RELEASE);
        AppleUSBXHCI::free();
    }

    IOReturn XHCI_CREATE_PORTS() override {
        const IOReturn r = AppleUSBXHCI::XHCI_CREATE_PORTS();
        uint32_t made = 0u, count = 0u;
        census(&made, &count);
        gCreateCalls = gCreateCalls + 1u;
        gCreateRc = static_cast<uint32_t>(r);
        sm8845_usbcon_printf("[usb] xhci: createPorts rc=0x%x made=%u/%u\r\n",
                             static_cast<unsigned>(r), made, count);
        return r;
    }

    // 26C5035r AppleUSBHostController/AppleUSBXHCI fields: +0x548 port array, +0x550 port count.
    void census(uint32_t *made, uint32_t *count) const {
        const uint8_t *self = reinterpret_cast<const uint8_t *>(this);
        void *const *ports = *reinterpret_cast<void *const *const *>(self + 0x548u);
        const uint32_t n = *reinterpret_cast<const uint32_t *>(self + 0x550u);
        *count = n;
        *made = 0u;
        for (uint32_t i = 0u; ports && i < n && i < 32u; ++i) {
            if (ports[i] != nullptr) (*made)++;
        }
    }
};
OSDefineMetaClassAndStructors(Opd2515XhciHost, AppleUSBXHCI)

namespace {

int gClassState = 0;
Opd2515UsbHostNub *gNub = nullptr;
Opd2515XhciHost *gHost = nullptr;

__attribute__((noinline))
int ensureClasses() {
    if (gClassState != 0) return gClassState;
    const OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.driver.usb.AppleUSBXHCI");
    void *handle = nullptr;
    if (loaded != kOSReturnSuccess && loaded != kOSKextReturnStartStopError) {
        gClassState = -1;
    } else if (!(handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name))) {
        gClassState = -2;
    } else {
        opd2515_xhci_static_init();
        gClassState = OSMetaClass::postModLoad(handle) ? -3 : 1;
    }
    if (gClassState < 0) {
        sm8845_usbcon_printf("[usb] xhci: class init failed (%d, kext=0x%x)\r\n", gClassState, loaded);
    }
    return gClassState;
}

} // namespace

extern "C" int opd2515_xhci_enter(void) {
    if (ensureClasses() < 0) return -1;
    if (gNub) return -2;

    if (!gIoTimeoutRaised) {
        // Under Gunyah EL2, 32-bit MMIO reads from AppleUSBXHCI via ml_io_read32() can
        // occasionally exceed DEVELOPMENT XNU's 500 us report-phy-read-delay threshold.
        (void)ml_io_increase_timeouts_phys(kXhciBasePhys, kXhciWinSize, 50000u, 50000u);
        gIoTimeoutRaised = true;
    }

    opd2515_pm_set_usb_host_active(1);
    __atomic_store_n(&gHostStopped, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gHostFreed, 0u, __ATOMIC_RELEASE);
    gDevN = 0u;
    gSeenIrqs = gIrqs;
    gEnterAt = mach_absolute_time();
    nanoseconds_to_absolutetime(250ULL * 1000000ULL, &gHoldAbs);
    gBusyUntil = gEnterAt + gHoldAbs;

    if (!gRegsMap) {
        if (IODeviceMemory *mem = IODeviceMemory::withRange(kXhciBasePhys, kXhciWinSize)) {
            gRegsMap = mem->map(kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly);
            mem->release();
        }
    }
    gRtVa = nullptr;
    if (gRegsMap && gRegsMap->getVirtualAddress()) {
        volatile uint8_t *base = reinterpret_cast<volatile uint8_t *>(gRegsMap->getVirtualAddress());
        const uint32_t rts = ld32(reinterpret_cast<volatile uint32_t *>(base + 0x18u)) & ~0x1fu;
        if (rts != 0u && rts + 0x80u <= kXhciWinSize) gRtVa = base + rts;
    }

    Opd2515UsbHostNub *nub = OSTypeAlloc(Opd2515UsbHostNub);
    IODeviceMemory *range = IODeviceMemory::withRange(kXhciBasePhys, kXhciWinSize);
    const OSObject *rangeObj = range;
    OSArray *ranges = rangeObj ? OSArray::withObjects(&rangeObj, 1u) : nullptr;
    const uint32_t busZero = 0u;
    OSData *zero = OSData::withBytes(&busZero, sizeof(busZero));
    IOService *platform = IOService::getPlatform();

    int step = 0;
    if (!nub || !nub->init() || !ranges || !zero || !platform) {
        step = -3;
    } else {
        nub->setDeviceMemory(ranges);
        nub->setName("usb-host0");
        nub->setProperty("bus-number", zero);
        if (!nub->attach(platform)) {
            step = -4;
        } else {
            nub->registerService();
            gActiveNub = nub;
            __asm__ volatile("dmb ish" ::: "memory");
            Opd2515XhciHost *host = OSTypeAlloc(Opd2515XhciHost);
            if (!host || !host->init()) {
                step = -5;
            } else if (!host->attach(nub)) {
                step = -6;
            } else if (!host->start(nub)) {
                host->detach(nub);
                step = -7;
            } else {
                gHost = host;
                gHost->retain();
            }
            OSSafeReleaseNULL(host);
        }
    }
    OSSafeReleaseNULL(ranges);
    OSSafeReleaseNULL(range);
    OSSafeReleaseNULL(zero);

    if (step == 0) {
        gNub = nub;
        opd2515_xhci_devon();
        return 0;
    }

    gActiveNub = nullptr;
    (void)armcpu_spi_mask(kUsbCoreIntid, true);
    if (nub) {
        if (step <= -5) nub->terminate(kIOServiceSynchronous);
        nub->release();
    }
    opd2515_pm_set_usb_host_active(0);
    return step;
}

extern "C" void opd2515_xhci_leave(void) {
    if (__atomic_exchange_n(&gLeaving, 1u, __ATOMIC_ACQ_REL) != 0u) return;
    Opd2515UsbHostNub *nub = gNub;
    Opd2515XhciHost *host  = gHost;
    if (!nub) {
        opd2515_pm_set_usb_host_active(0);
        __atomic_store_n(&gLeaving, 0u, __ATOMIC_RELEASE);
        return;
    }
    gNub  = nullptr;
    gHost = nullptr;
    __asm__ volatile("dmb ish" ::: "memory");

    // AppleUSBHostController::didTerminate() defers setPowerState(0) -> lowerOnePowerStateTo
    // -> AppleUSBXHCI::saveState() to an async thread_call (`didTerminateThreadCall`).
    // Keep IRQ/poll active and wait until Opd2515XhciHost::stop() (and free()) finish BEFORE
    // returning to leaveHostInternal() to reset DWC3 / re-mux QSCRATCH clocks back to Device.
    nub->terminate(kIOServiceSynchronous);

    uint32_t waitMs = 0u;
    if (host) {
        while (waitMs < 4000u && __atomic_load_n(&gHostStopped, __ATOMIC_ACQUIRE) == 0u) {
            IOSleep(10);
            waitMs += 10u;
        }
        host->release();
        host = nullptr;
        uint32_t freeMs = 0u;
        while (freeMs < 500u && __atomic_load_n(&gHostFreed, __ATOMIC_ACQUIRE) == 0u) {
            IOSleep(10);
            freeMs += 10u;
        }
        waitMs += freeMs;
    }

    const uint32_t stopped = __atomic_load_n(&gHostStopped, __ATOMIC_ACQUIRE);
    const uint32_t freed   = __atomic_load_n(&gHostFreed, __ATOMIC_ACQUIRE);
    sm8845_usbcon_printf("[usb] xhci: leave teardown stop=%u free=%u wait=%ums\r\n",
                         stopped, freed, waitMs);

    gActiveNub = nullptr;
    __asm__ volatile("dmb ish" ::: "memory");
    (void)armcpu_spi_mask(kUsbCoreIntid, true);
    if (gPollCall) thread_call_cancel_wait(gPollCall);
    nub->release();
    opd2515_pm_set_usb_host_active(0);
    __atomic_store_n(&gLeaving, 0u, __ATOMIC_RELEASE);
}

extern "C" __attribute__((noinline)) void opd2515_xhci_devon(void) {
    if (!gHost) return;
    OSIterator *it = gHost->getChildIterator(gIOServicePlane);
    while (OSObject *o = it ? it->getNextObject() : nullptr) {
        IOService *port = OSDynamicCast(IOService, o);
        if (!port || !port->metaCast("AppleUSBHostPort")) continue;
        IORegistryEntry *c = (gDevN < 8u) ? port->copyChildEntry(gIOServicePlane) : nullptr;
        IOService *dev = OSDynamicCast(IOService, c);
        if (dev && dev->metaCast("IOUSBHostDevice")) {
            const uint32_t id = static_cast<uint32_t>(dev->getRegistryEntryID());
            const uint32_t was = static_cast<uint32_t>(dev->getPowerState());
            bool seen = false;
            for (uint32_t k = 0u; k < gDevN; ++k) seen = seen || (gDevIds[k] == id);
            if (was < 2u && !seen) {
                gDevIds[gDevN++] = id;
                (void)dev->powerStateDidChangeTo(kIOPMPowerOn, 3u, port);
                const IOReturn r = dev->setPowerState(2u, dev);
                sm8845_usbcon_printf("[usb] xhci: devon id=0x%x %u->2 rc=0x%x\r\n", id, was, static_cast<unsigned>(r));
            }
        }
        OSSafeReleaseNULL(c);
    }
    OSSafeReleaseNULL(it);
}

extern "C" __attribute__((noinline)) void opd2515_xhci_dump_status(void) {
    uint32_t devs = 0u, hids = 0u, mass = 0u, lastVidPid = 0u;
    if (OSDictionary *match = IOService::serviceMatching("IOUSBHostDevice")) {
        if (OSIterator *it = IOService::getMatchingServices(match)) {
            while (OSObject *o = it->getNextObject()) {
                IORegistryEntry *e = OSDynamicCast(IORegistryEntry, o);
                if (!e) continue;
                devs++;
                OSNumber *v = OSDynamicCast(OSNumber, e->getProperty("idVendor"));
                OSNumber *p = OSDynamicCast(OSNumber, e->getProperty("idProduct"));
                if (v && p) lastVidPid = (v->unsigned32BitValue() << 16) | (p->unsigned32BitValue() & 0xffffu);
            }
            it->release();
        }
        match->release();
    }
    const char *kinds[2] = { "IOUSBHostHIDDevice", "IOUSBMassStorageDriver" };
    uint32_t *dst[2] = { &hids, &mass };
    for (int i = 0; i < 2; ++i) {
        if (OSDictionary *m = IOService::serviceMatching(kinds[i])) {
            if (OSIterator *it = IOService::getMatchingServices(m)) {
                while (it->getNextObject()) (*dst[i])++;
                it->release();
            }
            m->release();
        }
    }
    uint32_t made = 0u, count = 0u;
    if (gHost) gHost->census(&made, &count);
    sm8845_usbcon_printf("[usb] xhci: active=%u pwr=%u ports=%u/%u irqs=%u sec=%u polls=%u devs=%u(hid=%u mass=%u last=%04x:%04x) told=%u(st=%u) cp=%u(0x%x)\r\n",
                         gHost ? 1u : 0u, gHost ? static_cast<uint32_t>(gHost->getPowerState()) : 0xffu,
                         made, count, gIrqs, gSecCalls, gPolls, devs, hids, mass,
                         lastVidPid >> 16, lastVidPid & 0xffffu, gToldSelf, gToldState, gCreateCalls, gCreateRc);
}

extern "C" __attribute__((noinline)) uint32_t opd2515_xhci_get_dev_count(void) {
    if (!gHost) return 0u;
    uint32_t devs = 0u;
    if (OSDictionary *match = IOService::serviceMatching("IOUSBHostDevice")) {
        if (OSIterator *it = IOService::getMatchingServices(match)) {
            while (it->getNextObject()) devs++;
            it->release();
        }
        match->release();
    }
    return devs;
}
