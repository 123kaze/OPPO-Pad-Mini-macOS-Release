// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): macOS IOKit "Opd2515Camera" IOService + Opd2515CameraUserClient.
//
// Exposes zero-copy RO mapping of the 16 MiB + 4 KiB camera DMA ring via clientMemoryForType(0)
// and 5 scalar-only externalMethod selectors (defined in Opd2515CameraProto.h) for the Phase 4
// CoreMediaIO Camera Extension (OPDCamera). Uses kIOUserClientDefaultLockingKey=false so
// waitFrame never blocks stop/clientClose, and refcounted releaseStream() guarantees 100%
// hardware power-down even if a userspace client crashes.

#include "Opd2515CameraProto.h"
#include "Opd2515Camera.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/OSAtomic.h>
#include <libkern/OSKextLib.h>
#include <mach/kmod.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
void opd2515_cam_svc_static_init(void) __asm__("__GLOBAL__sub_I_Opd2515CameraService.cpp");
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
}

using namespace opd2515_cam;

class Opd2515Camera : public IOService {
    OSDeclareDefaultStructors(Opd2515Camera)
public:
    bool start(IOService *provider) override;
};

OSDefineMetaClassAndStructors(Opd2515Camera, IOService)

bool Opd2515Camera::start(IOService *provider) {
    if (!IOService::start(provider)) return false;
    setName("Opd2515Camera");
    setProperty("IOUserClientClass", "Opd2515CameraUserClient");
    setProperty("Opd2515CameraABI", static_cast<unsigned long long>(kCamShmVersion), 32);
    setProperty("Opd2515CameraDevices", static_cast<unsigned long long>(kCamCount), 32);
    registerService();
    return true;
}

class Opd2515CameraUserClient : public IOUserClient {
    OSDeclareDefaultStructors(Opd2515CameraUserClient)

    SInt32   streaming_;
    uint32_t activeCam_;

    void releaseStream() {
        if (OSCompareAndSwap(1, 0, &streaming_)) {
            opd2515_camera_uc_stop(activeCam_);
        }
    }

    static IOReturn sGetCaps(OSObject *, void *, IOExternalMethodArguments *args) {
        uint64_t out[4] = {};
        if (opd2515_camera_uc_get_caps(out) != 0) return kIOReturnNotReady;
        for (uint32_t i = 0u; i < 4u; ++i) args->scalarOutput[i] = out[i];
        return kIOReturnSuccess;
    }

    static IOReturn sStart(OSObject *target, void *, IOExternalMethodArguments *args) {
        Opd2515CameraUserClient *uc = OSDynamicCast(Opd2515CameraUserClient, target);
        if (!uc) return kIOReturnBadArgument;
        const uint32_t camId = static_cast<uint32_t>(args->scalarInput[0]);
        const uint32_t mode  = static_cast<uint32_t>(args->scalarInput[1]);
        if (camId >= kCamCount) return kIOReturnBadArgument;

        // If switching cameras on an already-streaming client, stop old first
        if (OSCompareAndSwap(1, 0, &uc->streaming_)) {
            opd2515_camera_uc_stop(uc->activeCam_);
        }
        uint64_t out[4] = {};
        if (opd2515_camera_uc_start(camId, mode, out) != 0) {
            return kIOReturnIOError;
        }
        uc->activeCam_ = camId;
        (void)OSCompareAndSwap(0, 1, &uc->streaming_);
        for (uint32_t i = 0u; i < 4u; ++i) args->scalarOutput[i] = out[i];
        return kIOReturnSuccess;
    }

    static IOReturn sStop(OSObject *target, void *, IOExternalMethodArguments *) {
        Opd2515CameraUserClient *uc = OSDynamicCast(Opd2515CameraUserClient, target);
        if (uc) uc->releaseStream();
        return kIOReturnSuccess;
    }

    static IOReturn sWaitFrame(OSObject *, void *, IOExternalMethodArguments *args) {
        uint64_t out[4] = {};
        const uint64_t lastSeq   = args->scalarInput[0];
        const uint32_t timeoutMs = static_cast<uint32_t>(args->scalarInput[1]);
        const int rc = opd2515_camera_uc_wait_frame(lastSeq, timeoutMs, out);
        for (uint32_t i = 0u; i < 4u; ++i) args->scalarOutput[i] = out[i];
        if (rc == 0) return kIOReturnSuccess;
        if (rc == 1) return kIOReturnTimeout;
        return kIOReturnNotReady;
    }

