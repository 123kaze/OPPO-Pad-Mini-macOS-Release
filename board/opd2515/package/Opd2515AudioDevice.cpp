// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): Native macOS IOAudio2Device Built-In Speaker Driver.
//
// Publishes built-in "Speaker" (UID "Speaker", 48 kHz, 2ch x 16-bit LPCM) with native macOS
// volume (levl/vlme, 0..64 on 16-step dB curve with 480-frame ramp + TPDF dither) and mute
// (togl/mute) controls so coreaudiod matches it natively and physical Volume +/- keys drive
// the native macOS volume HUD and gain immediately.
//
// Provenance: adapted from UniXNU-iceland IcelandAudioDevice.cpp (BSD-2-Clause-Patent,
// Copyright (c) 2026 UniXNU-piano / UniXNU-iceland contributors) & UniXNU-sheng #162 curve.
//
// Build rule: compiled with __mod_init_func stripped; static init runs via preModLoad/postModLoad.
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/OSKextLib.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/ipc_mig.h>
#include <mach/kmod.h>
#include <mach/message.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "Opd2515AudioVolume.h"

extern "C" {
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
void sm8845_usbcon_register_cmd(int (*fn)(const char *line));
void opd2515_audio_static_init(void) __asm__("__GLOBAL__sub_I_Opd2515AudioDevice.cpp");
void opd2515_audio_init(void);
void opd2515_audio_set_sink(void (*fn)(const int16_t *frames, uint32_t count));
void opd2515_audio_set_dp_sink(void (*fn)(const int16_t *frames, uint32_t count));
void opd2515_audio_dp_set_present(int present, const char *name);
int  opd2515_audio_dp_is_running(void);
void opd2515_audio_push_mic(const int16_t *samples, uint32_t count);
}

extern kmod_info_t g_kernel_kmod_info;

