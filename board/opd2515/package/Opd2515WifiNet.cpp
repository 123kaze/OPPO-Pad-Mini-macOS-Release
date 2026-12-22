// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): macOS 27.3 (26C5035r) Apple80211 & BSD en0 network bridge
// for the native WCN7750 SNOC Wi-Fi driver (Opd2515Wifi.cpp + Opd2515Ethernet.cpp).
//
// Uses Opd2515WifiScan.h (shared with tests/wifi_host_test.cpp) for all Apple80211
// wire ABI layouts, capability bitmap, and scan result timestamp/IE framing.
#include "Opd2515Wifi.h"
#include "Opd2515WifiAwdlBridge.h"
#include "Opd2515WifiDiagProto.h"
#include "Opd2515WifiScan.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <sys/errno.h>
#include <sys/kern_event.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <sys/systm.h>
#include <sys/kpi_mbuf.h>
#include <net/if.h>
#include <net/if_media.h>
#include <net/kpi_interface.h>
extern "C" {
#include <net/bpf.h>
}
#include <string.h>
#include <stdint.h>

extern "C" int opd2515_kev_post(struct kev_msg *) __asm__("_kev_post_msg");
extern "C" void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);

namespace {

using namespace opd2515_a80211;

constexpr uint32_t kScanTypeCached = 3u;

struct WifiNetState {
    IOLock *ioctlLock = nullptr;
    IOLock *txLock = nullptr;
    ifnet_t ifp = nullptr;
    bool attached = false;
    bool power = true;
    bool linkSuppressed = false;
    bool keyed = false;
    bool assocModern = true;
    volatile bool announceDriver = false;
    volatile bool manualJoinActive = false;
    volatile bool joinPending = false;
    uint32_t expectedJoinGen = 0u;
    volatile uint32_t scanning = 0u;
    uint64_t scanStartMs = 0u;
    int32_t assocResult = kAssocPending;
    uint32_t scanCursor = 0u;
    uint32_t connectionId = 0u;
    uint32_t lastCleanedConnId = 0u;
    uint32_t powerSaveMode = 0u;
    uint64_t linkUpMs = 0u;
    uint32_t loggedGetBits[20] = {}; // tracks first-seen Apple80211 GET types 0..639
    uint32_t loggedSetBits[20] = {}; // tracks first-seen Apple80211 SET types 0..639
    uint32_t ioctlErrLogCnt = 0u;

    // RX batch queue (owned by Wi-Fi worker thread)
    mbuf_t rxHead = nullptr;
    mbuf_t rxTail = nullptr;
    uint32_t rxPendingPkts = 0u;
    uint32_t rxPendingBytes = 0u;
    uint32_t rxDelivered = 0u;
    uint32_t rxErrors = 0u;
    uint32_t txDelivered = 0u;
    uint32_t txErrors = 0u;
    uint32_t arpLogCnt = 0u;
    uint32_t dhcpLogCnt = 0u;
    uint32_t icmpLogCnt = 0u;
    uint32_t ioctlScanLogCnt = 0u;
    uint8_t  dhcpIp[4] = {};
    uint8_t  dhcpSrv[4] = {};

    thread_call_t cachedScanCall = nullptr;

    // Lock-protected BSS scratch buffers (keep every stack frame <= 512 B!)
    uint8_t               txBuf[2048] = {};
    Opd2515WifiBss        bssTmp = {};
    AssocEvent27          assocEvTmp = {};
    DriverAvailableEvent  availEvTmp = {};
    ScanMultipleParsed    scanMultTmp = {};
    uint32_t              scanFreqsTmp[kScanMaxFreqs] = {};
    uint32_t              chanMhzTmp[400] = {};
};

WifiNetState gNet;

uint64_t nowNs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_continuous_time(), &ns);
    return ns;
}

uint64_t nowMs() { return nowNs() / 1000000ULL; }

void ensureLocks() {
    if (!gNet.ioctlLock) gNet.ioctlLock = IOLockAlloc();
    if (!gNet.txLock) gNet.txLock = IOLockAlloc();
}

void postEvent(uint32_t code, const void *payload, size_t length) {
    char name[16] = "en0";
    struct kev_msg msg;
    memset(&msg, 0, sizeof(msg));
    msg.vendor_code = KEV_VENDOR_APPLE;
    msg.kev_class = 6; // KEV_IEEE80211_CLASS
    msg.kev_subclass = 1;
    msg.event_code = code;
    msg.dv[0].data_length = sizeof(name);
    msg.dv[0].data_ptr = name;
    msg.dv[1].data_length = static_cast<uint32_t>(length);
    msg.dv[1].data_ptr = const_cast<void *>(payload);
    int rc = opd2515_kev_post(&msg);
    if (rc != 0 || code == kEvDriverAvailable || code == kEvAssocDone || code == kEvPowerChanged) {
        sm8845_usbcon_printf("[wifi-net] kev_post code=%u len=%u -> %d\r\n",
                             code, static_cast<uint32_t>(length), rc);
    }
}

void postDriverAvailable(bool avail) {
    memset(&gNet.availEvTmp, 0, sizeof(gNet.availEvTmp));
    // macOS 27.3 DRIVER_AVAILABLE (event 55, 248B): offset +0 must stay 0; only +8 carries available flag.
    gNet.availEvTmp.available = avail ? 1u : 0u;
    postEvent(kEvDriverAvailable, &gNet.availEvTmp, sizeof(gNet.availEvTmp));
}

void postLink(bool up) {
    gNet.linkUpMs = up ? nowMs() : 0ULL;
    opd2515_ethernet_wifi_link(up);
}

void postLinkDown(bool involuntary, int reason) {
    postLink(false);
    LinkEvent ev = {};
    ev.down = 1u;
    ev.involuntary = involuntary ? 1u : 0u;
    ev.reason = static_cast<uint32_t>(reason);
    postEvent(kEvLinkChanged, &ev, sizeof(ev));
    postEvent(kEvSsidChanged, nullptr, 0u);
    postEvent(kEvBssidChanged, nullptr, 0u);
    sm8845_usbcon_printf("[wifi-net] link DOWN posted to en0 + airportd (invol=%u reason=%d)\r\n",
                         involuntary ? 1u : 0u, reason);
}

void postAssocResult() {
    if (gNet.assocModern) {
        Opd2515WifiStatus st;
        opd2515_wifi_get_status(&st);
        memset(&gNet.assocEvTmp, 0, sizeof(gNet.assocEvTmp));
        gNet.assocEvTmp.result = static_cast<uint32_t>(gNet.assocResult);
        gNet.assocEvTmp.has_result = 1u;
        memcpy(gNet.assocEvTmp.attempts[0], st.bssid, 6u);
        memcpy(gNet.assocEvTmp.join_addr, st.bssid, 6u);
        postEvent(kEvAssocDone, &gNet.assocEvTmp, sizeof(gNet.assocEvTmp));
    } else {
        postEvent(kEvAssocDone, nullptr, 0u);
    }
}

