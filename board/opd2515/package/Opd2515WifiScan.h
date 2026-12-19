// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C++ (zero XNU dependency) macOS 27.3 (26C5035r) Apple80211 wire ABI structs,
// static_asserts, capability bitmap, and scan request/result codecs.
// Shared identically between kernel (Opd2515WifiNet.cpp) and Mac host unit tests.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace opd2515_a80211 {

constexpr unsigned long kSiocSa80211 = 0x802869c8UL; // _IOW('i', 200, apple80211req)
constexpr unsigned long kSiocGa80211 = 0xc02869c9UL; // _IOWR('i', 201, apple80211req)

// Apple80211 ioctl request types (26C5035r)
enum ReqType : int32_t {
    kSsid                   = 1,
    kAuthType               = 2,
    kCipherKey              = 3,
    kChannel                = 4,
    kPowerSave              = 5,
    kTxPower                = 7,
    kRate                   = 8,
    kBssid                  = 9,
    kScanReq                = 10,
    kScanResult             = 11,
    kCardCaps               = 12,
    kState                  = 13,
    kPhyMode                = 14,
    kOpMode                 = 15,
    kRssi                   = 16,
    kNoise                  = 17,
    kPower                  = 19,
    kAssociate              = 20,
    kAssociateResult        = 21,
    kDisassociate           = 22,
    kSupportedChannels      = 27,
    kLocale                 = 28,
    kDeauth                 = 29,
    kDriverVersion          = 43,
    kHardwareVersion        = 44,
    kRsnIe                  = 46,
    kWpaIe                  = 47,
    kCountryCode            = 51,
    kMcs                    = 57,
    kScanReqMultiple        = 86,
    kScanCacheClear         = 90,
    kCurrentNetwork         = 103,
    kChannelsInfo           = 207,
    kHwSupportedChannels    = 254,
    kAbortScan              = 382,
    kVirtualIfState         = 503,
    kDeviceTypeInDhcpAllow  = 552,
    kProtocolCleanupComplete = 560,
    kConnectionId           = 563,
};

enum EvCode : uint32_t {
    kEvPowerChanged    = 1,
    kEvSsidChanged     = 2,
    kEvBssidChanged    = 3,
    kEvLinkChanged     = 4,
    kEvAssocDone       = 9,
    kEvScanDone        = 10,
    kEvScanCacheUpdated = 15, // APPLE80211_M_SCAN_CACHE_UPDATED on 26C5035r
    kEvDriverAvailable = 55,
};

// A completion alone does not say whether any BSS was refreshed. Access
// under the Wi-Fi lock. Cached replies never begin a firmware scan.
struct ScanCacheRefresh {
    uint32_t id;
    bool changed;

    void begin(uint32_t scanId) { id = scanId; changed = false; }
    void noteBss() { if (id) changed = true; }
    void cancel() { begin(0); }
    bool finish(uint32_t scanId, bool success) {
        if (!id || id != scanId) return false;
        const bool publish = success && changed;
        cancel();
        return publish;
    }
};

enum AssocResultCode : int32_t {
    kAssocPending = 0,
    kAssocOk      = 1,
    kAssocFailed  = 2,
    kAssocTimeout = 9,
    kAssocBadKey  = 21,
};

struct Apple80211Req {
    char     req_if_name[16];
    int32_t  req_type;
    int32_t  req_val;
    uint32_t req_len;
    uint32_t req_kernel;
    uint64_t req_data;
};
static_assert(sizeof(Apple80211Req) == 40 && __builtin_offsetof(Apple80211Req, req_data) == 32,
              "Apple80211Req ABI layout");

struct WifiChannel {
    uint32_t version;
    uint32_t channel;
    uint32_t flags;
};
static_assert(sizeof(WifiChannel) == 12, "WifiChannel ABI layout");

struct ChannelsList {
    uint32_t    version;
    uint32_t    count;
    WifiChannel list[401];
    uint32_t    unused;
};
static_assert(sizeof(ChannelsList) == 4824, "ChannelsList ABI layout");