namespace {

enum : uint32_t {
    kRate             = 48000u,
    kPeriodFrames     = 240u,         // 5 ms
    kRingFrames       = 32u * 240u,   // 160 ms (30 KiB @ stereo 16-bit)
    kChannels         = 2u,
    kMicChannels      = 1u,
    kStreamID         = 1u,
    kSafetyOffset     = 2u * kPeriodFrames,
    kLatency          = kPeriodFrames,
    kDpLatency        = 2u * kPeriodFrames,
    kTransportBuiltIn = 0x626c746eu,  // 'bltn'
    kTransportDp      = 0x64707274u,  // 'dprt'
    kFormatLinearPCM  = 0x6c70636du,  // 'lpcm'
    kFlagsS16         = 0x4u | 0x8u,  // signed integer, packed, little endian
    kTerminalSpeaker  = 0x73706b72u,  // 'spkr'
    kTerminalMic      = 0x6d696372u,  // 'micr'
    kTerminalDp       = 0x64707274u,  // 'dprt'
    kStatusType       = 0u,
    kStreamMemory     = 0x10000000u,
    kSilence          = 8u,
    kMicRingCap       = 16384u,       // power-of-2 mono samples (~341 ms)
};

struct EngineStatus {
    volatile uint64_t sampleTime, hostTime, seed, reserved, writeEnd;
};
static_assert(sizeof(EngineStatus) >= 0x28, "EngineStatus size");
static_assert(kRingFrames % kPeriodFrames == 0, "ring multiple of period");

constexpr int64_t fixed64(uint32_t hz) {
    return static_cast<int64_t>(hz) << 32;
}

const IOOptionBits kShared = static_cast<IOOptionBits>(kIODirectionInOut) |
                             static_cast<IOOptionBits>(kIOMemoryKernelUserShared);

typedef void (*AudioSinkFn)(const int16_t *frames, uint32_t count);
AudioSinkFn volatile gAudioSink = nullptr;
AudioSinkFn volatile gDpAudioSink = nullptr;

// Lock-free SPSC ring feeding captured WCD9378 mono 16-bit samples into built-in "Mic" IOAudio2Device
int16_t  gMicPcmRing[kMicRingCap];
volatile uint32_t gMicWr = 0, gMicRd = 0;
volatile uint64_t gMicPushed = 0, gMicPopped = 0, gMicPeriods = 0;

volatile int      gStage      = 0;
volatile uint32_t gClients    = 0;
volatile uint32_t gRunning    = 0;
volatile uint64_t gStarts     = 0;
volatile uint64_t gPeriods    = 0;
volatile uint64_t gSound      = 0;
volatile uint64_t gLate       = 0;
volatile uint64_t gSelectors  = 0;
volatile uint64_t gBadSel     = 0;
volatile uint64_t gMaps       = 0;
uint32_t          gVolLogs    = 0;

// A6.2 DisplayPort audio device telemetry & hotplug control
volatile uint32_t gDpClients  = 0;
volatile uint32_t gDpRunning  = 0;
volatile uint64_t gDpStarts   = 0;
volatile uint64_t gDpPeriods  = 0;
volatile uint64_t gDpSound    = 0;
volatile uint64_t gDpLate     = 0;
volatile uint32_t gDpWantPlug = 0;
volatile uint32_t gDpHasPlug  = 0;
volatile uint32_t gDpPlugSeq  = 0;
char              gDpWantName[32] = "DisplayPort";

void setNumber(OSDictionary *d, const char *key, uint64_t value, unsigned bits = 32) {
    if (OSNumber *n = OSNumber::withNumber(value, bits)) {
        d->setObject(key, n);
        n->release();
    }
}

void setNumber(IORegistryEntry *e, const char *key, uint64_t value, unsigned bits = 32) {
    if (OSNumber *n = OSNumber::withNumber(value, bits)) {
        e->setProperty(key, n);
        n->release();
    }
}

OSDictionary *makeFormat(uint32_t ch) {
    OSDictionary *f = OSDictionary::withCapacity(8);
    if (!f) return nullptr;
    setNumber(f, "sample rate", static_cast<uint64_t>(fixed64(kRate)), 64);
    setNumber(f, "format ID", kFormatLinearPCM);
    setNumber(f, "format flags", kFlagsS16);
    setNumber(f, "bytes per packet", 2u * ch);
    setNumber(f, "frames per packet", 1u);
    setNumber(f, "bytes per frame", 2u * ch);
    setNumber(f, "channels per frame", ch);
    setNumber(f, "bits per channel", 16u);
    return f;
}

OSArray *makeStreams(uint32_t ch, uint32_t terminal) {
    OSDictionary *stream = OSDictionary::withCapacity(8);
    OSDictionary *cur = makeFormat(ch);
    OSDictionary *rng = makeFormat(ch);
    OSArray *avail = OSArray::withCapacity(1);
    OSArray *list = OSArray::withCapacity(1);
    if (stream && cur && rng && avail && list) {
        setNumber(rng, "min sample rate", static_cast<uint64_t>(fixed64(kRate)), 64);
        setNumber(rng, "max sample rate", static_cast<uint64_t>(fixed64(kRate)), 64);
        avail->setObject(rng);
        setNumber(stream, "stream ID", kStreamID);
        setNumber(stream, "starting channel", 1u);
        setNumber(stream, "latency", 0u);
        setNumber(stream, "terminal type", terminal);
        stream->setObject("current format", cur);
        stream->setObject("available formats", avail);
        list->setObject(stream);
    }
    OSSafeReleaseNULL(stream);
    OSSafeReleaseNULL(cur);
    OSSafeReleaseNULL(rng);
    OSSafeReleaseNULL(avail);
    return list;
}

uint64_t framesToAbs(uint64_t frames) {
    uint64_t t = 0;
    nanoseconds_to_absolutetime(frames * 1000000000ULL / kRate, &t);
    return t;
}

OSDictionary *makeControl(bool mute, uint32_t value) {
    static const char *const keys[] = {
        "control ID", "UsageCase", "base class", "class", "scope", "element", "value",
        "minimum value", "maximum value", "left value", "center value", "right value",
        "left channel", "right channel", "IOAudioEngineDescription", "selectors",
        "mapping options", "descriptor", "integer steps",
    };
    const uint32_t values[] = {
        mute ? 2u : 1u, mute ? 2u : 1u,
        mute ? 0x746f676cu : 0x6c65766cu, // 'togl' / 'levl'
        mute ? 0x6d757465u : 0x766c6d65u, // 'mute' / 'vlme'
        0x6f757470u, 0u,                  // 'outp', element 0
        value, 0u, mute ? 1u : static_cast<uint32_t>(iceaud::kVolRawMax),
        value, value, value, 1u, 2u, 0u, 0u, 0u, 0u, 1u,
    };
    OSDictionary *d = OSDictionary::withCapacity(24);
    OSArray *sels = OSArray::withCapacity(2);
    OSArray *map = mute ? nullptr : OSArray::withCapacity(16);
    if (!d || !sels || (!mute && !map)) {
        OSSafeReleaseNULL(d);
        OSSafeReleaseNULL(sels);
        OSSafeReleaseNULL(map);
        return nullptr;
    }
    for (uint32_t i = 0; i < sizeof(values) / sizeof(values[0]); ++i) {
        setNumber(d, (i == 18 && !mute) ? "transfer function" : keys[i],
                  (i == 18 && !mute) ? 0u : values[i]);
    }
    setNumber(d, "SampleRate", static_cast<uint64_t>(fixed64(kRate)), 64);
    d->setObject("read only", kOSBooleanFalse);
    static const uint32_t kPropSels[2] = { 0x6376616cu, 0x63726e67u }; // 'cval', 'crng'
    for (uint32_t s : kPropSels) {
        if (OSNumber *n = OSNumber::withNumber(s, 32)) {
            sels->setObject(n);
            n->release();
        }
    }
    d->setObject("property selectors", sels);
    sels->release();
    for (uint32_t s = 0; map && s < 16u; ++s) {
        if (OSDictionary *r = OSDictionary::withCapacity(4)) {
            setNumber(r, "start int value", 4u * s);
            setNumber(r, "start db value",
                      static_cast<uint64_t>(static_cast<int64_t>(iceaud::kStepDb8[s]) * (static_cast<int64_t>(1) << 29)), 64);
            setNumber(r, "integer steps", 4u);
            setNumber(r, "db per step",
                      static_cast<uint64_t>(static_cast<int64_t>(iceaud::kStepDb8[s + 1] - iceaud::kStepDb8[s]) * (static_cast<int64_t>(1) << 27)), 64);
            map->setObject(r);
            r->release();
        }
    }
    if (map) {
        d->setObject("range map", map);
        map->release();
    }
    return d;
}

bool reparentMeta(const OSMetaClass *meta, const OSMetaClass *defined, const char *family) {
    const OSSymbol *name = OSSymbol::withCString(family);
    const OSMetaClass *parent = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
    OSSafeReleaseNULL(name);
    const OSMetaClass **link = reinterpret_cast<const OSMetaClass **>(const_cast<OSMetaClass *>(meta)) + 2;
    bool conforms = false;
    for (const OSMetaClass *c = parent; c && !conforms; c = c->getSuperClass()) {
        conforms = (c == defined);
    }
    if (!parent || *link != defined || !conforms) return false;
    *link = parent;
    return true;
}

} // namespace

