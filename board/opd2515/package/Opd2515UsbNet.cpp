// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): independent USB-C CDC-ECM management NIC en1
// (IOEthernetController of com.apple.iokit.IONetworkingFamily, verified against net-ether-26C5035r.json).
//
// Physically isolated from built-in Wi-Fi en0 (Opd2515Ethernet):
//   - Consumes board.toml usbnet=1 + sm8845_usbnet_* DWC3 CDC-ECM ring
//   - Plain IOEthernetController (no IO80211Controller / IFNET_SUBFAMILY_WIFI)
//   - Explicit IOBuiltin = false, fixed unit en1 (network-interface-unit-en = 1)
//   - Fixed locally administered MAC 02:4f:50:44:25:17 (distinct from Wi-Fi en0 and host-side ECM
//     02:4f:50:44:25:16) -> deterministic IPv6 Link-Local fe80::4f:50ff:fe44:2517 (zero sudo/DHCP/route impact).
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>
#include <kern/thread.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <sys/kpi_mbuf.h>
#include <sys/socket.h>
#include <net/kpi_interface.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-anon-enum-enum-conversion"
#define __PRIVATE_SPI__
#include <IOKit/network/IOEthernetController.h>
#include <IOKit/network/IOEthernetInterface.h>
#include <IOKit/network/IONetworkMedium.h>
#include <IOKit/network/IOOutputQueue.h>
#pragma clang diagnostic pop

static_assert(sizeof(IOEthernetController) == OPD2515_ETHERNET_CONTROLLER_SIZE,
              "IOEthernetController size must match 26C5035r collection");

extern kmod_info_t g_kernel_kmod_info;
extern "C" int opd2515_lpm_is_sleeping(void);
extern "C" {
void opd2515_usbnet_static_init(void) __asm__("__GLOBAL__sub_I_Opd2515UsbNet.cpp");
volatile int opd2515_usbnet_state = 0;
int      sm8845_usbnet_active(void);
int      sm8845_usbnet_tx(const void *buf, uint32_t len);
uint32_t sm8845_usbnet_rx(void *buf, uint32_t cap);
void     sm8845_usbnet_get_stats(uint32_t *active, uint32_t *alt, uint32_t *filter,
                                 uint64_t *tx_ok, uint64_t *tx_drop, uint64_t *tx_bytes,
                                 uint64_t *rx_ok, uint64_t *rx_drop, uint64_t *rx_bytes);
void     sm8845_usbcon_register_cmd(int (*fn)(const char *line));
void     sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
}

namespace {

constexpr UInt64   kUsbNetLinkSpeedBps = 480ULL * 1000 * 1000; // USB 2.0 HS CDC-ECM
constexpr uint32_t kUsbNetFrameCap     = 1536u;
// Locally administered device MAC -> EUI-64 IPv6 Link-Local fe80::4f:50ff:fe44:2517
constexpr uint8_t  kUsbNetMac[6]       = { 0x02, 0x4f, 0x50, 0x44, 0x25, 0x17 };

}  // namespace

class Opd2515UsbNet : public IOEthernetController {
    OSDeclareDefaultStructors(Opd2515UsbNet)

    IOEthernetInterface   *fInterface = nullptr;
    const IONetworkMedium *fMedium    = nullptr;
    IOLock                *fTxLock    = nullptr;
    uint8_t               *fTxBuf     = nullptr;
    uint8_t               *fRxBuf     = nullptr;
    uint8_t                fAddress[6] = {};
    volatile uint32_t      fEnabled   = 0;
    volatile uint32_t      fStopping  = 0;
    uint64_t               fTxCalls   = 0;
    uint64_t               fRxDelivered = 0;
    uint64_t               fRxErrs    = 0;
    uint16_t               fLastTxEth = 0;
    uint16_t               fLastRxEth = 0;
    uint32_t               fLastRxLen = 0;

    static void rxWorkerEntry(void *arg, wait_result_t) {
        static_cast<Opd2515UsbNet *>(arg)->rxLoop();
        thread_terminate(current_thread());
    }

