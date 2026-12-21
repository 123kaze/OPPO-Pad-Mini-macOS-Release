// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): built-in Wi-Fi en0 + optional virtual awdl0 (boot-arg awdl=1)
// (IOEthernetController + IOEthernetInterface + IOUserClient of com.apple.iokit.IONetworkingFamily,
// verified against net-ether-26C5035r.json).
//
// Exposes en0 (Infrastructure) and awdl0 (AirLink P2P, IFEF_AWDL | IFEF_IPV6_ND6ALT + IOUC 64 KiB
// event pipe) to macOS 27.3 (26C5035r), and brings up USB-C CDC-ECM en1 after IONetworkingFamily loads.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSData.h>
#include <libkern/OSKextLib.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <sys/kpi_mbuf.h>
#include <net/kpi_interface.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-anon-enum-enum-conversion"
#define __PRIVATE_SPI__
#include <IOKit/network/IOEthernetController.h>
#include <IOKit/network/IOEthernetInterface.h>
#include <IOKit/network/IONetworkMedium.h>
#include <IOKit/network/IOOutputQueue.h>
#pragma clang diagnostic pop

#include "Opd2515Wifi.h"
#include "Opd2515WifiAwdlBridge.h"
#include "Opd2515WifiAwdlIoucRing.h"

static_assert(sizeof(IOEthernetController) == OPD2515_ETHERNET_CONTROLLER_SIZE,
              "IOEthernetController size must match 26C5035r collection");
static_assert(sizeof(IOEthernetInterface) == OPD2515_ETHERNET_INTERFACE_SIZE,
              "IOEthernetInterface size must match 26C5035r collection");
static_assert(sizeof(opd_awdl_iouc_event_meta) == 0x30u, "IO80211 event pipe metadata header size");
static_assert(sizeof(opd_awdl_iouc_ring_state) == 8u, "IO80211 event pipe ring state size");

extern kmod_info_t g_kernel_kmod_info;
extern "C" {
void opd2515_ethernet_static_init(void) __asm__("__GLOBAL__sub_I_Opd2515Ethernet.cpp");
void opd2515_usbnet_attach_after_ionet(void);
void opd2515_usbnet_dump_status(void);
volatile int opd2515_ethernet_state = 0;
void proc_selfname(char *buf, int size);
int  proc_selfpid(void);
void sm8845_usbcon_register_cmd(int (*fn)(const char *line));
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
}

class Opd2515WifiUserClient;

namespace {

constexpr unsigned long kSiocSa80211 = 0x802869c8UL; // _IOW('i', 200, apple80211req)
constexpr unsigned long kSiocGa80211 = 0xc02869c9UL; // _IOWR('i', 201, apple80211req)
constexpr int32_t  kA80211IocCardCaps         = 12;
constexpr int32_t  kA80211IocVirtualIfCreate  = 94;
constexpr int32_t  kA80211IocVirtualIfDelete  = 95;
constexpr int32_t  kA80211IocGatewayAddress   = 450;
constexpr uint32_t kA80211VirtRoleAwdl        = 6u;
constexpr uint32_t kA80211CapsExtBytes        = 23u;
constexpr UInt64   kDefaultLinkSpeedBps       = 1000ULL * 1000 * 1000;

// XNU extended interface flags required on awdl0 (bsd/net/kpi_interface.c ifnet_awdl_check_eflags).
constexpr uint32_t kIfefLocalnetPrivate = 0x00020000u;
constexpr uint32_t kIfefIpv6Nd6Alt      = 0x00040000u;
constexpr uint32_t kIfefRestrictedRecv  = 0x00080000u;
constexpr uint32_t kIfefAwdl            = 0x00100000u;
constexpr uint32_t kIfefNoAckPri        = 0x00200000u;
constexpr uint32_t kAwdlEflagsMask      =
    kIfefLocalnetPrivate | kIfefIpv6Nd6Alt | kIfefRestrictedRecv | kIfefAwdl | kIfefNoAckPri;
static_assert(kAwdlEflagsMask == 0x003e0000u, "AWDL eflags mask");

struct Apple80211ReqWire {
    char        req_if_name[16];
    int32_t     req_type;
    int32_t     req_val;
    uint32_t    req_len;
    uint32_t    req_kernel;
    user_addr_t req_data;
};
static_assert(sizeof(Apple80211ReqWire) == 40 && __builtin_offsetof(Apple80211ReqWire, req_data) == 32,
              "apple80211req wire layout");

int (*volatile gWifiOutput)(void *) = nullptr;
int (*volatile gWifiRequest)(unsigned long, void *) = nullptr;
int (*volatile gWifiKernelRequest)(unsigned long, void *, void *, uint32_t) = nullptr;
volatile bool gWifiLink = false;

int (*volatile gAwdlOutput)(void *) = nullptr;
int (*volatile gAwdlRequest)(unsigned long, void *) = nullptr;
int (*volatile gAwdlKernelRequest)(unsigned long, void *, void *, uint32_t) = nullptr;
volatile bool gAwdlLink = false;
volatile bool gAwdlEnabled = false;

IOLock *gAwdlEventPipeLock = nullptr;
Opd2515WifiUserClient *gAwdlEventPipeClients = nullptr;

IOLock *awdlEventPipeLock() {
    IOLock *lock = gAwdlEventPipeLock;
    if (!lock) {
        IOLock *created = IOLockAlloc();
        if (created && !OSCompareAndSwapPtr(nullptr, created, &gAwdlEventPipeLock)) {
            IOLockFree(created);
        }
        lock = gAwdlEventPipeLock;
    }
    return lock;
}

bool wifiBackendDeferred() {
    unsigned rproc = 0;
    return PE_parse_boot_argn("rproc", &rproc, sizeof(rproc)) && rproc != 0u;
}

void deriveBoardMac(uint8_t out[6]) {
    uint64_t seed = 0;
    if (IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
        // Prefer per-device /chosen/mac-address-wifi0 (matches NVRAM ROM and Absinthe NAC).
        if (OSData *mac = OSDynamicCast(OSData, chosen->getProperty("mac-address-wifi0"))) {
            if (mac->getLength() == 6u) {
                uint8_t tmp[6];
                memcpy(tmp, mac->getBytesNoCopy(), sizeof(tmp));
                const bool nonZero = (tmp[0] | tmp[1] | tmp[2] | tmp[3] | tmp[4] | tmp[5]) != 0u;
                if (nonZero && (tmp[0] & 0x01u) == 0u) {
                    memcpy(out, tmp, sizeof(tmp));
                    chosen->release();
                    return;
                }
            }
        }
        OSData *id = OSDynamicCast(OSData, chosen->getProperty("unique-chip-id"));
        if (id && id->getLength() >= sizeof(seed)) {
            memcpy(&seed, id->getBytesNoCopy(), sizeof(seed));
        }
        chosen->release();
    }
    if (!seed) {
        out[0] = 0x02; out[1] = 0x4f; out[2] = 0x50;
        out[3] = 0x44; out[4] = 0x25; out[5] = 0x15;
        return;
    }
    uint64_t h = 0xcbf29ce484222325ull;
    for (unsigned i = 0; i < 8u; ++i) {
        h = (h ^ ((seed >> (8u * i)) & 0xffu)) * 0x100000001b3ull;
    }
    for (unsigned i = 0; i < 6u; ++i) {
        out[i] = static_cast<uint8_t>(h >> (8u * i));
    }
    out[0] = static_cast<uint8_t>((out[0] & 0xfeu) | 0x02u);
}

}  // namespace