class Opd2515AudioDevice : public IOService {
    OSDeclareDefaultStructors(Opd2515AudioDevice)
    typedef IOService super;
public:
    IOBufferMemoryDescriptor *statusMemory = nullptr;
    IOBufferMemoryDescriptor *ring = nullptr;
    IOLock *lock = nullptr;
    IOLock *ownLock = nullptr;
    thread_t engine = nullptr;
    bool isInput = false;
    bool isDp = false;
    bool gone = false;
    bool running = false;
    bool stopping = false;
    uint32_t dpPlug = 0;
    char dpName[32] = {};
    uint64_t startTime = 0;
    uint32_t seed = 0;
    int32_t hogOwner = -1;
    iceaud::Owners owners = {};
    iceaud::Slew slew = {};
    volatile uint32_t volWant = 0;
    uint32_t volRaw = 48u; // start at -16 dB (75% bar)
    bool volMute = false;

    uint32_t channels() const { return isInput ? kMicChannels : kChannels; }
    bool initDevice(bool input, bool dp = false);
    void free() override;
    bool start(IOService *provider) override;
    EngineStatus *status() { return static_cast<EngineStatus *>(statusMemory->getBytesNoCopy()); }
    IOMemoryDescriptor *memory(uint32_t type);
    IOReturn startIO();
    IOReturn stopIO();
    void forceStop();
    IOReturn own(bool &mine, bool startReq);
    OSArray *controls();
    IOReturn setControl(uint32_t id, uint64_t raw);
    void publish(IORegistryEntry *entry);
    IOReturn setProperties(OSObject *properties) override;
    IOReturn apply(OSObject *properties, IORegistryEntry *client);
    static void engineMain(void *self, wait_result_t);
    void run();
};

class Opd2515AudioUserClient : public IOUserClient {
    OSDeclareDefaultStructors(Opd2515AudioUserClient)
    typedef IOUserClient super;
    Opd2515AudioDevice *device = nullptr;
    bool startedIO = false;
    mach_port_t port = MACH_PORT_NULL;
public:
    bool start(IOService *provider) override;
    void free() override;
    IOReturn clientClose() override;
    void stop(IOService *provider) override;
    mach_msg_return_t notify(uint32_t id, uint32_t value);
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
                            IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) override;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override;
    IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon) override;
    IOReturn setProperties(OSObject *properties) override;
};

OSDefineMetaClassAndStructors(Opd2515AudioDevice, IOService)
OSDefineMetaClassAndStructors(Opd2515AudioUserClient, IOUserClient)

static Opd2515AudioDevice *gSpeakerDev = nullptr;
static Opd2515AudioDevice *gMicDev = nullptr;
static Opd2515AudioDevice *gDpDev = nullptr;
static IOService *gDpNub = nullptr;

bool Opd2515AudioDevice::initDevice(bool input, bool dp) {
    if (!super::init(nullptr)) return false;
    isInput = input;
    isDp = dp && !input;
    gone = false;
    dpPlug = 0;
    strlcpy(dpName, "DisplayPort", sizeof(dpName));
    hogOwner = -1;
    volRaw = 48u;
    volMute = false;
    volWant = iceaud::gainQ24(volRaw, false);
    iceaud::slewReset(slew, volWant);
    lock = IOLockAlloc();
    ownLock = IOLockAlloc();
    statusMemory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kShared, page_size, page_size);
    ring = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kShared, kRingFrames * 2u * channels(), page_size);
    if (!lock || !ownLock || !statusMemory || !ring) return false;
    bzero(statusMemory->getBytesNoCopy(), page_size);
    bzero(ring->getBytesNoCopy(), ring->getLength());
    return true;
}

void Opd2515AudioDevice::free() {
    OSSafeReleaseNULL(statusMemory);
    OSSafeReleaseNULL(ring);
    if (lock) { IOLockFree(lock); lock = nullptr; }
    if (ownLock) { IOLockFree(ownLock); ownLock = nullptr; }
    super::free();
}

OSArray *Opd2515AudioDevice::controls() {
    OSArray *a = OSArray::withCapacity(2);
    for (uint32_t id = 1u; a && !isInput && id <= 2u; ++id) {
        if (OSDictionary *d = makeControl(id == 2u, id == 2u ? static_cast<uint32_t>(volMute) : volRaw)) {
            a->setObject(d);
            d->release();
        }
    }
    return a;
}