// CHANNELS_INFO (207): 0x2720 (10016) bytes (26C5035r copyChanInfoListForInterfaceWithName)
struct ChannelsInfo {
    uint8_t  unknown0[12];
    uint16_t count;
    uint8_t  unknown1[800];
    uint8_t  number[400];
    uint8_t  indoor[400];
    uint8_t  dfs[400];
    uint8_t  passive[400];
    uint8_t  wide40[400];
    uint8_t  wide80[400];
    uint8_t  unknown2[1602];
    uint32_t flags[400];
    uint8_t  unknown3[3600];
} __attribute__((packed));
static_assert(sizeof(ChannelsInfo) == 0x2720 &&
              __builtin_offsetof(ChannelsInfo, count) == 0x0c &&
              __builtin_offsetof(ChannelsInfo, number) == 0x32e &&
              __builtin_offsetof(ChannelsInfo, dfs) == 0x64e &&
              __builtin_offsetof(ChannelsInfo, passive) == 0x7de &&
              __builtin_offsetof(ChannelsInfo, flags) == 0x12d0,
              "26C5035r ChannelsInfo ABI layout");

// DRIVER_AVAILABLE (event 55): 0xf8 (248) bytes, available at +8 (requires XNU KEV cluster patch)
struct DriverAvailableEvent {
    uint32_t version;
    uint32_t flags;
    uint32_t available;
    uint32_t unused0;
    uint32_t reason;
    uint32_t subreason;
    uint8_t  unused1[0xf8 - 24];
};
static_assert(sizeof(DriverAvailableEvent) == 0xf8 &&
              __builtin_offsetof(DriverAvailableEvent, available) == 8,
              "26C5035r DriverAvailableEvent ABI layout");

constexpr uint32_t kScanResultBytes   = 0x8e8u;
constexpr uint32_t kScanElementsOff   = 0x8cu;
constexpr uint32_t kScanElementsMax   = 2048u;
constexpr uint32_t kScanTimestampOff  = 0x8d0u;

struct ScanResult {
    uint32_t    version;
    WifiChannel ch;
    uint16_t    noise_known;
    int16_t     noise;
    int16_t     snr;
    int16_t     rssi;
    uint16_t    beacon_interval;
    uint16_t    capability;
    uint8_t     bssid[6];
    uint8_t     rate_count;
    uint8_t     unused0;
    uint32_t    rates[15];
    uint8_t     ssid_length;
    uint8_t     ssid[32];
    uint8_t     unused1[3];
    uint32_t    age_ms;
    uint8_t     flags;
    uint8_t     unused2;
    uint16_t    elements_length;
    uint8_t     elements[kScanElementsMax];
    uint8_t     unused3[68];
    uint64_t    timestamp;
    uint8_t     unused4[16];
};
static_assert(sizeof(ScanResult) == kScanResultBytes &&
              __builtin_offsetof(ScanResult, ssid_length) == 0x60 &&
              __builtin_offsetof(ScanResult, age_ms) == 0x84 &&
              __builtin_offsetof(ScanResult, elements) == kScanElementsOff &&
              __builtin_offsetof(ScanResult, timestamp) == kScanTimestampOff,
              "26C5035r ScanResult ABI layout");

struct AssocParams {
    uint32_t ssid_length;
    uint8_t  ssid[32];
    uint8_t  bssid[6];
    uint8_t  unused[2];
    uint32_t key_version;
    uint32_t key_length;
    uint32_t key_cipher;
    uint16_t key_flags;
    uint16_t key_index;
    uint8_t  key[64];
};
static_assert(sizeof(AssocParams) == 0x7c &&
              __builtin_offsetof(AssocParams, key_length) == 0x30 &&
              __builtin_offsetof(AssocParams, key_cipher) == 0x34 &&
              __builtin_offsetof(AssocParams, key) == 0x3c,
              "AssocParams ABI layout");