void noteArpDhcp(const uint8_t *e, uint32_t n, bool out) {
    if (n < 34u) return;
    uint16_t ethType = static_cast<uint16_t>((e[12] << 8) | e[13]);
    if (ethType == 0x0806u && n >= 42u && gNet.arpLogCnt < 16u) {
        gNet.arpLogCnt++;
        sm8845_usbcon_printf("[wifi-net] arp %s op=%u %u.%u.%u.%u -> %u.%u.%u.%u\r\n",
                             out ? "out" : "in", e[21],
                             e[28], e[29], e[30], e[31], e[38], e[39], e[40], e[41]);
    } else if (ethType == 0x0800u && e[23] == 17u) {
        uint32_t ihl = static_cast<uint32_t>(e[14] & 0x0fu) * 4u;
        if (14u + ihl + 8u <= n) {
            const uint8_t *udp = e + 14u + ihl;
            uint16_t sp = static_cast<uint16_t>((udp[0] << 8) | udp[1]);
            uint16_t dp = static_cast<uint16_t>((udp[2] << 8) | udp[3]);
            if ((sp == 67u || sp == 68u) && (dp == 67u || dp == 68u)) {
                const uint8_t *bootp = udp + 8u;
                uint32_t blen = n - (14u + ihl + 8u);
                uint8_t msgType = 0u;
                if (blen > 240u && bootp[236] == 99u && bootp[237] == 130u && bootp[238] == 83u && bootp[239] == 99u) {
                    for (uint32_t o = 240u; o + 2u <= blen; ) {
                        uint8_t opt = bootp[o];
                        if (opt == 255u) break;
                        if (opt == 0u) { o++; continue; }
                        uint8_t ol = bootp[o + 1u];
                        if (o + 2u + ol > blen) break;
                        if (opt == 53u && ol >= 1u) msgType = bootp[o + 2u];
                        o += 2u + ol;
                    }
                }
                if (!out && blen >= 24u && (msgType == 2u || msgType == 5u)) {
                    memcpy(gNet.dhcpIp,  bootp + 16u, 4u); // yiaddr
                    memcpy(gNet.dhcpSrv, bootp + 20u, 4u); // siaddr
                }
                if (gNet.dhcpLogCnt < 20u) {
                    gNet.dhcpLogCnt++;
                    if (blen >= 24u) {
                        sm8845_usbcon_printf("[wifi-net] dhcp %s type=%u len=%u sp=%u dp=%u yiaddr=%u.%u.%u.%u\r\n",
                                             out ? "out" : "in", msgType, n, sp, dp,
                                             bootp[16], bootp[17], bootp[18], bootp[19]);
                    } else {
                        sm8845_usbcon_printf("[wifi-net] dhcp %s len=%u sp=%u dp=%u\r\n",
                                             out ? "out" : "in", n, sp, dp);
                    }
                }
            }
        }
    } else if (ethType == 0x0800u && e[23] == 1u && gNet.icmpLogCnt < 12u) {
        uint32_t ihl = static_cast<uint32_t>(e[14] & 0x0fu) * 4u;
        if (14u + ihl + 4u <= n) {
            gNet.icmpLogCnt++;
            const uint8_t *icmp = e + 14u + ihl;
            sm8845_usbcon_printf("[wifi-net] icmp %s type=%u code=%u %u.%u.%u.%u -> %u.%u.%u.%u\r\n",
                                 out ? "out" : "in", icmp[0], icmp[1],
                                 e[26], e[27], e[28], e[29], e[30], e[31], e[32], e[33]);
        }
    }
}

// ---- Callbacks from Opd2515Wifi.cpp ----
void onScanDone(bool cacheUpdated) {
    ensureLocks();
    IOLockLock(gNet.ioctlLock);
    __atomic_store_n(&gNet.scanning, 0u, __ATOMIC_RELEASE);
    gNet.scanStartMs = 0u;
    gNet.scanCursor = 0u;
    const bool publish = cacheUpdated && gNet.power;
    IOLockUnlock(gNet.ioctlLock);
    postEvent(kEvScanDone, nullptr, 0u);
    // Notify cache observers after releasing the lock. No auto-join payload.
    if (publish) postEvent(kEvScanCacheUpdated, nullptr, 0u);
}

void cachedScanDoneCb(thread_call_param_t, thread_call_param_t) { onScanDone(false); }

void onConnectDone(int result) {
    ensureLocks();
    IOLockLock(gNet.ioctlLock);
    const bool manual = __atomic_exchange_n(&gNet.manualJoinActive, false, __ATOMIC_ACQ_REL);
    const uint32_t doneGen = opd2515_wifi_get_done_join_gen();
    if (!manual && gNet.expectedJoinGen != 0u && doneGen != 0u && doneGen != gNet.expectedJoinGen) {
        sm8845_usbcon_printf("[wifi-net] onConnectDone res=%d ignoring stale gen=%u (want=%u)\r\n",
                             result, doneGen, gNet.expectedJoinGen);
        IOLockUnlock(gNet.ioctlLock);
        return;
    }
    if (!manual && result != OPD_WIFI_RES_OK && opd2515_wifi_has_pending_connect()) {
        sm8845_usbcon_printf("[wifi-net] onConnectDone res=%d deferred (newer join queued)\r\n", result);
        IOLockUnlock(gNet.ioctlLock);
        return;
    }
    if (manual && result == OPD_WIFI_RES_OK && !opd2515_wifi_teardown_pending()) {
        // Manual serial `s6 wifi join` explicitly clears boot-time suppression/power-off for testing
        gNet.linkSuppressed = false;
        if (!gNet.power) {
            gNet.power = true;
            postEvent(kEvPowerChanged, nullptr, 0u);
        }
    }
    if (!gNet.power || gNet.linkSuppressed) {
        sm8845_usbcon_printf("[wifi-net] onConnectDone res=%d suppressed (pwr=%u sup=%u)\r\n",
                             result, gNet.power ? 1u : 0u, gNet.linkSuppressed ? 1u : 0u);
        IOLockUnlock(gNet.ioctlLock);
        return;
    }
    gNet.assocResult = (result == OPD_WIFI_RES_OK) ? kAssocOk
                     : (result == OPD_WIFI_RES_BAD_KEY) ? kAssocBadKey
                     : (result == OPD_WIFI_RES_TIMEOUT) ? kAssocTimeout
                     : kAssocFailed;
    const bool pending = __atomic_exchange_n(&gNet.joinPending, false, __ATOMIC_ACQ_REL);
    if (result == OPD_WIFI_RES_OK) {
        if (++gNet.connectionId == 0u) gNet.connectionId = 1u;
        opd2515_ethernet_wifi_speed(1000ULL * 1000 * 1000);
    }
    postLink(result == OPD_WIFI_RES_OK);
    if (pending) postAssocResult();
    if (result == OPD_WIFI_RES_OK) {
        postEvent(kEvSsidChanged, nullptr, 0u);
        postEvent(kEvBssidChanged, nullptr, 0u);
        Opd2515WifiStatus st;
        opd2515_wifi_get_status(&st);
        LinkEvent ev = {};
        ev.rssi = st.rssiDbm;
        ev.noise = static_cast<uint16_t>(-95);
        ev.snr = static_cast<uint16_t>(st.rssiDbm > -95 ? st.rssiDbm + 95 : 0);
        postEvent(kEvLinkChanged, &ev, sizeof(ev));
        sm8845_usbcon_printf("[wifi-net] link UP posted to en0 + airportd (connId=%u ssid='%.*s' freq=%u)\r\n",
                             gNet.connectionId, st.ssidLen, reinterpret_cast<const char *>(st.ssid), st.freqMhz);
    }
    IOLockUnlock(gNet.ioctlLock);
}