// ---- User client for macOS CoreWLAN / airportd / wifip2pd (IOServiceOpen type 0) ----
class Opd2515WifiUserClient : public IOUserClient {
    OSDeclareDefaultStructors(Opd2515WifiUserClient)
    enum { kInputSize = 0x3c30, kRequestAt = 0x3c08, kDataAt = 8, kDataMax = 0x3c00 };
    bool fAdmin = false;
    bool fIsAwdl = false;
    int  fPid = 0;
    char fProc[20] = {};
    IOBufferMemoryDescriptor *fEventRingBuffer = nullptr;
    IOBufferMemoryDescriptor *fEventRingState = nullptr;
    OSAsyncReference64 fEventAsyncRef = {};
    bool fEventHaveAsyncRef = false;
    bool fEventPipeRegistered = false;
    uint16_t fEventSeq = 0;
    Opd2515WifiUserClient *fEventPipeNext = nullptr;
public:
    void setIsAwdl(bool value) { fIsAwdl = value; }
    bool isAdmin() const { return fAdmin; }
    int clientPid() const { return fPid; }
    const char *clientProc() const { return fProc; }
    Opd2515WifiUserClient *nextEventPipeClient() const { return fEventPipeNext; }

    bool initWithTask(task_t owningTask, void *securityID, UInt32 type) override {
        if (!IOUserClient::initWithTask(owningTask, securityID, type)) return false;
        fAdmin = clientHasPrivilege(securityID, kIOClientPrivilegeAdministrator) == kIOReturnSuccess;
        fPid = proc_selfpid();
        memset(fProc, 0, sizeof(fProc));
        proc_selfname(fProc, sizeof(fProc));
        return true;
    }

    void haltEventPipe() {
        OSAsyncReference64 oldRef = {};
        bool releaseOld = false;
        IOLock *lock = gAwdlEventPipeLock;
        if (lock) {
            IOLockLock(lock);
            if (fEventPipeRegistered) {
                for (Opd2515WifiUserClient **cur = &gAwdlEventPipeClients; *cur; cur = &(*cur)->fEventPipeNext) {
                    if (*cur == this) {
                        *cur = fEventPipeNext;
                        break;
                    }
                }
                fEventPipeNext = nullptr;
                fEventPipeRegistered = false;
            }
            if (fEventHaveAsyncRef) {
                memcpy(oldRef, fEventAsyncRef, sizeof(oldRef));
                memset(fEventAsyncRef, 0, sizeof(fEventAsyncRef));
                fEventHaveAsyncRef = false;
                releaseOld = true;
            }
            IOLockUnlock(lock);
        }
        if (releaseOld) releaseAsyncReference64(oldRef);
    }

    IOReturn initEventPipe() {
        if (!fIsAwdl) return kIOReturnUnsupported;
        IOLock *lock = awdlEventPipeLock();
        if (!lock) return kIOReturnNoMemory;
        IOBufferMemoryDescriptor *ring = nullptr;
        IOBufferMemoryDescriptor *state = nullptr;
        IOLockLock(lock);
        const bool needAlloc = !fEventRingBuffer || !fEventRingState;
        IOLockUnlock(lock);
        if (needAlloc) {
            const IOOptionBits memOpts = static_cast<IOOptionBits>(kIODirectionInOut) |
                                         static_cast<IOOptionBits>(kIOMemoryKernelUserShared);
            ring = IOBufferMemoryDescriptor::inTaskWithOptions(
                kernel_task, memOpts, OPD_AWDL_IOUC_RING_BYTES, page_size);
            state = IOBufferMemoryDescriptor::inTaskWithOptions(
                kernel_task, memOpts, OPD_AWDL_IOUC_STATE_BYTES, page_size);
            if (!ring || !state) {
                OSSafeReleaseNULL(ring);
                OSSafeReleaseNULL(state);
                return kIOReturnNoMemory;
            }
        }
        IOLockLock(lock);
        if (!fEventRingBuffer && ring) { fEventRingBuffer = ring; ring = nullptr; }
        if (!fEventRingState && state) { fEventRingState = state; state = nullptr; }
        if (fEventRingBuffer) memset(fEventRingBuffer->getBytesNoCopy(), 0, fEventRingBuffer->getLength());
        if (fEventRingState) memset(fEventRingState->getBytesNoCopy(), 0, fEventRingState->getLength());
        fEventSeq = 0;
        if (!fEventPipeRegistered) {
            fEventPipeNext = gAwdlEventPipeClients;
            gAwdlEventPipeClients = this;
            fEventPipeRegistered = true;
        }
        IOLockUnlock(lock);
        OSSafeReleaseNULL(ring);
        OSSafeReleaseNULL(state);
        return kIOReturnSuccess;
    }