    void rxLoop() {
        while (!__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
            if (!__atomic_load_n(&fEnabled, __ATOMIC_ACQUIRE) || !fInterface || !fRxBuf || !sm8845_usbnet_active()) {
                IOSleep(opd2515_lpm_is_sleeping() ? 250u : 20u);
                continue;
            }
            uint32_t batch = 0;
            while (batch < 16u) {
                uint32_t len = sm8845_usbnet_rx(fRxBuf, kUsbNetFrameCap);
                if (len < 14u) break;
                mbuf_t m = allocatePacket(len);
                if (!m) { fRxErrs++; break; }
                if (mbuf_copyback(m, 0, len, fRxBuf, MBUF_DONTWAIT) != 0) {
                    freePacket(m);
                    fRxErrs++;
                    break;
                }
                fLastRxEth = static_cast<uint16_t>((fRxBuf[12] << 8) | fRxBuf[13]);
                fLastRxLen = len;
                fInterface->inputPacket(m, len);
                fRxDelivered++;
                batch++;
            }
            IOSleep(batch > 0 ? 1u : (opd2515_lpm_is_sleeping() ? 200u : 4u));
        }
    }

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;

    UInt32 getFeatures() const override { return kIONetworkFeatureNoBSDWait; }

    IOReturn getHardwareAddress(IOEthernetAddress *out) override {
        if (!out) return kIOReturnBadArgument;
        memcpy(out->bytes, fAddress, sizeof(fAddress));
        return kIOReturnSuccess;
    }

    IOReturn enable(IONetworkInterface *) override {
        __atomic_store_n(&fEnabled, 1u, __ATOMIC_RELEASE);
        setLinkStatus(kIONetworkLinkValid | kIONetworkLinkActive, fMedium, kUsbNetLinkSpeedBps);
        return kIOReturnSuccess;
    }

    IOReturn disable(IONetworkInterface *) override {
        __atomic_store_n(&fEnabled, 0u, __ATOMIC_RELEASE);
        setLinkStatus(kIONetworkLinkValid, nullptr);
        return kIOReturnSuccess;
    }

    // Return Darwin errno_t directly (0, ENOBUFS, EINVAL), never kIOReturnOutputDropped (1 == EPERM).
    UInt32 outputPacket(mbuf_t packet, void *) override {
        if (!packet) return EINVAL;
        fTxCalls++;
        if (!__atomic_load_n(&fEnabled, __ATOMIC_ACQUIRE) || !fTxBuf || !fTxLock || !sm8845_usbnet_active()) {
            freePacket(packet);
            return ENOBUFS;
        }
        size_t total = mbuf_pkthdr_len(packet);
        if (total < 14u || total > kUsbNetFrameCap) {
            freePacket(packet);
            return EINVAL;
        }
        IOLockLock(fTxLock);
        int sent = 0;
        if (mbuf_copydata(packet, 0, total, fTxBuf) == 0) {
            fLastTxEth = static_cast<uint16_t>((fTxBuf[12] << 8) | fTxBuf[13]);
            sent = sm8845_usbnet_tx(fTxBuf, static_cast<uint32_t>(total));
        }
        IOLockUnlock(fTxLock);
        freePacket(packet);
        return sent ? 0u : static_cast<UInt32>(ENOBUFS);
    }