void onLinkLost(int reason) {
    opd2515_wifi_forget_scan_coverage();
    ensureLocks();
    IOLockLock(gNet.ioctlLock);
    const bool pending = __atomic_exchange_n(&gNet.joinPending, false, __ATOMIC_ACQ_REL);
    gNet.linkSuppressed = true;
    gNet.assocResult = kAssocFailed;
    postLinkDown(true, reason);
    if (pending) postAssocResult();
    IOLockUnlock(gNet.ioctlLock);
}

void onFlushRx() {
    if (!gNet.ifp) gNet.ifp = static_cast<ifnet_t>(opd2515_ethernet_ifnet());
    if (!gNet.ifp || !gNet.rxHead) return;
    mbuf_t pkts = gNet.rxHead;
    uint32_t cnt = gNet.rxPendingPkts;
    uint32_t bytes = gNet.rxPendingBytes;
    gNet.rxHead = gNet.rxTail = nullptr;
    gNet.rxPendingPkts = gNet.rxPendingBytes = 0u;
    errno_t err = ifnet_input(gNet.ifp, pkts, nullptr);
    if (err) {
        gNet.rxErrors += cnt;
    } else {
        ifnet_stat_increment_in(gNet.ifp, cnt, bytes, 0u);
        gNet.rxDelivered += cnt;
    }
}

void onRxEth(const uint8_t *frame, uint32_t len) {
    if (!gNet.ifp) gNet.ifp = static_cast<ifnet_t>(opd2515_ethernet_ifnet());
    if (!gNet.ifp || !frame || len < 14u || len > 2048u) return;

    constexpr size_t kAlign = 2u;
    mbuf_t m = nullptr;
    if (mbuf_allocpacket(MBUF_DONTWAIT, len + kAlign, nullptr, &m) != 0 || !m) {
        gNet.rxErrors++;
        return;
    }
    size_t done = 0u;
    bool first = true;
    for (mbuf_t n = m; n; n = mbuf_next(n)) {
        size_t room = mbuf_maxlen(n) - mbuf_leadingspace(n);
        if (first) {
            if (room < kAlign + 14u) break;
            mbuf_setdata(n, static_cast<uint8_t *>(mbuf_datastart(n)) + mbuf_leadingspace(n) + kAlign, 0);
            room -= kAlign;
        }
        size_t take = (len - done) < room ? (len - done) : room;
        memcpy(mbuf_data(n), frame + done, take);
        mbuf_setlen(n, take);
        done += take;
        first = false;
    }
    if (done != len) {
        mbuf_freem(m);
        gNet.rxErrors++;
        return;
    }
    noteArpDhcp(frame, len, false);
    mbuf_pkthdr_setlen(m, len);
    mbuf_pkthdr_setrcvif(m, gNet.ifp);
    // Critical for macOS IPConfiguration ARP/DHCP detection: tap /dev/bpf BEFORE stripping 14B Ethernet header!
    bpf_tap_in(gNet.ifp, DLT_EN10MB, m, nullptr, 0);
    mbuf_pkthdr_setheader(m, mbuf_data(m));
    mbuf_adj(m, 14);
    mbuf_setnextpkt(m, nullptr);

    if (gNet.rxTail) mbuf_setnextpkt(gNet.rxTail, m);
    else gNet.rxHead = m;
    gNet.rxTail = m;
    gNet.rxPendingPkts++;
    gNet.rxPendingBytes += len;
    if (gNet.rxPendingPkts >= 64u) onFlushRx();
}

// ---- BSD en0 TX entry (called from Opd2515Ethernet::outputPacket) ----
int wifiNetOutput(void *mbufPtr) {
    mbuf_t m = static_cast<mbuf_t>(mbufPtr);
    if (!m) return EINVAL;
    if (!gNet.ifp) gNet.ifp = static_cast<ifnet_t>(opd2515_ethernet_ifnet());
    size_t len = mbuf_pkthdr_len(m);
    if (len < 14u || len > sizeof(gNet.txBuf)) {
        mbuf_freem(m);
        if (gNet.ifp) ifnet_stat_increment_out(gNet.ifp, 0u, 0u, 1u);
        return EINVAL;
    }
    ensureLocks();
    IOLockLock(gNet.txLock);
    int rc = EINVAL;
    if (mbuf_copydata(m, 0, len, gNet.txBuf) == 0) {
        noteArpDhcp(gNet.txBuf, static_cast<uint32_t>(len), true);
        rc = opd2515_wifi_tx_eth(gNet.txBuf, static_cast<uint32_t>(len));
    }
    IOLockUnlock(gNet.txLock);
    mbuf_freem(m);
    if (rc == 0) {
        gNet.txDelivered++;
        if (gNet.ifp) ifnet_stat_increment_out(gNet.ifp, 1u, static_cast<uint32_t>(len), 0u);
    } else {
        gNet.txErrors++;
        if (gNet.ifp) ifnet_stat_increment_out(gNet.ifp, 0u, 0u, 1u);
    }
    return rc;
}

// ---- Apple80211 helpers ----
int copyOutReq(const Apple80211Req &rq, const void *src, size_t size) {
    if (rq.req_len == 0u || !rq.req_data) return EINVAL;
    size_t n = rq.req_len < size ? rq.req_len : size;
    if (rq.req_kernel) { memcpy(reinterpret_cast<void *>(rq.req_data), src, n); return 0; }
    return copyout(src, static_cast<user_addr_t>(rq.req_data), n);
}

int answerValue(Apple80211Req &rq, uint32_t value) {
    if (rq.req_len == 0u || !rq.req_data) { rq.req_val = static_cast<int32_t>(value); return 0; }
    const uint32_t w[2] = { 1u, value };
    return copyOutReq(rq, w, sizeof(w));
}

int answerBytes(Apple80211Req &rq, const void *src, uint32_t size) {
    if (!rq.req_data) return EINVAL;
    uint32_t n = rq.req_len < size ? rq.req_len : size;
    rq.req_len = size;
    if (rq.req_kernel) { memcpy(reinterpret_cast<void *>(rq.req_data), src, n); return 0; }
    return copyout(src, static_cast<user_addr_t>(rq.req_data), n);
}

int copyInReq(const Apple80211Req &rq, void *dst, size_t size) {
    if (!rq.req_data) return EINVAL;
    memset(dst, 0, size);
    size_t n = rq.req_len < size ? rq.req_len : size;
    if (rq.req_kernel) { memcpy(dst, reinterpret_cast<const void *>(rq.req_data), n); return 0; }
    return copyin(static_cast<user_addr_t>(rq.req_data), dst, n);
}

void visibleStatus(Opd2515WifiStatus &st) {
    opd2515_wifi_get_status(&st);
    if (gNet.power && gNet.linkSuppressed && st.state < OPD_STA_AUTH && !opd2515_wifi_teardown_pending()) {
        gNet.linkSuppressed = false;
    }
    if (!gNet.power || gNet.linkSuppressed || opd2515_wifi_teardown_pending()) {
        st.state = OPD_STA_IDLE;
        st.ssidLen = 0u;
        memset(st.ssid, 0, sizeof(st.ssid));
        memset(st.bssid, 0, sizeof(st.bssid));
        st.freqMhz = 0u;
        st.rssiDbm = 0;
    }
}