    IOReturn registerEventAsync(IOExternalMethodArguments *args) {
        if (!fIsAwdl) return kIOReturnUnsupported;
        if (!args || !args->asyncReference || args->asyncWakePort == MACH_PORT_NULL) return kIOReturnBadArgument;
        IOLock *lock = awdlEventPipeLock();
        if (!lock) return kIOReturnNoMemory;
        OSAsyncReference64 nextRef = {};
        const uint32_t count = args->asyncReferenceCount < kOSAsyncRef64Count ? args->asyncReferenceCount : kOSAsyncRef64Count;
        memcpy(nextRef, args->asyncReference, count * sizeof(io_user_reference_t));
        OSAsyncReference64 oldRef = {};
        bool releaseOld = false;
        IOLockLock(lock);
        if (fEventHaveAsyncRef) {
            memcpy(oldRef, fEventAsyncRef, sizeof(oldRef));
            releaseOld = true;
        }
        memcpy(fEventAsyncRef, nextRef, sizeof(fEventAsyncRef));
        fEventHaveAsyncRef = true;
        if (!fEventPipeRegistered && fEventRingBuffer && fEventRingState) {
            fEventPipeNext = gAwdlEventPipeClients;
            gAwdlEventPipeClients = this;
            fEventPipeRegistered = true;
        }
        IOLockUnlock(lock);
        if (releaseOld) releaseAsyncReference64(oldRef);
        return kIOReturnSuccess;
    }

    void pushAwdlEventLocked(uint32_t code, const void *payload, size_t length, uint64_t sec, uint64_t usec) {
        if (!fEventRingBuffer || !fEventRingState) return;
        uint8_t *ring = static_cast<uint8_t *>(fEventRingBuffer->getBytesNoCopy());
        auto *state = static_cast<volatile opd_awdl_iouc_ring_state *>(fEventRingState->getBytesNoCopy());
        if (!ring || !state) return;
        if (opd_awdl_iouc_ring_write(ring, static_cast<uint32_t>(fEventRingBuffer->getLength()),
                                     state, &fEventSeq, code, "awdl0", payload, length, sec, usec) &&
            fEventHaveAsyncRef) {
            sendAsyncResult64WithOptions(fEventAsyncRef, kIOReturnSuccess, nullptr, 0, kIOUserNotifyOptionCanDrop);
        }
    }

    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override {
        if (!fIsAwdl || !options || !memory) return kIOReturnUnsupported;
        IOLock *lock = gAwdlEventPipeLock;
        if (!lock) return kIOReturnNotReady;
        IOReturn rc = kIOReturnBadArgument;
        IOLockLock(lock);
        if (type == 1 && fEventRingBuffer) {
            *options = kIOMapReadOnly;
            fEventRingBuffer->retain();
            *memory = fEventRingBuffer;
            rc = kIOReturnSuccess;
        } else if (type == 2 && fEventRingState) {
            *options = 0;
            fEventRingState->retain();
            *memory = fEventRingState;
            rc = kIOReturnSuccess;
        }
        IOLockUnlock(lock);
        return rc;
    }

    IOReturn clientClose() override {
        haltEventPipe();
        terminate();
        return kIOReturnSuccess;
    }

    void free() override {
        haltEventPipe();
        OSSafeReleaseNULL(fEventRingBuffer);
        OSSafeReleaseNULL(fEventRingState);
        IOUserClient::free();
    }

    static IOReturn answerByte(IOExternalMethodArguments *args, uint8_t value) {
        if (!args->structureOutput || args->structureOutputSize < 1) return kIOReturnBadArgument;
        *static_cast<uint8_t *>(args->structureOutput) = value;
        args->structureOutputSize = 1;
        return kIOReturnSuccess;
    }

