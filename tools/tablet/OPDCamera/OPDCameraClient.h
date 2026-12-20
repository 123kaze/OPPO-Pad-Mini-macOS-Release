// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): Userspace IOKit client for Opd2515CameraUserClient.
#ifndef OPD2515_CAMERA_CLIENT_H
#define OPD2515_CAMERA_CLIENT_H

#include "../../../board/opd2515/package/Opd2515CameraProto.h"

#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <cstdint>
#include <cstdio>

namespace opd2515_cam_client {

using namespace opd2515_cam;

struct CamStreamInfo {
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint32_t slotBytes;
};

struct CamFrameEvent {
    uint64_t seq;
    uint32_t slotIdx;
    uint64_t timestampNs;
    uint32_t displayRotDeg;
};

class OPDCameraClient {
public:
    OPDCameraClient() = default;
    ~OPDCameraClient() { close(); }

    bool open() {
        if (conn_ != IO_OBJECT_NULL) return true;
        io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("Opd2515Camera"));
        if (svc == IO_OBJECT_NULL) {
            return false;
        }
        kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn_);
        IOObjectRelease(svc);
        if (kr != KERN_SUCCESS || conn_ == IO_OBJECT_NULL) {
            conn_ = IO_OBJECT_NULL;
            return false;
        }
        // Trigger lazy allocation in kernel before mapping RO shared ring
        uint64_t out[4] = {};
        uint32_t outCnt = 4;
        (void)IOConnectCallScalarMethod(conn_, kCamUcGetCaps, nullptr, 0, out, &outCnt);

        mach_vm_address_t addr = 0;
        mach_vm_size_t    size = 0;
        kr = IOConnectMapMemory64(conn_, 0, mach_task_self(), &addr, &size, kIOMapAnywhere);
        if (kr != KERN_SUCCESS || addr == 0 || size < kCamShmTotalBytes) {
            IOServiceClose(conn_);
            conn_ = IO_OBJECT_NULL;
            return false;
        }
        shmBase_ = reinterpret_cast<const uint8_t *>(static_cast<uintptr_t>(addr));
        shmSize_ = static_cast<size_t>(size);
        return true;
    }

    void close() {
        if (conn_ != IO_OBJECT_NULL) {
            if (shmBase_) {
                (void)IOConnectUnmapMemory64(conn_, 0, mach_task_self(),
                                             static_cast<mach_vm_address_t>(reinterpret_cast<uintptr_t>(shmBase_)));
                shmBase_ = nullptr;
                shmSize_ = 0;
            }
            IOServiceClose(conn_);
            conn_ = IO_OBJECT_NULL;
        }
    }

    bool isOpen() const { return conn_ != IO_OBJECT_NULL && shmBase_ != nullptr; }

    bool getCaps(uint64_t out[4]) {
        if (!open()) return false;
        uint32_t outCnt = 4;
        return IOConnectCallScalarMethod(conn_, kCamUcGetCaps, nullptr, 0, out, &outCnt) == KERN_SUCCESS;
    }

    bool startStream(CamId cam, CamStreamInfo *info) {
        if (!open()) return false;
        const uint64_t in[2] = { static_cast<uint64_t>(cam), 0ULL };
        uint64_t out[4] = {};
        uint32_t outCnt = 4;
        const kern_return_t kr = IOConnectCallScalarMethod(conn_, kCamUcStart, in, 2, out, &outCnt);
        if (kr != KERN_SUCCESS) return false;
        if (info) {
            info->width     = static_cast<uint32_t>(out[0]);
            info->height    = static_cast<uint32_t>(out[1]);
            info->stride    = static_cast<uint32_t>(out[2]);
            info->slotBytes = static_cast<uint32_t>(out[3]);
        }
        return true;
    }

    void stopStream(CamId cam) {
        if (conn_ == IO_OBJECT_NULL) return;
        const uint64_t in[1] = { static_cast<uint64_t>(cam) };
        (void)IOConnectCallScalarMethod(conn_, kCamUcStop, in, 1, nullptr, nullptr);
    }

    // Returns: 0 = new frame ready, 1 = timeout, < 0 = error/stopped
    int waitFrame(uint64_t lastSeq, uint32_t timeoutMs, CamFrameEvent *ev) {
        if (!isOpen()) return -1;
        const uint64_t in[2] = { lastSeq, timeoutMs };
        uint64_t out[4] = {};
        uint32_t outCnt = 4;
        const kern_return_t kr = IOConnectCallScalarMethod(conn_, kCamUcWaitFrame, in, 2, out, &outCnt);
        if (kr == kIOReturnTimeout) return 1;
        if (kr != KERN_SUCCESS) return -2;
        if (ev) {
            ev->seq           = out[0];
            ev->slotIdx       = static_cast<uint32_t>(out[1]);
            ev->timestampNs   = out[2];
            ev->displayRotDeg = static_cast<uint32_t>(out[3]);
        }
        return 0;
    }

    bool getStats(uint64_t out[4]) {
        if (!isOpen()) return false;
        uint32_t outCnt = 4;
        return IOConnectCallScalarMethod(conn_, kCamUcGetStats, nullptr, 0, out, &outCnt) == KERN_SUCCESS;
    }

    const Opd2515CamShmHeader *header() const {
        return shmBase_ ? reinterpret_cast<const Opd2515CamShmHeader *>(shmBase_) : nullptr;
    }

    const uint8_t *slotData(uint32_t slotIdx) const {
        if (!shmBase_ || slotIdx >= kCamRingSlots) return nullptr;
        return shmBase_ + kCamShmHeaderBytes + static_cast<size_t>(slotIdx) * kCamSlotBytes;
    }

private:
    io_connect_t   conn_    = IO_OBJECT_NULL;
    const uint8_t *shmBase_ = nullptr;
    size_t         shmSize_ = 0;
};

} // namespace opd2515_cam_client

#endif // OPD2515_CAMERA_CLIENT_H