uint32_t mapAppleState(uint32_t s) {
    switch (s) {
    case OPD_STA_SCANNING: return 1u;
    case OPD_STA_AUTH:     return 2u;
    case OPD_STA_ASSOC:
    case OPD_STA_KEYS:     return 3u;
    case OPD_STA_UP:       return 4u;
    default:               return 0u;
    }
}

uint32_t computeBssAgeMs(const Opd2515WifiBss &b, const Opd2515WifiStatus &st, uint64_t nowMsVal) {
    if (st.state == OPD_STA_UP && memcmp(b.bssid, st.bssid, 6u) == 0) return 0u;
    return (nowMsVal > b.lastSeenMs) ? static_cast<uint32_t>(nowMsVal - b.lastSeenMs) : 0u;
}

void fillScanResult(ScanResult &r, const Opd2515WifiBss &b, const Opd2515WifiStatus &st, uint32_t reqBytes) {
    memset(&r, 0, sizeof(r));
    r.version = 1u;
    fillChannel(r.ch, b.freqMhz ? b.freqMhz : 2412u);
    r.noise_known = 1u;
    r.noise = -95;
    r.rssi = b.rssiDbm;
    r.snr = static_cast<int16_t>(b.rssiDbm > -95 ? b.rssiDbm + 95 : 0);
    r.beacon_interval = b.beaconInt ? b.beaconInt : 100u;
    r.capability = b.caps;
    memcpy(r.bssid, b.bssid, 6u);
    r.ssid_length = b.ssidLen;
    memcpy(r.ssid, b.ssid, 32u);
    uint64_t now = nowNs();
    uint32_t ageMs = computeBssAgeMs(b, st, now / 1000000ULL);
    if (ageMs > 60000u) ageMs = 60000u;
    stampScanResult(r, b.ie, b.ieLen, ageMs, now, reqBytes);
}

uint32_t collectSupportedMhz(uint32_t outMhz[400]) {
    static const uint16_t kBaseFreqs[] = {
        2412, 2417, 2422, 2427, 2432, 2437, 2442, 2447, 2452, 2457, 2462, 2467, 2472,
        5180, 5200, 5220, 5240,
        5260, 5280, 5300, 5320,
        5500, 5520, 5540, 5560, 5580, 5600, 5620, 5640, 5660, 5680, 5700, 5720,
        5745, 5765, 5785, 5805, 5825
    };
    uint32_t n = 0u;
    for (uint16_t f : kBaseFreqs) outMhz[n++] = f;
    int cnt = opd2515_wifi_bss_count();
    for (int i = 0; i < cnt && n < 400u; ++i) {
        if (!opd2515_wifi_bss_get(i, &gNet.bssTmp) || !gNet.bssTmp.freqMhz) continue;
        uint32_t f = gNet.bssTmp.freqMhz;
        bool seen = false;
        for (uint32_t k = 0; k < n; ++k) {
            if (outMhz[k] == f) { seen = true; break; }
        }
        if (!seen) outMhz[n++] = f;
    }
    return n;
}

void detectCountry(char cc[3]) {
    cc[0] = 'X'; cc[1] = 'X'; cc[2] = '\0';
    int16_t best = -127;
    int cnt = opd2515_wifi_bss_count();
    for (int i = 0; i < cnt; ++i) {
        if (!opd2515_wifi_bss_get(i, &gNet.bssTmp) || gNet.bssTmp.rssiDbm <= best) continue;
        const uint8_t *ie = gNet.bssTmp.ie;
        uint32_t ieLen = gNet.bssTmp.ieLen;
        for (uint32_t o = 0; o + 2u <= ieLen && o + 2u + ie[o + 1u] <= ieLen; o += 2u + ie[o + 1u]) {
            if (ie[o] == 7u && ie[o + 1u] >= 2u &&
                ie[o + 2u] >= 'A' && ie[o + 2u] <= 'Z' &&
                ie[o + 3u] >= 'A' && ie[o + 3u] <= 'Z') {
                cc[0] = static_cast<char>(ie[o + 2u]);
                cc[1] = static_cast<char>(ie[o + 3u]);
                best = gNet.bssTmp.rssiDbm;
                break;
            }
        }
    }
    if (cc[0] == 'X' && cc[1] == 'X') {
        char regCc[3] = {};
        if (opd2515_wifi_get_country(regCc)) {
            cc[0] = regCc[0];
            cc[1] = regCc[1];
        }
    }
}

void disconnectUser() {
    opd2515_wifi_forget_scan_coverage();
    const bool pending = __atomic_exchange_n(&gNet.joinPending, false, __ATOMIC_ACQ_REL);
    gNet.expectedJoinGen = 0u;
    __atomic_store_n(&gNet.scanning, 0u, __ATOMIC_RELEASE);
    gNet.scanStartMs = 0u;
    gNet.linkSuppressed = true;
    gNet.assocResult = kAssocFailed;
    opd2515_wifi_req_disconnect();
    postLinkDown(false, 0);
    if (pending) postAssocResult();
}