void Opd2515AudioDevice::publish(IORegistryEntry *e) {
    const char *uid = isDp ? "DisplayPort-0" : (isInput ? "Mic" : "Speaker");
    const char *nm  = isDp ? dpName : (isInput ? "OPPO Pad Mini Microphone" : "OPPO Pad Mini Speakers");
    e->setProperty("device UID", uid);
    e->setProperty("device name", nm);
    e->setProperty("device manufacturer", isDp ? "OPD2515" : "Apple Inc.");
    e->setProperty("model UID", isDp ? "OPD2515-DisplayPort" : uid);
    setNumber(e, "transport type", isDp ? kTransportDp : kTransportBuiltIn);
    setNumber(e, "clock domain", isDp ? 2u : 1u);
    setNumber(e, "output latency", isDp ? kDpLatency : kLatency);
    setNumber(e, "input latency", kLatency);
    setNumber(e, "output safety offset", kSafetyOffset);
    setNumber(e, "input safety offset", kSafetyOffset);
    setNumber(e, "io buffer frame size", kRingFrames);
    setNumber(e, "sample rate", static_cast<uint64_t>(fixed64(kRate)), 64);
    setNumber(e, "exclusive access owner", static_cast<uint32_t>(hogOwner));
    e->setProperty("is running", running ? kOSBooleanTrue : kOSBooleanFalse);
    e->setProperty("is private", kOSBooleanFalse);
    e->setProperty("supports prewarming", kOSBooleanFalse);
    e->setProperty("supports client description", kOSBooleanFalse);
    e->setProperty("wants output trap", kOSBooleanFalse);
    e->setProperty("wants input trap", kOSBooleanFalse);
    if (OSArray *a = makeStreams(channels(), isDp ? kTerminalDp : (isInput ? kTerminalMic : kTerminalSpeaker))) {
        e->setProperty(isInput ? "input streams" : "output streams", a);
        a->release();
    }
    if (OSArray *a = controls()) {
        e->setProperty("controls", a);
        a->release();
    }
}

IOReturn Opd2515AudioDevice::setControl(uint32_t id, uint64_t raw) {
    if (isInput || (id != 1u && id != 2u) || raw > (id == 1u ? static_cast<uint64_t>(iceaud::kVolRawMax) : 1u)) {
        return kIOReturnBadArgument;
    }
    IOLockLock(lock);
    if (id == 1u) volRaw = static_cast<uint32_t>(raw);
    else          volMute = (raw != 0u);
    volWant = iceaud::gainQ24(volRaw, volMute);
    IOLockUnlock(lock);
    publish(this);
    return kIOReturnSuccess;
}

IOReturn Opd2515AudioDevice::own(bool &mine, bool startReq) {
    IOLockLock(ownLock);
    const int r = iceaud::own(owners, mine, startReq,
                              [this] { return startIO() == kIOReturnSuccess ? 0 : 1; },
                              [this] { stopIO(); });
    IOLockUnlock(ownLock);
    return r < 0 ? kIOReturnNoResources : kIOReturnSuccess;
}

bool Opd2515AudioDevice::start(IOService *provider) {
    if (!super::start(provider)) return false;
    publish(this);
    setProperty("IOUserClientClass", "Opd2515AudioUserClient");
    registerService();
    return true;
}

IOReturn Opd2515AudioDevice::apply(OSObject *properties, IORegistryEntry *client) {
    OSDictionary *d = OSDynamicCast(OSDictionary, properties);
    if (!d) return kIOReturnBadArgument;
    if (OSNumber *owner = OSDynamicCast(OSNumber, d->getObject("exclusive access owner"))) {
        IOLockLock(lock);
        hogOwner = static_cast<int32_t>(owner->unsigned32BitValue());
        IOLockUnlock(lock);
        setNumber(this, "exclusive access owner", static_cast<uint32_t>(hogOwner));
        if (client) setNumber(client, "exclusive access owner", static_cast<uint32_t>(hogOwner));
    }
    return kIOReturnSuccess;
}

IOReturn Opd2515AudioDevice::setProperties(OSObject *properties) {
    return apply(properties, nullptr);
}

IOMemoryDescriptor *Opd2515AudioDevice::memory(uint32_t type) {
    if (type == kStatusType) return statusMemory;
    if (type == kStreamMemory + kStreamID) return ring;
    return nullptr;
}

void Opd2515AudioDevice::forceStop() {
    IOLockLock(ownLock);
    gone = true;
    owners.users = 0;
    stopIO();
    IOLockUnlock(ownLock);
}

IOReturn Opd2515AudioDevice::startIO() {
    IOLockLock(lock);
    if (gone) {
        IOLockUnlock(lock);
        return kIOReturnNotAttached;
    }
    if (!running) {
        while (stopping) IOLockSleep(lock, &stopping, THREAD_UNINT);
        bzero(ring->getBytesNoCopy(), ring->getLength());
        EngineStatus *s = status();
        startTime = mach_absolute_time();
        s->sampleTime = 0;
        s->hostTime = startTime;
        s->seed = ++seed;
        s->writeEnd = 0;
        iceaud::slewReset(slew, volWant);
        __asm__ volatile("dmb ish" ::: "memory");
        running = true;
        setProperty("is running", kOSBooleanTrue);
        if (kernel_thread_start(engineMain, this, &engine) == KERN_SUCCESS) {
            thread_deallocate(engine);
        } else {
            running = false;
        }
        if (isDp) {
            __atomic_store_n(&gDpRunning, running ? 1u : 0u, __ATOMIC_RELEASE);
            gDpStarts = gDpStarts + 1u;
            sm8845_usbcon_printf("[audio] DP IO STARTED (plug=%u '%s' vol=%u/64%s)\r\n",
                                 dpPlug, dpName, volRaw, volMute ? " MUTED" : "");
        } else {
            gRunning = running ? 1u : 0u;
            gStarts = gStarts + 1u;
        }
    }
    const bool ok = running;
    IOLockUnlock(lock);
    return ok ? kIOReturnSuccess : kIOReturnNoResources;
}