struct AssocReqLegacy {
    uint32_t    version;
    uint16_t    mode;
    uint16_t    auth_lower;
    uint16_t    auth_upper;
    uint16_t    unused;
    AssocParams network;
    uint8_t     rest[0x250 - 0x88];
};
static_assert(sizeof(AssocReqLegacy) == 592 && __builtin_offsetof(AssocReqLegacy, network) == 0x0c,
              "AssocReqLegacy ABI layout");

struct AssocReq27 {
    uint32_t    version;
    uint16_t    mode;
    uint16_t    unused;
    uint32_t    auth_lower;
    uint32_t    auth_upper;
    AssocParams network;
    uint8_t     rest[0x290 - 0x8c];
};
static_assert(sizeof(AssocReq27) == 656 && __builtin_offsetof(AssocReq27, network) == 0x10,
              "AssocReq27 ABI layout");

struct AssocEvent27 {
    uint8_t  attempts[10][52];
    uint32_t reserved[2];
    uint32_t reason;
    uint32_t result;
    uint32_t has_result;
    uint8_t  join_addr[6];
    uint8_t  join_pad[2];
};
static_assert(sizeof(AssocEvent27) == 548 &&
              __builtin_offsetof(AssocEvent27, result) == 0x214 &&
              __builtin_offsetof(AssocEvent27, has_result) == 0x218 &&
              __builtin_offsetof(AssocEvent27, join_addr) == 0x21c,
              "26C5035r AssocEvent27 ABI layout");

struct LinkEvent {
    uint8_t  down;
    uint8_t  unused0[3];
    int32_t  rssi;
    uint16_t snr;
    uint16_t noise;
    uint8_t  unused1[4];
    uint8_t  involuntary;
    uint8_t  unused2[3];
    uint32_t reason;
    uint32_t subreason;
    uint8_t  unused3[4];
};
static_assert(sizeof(LinkEvent) == 32, "LinkEvent ABI layout");

// Card capabilities bitmap (23 bytes for macOS 27.3 26C5035r):
// AES/CCMP, WPA2, WME, SGI20, NAMED_SCAN(22), SCAN_DONE_EVENT(46), MFP_CAPABLE(48), MFP_REQUIRED(49), SAE(75), SAE_SHA256(76).
constexpr uint32_t kCapsBytes = 23u;
inline void fillCardCaps(uint8_t caps[kCapsBytes]) {
    static const uint8_t bits[] = { 1, 2, 3, 6, 9, 10, 13, 14, 17, 19, 22, 46, 48, 49, 75, 76 };
    memset(caps, 0, kCapsBytes);
    for (size_t i = 0; i < sizeof(bits); ++i) {
        caps[bits[i] / 8u] |= static_cast<uint8_t>(1u << (bits[i] % 8u));
    }
}

inline bool isRadarChannelMhz(uint32_t mhz) {
    return mhz >= 5260u && mhz <= 5720u;
}

inline void fillChannel(WifiChannel &c, uint32_t mhz) {
    c.version = 1u;
    if (mhz >= 5955u && mhz <= 7115u) {
        c.channel = (mhz - 5950u) / 5u;
        c.flags = 0x2u | 0x2000u; // 20MHz | 6GHz
    } else if (mhz >= 4900u) {
        c.channel = (mhz - 5000u) / 5u;
        c.flags = 0x2u | 0x10u; // 20MHz | 5GHz
    } else {
        c.channel = (mhz == 2484u) ? 14u : ((mhz >= 2412u) ? (mhz - 2407u) / 5u : 1u);
        c.flags = 0x2u | 0x8u;  // 20MHz | 2.4GHz
    }
}

inline uint32_t channelToMhz(uint32_t channel, uint32_t flags) {
    if (flags & 0x2000u) {
        if (channel >= 1u && channel <= 233u) return 5950u + 5u * channel;
        return 0u;
    }
    if (flags & 0x8u) {
        if (channel == 14u) return 2484u;
        if (channel >= 1u && channel <= 13u) return 2407u + 5u * channel;
        return 0u;
    }
    if (flags & 0x10u) {
        if (channel >= 1u && channel <= 196u) return 5000u + 5u * channel;
        return 0u;
    }
    return 0u;
}