int handleApple80211(bool isSet, Apple80211Req &rq) {
    ensureLocks();
    IOLockLock(gNet.ioctlLock);

    union Out {
        uint8_t        raw[0x1500];
        ChannelsList   chans;
        ChannelsInfo   chanInfo;
        ScanResult     res;
        AssocReq27     assoc27;
        AssocReqLegacy assocLeg;
    };
    Out *outp = static_cast<Out *>(IOMallocData(sizeof(Out)));
    if (!outp) {
        IOLockUnlock(gNet.ioctlLock);
        return ENOMEM;
    }
    memset(outp, 0, sizeof(Out));

    // Announce DRIVER_AVAILABLE (event 55, available=1) on first request after each UserClient open
    if (__atomic_exchange_n(&gNet.announceDriver, false, __ATOMIC_ACQ_REL)) {
        postDriverAvailable(true);
    }

    Opd2515WifiStatus st;
    visibleStatus(st);
    const int32_t type = rq.req_type;
    const uint32_t inLen = rq.req_len;
    uint32_t *w = reinterpret_cast<uint32_t *>(outp->raw);
    int rc = EOPNOTSUPP;

    if (isSet) {
        switch (type) {
        case kPower: {
            uint32_t in[6] = {};
            if (copyInReq(rq, in, sizeof(in))) {
                sm8845_usbcon_printf("[wifi-net] airportd SET power copyIn FAIL (len=%u)\r\n", rq.req_len);
                rc = EFAULT;
                break;
            }
            bool next = in[2] != 0u;
            sm8845_usbcon_printf("[wifi-net] airportd SET power=%u (was %u, in=[%u,%u,%u])\r\n",
                                 next ? 1u : 0u, gNet.power ? 1u : 0u, in[0], in[1], in[2]);
            gNet.power = next;
            if (!next) disconnectUser();
            else gNet.linkSuppressed = false;
            opd2515_wifi_awdl_radio_power(next ? 1 : 0);
            postEvent(kEvPowerChanged, nullptr, 0u);
            rc = 0;
            break;
        }
        case kScanReq:
        case kScanReqMultiple: {
            if (!gNet.power) {
                sm8845_usbcon_printf("[wifi-net] airportd SET scan type=%d REJECTED power=0 (ENETDOWN)\r\n", type);
                rc = ENETDOWN;
                break;
            }
            uint32_t scanType = 0u, ssidLen = 0u, nFreqs = 0u, nNamed = 0u;
            bool scanWildcard = true;
            const uint8_t *ssid = nullptr;
            if (type == kScanReq) {
                uint32_t want = rq.req_len < sizeof(outp->raw) ? rq.req_len : static_cast<uint32_t>(sizeof(outp->raw));
                if (want < 0x48u) want = 0x48u;
                if (copyInReq(rq, outp->raw, want)) {
                    sm8845_usbcon_printf("[wifi-net] airportd SET scan type=%d copyIn FAIL (len=%u)\r\n", type, rq.req_len);
                    rc = EFAULT;
                    break;
                }
                memcpy(&ssidLen, outp->raw + 16u, 4u);
                ssid = outp->raw + 20u;
                memcpy(&scanType, outp->raw + 0x34u, 4u);
                if (ssidLen > 32u) ssidLen = 0u;
                nNamed = ssidLen ? 1u : 0u;
                scanWildcard = (ssidLen == 0u);
                nFreqs = parseScanFrequencies(outp->raw, want, kScanOneChanCountOff, kScanOneChansOff, gNet.scanFreqsTmp);
            } else {
                uint32_t want = rq.req_len < sizeof(outp->raw) ? rq.req_len : static_cast<uint32_t>(sizeof(outp->raw));
                if (rq.req_len < kScanMultipleTypeOff + 4u || copyInReq(rq, outp->raw, want)) {
                    sm8845_usbcon_printf("[wifi-net] airportd SET scanMult copyIn FAIL (len=%u)\r\n", rq.req_len);
                    rc = EINVAL;
                    break;
                }
                if (!parseScanMultiple(outp->raw, want, &gNet.scanMultTmp)) {
                    sm8845_usbcon_printf("[wifi-net] airportd SET scanMult parse FAIL (len=%u)\r\n", rq.req_len);
                    rc = EINVAL;
                    break;
                }
                scanType = gNet.scanMultTmp.scanType;
                nNamed = gNet.scanMultTmp.named;
                scanWildcard = (gNet.scanMultTmp.wildcard != 0u) || (nNamed == 0u);
                pickScanMultipleTarget(gNet.scanMultTmp, &ssid, &ssidLen);
                nFreqs = parseScanFrequencies(outp->raw, want, kScanMultChanCountOff, kScanMultChansOff, gNet.scanFreqsTmp);
            }
            gNet.ioctlScanLogCnt++;
            sm8845_usbcon_printf("[wifi-net] airportd SET scan type=%d scanType=%u ssidLen=%u named=%u wc=%u nFreqs=%u (#%u, bss=%d)\r\n",
                                 type, scanType, ssidLen, nNamed, scanWildcard ? 1u : 0u, nFreqs,
                                 gNet.ioctlScanLogCnt, opd2515_wifi_bss_count());
            int bssCnt = opd2515_wifi_bss_count();
            if (scanType == kScanTypeCached && bssCnt > 0) {
                gNet.scanCursor = 0u;
                rc = 0;
                break;
            }
            // Coalesce concurrent scan requests while an on-air scan is already running (with 15s watchdog)
            uint64_t now = nowMs();
            if (__atomic_load_n(&gNet.scanning, __ATOMIC_ACQUIRE) != 0u) {
                if (opd_scan_guard_expired(1u, gNet.scanStartMs, now, 15000ULL)) {
                    sm8845_usbcon_printf("[wifi-net] WARNING: scan guard timed out after %llu ms, clearing\r\n",
                                         static_cast<unsigned long long>(now - gNet.scanStartMs));
                    __atomic_store_n(&gNet.scanning, 0u, __ATOMIC_RELEASE);
                    gNet.scanStartMs = 0u;
                } else {
                    gNet.scanCursor = 0u;
                    rc = 0;
                    break;
                }
            }
            const bool targetedScan = (nNamed > 0u) || (nFreqs > 0u && nFreqs <= 3u);
            bool joining = (st.state >= OPD_STA_AUTH && st.state < OPD_STA_UP);
            bool freshLink = (st.state == OPD_STA_UP && gNet.linkUpMs && (now - gNet.linkUpMs) < 15000ULL && !targetedScan);
            bool recentScan = st.state == OPD_STA_UP && bssCnt > 0 && !targetedScan &&
                              opd2515_wifi_scan_covers(gNet.scanFreqsTmp, nFreqs, now);
            if (joining || freshLink || recentScan) {
                if (!gNet.cachedScanCall) gNet.cachedScanCall = thread_call_allocate(cachedScanDoneCb, nullptr);
                if (gNet.cachedScanCall) {
                    __atomic_store_n(&gNet.scanning, 1u, __ATOMIC_RELEASE);
                    gNet.scanStartMs = now;
                    gNet.scanCursor = 0u;
                    uint64_t dl = 0;
                    clock_interval_to_deadline(500, kMillisecondScale, &dl);
                    thread_call_enter_delayed(gNet.cachedScanCall, dl);
                } else {
                    gNet.scanCursor = 0u;
                    postEvent(kEvScanDone, nullptr, 0u);
                }
                rc = 0;
                break;
            }
            __atomic_store_n(&gNet.scanning, 1u, __ATOMIC_RELEASE);
            gNet.scanStartMs = now;
            gNet.scanCursor = 0u;
            if (type == kScanReqMultiple && gNet.scanMultTmp.named > 0u) {
                rc = opd2515_wifi_req_scan_multi(gNet.scanMultTmp.ssid, gNet.scanMultTmp.length,
                                                 gNet.scanMultTmp.named, scanWildcard,
                                                 nFreqs ? gNet.scanFreqsTmp : nullptr, nFreqs);
            } else {
                rc = opd2515_wifi_req_scan((ssid && ssidLen && ssidLen <= 32u) ? ssid : nullptr,
                                           static_cast<uint8_t>(ssidLen <= 32u ? ssidLen : 0u),
                                           nFreqs ? gNet.scanFreqsTmp : nullptr, nFreqs);
            }
            if (rc != 0) {
                __atomic_store_n(&gNet.scanning, 0u, __ATOMIC_RELEASE);
                gNet.scanStartMs = 0u;
            }
            break;
        }
        case kAssociate: {
            if (!gNet.power) { rc = ENETDOWN; break; }
            if (rq.req_len != sizeof(AssocReqLegacy) && rq.req_len != sizeof(AssocReq27)) {
                rc = EINVAL;
                break;
            }
            if (copyInReq(rq, outp->raw, rq.req_len)) { rc = EFAULT; break; }
            const AssocParams *ap = nullptr;
            if (rq.req_len == sizeof(AssocReq27)) {
                if (outp->assoc27.version != 1u) { rc = EINVAL; break; }
                ap = &outp->assoc27.network;
                gNet.assocModern = true;
            } else {
                if (outp->assocLeg.version != 1u) { rc = EINVAL; break; }
                ap = &outp->assocLeg.network;
                gNet.assocModern = false;
            }
            if (!ap->ssid_length || ap->ssid_length > 32u || ap->key_length > 64u) { rc = EINVAL; break; }
            if (ap->key_length && !((ap->key_cipher == 6u && ap->key_length == 32u) ||
                                    (ap->key_cipher == 10u && ap->key_length >= 8u && ap->key_length <= 63u))) {
                rc = EINVAL;
                break;
            }
            // Drain any active association or pending teardown BEFORE queueing a new join (macOS UI network switch)
            Opd2515WifiStatus curSt;
            opd2515_wifi_get_status(&curSt);
            if (curSt.state >= OPD_STA_AUTH || opd2515_wifi_teardown_pending()) {
                postLink(false);
                opd2515_wifi_req_disconnect();
                IOLockUnlock(gNet.ioctlLock);
                for (uint32_t ms = 0; ms < 2000u; ms += 10u) {
                    opd2515_wifi_get_status(&curSt);
                    if (curSt.state < OPD_STA_AUTH && !opd2515_wifi_teardown_pending()) break;
                    IOSleep(10);
                }
                IOLockLock(gNet.ioctlLock);
                if (!gNet.power) { rc = ENETDOWN; break; }
            }
            char pass[65];
            memset(pass, 0, sizeof(pass));
            uint32_t passLen = ap->key_length;
            if (ap->key_length > 0u) {
                if (ap->key_cipher == 6u && ap->key_length == 32u) {
                    static const char kHex[] = "0123456789abcdef";
                    for (uint32_t i = 0; i < 32u; ++i) {
                        pass[2u * i]      = kHex[ap->key[i] >> 4];
                        pass[2u * i + 1u] = kHex[ap->key[i] & 0x0fu];
                    }
                    passLen = 64u;
                } else {
                    memcpy(pass, ap->key, ap->key_length);
                }
            }
            gNet.assocResult = kAssocPending;
            gNet.linkSuppressed = false;
            gNet.keyed = (passLen > 0u);
            __atomic_store_n(&gNet.manualJoinActive, false, __ATOMIC_RELEASE);
            __atomic_store_n(&gNet.joinPending, true, __ATOMIC_RELEASE);
            const bool isRawPmk = (ap->key_cipher == 6u && ap->key_length == 32u);
            sm8845_usbcon_printf("[wifi-net] airportd JOIN '%.*s' cipher=%u keyLen=%u\r\n",
                                 ap->ssid_length, reinterpret_cast<const char *>(ap->ssid),
                                 ap->key_cipher, ap->key_length);
            rc = opd2515_wifi_req_connect_ex(ap->ssid, static_cast<uint8_t>(ap->ssid_length),
                                             ap->bssid, passLen ? pass : nullptr, passLen, isRawPmk);
            if (rc == 0) {
                gNet.expectedJoinGen = opd2515_wifi_get_queued_join_gen();
            } else {
                gNet.assocResult = kAssocFailed;
                gNet.expectedJoinGen = 0u;
                __atomic_store_n(&gNet.joinPending, false, __ATOMIC_RELEASE);
            }
            memset(pass, 0, sizeof(pass));
            break;
        }
        case kDisassociate:
        case kDeauth:
            sm8845_usbcon_printf("[wifi-net] airportd SET disassoc/deauth (type=%d)\r\n", type);
            disconnectUser();
            rc = 0;
            break;
        case kPowerSave: {
            uint32_t mode = static_cast<uint32_t>(rq.req_val);
            if (rq.req_len >= 8u && rq.req_data) {
                uint32_t v[2] = {};
                if (copyInReq(rq, v, sizeof(v))) { rc = EFAULT; break; }
                mode = v[1];
            } else if (rq.req_len >= 4u && rq.req_data) {
                if (copyInReq(rq, &mode, sizeof(mode))) { rc = EFAULT; break; }
            }
            gNet.powerSaveMode = mode;
            rc = 0;
            break;
        }
        case kProtocolCleanupComplete: {
            uint32_t cid = static_cast<uint32_t>(rq.req_val);
            if (rq.req_len >= 4u && rq.req_data) {
                if (copyInReq(rq, &cid, sizeof(cid))) { rc = EFAULT; break; }
            }
            gNet.lastCleanedConnId = cid;
            rc = 0;
            break;
        }
        case 25: /* HOST_AP_MODE: stop (2) accepted as no-op */
            rc = (rq.req_val == 2) ? 0 : EOPNOTSUPP;
            break;
        case kRsnIe:
        case kWpaIe:
        case kLocale:
        case kCountryCode:
        case kAuthType:
        case kCipherKey:
            // Configuration setters are not cancellation requests.
            rc = 0;
            break;
        case kScanCacheClear:
            opd2515_wifi_forget_scan_coverage();
            gNet.scanCursor = 0u;
            rc = 0;
            break;
        case kAbortScan:
            __atomic_store_n(&gNet.scanning, 0u, __ATOMIC_RELEASE);
            gNet.scanStartMs = 0u;
            opd2515_wifi_req_abort_scan();
            rc = 0;
            break;
        case kVirtualIfState:
        case 85:  /* IE */
        case 383: /* SET_PROPERTY */
        case 469: /* OS_FEATURE_FLAGS */
        case 470: /* DHCP_RENEWAL_DATA */
        case 473: /* MIMO_CONFIG */
        case 481: /* HEARTBEAT */
        case 483: /* EXTERNAL_POWER_STATE */
        case 485: /* APP_STATE */
        case 512: /* INFRA_ENUMERATED */
        case 562: /* BTCOEX_EXT_PROFILE */
        case 564: /* FILTER_MONITOR_EVENTS */
        case 571: /* DEVICE_ORIENTATION */
        case 572: /* ACCESSORY_STATE */
        case 575: /* OS_ELIGIBILITY */
        case 582: /* REAL_TIME_3PARTY_APP */
            rc = 0;
            break;
        default:
            rc = EOPNOTSUPP;
            break;
        }
    } else {
        switch (type) {
        case kPower:
            w[0] = 1u; w[1] = 1u; w[2] = (gNet.power && st.state != OPD_STA_OFF) ? 1u : 0u;
            rc = copyOutReq(rq, w, 24u);
            break;
        case kState:
            rc = answerValue(rq, gNet.power ? mapAppleState(st.state) : 0u);
            break;
        case kOpMode:
            rc = answerValue(rq, 1u); // station
            break;
        case kAuthType:
            w[0] = 1u; w[1] = 1u;
            w[2] = (st.state == OPD_STA_UP && st.akmSuite == 8u) ? 0x40u : (gNet.keyed ? 0x10u : 0u);
            w[3] = 0u;
            rc = copyOutReq(rq, w, 16u);
            break;
        case kPowerSave:
            rc = answerValue(rq, gNet.powerSaveMode);
            break;
        case kCardCaps:
            fillCardCaps(outp->raw);
            rc = answerBytes(rq, outp->raw, kCapsBytes);
            break;
        case kPhyMode: {
            w[0] = 1u;
            w[1] = 0x1u | 0x2u | 0x4u | 0x8u | 0x10u | 0x80u | 0x100u; // 11a/b/g/n/ac/ax
            uint32_t actPhy = 0u;
            if (st.state == OPD_STA_UP) {
                if (st.phyMode == 3u)      actPhy = 0x100u; // 802.11ax HE
                else if (st.phyMode == 2u) actPhy = 0x80u;  // 802.11ac VHT
                else if (st.phyMode == 1u) actPhy = 0x10u;  // 802.11n HT
                else                       actPhy = 0x4u;   // 11a/g
            }
            w[2] = actPhy;
            rc = copyOutReq(rq, w, 12u);
            break;
        }
        case kMcs:
            if (st.state != OPD_STA_UP) { rc = ENOENT; break; }
            w[0] = 1u; w[1] = 7u;
            rc = copyOutReq(rq, w, 8u);
            break;
        case kSsid:
            rc = (st.state < OPD_STA_ASSOC) ? ENOENT : answerBytes(rq, st.ssid, st.ssidLen);
            break;
        case kBssid:
            rc = (st.state < OPD_STA_ASSOC) ? ENOENT : answerBytes(rq, st.bssid, 6u);
            break;
        case kChannel:
            if (st.state < OPD_STA_AUTH) { rc = ENOENT; break; }
            w[0] = 1u;
            fillChannel(*reinterpret_cast<WifiChannel *>(outp->raw + 4u), st.freqMhz ? st.freqMhz : 2412u);
            rc = copyOutReq(rq, w, 16u);
            break;
        case kRssi:
        case kNoise: {
            if (type == kRssi && st.state != OPD_STA_UP) { rc = ENOENT; break; }
            uint32_t v = static_cast<uint32_t>(type == kRssi ? static_cast<int32_t>(st.rssiDbm) : -95);
            w[0] = 1u; w[1] = 1u; w[2] = 0u;
            for (int i = 3; i < 13; ++i) w[i] = v;
            rc = copyOutReq(rq, w, 13u * 4u);
            break;
        }
        case kRate:
            rc = answerValue(rq, (st.state == OPD_STA_UP) ? (st.txRate100k / 10u) : 0u);
            break;
        case kTxPower:
            rc = answerValue(rq, 15u);
            break;
        case kDriverVersion:
        case kHardwareVersion: {
            const char *v = (type == kDriverVersion) ? "opd2515-wcn7750 1.0" : "WCN7750";
            strlcpy(reinterpret_cast<char *>(outp->raw), v, 256u);
            rc = copyOutReq(rq, outp->raw, 256u);
            break;
        }
        case kCountryCode: {
            char cc[3];
            detectCountry(cc);
            rc = answerBytes(rq, cc, 3u);
            break;
        }
        case kAssociateResult:
            rc = answerValue(rq, static_cast<uint32_t>(gNet.assocResult));
            break;
        case kSupportedChannels:
        case kHwSupportedChannels: {
            uint32_t n = collectSupportedMhz(gNet.chanMhzTmp);
            outp->chans.version = 1u;
            for (uint32_t i = 0; i < n; ++i) {
                fillChannel(outp->chans.list[i], gNet.chanMhzTmp[i]);
                outp->chans.list[i].flags |= isRadarChannelMhz(gNet.chanMhzTmp[i]) ? 0x100u : 0x80u;
            }
            outp->chans.count = n;
            rc = copyOutReq(rq, &outp->chans, sizeof(outp->chans));
            break;
        }
        case kScanResult: {
            int count = opd2515_wifi_bss_count();
            uint64_t nowMsVal = nowMs();
            bool found = false;
            while (gNet.scanCursor < static_cast<uint32_t>(count)) {
                bool ok = opd2515_wifi_bss_get(static_cast<int>(gNet.scanCursor), &gNet.bssTmp);
                gNet.scanCursor++;
                if (!ok) break;
                if (computeBssAgeMs(gNet.bssTmp, st, nowMsVal) <= 60000u) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                gNet.scanCursor = 0u;
                rc = EIO;
                break;
            }
            fillScanResult(outp->res, gNet.bssTmp, st, rq.req_len);
            rc = copyOutReq(rq, &outp->res, sizeof(outp->res));
            break;
        }
        case kCurrentNetwork: {
            if (st.state < OPD_STA_ASSOC) { rc = ENOENT; break; }
            int count = opd2515_wifi_bss_count();
            rc = ENOENT;
            for (int i = 0; i < count; ++i) {
                if (opd2515_wifi_bss_get(i, &gNet.bssTmp) &&
                    memcmp(gNet.bssTmp.bssid, st.bssid, 6u) == 0) {
                    fillScanResult(outp->res, gNet.bssTmp, st, rq.req_len);
                    outp->res.rssi = st.rssiDbm;
                    outp->res.snr = static_cast<int16_t>(st.rssiDbm > -95 ? st.rssiDbm + 95 : 0);
                    rc = copyOutReq(rq, &outp->res, sizeof(outp->res));
                    break;
                }
            }
            break;
        }
        case kChannelsInfo: {
            uint32_t n = collectSupportedMhz(gNet.chanMhzTmp);
            outp->chanInfo.count = static_cast<uint16_t>(n);
            for (uint32_t i = 0; i < n; ++i) {
                WifiChannel c;
                bool radar = isRadarChannelMhz(gNet.chanMhzTmp[i]);
                fillChannel(c, gNet.chanMhzTmp[i]);
                outp->chanInfo.number[i]  = static_cast<uint8_t>(c.channel);
                outp->chanInfo.dfs[i]     = radar ? 1u : 0u;
                outp->chanInfo.passive[i] = radar ? 1u : 0u;
                outp->chanInfo.flags[i]   = c.flags | (radar ? 0x100u : 0x80u);
            }
            rc = copyOutReq(rq, &outp->chanInfo, sizeof(outp->chanInfo));
            break;
        }
        case kDeviceTypeInDhcpAllow:
            if (rq.req_len == 0u || !rq.req_data) { rq.req_val = 0; rc = 0; }
            else { uint32_t allow = 0u; rc = copyOutReq(rq, &allow, sizeof(allow)); }
            break;
        case kConnectionId: {
            uint32_t id = (st.state == OPD_STA_UP) ? gNet.connectionId : 0u;
            if (rq.req_len == 0u || !rq.req_data) { rq.req_val = static_cast<int32_t>(id); rc = 0; }
            else rc = copyOutReq(rq, &id, sizeof(id));
            break;
        }
        default:
            rc = EOPNOTSUPP;
            break;
        }
    }

    // Zero-silence Apple80211 observability: separate GET/SET dedup + always log SET power/scan/join + errors
    bool firstSeen = false;
    if (type >= 0 && type < 640) {
        uint32_t *bits = isSet ? gNet.loggedSetBits : gNet.loggedGetBits;
        uint32_t word = static_cast<uint32_t>(type) >> 5;
        uint32_t bit  = 1u << (static_cast<uint32_t>(type) & 31u);
        if ((bits[word] & bit) == 0u) {
            bits[word] |= bit;
            firstSeen = true;
        }
    }
    const bool alwaysLogSet = isSet && (type == kPower || type == kScanReq || type == kScanReqMultiple ||
                                        type == kAssociate || type == kDisassociate || type == kDeauth);
    const bool expectedUnsupported = (!isSet && rc == EOPNOTSUPP &&
        (type == 96 || type == 97 || type == 115 || type == 387 || type == 423 || type == 574));
    if (firstSeen || alwaysLogSet || (!expectedUnsupported && (rc == EOPNOTSUPP || rc == EINVAL) && gNet.ioctlErrLogCnt < 48u)) {
        if (!firstSeen && !alwaysLogSet) gNet.ioctlErrLogCnt++;
        sm8845_usbcon_printf("[wifi-net] a80211 %s %c type=%d len=%u->%u val=%d rc=%d\r\n",
                             rq.req_kernel ? "uc" : "io", isSet ? 'S' : 'G',
                             type, inLen, rq.req_len, rq.req_val, rc);
    }

    memset(outp, 0, sizeof(Out));
    IOFreeData(outp, sizeof(Out));
    IOLockUnlock(gNet.ioctlLock);
    return rc;
}