    IOReturn handleRequest(IOExternalMethodArguments *args) {
        int (*handler)(unsigned long, void *, void *, uint32_t) = fIsAwdl ? gAwdlKernelRequest : gWifiKernelRequest;
        if (!handler) {
            sm8845_usbcon_printf("[wifi-uc] REJECT proc=%s(%d) awdl=%u no handler (ENXIO)\r\n",
                                 fProc, fPid, fIsAwdl ? 1u : 0u);
            return ENXIO;
        }
        uint8_t *input = static_cast<uint8_t *>(IOMallocData(kInputSize));
        if (!input) return kIOReturnNoMemory;
        IOReturn result = kIOReturnBadArgument;
        bool have = false;
        if (IOMemoryDescriptor *in = args->structureInputDescriptor) {
            if (in->getLength() == kInputSize && in->prepare() == kIOReturnSuccess) {
                have = in->readBytes(0, input, kInputSize) == kInputSize;
                in->complete();
            }
        } else if (args->structureInput && args->structureInputSize == kInputSize) {
            memcpy(input, args->structureInput, kInputSize);
            have = true;
        }
        if (!have) {
            sm8845_usbcon_printf("[wifi-uc] REJECT proc=%s(%d) bad input (inDesc=%p inSz=%u)\r\n",
                                 fProc, fPid, args->structureInputDescriptor,
                                 static_cast<uint32_t>(args->structureInputSize));
        } else {
            uint32_t code = 0, sent = 0, length = 0;
            int32_t reqType = 0;
            memcpy(&code, input, 4u);
            memcpy(&sent, input + 4u, 4u);
            memcpy(&reqType, input + kRequestAt + 16u, 4u);
            memcpy(&length, input + kRequestAt + 24u, 4u);
            const bool isSet = (code == kSiocSa80211);
            const uint32_t room = args->structureOutputDescriptor
                ? static_cast<uint32_t>(args->structureOutputDescriptorSize)
                : static_cast<uint32_t>(args->structureOutputSize);
            // Keep Boot #98 fix: room != 0u && room != 4u (covers 1/2/3B outputs like country code)
            if (!length) {
                if (isSet) length = sent;
                else if (room != 0u && room != 4u) length = room < kDataMax ? room : static_cast<uint32_t>(kDataMax);
                memcpy(input + kRequestAt + 24u, &length, 4u);
            }
            if (!((isSet || code == kSiocGa80211) && length <= kDataMax && sent <= kDataMax)) {
                sm8845_usbcon_printf("[wifi-uc] REJECT proc=%s(%d) bad args code=0x%x type=%d sent=%u len=%u room=%u\r\n",
                                     fProc, fPid, code, reqType, sent, length, room);
            } else if (isSet && !fAdmin) {
                result = kIOReturnNotPrivileged;
                sm8845_usbcon_printf("[wifi-uc] REJECT NotPrivileged proc=%s(%d) admin=%u SET type=%d sent=%u len=%u\r\n",
                                     fProc, fPid, fAdmin ? 1u : 0u, reqType, sent, length);
            } else {
                if (sent < length) memset(input + kDataAt + sent, 0, length - sent);
                if (!fIsAwdl && gAwdlEnabled && isSet && reqType == kA80211IocVirtualIfCreate) {
                    uint32_t role = 0u;
                    if (length >= 16u) memcpy(&role, input + kDataAt + 12u, 4u);
                    else memcpy(&role, input + kRequestAt + 20u, 4u);
                    result = (role == kA80211VirtRoleAwdl) ? 0 : EOPNOTSUPP;
                } else if (!fIsAwdl && gAwdlEnabled && isSet &&
                           (reqType == kA80211IocVirtualIfDelete || reqType == kA80211IocGatewayAddress)) {
                    result = 0;
                } else {
                    result = static_cast<IOReturn>(handler(code, input + kRequestAt, input + kDataAt, length));
                    if (!result && !isSet && !fIsAwdl && gAwdlEnabled && reqType == kA80211IocCardCaps) {
                        uint32_t capsLen = 0u;
                        memcpy(&capsLen, input + kRequestAt + 24u, 4u);
                        if (capsLen > kDataMax) capsLen = kDataMax;
                        if (capsLen < kA80211CapsExtBytes && room >= kA80211CapsExtBytes) {
                            memset(input + kDataAt + capsLen, 0, kA80211CapsExtBytes - capsLen);
                            capsLen = kA80211CapsExtBytes;
                            memcpy(input + kRequestAt + 24u, &capsLen, 4u);
                        }
                        if (capsLen >= 5u) input[kDataAt + 4u] |= 0x01u;                      // bit 32: APPLE80211_CAP_AWDL
                        if (capsLen >= 10u) input[kDataAt + 9u] &= static_cast<uint8_t>(~0x01u); // bit 72: NAN off
                    }
                }
                if (!result && !isSet) {
                    uint32_t value = 0;
                    memcpy(&value, input + kRequestAt + 20u, 4u);
                    memcpy(&length, input + kRequestAt + 24u, 4u);
                    if (length > kDataMax) length = kDataMax;
                    const void *from = length ? static_cast<const void *>(input + kDataAt) : &value;
                    const uint32_t bytes = length ? length : 4u;
                    if (IOMemoryDescriptor *out = args->structureOutputDescriptor) {
                        const uint32_t n = bytes < args->structureOutputDescriptorSize
                            ? bytes : static_cast<uint32_t>(args->structureOutputDescriptorSize);
                        if (out->prepare() != kIOReturnSuccess) {
                            result = kIOReturnVMError;
                        } else {
                            if (out->writeBytes(0, from, n) != n) result = kIOReturnVMError;
                            else args->structureOutputDescriptorSize = n;
                            out->complete();
                        }
                    } else if (args->structureOutput) {
                        const uint32_t n = bytes < args->structureOutputSize
                            ? bytes : static_cast<uint32_t>(args->structureOutputSize);
                        memcpy(args->structureOutput, from, n);
                        args->structureOutputSize = n;
                    }
                    if (result == kIOReturnVMError) {
                        sm8845_usbcon_printf("[wifi-uc] ERR VMError proc=%s(%d) GET type=%d bytes=%u room=%u\r\n",
                                             fProc, fPid, reqType, bytes, room);
                    }
                }
            }
        }
        memset(input, 0, kInputSize);
        IOFreeData(input, kInputSize);
        return result;
    }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *, OSObject *, void *) override {
        switch (selector) {
        case 0: return handleRequest(args);
        case 1: return answerByte(args, 1);
        case 2: return registerEventAsync(args);
        case 3: return initEventPipe();
        case 4:
            if (!fIsAwdl) return kIOReturnUnsupported;
            haltEventPipe();
            return kIOReturnSuccess;
        case 5: return answerByte(args, fIsAwdl ? 1 : 0);
        case 7: return answerByte(args, 0);
        default:
            sm8845_usbcon_printf("[wifi-uc] UNSUPPORTED selector=%u proc=%s(%d) awdl=%u admin=%u\r\n",
                                 selector, fProc, fPid, fIsAwdl ? 1u : 0u, fAdmin ? 1u : 0u);
            return kIOReturnUnsupported;
        }
    }
};

OSDefineMetaClassAndStructors(Opd2515WifiUserClient, IOUserClient)

// ---- Wi-Fi / AWDL IOEthernetInterface subclass ----
class Opd2515WifiInterface : public IOEthernetInterface {
    OSDeclareDefaultStructors(Opd2515WifiInterface)
public:
    bool fIsAwdl = false;
    const char *getNamePrefix() const override { return fIsAwdl ? "awdl" : "en"; }