IOReturn Opd2515AudioDevice::stopIO() {
    IOLockLock(lock);
    if (running) {
        running = false;
        stopping = true;
        while (stopping) IOLockSleep(lock, &stopping, THREAD_UNINT);
        setProperty("is running", kOSBooleanFalse);
        if (isDp) {
            __atomic_store_n(&gDpRunning, 0u, __ATOMIC_RELEASE);
            sm8845_usbcon_printf("[audio] DP IO STOPPED%s (plug=%u periods=%llu sound=%llu)\r\n",
                                 gone ? " (unplugged)" : "", dpPlug,
                                 static_cast<unsigned long long>(gDpPeriods),
                                 static_cast<unsigned long long>(gDpSound));
        } else {
            gRunning = 0u;
        }
    }
    IOLockUnlock(lock);
    return kIOReturnSuccess;
}

void Opd2515AudioDevice::engineMain(void *self, wait_result_t) {
    static_cast<Opd2515AudioDevice *>(self)->run();
}

void Opd2515AudioDevice::run() {
    retain();
    int16_t *buffer = static_cast<int16_t *>(ring->getBytesNoCopy());
    uint64_t done = 0;
    for (;;) {
        IOLockLock(lock);
        const bool live = running;
        IOLockUnlock(lock);
        if (!live) break;

        const uint64_t deadline = startTime + framesToAbs(done + kPeriodFrames);
        if (mach_absolute_time() > deadline + framesToAbs(kPeriodFrames)) {
            if (isDp) gDpLate = gDpLate + 1u;
            else      gLate = gLate + 1u;
        } else {
            clock_delay_until(deadline);
        }

        int16_t *at = buffer + static_cast<uint32_t>(done % kRingFrames) * channels();
        if (isInput) {
            uint32_t wr = __atomic_load_n(&gMicWr, __ATOMIC_ACQUIRE);
            uint32_t rd = __atomic_load_n(&gMicRd, __ATOMIC_RELAXED);
            uint32_t avail = wr - rd;
            uint32_t take = avail < kPeriodFrames ? avail : kPeriodFrames;
            for (uint32_t i = 0; i < take; ++i) {
                at[i] = gMicPcmRing[(rd + i) & (kMicRingCap - 1u)];
            }
            if (take < kPeriodFrames) bzero(at + take, (kPeriodFrames - take) * sizeof(int16_t));
            __atomic_store_n(&gMicRd, rd + take, __ATOMIC_RELEASE);
            gMicPopped = gMicPopped + take;
            gMicPeriods = gMicPeriods + 1u;
        } else if (isDp) {
            iceaud::apply(at, kPeriodFrames, slew, volWant, done);
            bool sound = false;
            for (uint32_t i = 0; i < kPeriodFrames * kChannels && !sound; ++i) {
                sound = (at[i] > static_cast<int16_t>(kSilence)) || (at[i] < -static_cast<int16_t>(kSilence));
            }
            if (AudioSinkFn sink = __atomic_load_n(&gDpAudioSink, __ATOMIC_ACQUIRE)) {
                sink(at, kPeriodFrames);
            }
            bzero(at, kPeriodFrames * 2u * kChannels);
            if (sound) gDpSound = gDpSound + 1u;
            gDpPeriods = gDpPeriods + 1u;
        } else {
            iceaud::apply(at, kPeriodFrames, slew, volWant, done);
            bool sound = false;
            for (uint32_t i = 0; i < kPeriodFrames * kChannels && !sound; ++i) {
                sound = (at[i] > static_cast<int16_t>(kSilence)) || (at[i] < -static_cast<int16_t>(kSilence));
            }
            if (AudioSinkFn sink = __atomic_load_n(&gAudioSink, __ATOMIC_ACQUIRE)) {
                sink(at, kPeriodFrames);
            }
            bzero(at, kPeriodFrames * 2u * kChannels);
            if (sound) gSound = gSound + 1u;
            gPeriods = gPeriods + 1u;
        }
        done += kPeriodFrames;
        if (done % kRingFrames == 0) {
            EngineStatus *s = status();
            s->hostTime = startTime + framesToAbs(done);
            __asm__ volatile("dmb ish" ::: "memory");
            s->sampleTime = done;
            __asm__ volatile("dmb ish" ::: "memory");
        }
    }
    IOLockLock(lock);
    stopping = false;
    IOLockWakeup(lock, &stopping, false);
    IOLockUnlock(lock);
    release();
}

bool Opd2515AudioUserClient::start(IOService *provider) {
    device = OSDynamicCast(Opd2515AudioDevice, provider);
    if (!device || !super::start(provider)) {
        device = nullptr;
        return false;
    }
    device->retain();
    setProperty(kIOUserClientDefaultLockingKey, kOSBooleanTrue);
    setProperty(kIOUserClientDefaultLockingSetPropertiesKey, kOSBooleanTrue);
    setProperty(kIOUserClientDefaultLockingSingleThreadExternalMethodKey, kOSBooleanTrue);
    device->publish(this);
    if (device->isDp) gDpClients = gDpClients + 1u;
    else              gClients = gClients + 1u;
    return true;
}

void Opd2515AudioUserClient::free() {
    if (port != MACH_PORT_NULL) {
        releaseNotificationPort(port);
        port = MACH_PORT_NULL;
    }
    OSSafeReleaseNULL(device);
    super::free();
}

IOReturn Opd2515AudioUserClient::clientClose() {
    if (device) device->own(startedIO, false);
    startedIO = false;
    if (!isInactive()) terminate();
    return kIOReturnSuccess;
}