int wifiNetIoctl(unsigned long cmd, void *arg) {
    if (!arg || (cmd != kSiocGa80211 && cmd != kSiocSa80211)) return EOPNOTSUPP;
    Apple80211Req *rq = static_cast<Apple80211Req *>(arg);
    rq->req_kernel = 0u;
    return handleApple80211(cmd == kSiocSa80211, *rq);
}

int wifiNetKernelReq(unsigned long cmd, void *reqPtr, void *dataPtr, uint32_t dataLen) {
    if (!reqPtr || (cmd != kSiocGa80211 && cmd != kSiocSa80211)) return EOPNOTSUPP;
    Apple80211Req *rq = static_cast<Apple80211Req *>(reqPtr);
    rq->req_kernel = 1u;
    rq->req_len = dataLen;
    rq->req_data = dataLen ? reinterpret_cast<uint64_t>(dataPtr) : 0ULL;
    return handleApple80211(cmd == kSiocSa80211, *rq);
}

} // namespace

extern "C" void opd2515_wifi_net_on_client_opened(void) {
    __atomic_store_n(&gNet.announceDriver, true, __ATOMIC_RELEASE);
}

extern "C" void opd2515_wifi_net_note_manual_join(void) {
    __atomic_store_n(&gNet.manualJoinActive, true, __ATOMIC_RELEASE);
}