    SInt32 performCommand(IONetworkController *controller, unsigned long cmd, void *arg0, void *arg1) override {
        if (cmd == kSiocSa80211 || cmd == kSiocGa80211) {
            int (*req)(unsigned long, void *) = fIsAwdl ? gAwdlRequest : gWifiRequest;
            if (!req || !arg1) return ENXIO;
            if (!fIsAwdl && gAwdlEnabled) {
                Apple80211ReqWire *rq = static_cast<Apple80211ReqWire *>(arg1);
                if (cmd == kSiocSa80211 && rq->req_type == kA80211IocVirtualIfCreate) {
                    uint32_t role = static_cast<uint32_t>(rq->req_val);
                    if (rq->req_data && rq->req_len >= 16u) {
                        if (copyin(rq->req_data + 12, &role, sizeof(role)) != 0) return EFAULT;
                    }
                    return (role == kA80211VirtRoleAwdl) ? 0 : EOPNOTSUPP;
                }
                if (cmd == kSiocSa80211 &&
                    (rq->req_type == kA80211IocVirtualIfDelete || rq->req_type == kA80211IocGatewayAddress)) {
                    return 0;
                }
                if (cmd == kSiocGa80211 && rq->req_type == kA80211IocCardCaps) {
                    const uint32_t userCap = rq->req_len;
                    const SInt32 rc = req(cmd, arg1);
                    if (rc == 0 && rq->req_data && userCap >= 5u) {
                        uint8_t caps[kA80211CapsExtBytes] = {};
                        const uint32_t have = rq->req_len < sizeof(caps) ? rq->req_len : static_cast<uint32_t>(sizeof(caps));
                        const uint32_t want = userCap >= sizeof(caps) ? static_cast<uint32_t>(sizeof(caps))
                                                                      : (have < userCap ? have : userCap);
                        if (have > 0u && copyin(rq->req_data, caps, have) == 0) {
                            caps[4] |= 0x01u;
                            caps[9] &= static_cast<uint8_t>(~0x01u);
                            if (copyout(caps, rq->req_data, want) == 0) rq->req_len = want;
                        }
                    }
                    return rc;
                }
            }
            return req(cmd, arg1);
        }
        return IOEthernetInterface::performCommand(controller, cmd, arg0, arg1);
    }

    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, IOUserClient **handler) override {
        char pname[20] = {};
        proc_selfname(pname, sizeof(pname));
        int pid = proc_selfpid();
        if (type != 0u) return IOEthernetInterface::newUserClient(owningTask, securityID, type, handler);
        if (!(fIsAwdl ? gAwdlKernelRequest : gWifiKernelRequest)) {
            sm8845_usbcon_printf("[wifi-net] newUserClient REJECT NotReady proc=%s(%d) awdl=%u type=%u\r\n",
                                 pname, pid, fIsAwdl ? 1u : 0u, type);
            return kIOReturnNotReady;
        }
        Opd2515WifiUserClient *client = OSTypeAlloc(Opd2515WifiUserClient);
        if (!client || !client->initWithTask(owningTask, securityID, type)) {
            OSSafeReleaseNULL(client);
            sm8845_usbcon_printf("[wifi-net] newUserClient REJECT initFail proc=%s(%d) type=%u\r\n", pname, pid, type);
            return kIOReturnNoMemory;
        }
        client->setIsAwdl(fIsAwdl);
        if (!client->attach(this)) {
            client->release();
            sm8845_usbcon_printf("[wifi-net] newUserClient REJECT attachFail proc=%s(%d)\r\n", pname, pid);
            return kIOReturnError;
        }
        if (!client->start(this)) {
            client->detach(this);
            client->release();
            sm8845_usbcon_printf("[wifi-net] newUserClient REJECT startFail proc=%s(%d)\r\n", pname, pid);
            return kIOReturnError;
        }
        static uint32_t sClientOpens = 0u;
        uint32_t n = __atomic_add_fetch(&sClientOpens, 1u, __ATOMIC_RELAXED);
        if (n <= 64u) {
            sm8845_usbcon_printf("[wifi-net] newUserClient #%u opened proc=%s(%d) awdl=%u admin=%u type=%u\r\n",
                                 n, client->clientProc(), client->clientPid(),
                                 fIsAwdl ? 1u : 0u, client->isAdmin() ? 1u : 0u, type);
        }
        if (!fIsAwdl) opd2515_wifi_net_on_client_opened();
        *handler = client;
        return kIOReturnSuccess;
    }

    IOReturn attachToDataLinkLayer(IOOptionBits options, void *parameter) override {
        setInterfaceSubType(IFNET_SUBFAMILY_WIFI);
        const IOReturn result = IOEthernetInterface::attachToDataLinkLayer(options, parameter);
        if (result == kIOReturnSuccess) {
            char name[16];
            snprintf(name, sizeof(name), "%s%u", getNamePrefix(), getUnitNumber());
            setProperty("IOInterfaceName", name);
            if (!fIsAwdl && getUnitNumber() == 0) {
                setProperty("IOBuiltin", true);
                setProperty("IOPrimaryInterface", true);
            }
            if (fIsAwdl) {
                ifnet_t ifp = getIfnet();
                if (!ifp) {
                    IOLog("OPD2515-Net: %s getIfnet() returned null\n", name);
                } else {
                    const errno_t err = ifnet_set_eflags(ifp, kAwdlEflagsMask, kAwdlEflagsMask);
                    if (err != 0) {
                        IOLog("OPD2515-Net: %s ifnet_set_eflags(0x%08x) failed (%d)\n",
                              name, static_cast<unsigned>(kAwdlEflagsMask), static_cast<int>(err));
                    }
                }
            }
        }
        return result;
    }
};

OSDefineMetaClassAndStructors(Opd2515WifiInterface, IOEthernetInterface)

// ---- Built-in en0 / awdl0 Wi-Fi Controller ----
class Opd2515Ethernet : public IOEthernetController {
    OSDeclareDefaultStructors(Opd2515Ethernet)

    IOEthernetInterface *fInterface = nullptr;
    const IONetworkMedium *fMedium = nullptr;
    uint8_t fAddress[6] = {};
    uint64_t fLinkSpeedBps = kDefaultLinkSpeedBps;
    uint64_t fTxCalls = 0;

public:
    bool fIsAwdl = false;
    bool fEnabled = false;
    bool fPublished = false;

    void publishService() {
        if (__atomic_exchange_n(&fPublished, true, __ATOMIC_ACQ_REL)) return;
        if (fInterface) fInterface->registerService();
        registerService();
        sm8845_usbcon_printf("[net] %s published to IORegistry (backend ready)\r\n",
                             fIsAwdl ? "awdl0" : "en0");
    }