    void printStatus() const {
        uint32_t act = 0, alt = 0, flt = 0;
        uint64_t txOk = 0, txDrp = 0, txB = 0, rxOk = 0, rxDrp = 0, rxB = 0;
        sm8845_usbnet_get_stats(&act, &alt, &flt, &txOk, &txDrp, &txB, &rxOk, &rxDrp, &rxB);
        ifnet_t ifp = fInterface ? fInterface->getIfnet() : nullptr;
        uint32_t flags = ifp ? static_cast<uint32_t>(ifnet_flags(ifp)) : 0u;
        uint8_t ip4[4] = {};
        bool has4 = false;
        bool has6 = false;
        if (ifp) {
            ifaddr_t *addrs = nullptr;
            if (ifnet_get_address_list_family(ifp, &addrs, AF_INET) == 0 && addrs) {
                for (size_t i = 0; addrs[i] != nullptr; ++i) {
                    struct sockaddr sa;
                    memset(&sa, 0, sizeof(sa));
                    if (ifaddr_address(addrs[i], &sa, sizeof(sa)) == 0 && sa.sa_family == AF_INET) {
                        memcpy(ip4, sa.sa_data + 2, 4u);
                        has4 = true;
                        break;
                    }
                }
                ifnet_free_address_list(addrs);
            }
            addrs = nullptr;
            if (ifnet_get_address_list_family(ifp, &addrs, AF_INET6) == 0 && addrs) {
                has6 = (addrs[0] != nullptr);
                ifnet_free_address_list(addrs);
            }
        }
        sm8845_usbcon_printf(
            "[net] en1 (USB-C ECM): mac=%02x:%02x:%02x:%02x:%02x:%02x en=%u flg=0x%x ipv6=%u ip4=%u.%u.%u.%u(%u) usb(act=%u alt=%u flt=0x%x) tx=%llu(ok=%llu drp=%llu %lluB eth=0x%04x) rx=%llu(ok=%llu drp=%llu err=%llu %lluB eth=0x%04x len=%u)\r\n",
            fAddress[0], fAddress[1], fAddress[2], fAddress[3], fAddress[4], fAddress[5],
            __atomic_load_n(&fEnabled, __ATOMIC_ACQUIRE), flags, has6 ? 1u : 0u,
            ip4[0], ip4[1], ip4[2], ip4[3], has4 ? 1u : 0u,
            act, alt, flt,
            (unsigned long long)fTxCalls, (unsigned long long)txOk, (unsigned long long)txDrp,
            (unsigned long long)txB, fLastTxEth,
            (unsigned long long)fRxDelivered, (unsigned long long)rxOk, (unsigned long long)rxDrp,
            (unsigned long long)fRxErrs, (unsigned long long)rxB, fLastRxEth, fLastRxLen);
    }

    IOReturn setPromiscuousMode(bool) override { return kIOReturnSuccess; }
    IOReturn setMulticastMode(bool) override { return kIOReturnSuccess; }
    IOReturn setMulticastList(IOEthernetAddress *, UInt32) override { return kIOReturnSuccess; }
};

OSDefineMetaClassAndStructors(Opd2515UsbNet, IOEthernetController)

static Opd2515UsbNet *volatile gUsbNetController = nullptr;

static int opd2515UsbNetCmd(const char *line) {
    if (strcmp(line, "usbnet") != 0 && strncmp(line, "usbnet ", 7) != 0) return 0;
    Opd2515UsbNet *c = __atomic_load_n(&gUsbNetController, __ATOMIC_ACQUIRE);
    sm8845_usbcon_printf("\r\n");
    if (c) c->printStatus();
    else sm8845_usbcon_printf("[net] en1 (USB-C ECM) not started (state=%d)\r\n", opd2515_usbnet_state);
    return 1;
}