extern "C" void opd2515_wifi_net_on_manual_leave(void) {
    ensureLocks();
    IOLockLock(gNet.ioctlLock);
    gNet.assocResult = kAssocPending;
    __atomic_store_n(&gNet.joinPending, false, __ATOMIC_RELEASE);
    __atomic_store_n(&gNet.manualJoinActive, false, __ATOMIC_RELEASE);
    postLinkDown(false, 3);
    IOLockUnlock(gNet.ioctlLock);
}

extern "C" void opd2515_wifi_net_dump_stats(void) {
    if (!gNet.ifp) gNet.ifp = static_cast<ifnet_t>(opd2515_ethernet_ifnet());
    uint32_t flags = gNet.ifp ? static_cast<uint32_t>(ifnet_flags(gNet.ifp)) : 0u;
    uint8_t bsdIp[4] = {};
    bool hasBsdIp = false;
    if (gNet.ifp) {
        ifaddr_t *addrs = nullptr;
        if (ifnet_get_address_list_family(gNet.ifp, &addrs, AF_INET) == 0 && addrs) {
            for (size_t i = 0; addrs[i] != nullptr; ++i) {
                struct sockaddr sa;
                memset(&sa, 0, sizeof(sa));
                if (ifaddr_address(addrs[i], &sa, sizeof(sa)) == 0 && sa.sa_family == AF_INET) {
                    memcpy(bsdIp, sa.sa_data + 2, 4u);
                    hasBsdIp = true;
                    break;
                }
            }
            ifnet_free_address_list(addrs);
        }
    }
    sm8845_usbcon_printf(
        "[wifi-net] stats: pwr=%u sup=%u flags=0x%x rxDeliv=%u rxErr=%u txDeliv=%u txErr=%u arp=%u dhcp=%u icmp=%u dhcpIp=%u.%u.%u.%u bsdIp=%u.%u.%u.%u(%u)\r\n",
        gNet.power ? 1u : 0u, gNet.linkSuppressed ? 1u : 0u, flags,
        gNet.rxDelivered, gNet.rxErrors, gNet.txDelivered, gNet.txErrors,
        gNet.arpLogCnt, gNet.dhcpLogCnt, gNet.icmpLogCnt,
        gNet.dhcpIp[0], gNet.dhcpIp[1], gNet.dhcpIp[2], gNet.dhcpIp[3],
        bsdIp[0], bsdIp[1], bsdIp[2], bsdIp[3], hasBsdIp ? 1u : 0u);
}