void Opd2515AudioUserClient::stop(IOService *provider) {
    if (device && device->isDp) {
        if (gDpClients > 0) gDpClients = gDpClients - 1u;
    } else if (gClients > 0) {
        gClients = gClients - 1u;
    }
    super::stop(provider);
}

mach_msg_return_t Opd2515AudioUserClient::notify(uint32_t id, uint32_t value) {
    struct {
        mach_msg_header_t header;
        uint32_t reserved, count;
        uint32_t controlID, event;
        int32_t value;
        uint32_t pad[5];
    } m;
    static_assert(sizeof(m) == sizeof(mach_msg_header_t) + 40, "IOAudio2 cval message size");
    if (port == MACH_PORT_NULL) return MACH_SEND_INVALID_DEST;
    bzero(&m, sizeof(m));
    m.header.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
    m.header.msgh_size = sizeof(m);
    m.header.msgh_remote_port = port;
    m.count = 1u;
    m.controlID = id;
    m.event = 0x6376616cu; // 'cval'
    m.value = static_cast<int32_t>(value);
    return mach_msg_send_from_kernel_with_options(&m.header, sizeof(m), MACH64_SEND_TIMEOUT, MACH_MSG_TIMEOUT_NONE);
}

IOReturn Opd2515AudioUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *a,
                                                IOExternalMethodDispatch *, OSObject *, void *) {
    if (!device) return kIOReturnNotAttached;
    gSelectors = gSelectors + 1u;
    switch (selector) {
    case 0: case 10: {
        if (device->gone) return kIOReturnNotAttached;
        IOReturn r = device->own(startedIO, true);
        if (selector == 10 && a->scalarOutputCount >= 1) {
            a->scalarOutput[0] = 0;
            a->scalarOutputCount = 1;
        }
        return r;
    }
    case 1: case 11:
        return device->own(startedIO, false);
    case 2:
        if (a->scalarInputCount >= 2 && a->scalarInput[0] <= 2 &&
            device->setControl(static_cast<uint32_t>(a->scalarInput[0]), a->scalarInput[1]) == kIOReturnSuccess) {
            const uint32_t id = static_cast<uint32_t>(a->scalarInput[0]);
            const uint32_t raw = static_cast<uint32_t>(a->scalarInput[1]);
            device->publish(this);
            const mach_msg_return_t sent = notify(id, raw);
            if (a->scalarOutputCount >= 1) {
                a->scalarOutput[0] = raw;
                a->scalarOutputCount = 1;
            }
            if (gVolLogs < 64u) {
                gVolLogs++;
                const int32_t e = -iceaud::rawDb8(device->volRaw);
                sm8845_usbcon_printf("[audio] volctl: %s=%u -> vol=%u/64 (-%d.%03d dB%s) cval=0x%x\r\n",
                                     id == 1u ? "vol" : "mute", raw, device->volRaw, e / 8, (e % 8) * 125,
                                     device->volMute ? " MUTED" : "", sent);
            }
            return kIOReturnSuccess;
        }
        return kIOReturnBadArgument;
    case 3:
        return kIOReturnSuccess;
    case 4: {
        int64_t rate = 0;
        if (a->structureInputSize == sizeof(rate)) memcpy(&rate, a->structureInput, sizeof(rate));
        return rate == fixed64(kRate) ? kIOReturnSuccess : kIOReturnUnsupported;
    }
    case 5: {
        struct {
            int64_t rate;
            uint32_t id, flags, bytesPerPacket, framesPerPacket, bytesPerFrame, channels, bits, reserved;
        } f;
        if (a->scalarInputCount < 1 || a->structureInputSize != sizeof(f)) return kIOReturnBadArgument;
        memcpy(&f, a->structureInput, sizeof(f));
        return (f.rate == fixed64(kRate) && f.id == kFormatLinearPCM && f.channels == device->channels() && f.bits == 16u)
               ? kIOReturnSuccess : kIOReturnUnsupported;
    }
    case 6: case 12:
        return kIOReturnSuccess;
    default:
        gBadSel = gBadSel + 1u;
        return kIOReturnUnsupported;
    }
}

IOReturn Opd2515AudioUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) {
    IOMemoryDescriptor *m = device ? device->memory(type) : nullptr;
    if (!m) return kIOReturnBadArgument;
    m->retain();
    *memory = m;
    *options = 0;
    gMaps = gMaps + 1u;
    return kIOReturnSuccess;
}

IOReturn Opd2515AudioUserClient::setProperties(OSObject *properties) {
    return device ? device->apply(properties, this) : kIOReturnNotReady;
}

IOReturn Opd2515AudioUserClient::registerNotificationPort(mach_port_t p, UInt32 type, io_user_reference_t) {
    if (type == 0) {
        const mach_port_t old = port;
        port = p;
        if (old != MACH_PORT_NULL) releaseNotificationPort(old);
    }
    return kIOReturnSuccess;
}

