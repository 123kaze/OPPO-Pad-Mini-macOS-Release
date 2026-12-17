// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): macOS IOKit "bluetooth" Service Publisher.
//
// Publishes the "bluetooth" IOService + /arm-io/bluetooth DT node + /chosen/mac-address-bluetooth0
// with transport-encoding = 3 (H4BC, avoids macOS 27.3 bluetoothd NULL pre-stop in plain H4)
// and transport-speed = 3200000 so bluetoothd opens /dev/cu.BLTH natively.
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>

extern "C" {
void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
void opd2515_bt_publish_service(const uint8_t mac[6], uint32_t speed);
}

namespace {

IOService *gBtService = nullptr;

void putBytes(OSDictionary *d, const char *key, const void *bytes, unsigned int len) {
    if (OSData *data = OSData::withBytes(bytes, len)) {
        d->setObject(key, data);
        data->release();
    }
}

} // namespace

extern "C" void opd2515_bt_publish_service(const uint8_t mac[6], uint32_t speed) {
    if (gBtService || !mac) return;

    IORegistryEntry *parent = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
    IORegistryEntry *existing = IORegistryEntry::fromPath("/arm-io/bluetooth", gIODTPlane);
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    IOService *platform = IOService::getPlatform();
    OSDictionary *props = OSDictionary::withCapacity(8);
    IOService *svc = OSTypeAlloc(IOService);

    const char *where = "/arm-io";
    if (!parent) {
        parent = IORegistryEntry::fromPath("/", gIODTPlane);
        where = "/";
    }
    if (!platform || !props || !svc) {
        sm8845_usbcon_printf("[bt] publish_service: missing platform/alloc\r\n");
        goto out;
    }

    {
        uint32_t encoding = 3u; // H4BC: plain H4 over /dev/cu.BLTH + valid pre-stop hook in macOS 27.3 bluetoothd
        putBytes(props, "name", "bluetooth", sizeof("bluetooth"));
        putBytes(props, "device_type", "bluetooth", sizeof("bluetooth"));
        putBytes(props, "compatible", "qcom,wcn7750-bt", sizeof("qcom,wcn7750-bt"));
        putBytes(props, "transport-encoding", &encoding, sizeof(encoding));
        putBytes(props, "transport-speed", &speed, sizeof(speed));
        putBytes(props, "local-mac-address", mac, 6u);

        if (!svc->init(props)) {
            sm8845_usbcon_printf("[bt] publish_service: IOService::init failed\r\n");
            goto out;
        }
        svc->setName("bluetooth");
        if (existing) {
            existing->setProperty("transport-encoding", &encoding, sizeof(encoding));
            existing->setProperty("transport-speed", &speed, sizeof(speed));
            existing->setProperty("local-mac-address", const_cast<uint8_t *>(mac), 6u);
            where = "/arm-io/bluetooth(updated)";
        } else if (parent) {
            svc->attachToParent(parent, gIODTPlane);
        }
        if (chosen) {
            chosen->setProperty("mac-address-bluetooth0", const_cast<uint8_t *>(mac), 6u);
        }
        if (!svc->attach(platform)) {
            sm8845_usbcon_printf("[bt] publish_service: attach(platform) failed\r\n");
            goto out;
        }
        if (!svc->start(platform)) {
            svc->detach(platform);
            sm8845_usbcon_printf("[bt] publish_service: start(platform) failed\r\n");
            goto out;
        }
        svc->registerService();
        gBtService = svc;
        svc = nullptr;
        sm8845_usbcon_printf("[bt] IOKit 'bluetooth' published (%s, enc=3 H4BC, speed=%u, mac=%02x:%02x:%02x:%02x:%02x:%02x)\r\n",
                             where, speed, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    }

out:
    OSSafeReleaseNULL(svc);
    OSSafeReleaseNULL(props);
    OSSafeReleaseNULL(parent);
    OSSafeReleaseNULL(existing);
    OSSafeReleaseNULL(chosen);
}