    bool start(IOService *provider) override;
    void stop(IOService *provider) override;

    UInt32 getFeatures() const override { return kIONetworkFeatureNoBSDWait; }

    IONetworkInterface *createInterface() override {
        Opd2515WifiInterface *made = OSTypeAlloc(Opd2515WifiInterface);
        if (made) {
            made->fIsAwdl = fIsAwdl;
            if (!made->init(this)) OSSafeReleaseNULL(made);
        }
        return made;
    }

    IOReturn getHardwareAddress(IOEthernetAddress *out) override {
        if (!out) return kIOReturnBadArgument;
        memcpy(out->bytes, fAddress, sizeof(fAddress));
        return kIOReturnSuccess;
    }

    IOReturn setHardwareAddress(const IOEthernetAddress *addr) override {
        if (!addr || !fIsAwdl) return kIOReturnUnsupported;
        if ((addr->bytes[0] & 1u) != 0u) return kIOReturnBadArgument;
        const bool changed = (memcmp(fAddress, addr->bytes, 6u) != 0);
        memcpy(fAddress, addr->bytes, 6u);
        ifnet_t ifp = bsdIfnet();
        if (ifp) (void)ifnet_set_lladdr(ifp, fAddress, 6u);
        if (changed) {
            sm8845_usbcon_printf("[awdl-k] setHardwareAddress -> %02x:%02x:%02x:%02x:%02x:%02x\r\n",
                                 fAddress[0], fAddress[1], fAddress[2], fAddress[3], fAddress[4], fAddress[5]);
            opd2515_wifi_awdl_on_mac_changed(fAddress);
        }
        return kIOReturnSuccess;
    }

    IOReturn setHardwareAddress(const void *addr, UInt32 addrBytes) override {
        if (!addr || addrBytes != 6u) return kIOReturnBadArgument;
        IOEthernetAddress ea{};
        memcpy(ea.bytes, addr, 6u);
        return setHardwareAddress(&ea);
    }

    void syncAwdlAddress(const uint8_t mac[6]) {
        if (!fIsAwdl || !mac || (mac[0] & 1u) != 0u) return;
        memcpy(fAddress, mac, 6u);
        ifnet_t ifp = bsdIfnet();
        if (ifp) (void)ifnet_set_lladdr(ifp, fAddress, 6u);
    }

    IOReturn enable(IONetworkInterface *) override {
        fEnabled = true;
        updateLink(fIsAwdl ? (gAwdlOutput && gAwdlLink) : (!gWifiOutput || gWifiLink));
        return kIOReturnSuccess;
    }

    IOReturn disable(IONetworkInterface *) override {
        fEnabled = false;
        setLinkStatus(kIONetworkLinkValid, nullptr);
        return kIOReturnSuccess;
    }

    // Return Darwin errno_t directly (0, ENOBUFS, EINVAL), never kIOReturnOutputDropped (1 == EPERM).
    UInt32 outputPacket(mbuf_t packet, void *) override {
        if (!packet) return EINVAL;
        fTxCalls++;
        int (*output)(void *) = fIsAwdl ? gAwdlOutput : gWifiOutput;
        if (output) return static_cast<UInt32>(output(packet));
        freePacket(packet);
        return ENOBUFS;
    }

    void updateLink(bool up) {
        if (up) setLinkStatus(kIONetworkLinkValid | kIONetworkLinkActive, fMedium, fLinkSpeedBps);
        else    setLinkStatus(kIONetworkLinkValid, nullptr);
    }

    void updateSpeed(uint64_t bps) {
        const uint64_t clamped = bps > kDefaultLinkSpeedBps ? bps : kDefaultLinkSpeedBps;
        if (clamped == fLinkSpeedBps) return;
        fLinkSpeedBps = clamped;
        if (fEnabled && !fIsAwdl && gWifiLink) setLinkStatus(kIONetworkLinkValid | kIONetworkLinkActive, fMedium, fLinkSpeedBps);
    }

    ifnet_t bsdIfnet() const { return fInterface ? fInterface->getIfnet() : nullptr; }
    void copyAddress(uint8_t out[6]) const { memcpy(out, fAddress, sizeof(fAddress)); }

    void printStatus() const {
        sm8845_usbcon_printf(
            "\r\n[net] %s (%s): mac=%02x:%02x:%02x:%02x:%02x:%02x en=%u attached=%u link=%u txCalls=%llu ifnet=%p\r\n",
            fIsAwdl ? "awdl0" : "en0",
            fIsAwdl ? "IO80211P2P AirLink" : "IO80211 Wi-Fi",
            fAddress[0], fAddress[1], fAddress[2], fAddress[3], fAddress[4], fAddress[5],
            fEnabled ? 1u : 0u,
            (fIsAwdl ? gAwdlOutput : gWifiOutput) ? 1u : 0u,
            (fIsAwdl ? gAwdlLink : gWifiLink) ? 1u : 0u,
            (unsigned long long)fTxCalls, bsdIfnet());
    }

    IOReturn setPromiscuousMode(bool) override { return kIOReturnSuccess; }
    IOReturn setMulticastMode(bool) override { return kIOReturnSuccess; }
    IOReturn setMulticastList(IOEthernetAddress *, UInt32) override { return kIOReturnSuccess; }
};

OSDefineMetaClassAndStructors(Opd2515Ethernet, IOEthernetController)

static Opd2515Ethernet *volatile gEthController = nullptr;
static Opd2515Ethernet *volatile gAwdlController = nullptr;

static int opd2515NetUsbconCmd(const char *line) {
    if (strcmp(line, "net") != 0 && strncmp(line, "net ", 4) != 0) return 0;
    Opd2515Ethernet *c = __atomic_load_n(&gEthController, __ATOMIC_ACQUIRE);
    if (c) {
        c->printStatus();
        opd2515_wifi_net_dump_stats();
    } else {
        sm8845_usbcon_printf("\r\n[net] en0 not started (state=%d)\r\n", opd2515_ethernet_state);
    }
    Opd2515Ethernet *a = __atomic_load_n(&gAwdlController, __ATOMIC_ACQUIRE);
    if (a) {
        a->printStatus();
        opd2515_wifi_awdl_dump_stats();
    }
    opd2515_usbnet_dump_status();
    return 1;
}