bool Opd2515UsbNet::start(IOService *provider) {
    memcpy(fAddress, kUsbNetMac, sizeof(fAddress));
    if (!IOEthernetController::start(provider)) return false;

    fTxLock = IOLockAlloc();
    fTxBuf = static_cast<uint8_t *>(IOMallocData(kUsbNetFrameCap));
    fRxBuf = static_cast<uint8_t *>(IOMallocData(kUsbNetFrameCap));
    if (!fTxLock || !fTxBuf || !fRxBuf) return false;

    OSDictionary *media = OSDictionary::withCapacity(1);
    IONetworkMedium *autoMed = IONetworkMedium::medium(
        static_cast<IOMediumType>(kIOMediumEthernetAuto) | static_cast<IOMediumType>(kIOMediumOptionFullDuplex),
        kUsbNetLinkSpeedBps);
    bool ok = media && autoMed && IONetworkMedium::addMedium(media, autoMed) && publishMediumDictionary(media);
    fMedium = ok ? IONetworkMedium::getMediumWithType(getMediumDictionary(), autoMed->getType()) : nullptr;
    OSSafeReleaseNULL(autoMed);
    OSSafeReleaseNULL(media);
    if (!ok || !fMedium || !setSelectedMedium(fMedium)) return false;

    setLinkStatus(kIONetworkLinkValid | kIONetworkLinkActive, fMedium, kUsbNetLinkSpeedBps);
    setProperty("IOBuiltin", false);

    // Bind explicitly to en1 so en0 remains strictly reserved for built-in Wi-Fi.
    const uint32_t unit = 1u;
    if (OSData *reserved = OSData::withBytes(&unit, sizeof(unit))) {
        setProperty("network-interface-unit-en", reserved);
        reserved->release();
    }

    if (!attachInterface(reinterpret_cast<IONetworkInterface **>(&fInterface), false)) {
        return false;
    }
    fInterface->setProperty("IOBuiltin", false);
    fInterface->setProperty("IOInterfaceName", "en1");
    fInterface->registerService();
    __atomic_store_n(&gUsbNetController, this, __ATOMIC_RELEASE);
    sm8845_usbcon_register_cmd(opd2515UsbNetCmd);

    thread_t rxTh = nullptr;
    if (kernel_thread_start(rxWorkerEntry, this, &rxTh) == KERN_SUCCESS) {
        thread_deallocate(rxTh);
    }

    IOLog("OPD2515-UsbNet: management en1 registered (MAC %02x:%02x:%02x:%02x:%02x:%02x, IOBuiltin=false)\n",
          fAddress[0], fAddress[1], fAddress[2], fAddress[3], fAddress[4], fAddress[5]);
    sm8845_usbcon_printf("[usbnet] en1 registered (MAC %02x:%02x:%02x:%02x:%02x:%02x, LL fe80::4f:50ff:fe44:2517)\r\n",
                         fAddress[0], fAddress[1], fAddress[2], fAddress[3], fAddress[4], fAddress[5]);
    return true;
}

void Opd2515UsbNet::stop(IOService *provider) {
    __atomic_store_n(&fStopping, 1u, __ATOMIC_RELEASE);
    if (fInterface) {
        detachInterface(fInterface);
        OSSafeReleaseNULL(fInterface);
    }
    IOEthernetController::stop(provider);
}

void Opd2515UsbNet::free() {
    if (fTxBuf) { IOFreeData(fTxBuf, kUsbNetFrameCap); fTxBuf = nullptr; }
    if (fRxBuf) { IOFreeData(fRxBuf, kUsbNetFrameCap); fRxBuf = nullptr; }
    if (fTxLock) { IOLockFree(fTxLock); fTxLock = nullptr; }
    IOEthernetController::free();
}

extern "C" void opd2515_usbnet_dump_status(void) {
    Opd2515UsbNet *c = __atomic_load_n(&gUsbNetController, __ATOMIC_ACQUIRE);
    if (c) c->printStatus();
    else sm8845_usbcon_printf("[net] en1 (USB-C ECM) not started (state=%d)\r\n", opd2515_usbnet_state);
}

extern "C" void opd2515_usbnet_attach_after_ionet(void) {
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("usbnet", &enabled, sizeof(enabled)) || enabled == 0) {
        opd2515_usbnet_state = 0;
        return;
    }
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        opd2515_usbnet_state = -2;
        return;
    }
    opd2515_usbnet_static_init();
    if (OSMetaClass::postModLoad(handle)) {
        opd2515_usbnet_state = -3;
        return;
    }
    Opd2515UsbNet *controller = OSTypeAlloc(Opd2515UsbNet);
    IOService *parent = IOService::getResourceService();
    bool attached = false;
    if (!controller || !controller->init(nullptr) || !parent) {
        opd2515_usbnet_state = -4;
    } else if (!(attached = controller->attach(parent))) {
        opd2515_usbnet_state = -5;
    } else if (!controller->start(parent)) {
        opd2515_usbnet_state = -6;
    } else {
        controller->registerService();
        controller->retain();
        opd2515_usbnet_state = 1;
    }
    if (opd2515_usbnet_state != 1) {
        if (attached) controller->detach(parent);
        IOLog("OPD2515-UsbNet: en1 not started (%d)\n", opd2515_usbnet_state);
        sm8845_usbcon_printf("[usbnet] en1 failed to start (%d)\r\n", opd2515_usbnet_state);
    }
    OSSafeReleaseNULL(controller);
}