namespace {

int cmdAudio(const char *line) {
    if (!line || strncmp(line, "audio", 5) != 0 || (line[5] != '\0' && line[5] != ' ' && line[5] != '\t')) {
        return 0;
    }
    sm8845_usbcon_printf("\r\n[audio] stage=%d clients=%u running=%u starts=%llu periods=%llu sound=%llu late=%llu sel=%llu(bad=%llu) maps=%llu vol=%u/64 mute=%u\r\n"
                         "[audio] mic: published=%u periods=%llu pushed=%llu popped=%llu\r\n"
                         "[audio] dp:  published=%u plug=%u clients=%u running=%u starts=%llu periods=%llu sound=%llu late=%llu name='%s'\r\n",
                         gStage, gClients, gRunning,
                         static_cast<unsigned long long>(gStarts), static_cast<unsigned long long>(gPeriods),
                         static_cast<unsigned long long>(gSound), static_cast<unsigned long long>(gLate),
                         static_cast<unsigned long long>(gSelectors), static_cast<unsigned long long>(gBadSel),
                         static_cast<unsigned long long>(gMaps),
                         gSpeakerDev ? gSpeakerDev->volRaw : 0u,
                         (gSpeakerDev && gSpeakerDev->volMute) ? 1u : 0u,
                         gMicDev ? 1u : 0u,
                         static_cast<unsigned long long>(gMicPeriods),
                         static_cast<unsigned long long>(gMicPushed),
                         static_cast<unsigned long long>(gMicPopped),
                         gDpDev ? 1u : 0u,
                         __atomic_load_n(&gDpHasPlug, __ATOMIC_ACQUIRE),
                         gDpClients, __atomic_load_n(&gDpRunning, __ATOMIC_ACQUIRE),
                         static_cast<unsigned long long>(gDpStarts),
                         static_cast<unsigned long long>(gDpPeriods),
                         static_cast<unsigned long long>(gDpSound),
                         static_cast<unsigned long long>(gDpLate),
                         gDpDev ? gDpDev->dpName : "-");
    return 1;
}

__attribute__((noinline))
bool publishDpAudio(uint32_t plug, const char *name) {
    IOService *resources = IOService::getResourceService();
    IOService *nub = resources ? OSTypeAlloc(IOService) : nullptr;
    if (!nub || !nub->init()) {
        OSSafeReleaseNULL(nub);
        return false;
    }
    nub->setName("opd2515-audio-dp");
    nub->setProperty("built-in", kOSBooleanFalse);
    if (!nub->attach(resources)) {
        nub->release();
        return false;
    }
    nub->registerService();
    Opd2515AudioDevice *dev = new Opd2515AudioDevice;
    bool ok = dev && dev->initDevice(false, true);
    if (ok) {
        dev->dpPlug = plug;
        strlcpy(dev->dpName, (name && name[0]) ? name : "DisplayPort", sizeof(dev->dpName));
        ok = dev->attach(nub) && dev->start(nub);
    }
    if (!ok) {
        if (dev) {
            if (dev->getProvider()) dev->detach(nub);
            dev->release();
        }
        nub->terminate();
        nub->release();
        return false;
    }
    gDpDev = dev;
    gDpNub = nub;
    sm8845_usbcon_printf("[audio] DP IOAudio2Device \"%s\" PUBLISHED (UID DisplayPort-0, plug=%u, transport='dprt', 48kHz 2ch 16-bit)\r\n",
                         dev->dpName, plug);
    return true;
}

__attribute__((noinline))
void unpublishDpAudio(const char *why) {
    Opd2515AudioDevice *d = gDpDev;
    IOService *nub = gDpNub;
    if (!d) return;
    const bool wasRun = d->running;
    d->forceStop();
    gDpDev = nullptr;
    gDpNub = nullptr;
    if (nub) nub->terminate();
    sm8845_usbcon_printf("[audio] DP IOAudio2Device \"%s\" UNPUBLISHED (%s, plug=%u, wasRun=%u, clients=%u)\r\n",
                         d->dpName, why ? why : "-", d->dpPlug, wasRun ? 1u : 0u, gDpClients);
    d->release();
    if (nub) nub->release();
}

void dpAudioHotplugWorker(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "opd2515-dpaud");
    uint32_t failedPlug = 0u;
    for (;;) {
        IOSleep(80);
        if (gStage != 4) continue;
        const uint32_t want = __atomic_load_n(&gDpWantPlug, __ATOMIC_ACQUIRE);
        if (gDpDev && want != gDpDev->dpPlug) {
            unpublishDpAudio(want == 0u ? "dp-unplug" : "dp-replug");
        }
        if (!gDpDev && want == 0u) {
            failedPlug = 0u;
        }
        if (!gDpDev && want != 0u && want != failedPlug) {
            char nm[32];
            memcpy(nm, gDpWantName, sizeof(nm));
            nm[sizeof(nm) - 1u] = '\0';
            if (!publishDpAudio(want, nm)) {
                failedPlug = want;
                sm8845_usbcon_printf("[audio] DP IOAudio2Device publish FAILED (plug=%u)\r\n", want);
            }
        }
        const uint32_t has = gDpDev ? gDpDev->dpPlug : 0u;
        if (__atomic_load_n(&gDpHasPlug, __ATOMIC_RELAXED) != has) {
            __atomic_store_n(&gDpHasPlug, has, __ATOMIC_RELEASE);
        }
    }
}