extern "C" bool opd2515_wifi_net_is_attached(void) {
    return __atomic_load_n(&gNet.attached, __ATOMIC_ACQUIRE);
}

extern "C" void opd2515_wifi_net_notify_recovered(void) {
    if (!__atomic_load_n(&gNet.attached, __ATOMIC_ACQUIRE)) return;
    ensureLocks();
    IOLockLock(gNet.ioctlLock);
    if (gNet.power) {
        gNet.linkSuppressed = false;
        postDriverAvailable(true);
        postEvent(kEvPowerChanged, nullptr, 0u);
        sm8845_usbcon_printf("[wifi-net] notified airportd of WPSS recovery (power=1)\r\n");
    }
    IOLockUnlock(gNet.ioctlLock);
}

extern "C" void opd2515_wifi_net_attach(void) {
    if (gNet.attached) return;
    ensureLocks();
    static const Opd2515WifiNetCallbacks kCbs = {
        onScanDone,
        onConnectDone,
        onLinkLost,
        onRxEth,
        onFlushRx,
    };
    opd2515_wifi_set_callbacks(&kCbs);
    if (opd2515_ethernet_wifi_attach(wifiNetOutput, wifiNetIoctl, wifiNetKernelReq)) {
        gNet.attached = true;
        sm8845_usbcon_printf("[wifi-net] attached WCN7750 SNOC to macOS en0 (IO80211Controller / airportd ready)\r\n");
        uint8_t primaryMac[6] = {};
        if (opd2515_ethernet_get_mac(primaryMac)) {
            uint8_t fwMac[6] = {};
            opd2515_wifi_get_mac(fwMac);
            if (memcmp(primaryMac, fwMac, 6u) != 0) {
                sm8845_usbcon_printf("[wifi-net] WARNING: en0 MAC != WMI MAC (%02x:%02x:%02x:%02x:%02x:%02x vs %02x:%02x:%02x:%02x:%02x:%02x)\r\n",
                                     primaryMac[0], primaryMac[1], primaryMac[2], primaryMac[3], primaryMac[4], primaryMac[5],
                                     fwMac[0], fwMac[1], fwMac[2], fwMac[3], fwMac[4], fwMac[5]);
            }
            opd2515_wifi_awdl_start(primaryMac);
        }
        opd2515_ethernet_publish_ready();
        IOLockLock(gNet.ioctlLock);
        postDriverAvailable(true);
        IOLockUnlock(gNet.ioctlLock);
    } else {
        sm8845_usbcon_printf("[wifi-net] WARNING: opd2515_ethernet_wifi_attach failed (en0 not ready yet)\r\n");
    }
}