bool Opd2515Ethernet::start(IOService *provider) {
    deriveBoardMac(fAddress);
    if (fIsAwdl) {
        fAddress[0] = static_cast<uint8_t>(((fAddress[0] ^ 0x04u) & 0xfcu) | 0x02u);
    }
    if (!IOEthernetController::start(provider)) return false;

    OSDictionary *media = OSDictionary::withCapacity(1);
    IONetworkMedium *auto1g = IONetworkMedium::medium(IOMediumType(kIOMediumIEEE80211Auto), kDefaultLinkSpeedBps);
    bool ok = media && auto1g && IONetworkMedium::addMedium(media, auto1g) && publishMediumDictionary(media);
    fMedium = ok ? IONetworkMedium::getMediumWithType(getMediumDictionary(), auto1g->getType()) : nullptr;
    OSSafeReleaseNULL(auto1g);
    OSSafeReleaseNULL(media);
    if (!ok || !fMedium || !setSelectedMedium(fMedium)) return false;

    if (!fIsAwdl) {
        setProperty("IOBuiltin", true);
    }
    setProperty("IOClassNameOverride", "IO80211Controller");

    if (!fIsAwdl) {
        const uint32_t unit = 0;
        if (OSData *reserved = OSData::withBytes(&unit, sizeof(unit))) {
            setProperty("network-interface-unit-en", reserved);
            reserved->release();
        }
    }

    if (!attachInterface(reinterpret_cast<IONetworkInterface **>(&fInterface), false)) {
        return false;
    }
    if (fIsAwdl) {
        fInterface->setProperty("IOClassNameOverride", "IO80211P2PInterface");
        fInterface->setProperty("IO80211VirtualInterfaceRole", "AirLink");
    } else {
        fInterface->setProperty("IOBuiltin", true);
        fInterface->setProperty("IOPrimaryInterface", true);
        fInterface->setProperty("IO80211InterfaceRole", "Infrastructure");
    }
    fInterface->setProperty("NativeSandboxGrantProcess", "airportd,sharingd,wifivelocityd,wifip2pd,rapportd");
    const bool deferred = wifiBackendDeferred();
    if (!deferred) {
        fInterface->registerService();
    }

    if (!fIsAwdl) {
        __atomic_store_n(&gEthController, this, __ATOMIC_RELEASE);
        sm8845_usbcon_register_cmd(opd2515NetUsbconCmd);
        IOLog("OPD2515-Net: built-in Wi-Fi en0 %s (MAC %02x:%02x:%02x:%02x:%02x:%02x)\n",
              deferred ? "prepared (deferred until WCN7750 ready)" : "registered",
              fAddress[0], fAddress[1], fAddress[2], fAddress[3], fAddress[4], fAddress[5]);
    } else {
        IOLog("OPD2515-Net: virtual P2P awdl0 %s (MAC %02x:%02x:%02x:%02x:%02x:%02x)\n",
              deferred ? "prepared (deferred until WCN7750 ready)" : "registered",
              fAddress[0], fAddress[1], fAddress[2], fAddress[3], fAddress[4], fAddress[5]);
    }
    return true;
}

void Opd2515Ethernet::stop(IOService *provider) {
    if (fInterface) {
        detachInterface(fInterface);
        OSSafeReleaseNULL(fInterface);
    }
    IOEthernetController::stop(provider);
}

namespace {

void ethernetWorker(void *, wait_result_t) {
    const OSReturn loaded = OSKextLoadKextWithIdentifier("com.apple.iokit.IONetworkingFamily");
    if (loaded != kOSReturnSuccess && loaded != kOSKextReturnStartStopError) {
        opd2515_ethernet_state = -1;
        thread_terminate(current_thread());
    }
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        opd2515_ethernet_state = -2;
        thread_terminate(current_thread());
    }
    opd2515_ethernet_static_init();
    if (OSMetaClass::postModLoad(handle)) {
        opd2515_ethernet_state = -3;
        thread_terminate(current_thread());
    }
    Opd2515Ethernet *controller = OSTypeAlloc(Opd2515Ethernet);
    IOService *parent = IOService::getResourceService();
    bool attached = false;
    const bool deferred = wifiBackendDeferred();
    if (!controller || !controller->init(nullptr) || !parent) {
        opd2515_ethernet_state = -4;
    } else if (!(attached = controller->attach(parent))) {
        opd2515_ethernet_state = -5;
    } else if (!controller->start(parent)) {
        opd2515_ethernet_state = -6;
    } else {
        if (!deferred) {
            __atomic_store_n(&controller->fPublished, true, __ATOMIC_RELEASE);
            controller->registerService();
        }
        controller->retain();
        opd2515_ethernet_state = 1;
    }
    if (opd2515_ethernet_state != 1) {
        if (attached) controller->detach(parent);
        IOLog("OPD2515-Net: en0 not started (%d)\n", opd2515_ethernet_state);
    } else {
        unsigned awdl = 0;
        if (PE_parse_boot_argn("awdl", &awdl, sizeof(awdl)) && awdl == 1u) {
            Opd2515Ethernet *awdlCtrl = OSTypeAlloc(Opd2515Ethernet);
            bool awdlAttached = false;
            if (awdlCtrl) awdlCtrl->fIsAwdl = true;
            if (awdlCtrl && awdlCtrl->init(nullptr) && (awdlAttached = awdlCtrl->attach(parent)) && awdlCtrl->start(parent)) {
                if (!deferred) {
                    __atomic_store_n(&awdlCtrl->fPublished, true, __ATOMIC_RELEASE);
                    awdlCtrl->registerService();
                }
                awdlCtrl->retain();
                __atomic_store_n(&gAwdlController, awdlCtrl, __ATOMIC_RELEASE);
                gAwdlEnabled = true;
            } else {
                if (awdlAttached) awdlCtrl->detach(parent);
                IOLog("OPD2515-Net: awdl0 controller not started\n");
            }
            OSSafeReleaseNULL(awdlCtrl);
        }
    }
    OSSafeReleaseNULL(controller);
    // IONetworkingFamily is loaded and en0/awdl0 are registered; bring up independent USB-C CDC-ECM en1.
    opd2515_usbnet_attach_after_ionet();
    thread_terminate(current_thread());
}

}  // namespace