inline uint32_t scanRdU32(const uint8_t *p) {
    uint32_t v = 0u;
    memcpy(&v, p, 4u);
    return v;
}

// kScanReq (10) and kScanReqMultiple (86) channel & SSID parsers (26C5035r __getScanData layout)
constexpr uint32_t kScanMultipleSsidCountOff = 0x08u;
constexpr uint32_t kScanMultipleSsidsOff     = 0x0cu;
constexpr uint32_t kScanMultipleSsidEntrySz  = 40u;
constexpr uint32_t kScanMultipleSsidMax      = 10u;
constexpr uint32_t kScanMultipleTypeOff      = 0x200u;
constexpr uint32_t kScanOneChanCountOff      = 0x44u;
constexpr uint32_t kScanOneChansOff          = 0x48u;
constexpr uint32_t kScanMultChanCountOff     = 0x210u;
constexpr uint32_t kScanMultChansOff         = 0x214u;
constexpr uint32_t kScanChanEntrySz          = 12u;
constexpr uint32_t kScanMaxChansRead         = 128u;
constexpr uint32_t kScanMaxFreqs             = 64u;

constexpr uint32_t kDefaultScanFreqCount = 38u;
static const uint32_t kDefaultScanFreqs[kDefaultScanFreqCount] = {
    2412u, 2417u, 2422u, 2427u, 2432u, 2437u, 2442u, 2447u, 2452u, 2457u, 2462u, 2467u, 2472u,
    5180u, 5200u, 5220u, 5240u,
    5260u, 5280u, 5300u, 5320u,
    5500u, 5520u, 5540u, 5560u, 5580u, 5600u, 5620u, 5640u, 5660u, 5680u, 5700u, 5720u,
    5745u, 5765u, 5785u, 5805u, 5825u,
};

// A single channel sweep is not evidence that the whole band was scanned.
// Accessed under the Wi-Fi lock. Only completed wildcard sweeps can satisfy
// later requests. Keep the existing 20-second limit and use no heap storage.
struct ScanCoverage {
    static_assert(kDefaultScanFreqCount <= 64u, "coverage mask size");
    uint64_t completed[kDefaultScanFreqCount];
    uint64_t pending;

    static uint64_t bit(uint32_t mhz) {
        for (uint32_t i = 0; i < kDefaultScanFreqCount; ++i)
            if (kDefaultScanFreqs[i] == mhz) return 1ULL << i;
        return 0;
    }
    void clear() {
        memset(completed, 0, sizeof(completed));
        pending = 0;
    }
    void begin(const uint32_t *freqs, uint32_t count, bool wildcard) {
        pending = 0;
        if (!wildcard || !freqs || count > kScanMaxFreqs) return;
        for (uint32_t i = 0; i < count; ++i) pending |= bit(freqs[i]);
    }
    void finish(bool successful, uint64_t now) {
        if (successful) {
            for (uint32_t i = 0; i < kDefaultScanFreqCount; ++i)
                if (pending & (1ULL << i)) completed[i] = now;
        }
        pending = 0;
    }
    bool covers(const uint32_t *freqs, uint32_t count, uint64_t now) const {
        if (!count) { freqs = kDefaultScanFreqs; count = kDefaultScanFreqCount; }
        if (!freqs || count > kScanMaxFreqs) return false;
        for (uint32_t i = 0; i < count; ++i) {
            const uint64_t mask = bit(freqs[i]);
            if (!mask) return false;
            const uint64_t seen = completed[__builtin_ctzll(mask)];
            if (!seen || now < seen || now - seen >= 20000ULL) return false;
        }
        return true;
    }
};

struct ScanMultipleParsed {
    uint32_t named;
    uint32_t wildcard;
    uint32_t scanType;
    uint8_t  length[kScanMultipleSsidMax];
    uint8_t  ssid[kScanMultipleSsidMax][32];
};