void audioAttachWorker(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "opd2515-audio");
    // Wait briefly so IOAudio2Family & IOResources are ready
    IOSleep(2500);
    IOService *resources = IOService::getResourceService();
    if (!resources) {
        gStage = -1;
        sm8845_usbcon_printf("[audio] IOAudio2Device init failed: no IOResources\r\n");
        return;
    }
    gStage = 1;
    const OSReturn fam = OSKextLoadKextWithIdentifier("com.apple.iokit.IOAudio2Family");
    void *mod = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!mod) {
        gStage = -5;
        sm8845_usbcon_printf("[audio] preModLoad failed\r\n");
        return;
    }
    opd2515_audio_static_init();
    if (OSMetaClass::postModLoad(mod)) {
        gStage = -6;
        sm8845_usbcon_printf("[audio] postModLoad failed\r\n");
        return;
    }
    gStage = 2;
    if (!reparentMeta(Opd2515AudioDevice::metaClass, IOService::metaClass, "IOAudio2Device") ||
        !reparentMeta(Opd2515AudioUserClient::metaClass, IOUserClient::metaClass, "IOAudio2DeviceUserClient")) {
        gStage = -2;
        sm8845_usbcon_printf("[audio] IOAudio2Family reparent failed (load=0x%x)\r\n", fam);
        return;
    }
    gStage = 3;
    Opd2515AudioDevice *dev = new Opd2515AudioDevice;
    if (!dev || !dev->initDevice(false)) {
        OSSafeReleaseNULL(dev);
        gStage = -3;
        sm8845_usbcon_printf("[audio] Opd2515AudioDevice(Speaker) alloc/init failed\r\n");
        return;
    }
    if (!dev->attach(resources) || !dev->start(resources)) {
        dev->detach(resources);
        dev->release();
        gStage = -4;
        sm8845_usbcon_printf("[audio] Opd2515AudioDevice(Speaker) attach/start failed\r\n");
        return;
    }
    gSpeakerDev = dev;

    Opd2515AudioDevice *mic = new Opd2515AudioDevice;
    if (mic && mic->initDevice(true) && mic->attach(resources) && mic->start(resources)) {
        gMicDev = mic;
        sm8845_usbcon_printf("[audio] Built-in IOAudio2Device \"Mic\" PUBLISHED (48kHz 1ch 16-bit)\r\n");
    } else {
        if (mic) { mic->detach(resources); mic->release(); }
        sm8845_usbcon_printf("[audio] Built-in \"Mic\" publish failed (Speaker unaffected)\r\n");
    }

    gStage = 4;
    sm8845_usbcon_printf("[audio] Built-in IOAudio2Device \"Speaker\" PUBLISHED (48kHz 2ch 16-bit, vol/mute controls ON)\r\n");
    thread_t dpTh = nullptr;
    if (kernel_thread_start(dpAudioHotplugWorker, nullptr, &dpTh) == KERN_SUCCESS) {
        thread_deallocate(dpTh);
    }
}

} // namespace

extern "C" void opd2515_audio_set_sink(void (*fn)(const int16_t *frames, uint32_t count)) {
    __atomic_store_n(&gAudioSink, fn, __ATOMIC_RELEASE);
}

extern "C" void opd2515_audio_set_dp_sink(void (*fn)(const int16_t *frames, uint32_t count)) {
    __atomic_store_n(&gDpAudioSink, fn, __ATOMIC_RELEASE);
}

extern "C" void opd2515_audio_dp_set_present(int present, const char *name) {
    if (present) {
        strlcpy(gDpWantName, (name && name[0]) ? name : "DisplayPort", sizeof(gDpWantName));
        uint32_t seq = __atomic_add_fetch(&gDpPlugSeq, 1u, __ATOMIC_ACQ_REL);
        if (seq == 0u) seq = __atomic_add_fetch(&gDpPlugSeq, 1u, __ATOMIC_ACQ_REL);
        __atomic_store_n(&gDpWantPlug, seq, __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&gDpWantPlug, 0u, __ATOMIC_RELEASE);
        // Wait synchronously up to 2s so coreaudiod IO stops & device terminates BEFORE DP link off
        for (uint32_t ms = 0u; ms < 2000u && __atomic_load_n(&gDpHasPlug, __ATOMIC_ACQUIRE) != 0u; ms += 20u) {
            IOSleep(20);
        }
    }
}

extern "C" int opd2515_audio_dp_is_running(void) {
    return __atomic_load_n(&gDpRunning, __ATOMIC_ACQUIRE) != 0u ? 1 : 0;
}

extern "C" void opd2515_audio_push_mic(const int16_t *samples, uint32_t count) {
    if (!samples || !count) return;
    uint32_t wr = __atomic_load_n(&gMicWr, __ATOMIC_RELAXED);
    uint32_t rd = __atomic_load_n(&gMicRd, __ATOMIC_ACQUIRE);
    uint32_t space = kMicRingCap - (wr - rd);
    uint32_t n = count < space ? count : space;
    for (uint32_t i = 0; i < n; ++i) {
        gMicPcmRing[(wr + i) & (kMicRingCap - 1u)] = samples[i];
    }
    __atomic_store_n(&gMicWr, wr + n, __ATOMIC_RELEASE);
    gMicPushed = gMicPushed + n;
}

extern "C" void opd2515_audio_get_hwmon(uint32_t *outClients, uint32_t *outRunning,
                                        uint8_t *outSpkActive, uint8_t *outMicActive,
                                        uint32_t *outRate, uint64_t *outBadSel) {
    if (outClients) *outClients = gClients;
    if (outRunning) *outRunning = gRunning;
    if (outSpkActive) *outSpkActive = (gSpeakerDev && gSpeakerDev->running) ? 1u : 0u;
    if (outMicActive) *outMicActive = (gMicDev && gMicDev->running) ? 1u : 0u;
    if (outRate) *outRate = kRate;
    if (outBadSel) *outBadSel = gBadSel;
}

extern "C" void opd2515_audio_init(void) {
    static bool sStarted = false;
    if (sStarted) return;
    sStarted = true;
    sm8845_usbcon_register_cmd(cmdAudio);
    thread_t th = nullptr;
    if (kernel_thread_start(audioAttachWorker, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    }
}