extern "C" bool opd2515_ethernet_get_mac(uint8_t out[6]) {
    Opd2515Ethernet *c = __atomic_load_n(&gEthController, __ATOMIC_ACQUIRE);
    if (!c || !out) return false;
    c->copyAddress(out);
    return true;
}

extern "C" bool opd2515_ethernet_wifi_attach(int (*output)(void *mbuf),
                                             int (*request)(unsigned long, void *),
                                             int (*kernelRequest)(unsigned long, void *, void *, uint32_t)) {
    Opd2515Ethernet *c = __atomic_load_n(&gEthController, __ATOMIC_ACQUIRE);
    if (!c || !output) return false;
    gWifiLink = false;
    __atomic_store_n(&gWifiRequest, request, __ATOMIC_RELEASE);
    __atomic_store_n(&gWifiKernelRequest, kernelRequest, __ATOMIC_RELEASE);
    __atomic_store_n(&gWifiOutput, output, __ATOMIC_RELEASE);
    if (c->fEnabled) c->updateLink(false);
    return true;
}

extern "C" void opd2515_ethernet_wifi_link(bool up) {
    gWifiLink = up;
    Opd2515Ethernet *c = __atomic_load_n(&gEthController, __ATOMIC_ACQUIRE);
    if (c && c->fEnabled) c->updateLink(up);
}

extern "C" void opd2515_ethernet_wifi_speed(uint64_t bps) {
    Opd2515Ethernet *c = __atomic_load_n(&gEthController, __ATOMIC_ACQUIRE);
    if (c) c->updateSpeed(bps);
}

extern "C" void *opd2515_ethernet_ifnet(void) {
    Opd2515Ethernet *c = __atomic_load_n(&gEthController, __ATOMIC_ACQUIRE);
    return c ? static_cast<void *>(c->bsdIfnet()) : nullptr;
}

extern "C" bool opd2515_ethernet_awdl_attach(int (*output)(void *mbuf),
                                             int (*request)(unsigned long, void *),
                                             int (*kernelRequest)(unsigned long, void *, void *, uint32_t)) {
    Opd2515Ethernet *c = __atomic_load_n(&gAwdlController, __ATOMIC_ACQUIRE);
    if (!c || !output) return false;
    gAwdlLink = false;
    __atomic_store_n(&gAwdlRequest, request, __ATOMIC_RELEASE);
    __atomic_store_n(&gAwdlKernelRequest, kernelRequest, __ATOMIC_RELEASE);
    __atomic_store_n(&gAwdlOutput, output, __ATOMIC_RELEASE);
    if (c->fEnabled) c->updateLink(false);
    return true;
}

extern "C" void opd2515_ethernet_publish_ready(void) {
    // Publish en0 & awdl0 only after both WCN7750 backends are attached so wifip2pd's
    // IOServiceAddMatchingNotification ("IOServiceMatched") never hits kIOReturnNotReady/ENXIO
    // and permanently transitions into "because there is no Wi-Fi" on cold boot.
    Opd2515Ethernet *eth = __atomic_load_n(&gEthController, __ATOMIC_ACQUIRE);
    Opd2515Ethernet *awdl = __atomic_load_n(&gAwdlController, __ATOMIC_ACQUIRE);
    if (eth && __atomic_load_n(&gWifiKernelRequest, __ATOMIC_ACQUIRE)) {
        eth->publishService();
    }
    if (awdl && __atomic_load_n(&gAwdlKernelRequest, __ATOMIC_ACQUIRE)) {
        awdl->publishService();
    }
}

extern "C" void opd2515_ethernet_awdl_link(bool up) {
    gAwdlLink = up;
    Opd2515Ethernet *c = __atomic_load_n(&gAwdlController, __ATOMIC_ACQUIRE);
    if (c && c->fEnabled) c->updateLink(up);
}

extern "C" void *opd2515_ethernet_awdl_ifnet(void) {
    Opd2515Ethernet *c = __atomic_load_n(&gAwdlController, __ATOMIC_ACQUIRE);
    return c ? static_cast<void *>(c->bsdIfnet()) : nullptr;
}

extern "C" bool opd2515_ethernet_awdl_mac(uint8_t out[6]) {
    Opd2515Ethernet *c = __atomic_load_n(&gAwdlController, __ATOMIC_ACQUIRE);
    if (!c || !out) return false;
    c->copyAddress(out);
    return true;
}

extern "C" void opd2515_ethernet_awdl_set_mac(const uint8_t mac[6]) {
    Opd2515Ethernet *c = __atomic_load_n(&gAwdlController, __ATOMIC_ACQUIRE);
    if (c && mac) c->syncAwdlAddress(mac);
}

extern "C" void opd2515_ethernet_awdl_post_event(uint32_t code, const void *payload, size_t length) {
    IOLock *lock = gAwdlEventPipeLock;
    if (!lock) return;
    clock_sec_t sec = 0;
    clock_usec_t usec = 0;
    clock_get_calendar_microtime(&sec, &usec);
    IOLockLock(lock);
    for (Opd2515WifiUserClient *c = gAwdlEventPipeClients; c; c = c->nextEventPipeClient()) {
        c->pushAwdlEventLocked(code, payload, length, static_cast<uint64_t>(sec), static_cast<uint64_t>(usec));
    }
    IOLockUnlock(lock);
}

extern "C" void opd2515_ethernet_probe(void) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("ethernet", &enabled, sizeof(enabled)) || enabled != 1) return;
    thread_t thread = nullptr;
    if (kernel_thread_start(ethernetWorker, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    } else {
        opd2515_ethernet_state = -7;
    }
}