inline bool parseScanMultiple(const uint8_t *req, size_t size, ScanMultipleParsed *out) {
    if (!req || !out) return false;
    memset(out, 0, sizeof(*out));
    if (size < kScanMultipleTypeOff + 4u) return false;
    const uint32_t count = scanRdU32(req + kScanMultipleSsidCountOff);
    if (count > kScanMultipleSsidMax) return false;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *ent = req + kScanMultipleSsidsOff + i * kScanMultipleSsidEntrySz;
        const uint32_t len = scanRdU32(ent + 4u);
        if (len > 32u) return false;
        if (len == 0u) {
            out->wildcard = 1u;
            continue;
        }
        out->length[out->named] = static_cast<uint8_t>(len);
        memcpy(out->ssid[out->named], ent + 8u, len);
        out->named++;
    }
    out->scanType = scanRdU32(req + kScanMultipleTypeOff);
    return true;
}

inline void pickScanMultipleTarget(const ScanMultipleParsed &s, const uint8_t **ssid, uint32_t *len) {
    if (s.named == 1u && !s.wildcard) {
        *ssid = s.ssid[0];
        *len  = s.length[0];
        return;
    }
    *ssid = nullptr;
    *len  = 0u;
}

inline uint32_t parseScanFrequencies(const uint8_t *req, size_t size,
                                     uint32_t countOff, uint32_t listOff,
                                     uint32_t outMhz[kScanMaxFreqs]) {
    if (!req || size < static_cast<size_t>(countOff) + 4u) return 0u;
    const uint32_t count = scanRdU32(req + countOff);
    if (count == 0u || count > kScanMaxChansRead ||
        size < static_cast<size_t>(listOff) + static_cast<size_t>(count) * kScanChanEntrySz) {
        return 0u;
    }
    uint32_t n = 0u;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *ent = req + listOff + i * kScanChanEntrySz;
        const uint32_t mhz = channelToMhz(scanRdU32(ent + 4u), scanRdU32(ent + 8u));
        if (!mhz) continue;
        bool dup = false;
        for (uint32_t k = 0; k < n; ++k) {
            if (outMhz[k] == mhz) { dup = true; break; }
        }
        if (dup) continue;
        if (n >= kScanMaxFreqs) return 0u; // fall back to full sweep
        outMhz[n++] = mhz;
    }
    return n;
}

// Truncate an 802.11 IE stream strictly on TLV boundaries so CoreWLAN never sees a half-TLV.
inline uint32_t trimIeToBoundary(const uint8_t *ies, uint32_t len, uint32_t cap) {
    if (!ies || len == 0u || cap < 2u) return 0u;
    const uint32_t lim = len < cap ? len : cap;
    uint32_t off = 0u;
    while (off + 2u <= lim) {
        uint32_t elemLen = 2u + static_cast<uint32_t>(ies[off + 1u]);
        if (off + elemLen > lim) break;
        off += elemLen;
    }
    return off;
}

inline void stampScanResult(ScanResult &r, const uint8_t *ies, uint32_t ieLen,
                            uint32_t ageMs, uint64_t nowNs, uint32_t reqBytes) {
    uint16_t room = 0u;
    if (reqBytes > kScanElementsOff) {
        uint32_t avail = reqBytes - kScanElementsOff;
        room = static_cast<uint16_t>(avail < kScanElementsMax ? avail : kScanElementsMax);
    }
    uint16_t copyLen = static_cast<uint16_t>(ieLen < room ? ieLen : room);
    r.age_ms = ageMs;
    const uint64_t ageNs = static_cast<uint64_t>(ageMs) * 1000000ULL;
    r.timestamp = nowNs > ageNs ? nowNs - ageNs : 0ULL;
    r.elements_length = copyLen;
    if (copyLen > 0u && ies) memcpy(r.elements, ies, copyLen);
}

} // namespace opd2515_a80211