    static IOReturn sGetStats(OSObject *, void *, IOExternalMethodArguments *args) {
        uint64_t out[4] = {};
        if (opd2515_camera_uc_get_stats(out) != 0) return kIOReturnNotReady;
        for (uint32_t i = 0u; i < 4u; ++i) args->scalarOutput[i] = out[i];
        return kIOReturnSuccess;
    }

public:
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free(void) override;
    IOReturn clientClose(void) override;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *dispatch, OSObject *target, void *reference) override;
};

OSDefineMetaClassAndStructors(Opd2515CameraUserClient, IOUserClient)

bool Opd2515CameraUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type) {
    streaming_ = 0;
    activeCam_ = 0u;
    if (!IOUserClient::initWithTask(owningTask, securityID, type)) return false;
    setProperty("IOUserClientDefaultLocking", kOSBooleanFalse);
    return true;
}

bool Opd2515CameraUserClient::start(IOService *provider) {
    if (OSDynamicCast(Opd2515Camera, provider) == nullptr) return false;
    return IOUserClient::start(provider);
}

void Opd2515CameraUserClient::stop(IOService *provider) {
    releaseStream();
    IOUserClient::stop(provider);
}

void Opd2515CameraUserClient::free(void) {
    releaseStream();
    IOUserClient::free();
}

IOReturn Opd2515CameraUserClient::clientClose(void) {
    releaseStream();
    if (getProvider() != nullptr) terminate();
    return kIOReturnSuccess;
}

IOReturn Opd2515CameraUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) {
    if (!memory || !options || type != 0u) return kIOReturnBadArgument;
    *memory = nullptr;
    IOBufferMemoryDescriptor *desc = reinterpret_cast<IOBufferMemoryDescriptor *>(opd2515_camera_uc_get_shm_desc());
    if (!desc) return kIOReturnNoMemory;
    desc->retain();
    *memory  = desc;
    *options = kIOMapReadOnly;
    return kIOReturnSuccess;
}

IOReturn Opd2515CameraUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                                 IOExternalMethodDispatch *, OSObject *, void *) {
    static const IOExternalMethodDispatch kMethods[5] = {
        { &Opd2515CameraUserClient::sGetCaps,   0, 0, 4, 0 },
        { &Opd2515CameraUserClient::sStart,     2, 0, 4, 0 },
        { &Opd2515CameraUserClient::sStop,      1, 0, 0, 0 },
        { &Opd2515CameraUserClient::sWaitFrame, 2, 0, 4, 0 },
        { &Opd2515CameraUserClient::sGetStats,  0, 0, 4, 0 },
    };
    if (selector >= 5u) return kIOReturnUnsupported;
    return IOUserClient::externalMethod(selector, args,
                                        const_cast<IOExternalMethodDispatch *>(&kMethods[selector]),
                                        this, nullptr);
}

namespace {
bool gCamSvcPublished = false;
}

extern "C" void opd2515_camera_publish_service(void) {
    if (gCamSvcPublished) return;
    IOService *parent = IOService::getResourceService();
    if (!parent) parent = IOService::getPlatform();
    if (!parent) {
        sm8845_usbcon_printf("[cam] service publish skipped: no parent\r\n");
        return;
    }
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        sm8845_usbcon_printf("[cam] service preModLoad failed\r\n");
        return;
    }
    opd2515_cam_svc_static_init();
    if (OSMetaClass::postModLoad(handle) != 0) {
        sm8845_usbcon_printf("[cam] service postModLoad failed\r\n");
        return;
    }
    Opd2515Camera *svc = OSTypeAlloc(Opd2515Camera);
    bool attached = false;
    if (svc && svc->init() && (attached = svc->attach(parent)) && svc->start(parent)) {
        gCamSvcPublished = true;
        sm8845_usbcon_printf("[cam] IOService 'Opd2515Camera' published (UC='Opd2515CameraUserClient')\r\n");
    } else {
        if (attached) svc->detach(parent);
        sm8845_usbcon_printf("[cam] IOService 'Opd2515Camera' publish FAILED\r\n");
    }
    OSSafeReleaseNULL(svc);
}
