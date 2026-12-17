// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C++17 (zero XNU dependency) Apple AWDL L2 wire protocol engine for OPD2515 WCN7750.
//
// Shared directly between kernel driver (Opd2515Wifi.cpp / Opd2515WifiAwdl.cpp) and
// Mac host ASan+UBSan unit test suite (tests/awdl_host_test.cpp) — single source of truth.
//
// Covers:
//   - AWDL PSF/MIF 802.11 Management Action frame codec (Category 0x7f, OUI 00:17:f2, Type 0x08)
//   - Sync Params (0x04), ChanSeq (0x05), Election v1/v2 (0x0b/0x17), DataPathState (0x0c), Version (0x15)
//   - 802.11 QoS-Data RAW (ToDS=0, FromDS=0, BSSID 00:25:00:ff:94:73, LLC/SNAP 00:17:f2:08:00) <-> Ethernet
//   - QTimer/CNTVCT_EL0 calibrated 64-bit TSF clock + 32-bit RX TSF wrap reconstruction + 16-slot AW schedule
//   - Election tree & bounded 16-slot LRU peer table with explicit aging & zero-silence drop counters
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace opd2515_awdl {

// ---- Hardware / WCN7750 hard-boundary invariants ----
// Verified from wpss_seg06.elf @ 0xc03ee950 / 0xc03e34c4..0xc03e36d0 / 0xc03ea7f4:
//   WMI_VDEV_TYPE_AP   = 1 (opmode=2): allocates vdev+0x210, schedules radio on VDEV_START,
//                                      skips beacon TX when no BCN_TMPL is sent, multi-peer RAW!
//   WMI_VDEV_TYPE_IBSS = 3 (opmode=0): omits vdev+0x210 allocator -> NULL deref at 0xc03ea7f8 in VDEV_UP!
//   WMI_VDEV_TYPE_OCB  = 6           : HARD ASSERTION at 0xc03ee9f8 in VDEV_CREATE!
constexpr uint32_t kWmiVdevTypeAp   = 1u;
constexpr uint32_t kWmiVdevTypeIbss = 3u;
constexpr uint32_t kWmiVdevTypeOcb  = 6u;

inline constexpr bool isAllowedAwdlVdevType(uint32_t vdevType) {
    return vdevType == kWmiVdevTypeAp && vdevType != kWmiVdevTypeOcb && vdevType != kWmiVdevTypeIbss;
}
static_assert(isAllowedAwdlVdevType(kWmiVdevTypeAp), "AWDL must use WMI_VDEV_TYPE_AP (1, beaconless RAW)");
static_assert(!isAllowedAwdlVdevType(kWmiVdevTypeIbss), "WMI_VDEV_TYPE_IBSS (3) NULL-derefs vdev+0x210 in VDEV_UP");
static_assert(!isAllowedAwdlVdevType(kWmiVdevTypeOcb), "WMI_VDEV_TYPE_OCB (6) crashes WPSS");

// ---- AWDL Wire Constants ----
constexpr uint8_t  kAwdlBssid[6]     = { 0x00u, 0x25u, 0x00u, 0xffu, 0x94u, 0x73u };
constexpr uint8_t  kAwdlBcast[6]     = { 0xffu, 0xffu, 0xffu, 0xffu, 0xffu, 0xffu };
constexpr uint8_t  kAwdlOui[3]       = { 0x00u, 0x17u, 0xf2u };
constexpr uint8_t  kAwdlLlcSnap[8]   = { 0xaau, 0xaau, 0x03u, 0x00u, 0x17u, 0xf2u, 0x08u, 0x00u };

constexpr uint8_t  kAwdlCategoryVendor = 0x7fu;
constexpr uint8_t  kAwdlType           = 0x08u;
constexpr uint8_t  kAwdlVersion10      = 0x10u;
constexpr uint8_t  kAwdlSubtypePsf     = 0x00u;
constexpr uint8_t  kAwdlSubtypeMif     = 0x03u;

constexpr uint16_t kAwdlDataMagicLe    = 0x0403u; // Apple AWDL_DATA_HEAD (wire bytes 0x03, 0x04)
constexpr uint32_t kAwdlAfHdrLen       = 16u;
constexpr uint32_t kAwdl80211MgmtHdr   = 24u;
constexpr uint32_t kAwdl80211QosHdr    = 26u;
constexpr uint32_t kAwdlRawDataHdrLen  = 26u + 8u + 8u; // 802.11 QoS(26) + LLC/SNAP(8) + AWDL Data(8) = 42 B

constexpr uint32_t kAwdlTuUs           = 1024u;
constexpr uint32_t kAwdlAwPeriodTu     = 16u;
constexpr uint32_t kAwdlAwUs           = kAwdlAwPeriodTu * kAwdlTuUs; // 16384 us
constexpr uint32_t kAwdlEawSlots       = 16u;
constexpr uint32_t kAwdlAwsPerSlot     = 4u;                          // step_count = 3 => 4 AWs = 64 TU
constexpr uint32_t kAwdlSlotUs         = kAwdlAwUs * kAwdlAwsPerSlot; // 65536 us
constexpr uint32_t kAwdlMaxPeers       = 16u;
constexpr uint32_t kAwdlPeerTimeoutMs  = 20000u;

// AWDL TLV Types (3-byte header: u8 type, le16 len) — Apple AWDL / OWL verified wire IDs
constexpr uint8_t kTlvSsthReq          = 0x00u;
constexpr uint8_t kTlvServiceReq       = 0x01u;
constexpr uint8_t kTlvServiceResp      = 0x02u;
constexpr uint8_t kTlvSyncParams       = 0x04u; // 73 B (33 B fixed + 38 B embedded ChanSeq + 2 B pad)
constexpr uint8_t kTlvElectionV1       = 0x05u; // 21 B (NOT ChanSeq!)
constexpr uint8_t kTlvServiceParams    = 0x06u; // 9 B
constexpr uint8_t kTlvHtCaps           = 0x07u; // 8 B
constexpr uint8_t kTlvDataPathState    = 0x0cu; // 15 B
constexpr uint8_t kTlvArpa             = 0x10u; // hostname
constexpr uint8_t kTlvVhtCaps          = 0x11u; // IEEE 802.11 container
constexpr uint8_t kTlvChanSeq          = 0x12u; // 41 B (38 B ChanSeq + 3 B pad)
constexpr uint8_t kTlvSyncTree         = 0x14u; // 6 B * depth
constexpr uint8_t kTlvVersion          = 0x15u; // 2 B
constexpr uint8_t kTlvNanSync          = 0x17u; // NAN sync (NOT ElectionV2!)
constexpr uint8_t kTlvElectionV2       = 0x18u; // 40 B

// AWDL Channel Sequence Encoding (struct awdl_chanseq.encoding)
constexpr uint8_t kChanEncSimple       = 0u; // 1 B/slot: {chan}
constexpr uint8_t kChanEncLegacy       = 1u; // 2 B/slot: {flags, chan}
constexpr uint8_t kChanEncOpClass      = 3u; // 2 B/slot: {chan, opclass}

// ---- Endian Helpers ----
inline uint16_t rdLe16(const uint8_t *p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}
inline uint32_t rdLe32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
inline uint16_t rdBe16(const uint8_t *p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}
inline void wrLe16(uint8_t *p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
}
inline void wrLe32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
    p[2] = static_cast<uint8_t>(v >> 16);
    p[3] = static_cast<uint8_t>(v >> 24);
}
inline void wrBe16(uint8_t *p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v >> 8);
    p[1] = static_cast<uint8_t>(v);
}

inline void deriveAwdlMac(const uint8_t en0Mac[6], uint8_t out[6]) {
    memcpy(out, en0Mac, 6u);
    out[0] = static_cast<uint8_t>(((out[0] ^ 0x04u) & 0xfcu) | 0x02u);
}

inline uint32_t chanToFreqMhz(uint8_t ch) {
    if (ch >= 1u && ch <= 13u) return 2407u + static_cast<uint32_t>(ch) * 5u;
    if (ch == 14u) return 2484u;
    if (ch >= 36u && ch <= 177u) return 5000u + static_cast<uint32_t>(ch) * 5u;
    return 0u;
}

inline uint8_t freqMhzToChan(uint32_t mhz) {
    if (mhz >= 2412u && mhz <= 2472u) return static_cast<uint8_t>((mhz - 2407u) / 5u);
    if (mhz == 2484u) return 14u;
    if (mhz >= 5180u && mhz <= 5885u) return static_cast<uint8_t>((mhz - 5000u) / 5u);
    return 0u;
}

inline uint8_t chanToOpClass(uint8_t ch) {
    // Matches Apple AWDL / OWL CHAN_OPCLASS_* (ch 6 -> 0x51/81, ch 44/149 -> 0x80/128)
    if (ch >= 1u && ch <= 13u) return 81u;
    if (ch >= 36u && ch <= 48u) return 128u;
    if (ch >= 149u && ch <= 165u) return 128u;
    if (ch >= 52u && ch <= 64u) return 118u;
    if (ch >= 100u && ch <= 144u) return 121u;
    return 81u;
}

inline uint8_t decodeLegacyChanEntry(uint8_t flags, uint8_t chan) {
    if (chan == 0u) return 0u;
    if (chanToFreqMhz(chan) != 0u) {
        // Apple macOS 27 40 MHz center channels in legacy encoding:
        //   0x1d 0x97 (center 151, lower) -> primary 149
        //   0x1e 0x36 (center 54, upper)  -> primary 56
        if (chan == 151u) return 149u;
        if (chan == 159u) return 157u;
        if (chan == 38u)  return 36u;
        if (chan == 46u)  return 44u;
        if (chan == 54u)  return (flags & 0x02u) ? 56u : 52u;
        if (chan == 62u)  return (flags & 0x02u) ? 64u : 60u;
        return chan;
    }
    return 0u;
}

inline bool parseAwdlChanSeqBody(const uint8_t *cs, uint32_t csLen,
                                 uint8_t outSeq[16], uint8_t *outCnt,
                                 uint8_t *outEnc, uint8_t *outStep) {
    if (!cs || csLen < 6u) return false;
    uint8_t cnt = static_cast<uint8_t>(cs[0] + 1u);
    if (cnt > 16u) cnt = 16u;
    uint8_t enc = cs[1];
    if (outCnt)  *outCnt  = cnt;
    if (outEnc)  *outEnc  = enc;
    if (outStep) *outStep = cs[3];
    memset(outSeq, 0, 16u);
    if (enc == kChanEncSimple) {
        for (uint8_t i = 0; i < cnt && (6u + i) < csLen; ++i) {
            outSeq[i] = cs[6u + i];
        }
        return true;
    }
    if (enc == kChanEncLegacy) {
        // 2 B/slot: {flags, chan_num}
        for (uint8_t i = 0; i < cnt && (6u + i * 2u + 1u) < csLen; ++i) {
            outSeq[i] = decodeLegacyChanEntry(cs[6u + i * 2u], cs[6u + i * 2u + 1u]);
        }
        return true;
    }
    if (enc == kChanEncOpClass) {
        // 2 B/slot: {chan_num, opclass}
        for (uint8_t i = 0; i < cnt && (6u + i * 2u + 1u) < csLen; ++i) {
            uint8_t ch = cs[6u + i * 2u];
            outSeq[i] = chanToFreqMhz(ch) ? ch : 0u;
        }
        return true;
    }
    return false;
}

inline void fillCountryChanSeq(const char cc[2], uint8_t seq[16], uint8_t *masterCh, uint8_t *secCh) {
    char c0 = cc ? cc[0] : 'C';
    char c1 = cc ? cc[1] : 'N';
    uint8_t pri = 149u;
    uint8_t sec = 6u;
    if ((c0 == 'U' && c1 == 'S') || (c0 == 'C' && c1 == 'A')) {
        pri = 44u;
        sec = 149u;
    } else if ((c0 == 'D' && c1 == 'E') || (c0 == 'G' && c1 == 'B') ||
               (c0 == 'F' && c1 == 'R') || (c0 == 'J' && c1 == 'P') ||
               (c0 == 'E' && c1 == 'U')) {
        pri = 44u;
        sec = 6u;
    }
    if (masterCh) *masterCh = pri;
    if (secCh) *secCh = sec;
    if (seq) {
        // Exact Apple macOS 27 production high-throughput MCC-balanced schedule observed in Host Mac wifip2pd:
        //   [pri, pri, pri, pri, pri, pri, 0, 0, sec, pri, pri, pri, pri, pri, 0, 0]
        // Gives 11/16 (68.75%) VHT80 airtime on primary ch 149 (3.7x vs 3/16) while preserving 4/16 (25%)
        // off-slots (6,7,14,15) for single-MAC MCC en0 traffic and slot 8 on secondary social ch 6.
        memset(seq, 0, 16u);
        for (uint32_t i = 0u; i <= 5u; ++i)  seq[i] = pri;
        seq[8] = sec;
        for (uint32_t i = 9u; i <= 13u; ++i) seq[i] = pri;
    }
}

// ---- Zero-Silence Drop & Diagnostic Counters ----
struct AwdlDropCounters {
    uint32_t afShort = 0u;
    uint32_t afBadOui = 0u;
    uint32_t afSelfLoop = 0u;
    uint32_t afTruncTlv = 0u;
    uint32_t dataTxBadLen = 0u;
    uint32_t dataTxCap = 0u;
    uint32_t dataRxShort = 0u;
    uint32_t dataRxNotData = 0u;
    uint32_t dataRxBadDs = 0u;
    uint32_t dataRxBadLlc = 0u;
    uint32_t dataRxBadMagic = 0u;
    uint32_t dataRxCap = 0u;
    uint32_t dataRxAmsdu = 0u;
    uint32_t dataRxQosPad = 0u;
    uint32_t dataRxOuterSnap = 0u;
    uint32_t dataRxFcsTrim = 0u;
    uint32_t peerTableEvict = 0u;
};

// ---- 1. AWDL Action Frame Parser & Builder ----
inline bool isAwdlActionBody(const uint8_t *body, uint32_t len) {
    if (!body || len < kAwdlAfHdrLen) return false;
    return body[0] == kAwdlCategoryVendor &&
           body[1] == kAwdlOui[0] && body[2] == kAwdlOui[1] && body[3] == kAwdlOui[2] &&
           body[4] == kAwdlType && body[5] != 0x00u;
}

inline bool isAwdlActionFrame80211(const uint8_t *frm, uint32_t len) {
    if (!frm || len < kAwdl80211MgmtHdr + kAwdlAfHdrLen) return false;
    if ((frm[0] & 0xfcu) != 0xd0u) return false; // Mgmt Action (type=0, subtype=0xd)
    return isAwdlActionBody(frm + kAwdl80211MgmtHdr, len - kAwdl80211MgmtHdr);
}

struct ParsedAwdlAction {
    bool     valid = false;
    uint8_t  version = 0u;
    uint8_t  subtype = 0u; // 0=PSF, 3=MIF
    uint8_t  srcMac[6] = {};
    uint8_t  bssid[6] = {};
    uint32_t phyTxTime = 0u;
    uint32_t targetTxTime = 0u;

    // Sync Params (0x04)
    bool     hasSyncParams = false;
    uint8_t  nextAwChan = 0u;
    uint16_t txDownCounter = 0u;
    uint8_t  masterChan = 0u;
    uint8_t  guardTime = 0u;
    uint16_t awPeriod = 16u;
    uint16_t afPeriod = 110u;
    uint8_t  masterAddr[6] = {};
    uint8_t  presenceMode = 4u;
    uint16_t nextAwSeq = 0u;

    // Channel Sequence (0x05)
    bool     hasChanSeq = false;
    uint8_t  chanSeqCount = 0u;
    uint8_t  chanSeqEncoding = 0u;
    uint8_t  chanSeqStep = 3u;
    uint8_t  chanSeq[16] = {};

    // Election (0x17 v2 preferred, fallback 0x0b v1)
    bool     hasElection = false;
    uint8_t  topMaster[6] = {};
    uint32_t topMasterMetric = 0u;
    uint32_t selfMetric = 0u;
    uint32_t distToMaster = 0u;
    uint32_t masterCounter = 0u;

    // Version (0x15)
    bool     hasVersion = false;
    uint8_t  peerVer = 0u;
    uint8_t  devClass = 0u;

    // Service TLVs present
    bool     hasServiceResp = false;
    bool     hasServiceParams = false;
    uint32_t tlvCount = 0u;
};

inline bool parseAwdlActionBody(const uint8_t *body, uint32_t len,
                                const uint8_t srcMac[6], const uint8_t bssid[6],
                                ParsedAwdlAction *out, AwdlDropCounters *drops = nullptr) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    out->awPeriod = 16u;
    out->afPeriod = 110u;
    out->presenceMode = 4u;
    out->chanSeqStep = 3u;
    if (!body || len < kAwdlAfHdrLen) {
        if (drops) drops->afShort++;
        return false;
    }
    if (!isAwdlActionBody(body, len)) {
        if (drops) drops->afBadOui++;
        return false;
    }
    out->version      = body[5];
    out->subtype      = body[6];
    out->phyTxTime    = rdLe32(body + 8u);
    out->targetTxTime = rdLe32(body + 12u);
    if (srcMac) memcpy(out->srcMac, srcMac, 6u);
    if (bssid)  memcpy(out->bssid, bssid, 6u);

    uint32_t pos = kAwdlAfHdrLen;
    while (pos + 3u <= len) {
        uint8_t  tType = body[pos];
        uint16_t tLen  = rdLe16(body + pos + 1u);
        pos += 3u;
        if (pos + tLen > len) {
            if (drops) drops->afTruncTlv++;
            break;
        }
        const uint8_t *val = body + pos;
        out->tlvCount++;

        switch (tType) {
        case kTlvSyncParams:
            if (tLen >= 31u) {
                out->hasSyncParams = true;
                out->nextAwChan    = val[0];
                out->txDownCounter = rdLe16(val + 1u);
                out->masterChan    = val[3] ? val[3] : val[0];
                out->guardTime     = val[4];
                out->awPeriod      = rdLe16(val + 5u);
                out->afPeriod      = rdLe16(val + 7u);
                memcpy(out->masterAddr, val + 21u, 6u);
                out->presenceMode  = val[27];
                out->nextAwSeq     = rdLe16(val + 29u);
                // macOS 27 / Apple AWDL embeds struct awdl_chanseq at +33 inside TLV 0x04 (total 73 B)
                if (tLen >= 39u) {
                    if (parseAwdlChanSeqBody(val + 33u, tLen - 33u,
                                             out->chanSeq, &out->chanSeqCount,
                                             &out->chanSeqEncoding, &out->chanSeqStep)) {
                        out->hasChanSeq = true;
                    }
                }
            }
            break;

        case kTlvChanSeq:
            if (tLen >= 6u) {
                if (parseAwdlChanSeqBody(val, tLen,
                                         out->chanSeq, &out->chanSeqCount,
                                         &out->chanSeqEncoding, &out->chanSeqStep)) {
                    out->hasChanSeq = true;
                }
            }
            break;

        case kTlvElectionV1:
            // struct awdl_election_params_tlv payload (21 B):
            // +0 flags(1), +1 id(2), +3 distancetop(1), +4 unk(1), +5 top_master(6), +11 top_metric(4), +15 self_metric(4), +19 pad(2)
            if (!out->hasElection && tLen >= 19u) {
                out->hasElection     = true;
                out->distToMaster    = val[3];
                memcpy(out->topMaster, val + 5u, 6u);
                out->topMasterMetric = rdLe32(val + 11u);
                out->selfMetric      = rdLe32(val + 15u);
            }
            break;

        case kTlvElectionV2:
            if (tLen >= 28u) {
                out->hasElection     = true;
                memcpy(out->topMaster, val + 0u, 6u);
                out->masterCounter   = rdLe32(val + 12u);
                out->distToMaster    = rdLe32(val + 16u);
                out->topMasterMetric = rdLe32(val + 20u);
                out->selfMetric      = rdLe32(val + 24u);
            }
            break;

        case kTlvVersion:
            if (tLen >= 2u) {
                out->hasVersion = true;
                out->peerVer    = val[0];
                out->devClass   = val[1];
            }
            break;

        case kTlvServiceResp:
            out->hasServiceResp = true;
            break;

        case kTlvServiceParams:
            out->hasServiceParams = true;
            break;

        default:
            break;
        }
        pos += tLen;
    }

    out->valid = true;
    return true;
}

struct AwdlBuildActionParams {
    uint8_t        subtype = kAwdlSubtypePsf;
    const uint8_t *dstMac = kAwdlBcast;
    const uint8_t *srcMac = nullptr;
    const uint8_t *bssid = kAwdlBssid;
    uint16_t       seq80211 = 0u;
    uint32_t       phyTxTimeUs = 0u;
    uint32_t       targetTxTimeUs = 0u;
    uint8_t        masterChan = 149u;
    uint8_t        nextAwChan = 149u;
    uint16_t       txDownCounter = 0u;
    uint16_t       remainingAwLen = 0u;
    uint16_t       nextAwSeq = 0u;
    uint8_t        chanSeq[16] = {};
    uint8_t        topMaster[6] = {};
    uint8_t        syncAddr[6] = {};
    uint32_t       topMasterMetric = 60u;
    uint32_t       selfMetric = 60u;
    uint32_t       distToMaster = 0u;
    uint32_t       masterCounter = 0u;
    uint32_t       selfCounter = 0u;
    char           country[2] = {'C', 'N'};
    const uint8_t *serviceParamsVal = nullptr;
    uint16_t       serviceParamsLen = 0u;
    const uint8_t *extraTlvs = nullptr;
    uint32_t       extraTlvsLen = 0u;
};

// Locate the first TLV of `wantType` in a packed [u8 type, u16le len, val[len]] buffer.
inline bool findAwdlTlv(const uint8_t *tlvs, uint32_t len, uint8_t wantType,
                        const uint8_t **outVal, uint16_t *outLen) {
    if (!tlvs || len < 3u) return false;
    uint32_t pos = 0u;
    while (pos + 3u <= len) {
        uint8_t  tt = tlvs[pos];
        uint16_t tl = rdLe16(tlvs + pos + 1u);
        pos += 3u;
        if (pos + tl > len) break;
        if (tt == wantType) {
            if (outVal) *outVal = tlvs + pos;
            if (outLen) *outLen = tl;
            return true;
        }
        pos += tl;
    }
    return false;
}

inline uint32_t appendAwdlTlv(uint8_t *buf, uint32_t pos, uint32_t cap,
                              uint8_t type, const uint8_t *val, uint16_t len) {
    if (pos + 3u + len > cap) return 0u;
    buf[pos] = type;
    wrLe16(buf + pos + 1u, len);
    if (len > 0u && val) memcpy(buf + pos + 3u, val, len);
    return pos + 3u + len;
}

inline void fillOpClassChanSeqBytes(uint8_t out[38], const uint8_t chanSeq[16]) {
    memset(out, 0, 38u);
    out[0] = 15u;             // count - 1 = 15 (16 slots)
    out[1] = kChanEncOpClass; // encoding = 3 (OPCLASS: {chan, opclass})
    out[2] = 0u;              // duplicate_count
    out[3] = 3u;              // step_count = 3 (4 AWs per slot)
    out[4] = 0xffu;           // fill_channel = 0xffff
    out[5] = 0xffu;
    for (uint32_t i = 0; i < 16u; ++i) {
        uint8_t ch = chanSeq[i];
        out[6u + i * 2u]      = ch;
        out[6u + i * 2u + 1u] = ch ? chanToOpClass(ch) : 0u;
    }
}

inline uint32_t buildAwdlActionFrame80211(uint8_t *out, uint32_t cap, const AwdlBuildActionParams &p) {
    if (!out || !p.srcMac || cap < 360u) return 0u;
    const uint8_t *da = p.dstMac ? p.dstMac : kAwdlBcast;
    const uint8_t *bssid = p.bssid ? p.bssid : kAwdlBssid;

    // 1. 24B 802.11 Management Action header
    memset(out, 0, kAwdl80211MgmtHdr);
    out[0] = 0xd0u; // Mgmt Action
    out[1] = 0x00u;
    memcpy(out + 4u, da, 6u);
    memcpy(out + 10u, p.srcMac, 6u);
    memcpy(out + 16u, bssid, 6u);
    wrLe16(out + 22u, static_cast<uint16_t>((p.seq80211 & 0x0fffu) << 4));

    // 2. 16B AWDL Action Frame header
    uint32_t pos = kAwdl80211MgmtHdr;
    out[pos + 0u] = kAwdlCategoryVendor;
    out[pos + 1u] = kAwdlOui[0];
    out[pos + 2u] = kAwdlOui[1];
    out[pos + 3u] = kAwdlOui[2];
    out[pos + 4u] = kAwdlType;
    out[pos + 5u] = kAwdlVersion10;
    out[pos + 6u] = p.subtype;
    out[pos + 7u] = 0x00u;
    wrLe32(out + pos + 8u, p.phyTxTimeUs);
    wrLe32(out + pos + 12u, p.targetTxTimeUs);
    pos += kAwdlAfHdrLen;

    uint8_t cseqBody[38];
    fillOpClassChanSeqBytes(cseqBody, p.chanSeq);

    // 3. TLV 0x04: Synchronization Parameters (73 bytes: 33 B fixed + 38 B embedded ChanSeq + 2 B pad)
    uint8_t sync[73] = {};
    sync[0] = p.nextAwChan ? p.nextAwChan : p.masterChan;
    wrLe16(sync + 1u, p.txDownCounter);
    sync[3] = p.masterChan;
    sync[4] = 0u; // guard_time
    wrLe16(sync + 5u, static_cast<uint16_t>(kAwdlAwPeriodTu));
    wrLe16(sync + 7u, 110u); // af_period
    wrLe16(sync + 9u, 0x1800u);
    wrLe16(sync + 11u, static_cast<uint16_t>(kAwdlAwPeriodTu));
    wrLe16(sync + 13u, static_cast<uint16_t>(kAwdlAwPeriodTu));
    wrLe16(sync + 15u, p.remainingAwLen);
    sync[17] = 3u; sync[18] = 3u; sync[19] = 3u; sync[20] = 3u;
    memcpy(sync + 21u, p.topMaster, 6u);
    sync[27] = 4u; // presence_mode
    sync[28] = 0u;
    wrLe16(sync + 29u, p.nextAwSeq);
    wrLe16(sync + 31u, p.nextAwSeq); // ap_alignment = next_aw_seq (matches OWL)
    memcpy(sync + 33u, cseqBody, 38u);
    sync[71] = 0u; sync[72] = 0u;
    pos = appendAwdlTlv(out, pos, cap, kTlvSyncParams, sync, sizeof(sync));
    if (!pos) return 0u;

    // 4. TLV 0x05: Election Parameters v1 (21 bytes)
    uint8_t el1[21] = {};
    el1[3] = static_cast<uint8_t>(p.distToMaster & 0xffu);
    memcpy(el1 + 5u, p.topMaster, 6u);
    wrLe32(el1 + 11u, p.topMasterMetric);
    wrLe32(el1 + 15u, p.selfMetric);
    pos = appendAwdlTlv(out, pos, cap, kTlvElectionV1, el1, sizeof(el1));
    if (!pos) return 0u;

    // 5. TLV 0x12: Channel Sequence (41 bytes: 38 B ChanSeq + 3 B pad)
    uint8_t cseqTlv[41] = {};
    memcpy(cseqTlv, cseqBody, 38u);
    pos = appendAwdlTlv(out, pos, cap, kTlvChanSeq, cseqTlv, sizeof(cseqTlv));
    if (!pos) return 0u;

    // 6. TLV 0x18: Election Parameters v2 (40 bytes)
    uint8_t el2[40] = {};
    memcpy(el2 + 0u, p.topMaster, 6u);
    const bool hasSyncAddr = (p.syncAddr[0] | p.syncAddr[1] | p.syncAddr[2] |
                              p.syncAddr[3] | p.syncAddr[4] | p.syncAddr[5]) != 0u;
    memcpy(el2 + 6u, hasSyncAddr ? p.syncAddr : p.topMaster, 6u);
    wrLe32(el2 + 12u, p.masterCounter);
    wrLe32(el2 + 16u, p.distToMaster);
    wrLe32(el2 + 20u, p.topMasterMetric);
    wrLe32(el2 + 24u, p.selfMetric);
    wrLe32(el2 + 36u, p.selfCounter ? p.selfCounter : p.masterCounter);
    pos = appendAwdlTlv(out, pos, cap, kTlvElectionV2, el2, sizeof(el2));
    if (!pos) return 0u;

    // 7. TLV 0x06: Service Parameters — preserve wifip2pd's exact SUI + SSTH on BOTH PSF & MIF!
    // Never emit a zeroed 0x06 when serviceParamsVal (or extraTlvs's 0x06) carries a real SUI,
    // otherwise Apple IO80211AWDLPeer sees SUI oscillate N <-> 0 and ages out _airdrop._tcp!
    const uint8_t *svcVal = p.serviceParamsVal;
    uint16_t       svcLen = p.serviceParamsLen;
    if (!svcVal && p.extraTlvs && p.extraTlvsLen >= 3u) {
        (void)findAwdlTlv(p.extraTlvs, p.extraTlvsLen, kTlvServiceParams, &svcVal, &svcLen);
    }
    if (svcVal && svcLen >= 6u) {
        pos = appendAwdlTlv(out, pos, cap, kTlvServiceParams, svcVal, svcLen);
    } else {
        uint8_t svcP[9] = {};
        pos = appendAwdlTlv(out, pos, cap, kTlvServiceParams, svcP, sizeof(svcP));
    }
    if (!pos) return 0u;

    // 8. TLV 0x07: HT Capabilities (8 bytes, on MIF) — Apple 0x11ce caps + 2x2 MIMO (MCS 0..15)
    if (p.subtype == kAwdlSubtypeMif) {
        uint8_t ht[8] = {};
        wrLe16(ht + 2u, 0x11ceu);
        ht[4] = 0x1bu;
        ht[5] = 0xffu;
        ht[6] = 0xffu;
        pos = appendAwdlTlv(out, pos, cap, kTlvHtCaps, ht, sizeof(ht));
        if (!pos) return 0u;
    }

    // 9. TLV 0x14: Sync Tree (6 bytes if master, 12 bytes if child)
    uint8_t stree[12] = {};
    memcpy(stree, p.topMaster, 6u);
    uint16_t streeLen = 6u;
    if (memcmp(p.topMaster, p.srcMac, 6u) != 0) {
        memcpy(stree + 6u, p.srcMac, 6u);
        streeLen = 12u;
    }
    pos = appendAwdlTlv(out, pos, cap, kTlvSyncTree, stree, streeLen);
    if (!pos) return 0u;

    // 10. TLV 0x0c: Data Path State (15 bytes, exact OWL struct awdl_data_path_state_tlv)
    uint8_t dp[15] = {};
    wrLe16(dp + 0u, 0x8f24u); // flags: country + social + unicast + awdl_addr + ext_flags
    dp[2] = static_cast<uint8_t>(p.country[0]);
    dp[3] = static_cast<uint8_t>(p.country[1]);
    dp[4] = 0x00u; // NUL-terminated 2-char country code
    uint16_t socialBits = 0x0005u; // ch 6 (bit 0) | ch 149 (bit 2)
    if (p.masterChan == 44u) socialBits |= 0x0002u;
    wrLe16(dp + 5u, socialBits);
    memcpy(dp + 7u, p.srcMac, 6u);
    wrLe16(dp + 13u, 0x0000u); // ext_flags
    pos = appendAwdlTlv(out, pos, cap, kTlvDataPathState, dp, sizeof(dp));
    if (!pos) return 0u;

    // 11. TLV 0x15: Version (2 bytes: ver=0x42, devClass=0x01 macOS)
    const uint8_t ver[2] = { 0x42u, 0x01u };
    pos = appendAwdlTlv(out, pos, cap, kTlvVersion, ver, sizeof(ver));
    if (!pos) return 0u;

    // 12. Optional caller-provided service / DNS-SD TLVs (skip duplicate TLV 0x06 already emitted above)
    if (p.extraTlvs && p.extraTlvsLen > 0u) {
        uint32_t epos = 0u;
        while (epos + 3u <= p.extraTlvsLen) {
            uint8_t  tt = p.extraTlvs[epos];
            uint16_t tl = rdLe16(p.extraTlvs + epos + 1u);
            uint32_t rl = 3u + static_cast<uint32_t>(tl);
            if (epos + rl > p.extraTlvsLen) break;
            if (tt != kTlvServiceParams) {
                if (pos + rl > cap) return 0u;
                memcpy(out + pos, p.extraTlvs + epos, rl);
                pos += rl;
            }
            epos += rl;
        }
    }
    return pos;
}

inline bool extractEui64MacFromIpv6Eth(const uint8_t *eth, uint32_t len, uint8_t outMac[6]) {
    if (!eth || !outMac || len < 54u) return false;
    // EtherType == 0x86dd (IPv6) and version == 6
    if (eth[12] != 0x86u || eth[13] != 0xddu || (eth[14] >> 4) != 6u) return false;
    const uint8_t *src = eth + 22u; // 14B Eth + 8B IPv6 src offset
    // fe80::XXYY:ZZff:feAA:BBCC
    if (src[0] != 0xfeu || src[1] != 0x80u) return false;
    if (src[2] | src[3] | src[4] | src[5] | src[6] | src[7]) return false;
    if (src[11] != 0xffu || src[12] != 0xfeu) return false;
    uint8_t b0 = static_cast<uint8_t>(src[8] ^ 0x02u);
    if ((b0 & 1u) != 0u) return false; // reject multicast
    outMac[0] = b0;
    outMac[1] = src[9];
    outMac[2] = src[10];
    outMac[3] = src[13];
    outMac[4] = src[14];
    outMac[5] = src[15];
    return true;
}

// ---- 2. 802.11 QoS-Data RAW <-> Ethernet Frame Conversion ----
inline uint32_t encapEthToAwdlRaw80211(const uint8_t *eth, uint32_t ethLen,
                                       const uint8_t bssid[6], uint16_t seq80211, uint16_t awdlDataSeq,
                                       uint8_t *out, uint32_t outCap,
                                       AwdlDropCounters *drops = nullptr) {
    if (!eth || ethLen < 14u || ethLen > 1518u) {
        if (drops) drops->dataTxBadLen++;
        return 0u;
    }
    const uint32_t payloadLen = ethLen - 14u;
    const uint32_t total = kAwdlRawDataHdrLen + payloadLen;
    if (!out || outCap < total) {
        if (drops) drops->dataTxCap++;
        return 0u;
    }
    const uint8_t *useBssid = bssid ? bssid : kAwdlBssid;

    // 26B 802.11 QoS-Data header (ToDS=0, FromDS=0)
    memset(out, 0, kAwdl80211QosHdr);
    out[0] = 0x88u; // Type=Data(2), Subtype=QoS-Data(8)
    out[1] = 0x00u; // ToDS=0, FromDS=0
    memcpy(out + 4u,  eth + 0u, 6u);   // Addr1 = DA
    memcpy(out + 10u, eth + 6u, 6u);   // Addr2 = SA
    memcpy(out + 16u, useBssid, 6u);   // Addr3 = BSSID (00:25:00:ff:94:73)
    wrLe16(out + 22u, static_cast<uint16_t>((seq80211 & 0x0fffu) << 4));
    wrLe16(out + 24u, 0x0000u);        // QoS control: TID 0

    // 8B Apple AWDL LLC/SNAP
    memcpy(out + 26u, kAwdlLlcSnap, 8u);

    // 8B AWDL Data Header
    wrLe16(out + 34u, kAwdlDataMagicLe);
    wrLe16(out + 36u, awdlDataSeq);
    wrLe16(out + 38u, 0x0000u);
    out[40] = eth[12]; // EtherType BE16 (e.g. 0x86 0xdd)
    out[41] = eth[13];

    if (payloadLen > 0u) memcpy(out + 42u, eth + 14u, payloadLen);
    return total;
}

// Decapsulate one or more AWDL RAW 802.11 Data/QoS-Data/A-MSDU frames into Ethernet frames.
// Handles:
//   - Standard Data (24B) / QoS-Data (26B) + optional HTC/Order (+4B)
//   - Optional 2-byte HW QoS-header alignment padding before LLC/SNAP
//   - Optional 8-byte outer RFC-1042 SNAP+Length wrapper (`aa aa 03 00 00 00 <len_be16>`)
//     emitted by Apple macOS Wi-Fi on QoS-Data AWDL frames (exact inner length strips 4B FCS!)
//   - Trailing 4-byte 802.11 FCS trimming on direct IPv6 RAW frames (WCN7750 RX_DECAP_TYPE=0)
//   - 802.11n/ac QoS A-MSDU (QoS Control bit 7 = 0x80): 1..N subframes (DA[6]+SA[6]+Len[2]+LLC+AWDL+Payload)
inline bool hasRfc1042OuterSnap(const uint8_t *p, uint32_t avail, uint32_t *outInnerLen) {
    static constexpr uint8_t kRfc1042[6] = { 0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00 };
    if (avail < 8u + 16u) return false;
    if (memcmp(p, kRfc1042, 6u) != 0) return false;
    uint32_t innerLen = (static_cast<uint32_t>(p[6]) << 8) | p[7];
    if (innerLen < 16u || 8u + innerLen > avail) return false;
    if (memcmp(p + 8u, kAwdlLlcSnap, 8u) != 0) return false;
    if (outInnerLen) *outInnerLen = innerLen;
    return true;
}

template <typename EmitFn>
inline uint32_t decapAwdlRaw80211Multi(const uint8_t *raw, uint32_t rawLen,
                                       uint8_t *outEth, uint32_t outCap,
                                       AwdlDropCounters *drops, EmitFn &&emit) {
    if (!raw || rawLen < 24u + 16u) {
        if (drops) drops->dataRxShort++;
        return 0u;
    }
    uint8_t ftype = static_cast<uint8_t>((raw[0] >> 2) & 0x03u);
    uint8_t fsub  = static_cast<uint8_t>((raw[0] >> 4) & 0x0fu);
    if (ftype != 2u || (fsub != 0u && fsub != 8u)) {
        if (drops) drops->dataRxNotData++;
        return 0u;
    }
    // Must be IBSS / Ad-hoc (ToDS=0, FromDS=0)
    if ((raw[1] & 0x03u) != 0u) {
        if (drops) drops->dataRxBadDs++;
        return 0u;
    }
    uint32_t hdrLen = (fsub == 8u) ? 26u : 24u;
    if (raw[1] & 0x80u) hdrLen += 4u; // +Order/HTC field if present
    if (rawLen < hdrLen + 16u) {
        if (drops) drops->dataRxShort++;
        return 0u;
    }

    // Case A: QoS A-MSDU (QoS Control bit 7 == 0x80)
    if (fsub == 8u && (raw[24] & 0x80u) != 0u) {
        uint32_t pos = hdrLen;
        // Skip optional 2-byte HW QoS alignment padding if subframe header starts at +2
        if (pos + 16u + 16u <= rawLen &&
            memcmp(raw + pos + 14u, kAwdlLlcSnap, 8u) != 0 &&
            memcmp(raw + pos + 16u, kAwdlLlcSnap, 8u) == 0) {
            pos += 2u;
            if (drops) drops->dataRxQosPad++;
        }
        uint32_t emitted = 0u;
        while (pos + 14u + 16u <= rawLen) {
            const uint8_t *sub = raw + pos;
            uint16_t subLen = static_cast<uint16_t>((static_cast<uint16_t>(sub[12]) << 8) | sub[13]);
            if (subLen < 16u || pos + 14u + subLen > rawLen) break;
            const uint8_t *llc = sub + 14u;
            uint32_t effSubLen = subLen;
            uint32_t outerInner = 0u;
            if (memcmp(llc, kAwdlLlcSnap, 8u) != 0 && hasRfc1042OuterSnap(llc, subLen, &outerInner)) {
                llc += 8u;
                effSubLen = outerInner;
                if (drops) drops->dataRxOuterSnap++;
            }
            if (memcmp(llc, kAwdlLlcSnap, 8u) == 0) {
                const uint8_t *awdlHdr = llc + 8u;
                if (awdlHdr[0] == 0x03u) {
                    const uint32_t payloadLen = effSubLen - 16u;
                    const uint32_t ethLen = 14u + payloadLen;
                    if (outEth && outCap >= ethLen) {
                        memcpy(outEth + 0u, sub + 0u, 6u); // Subframe DA
                        memcpy(outEth + 6u, sub + 6u, 6u); // Subframe SA
                        outEth[12] = awdlHdr[6];
                        outEth[13] = awdlHdr[7];
                        if (payloadLen > 0u) memcpy(outEth + 14u, awdlHdr + 8u, payloadLen);
                        if (drops) drops->dataRxAmsdu++;
                        emit(outEth, ethLen);
                        emitted++;
                    } else if (drops) {
                        drops->dataRxCap++;
                    }
                } else if (drops) {
                    drops->dataRxBadMagic++;
                }
            } else if (drops) {
                drops->dataRxBadLlc++;
            }
            uint32_t adv = (14u + static_cast<uint32_t>(subLen) + 3u) & ~3u;
            if (adv == 0u || pos + adv > rawLen) break;
            pos += adv;
        }
        if (emitted == 0u && drops && drops->dataRxBadLlc == 0u && drops->dataRxBadMagic == 0u) {
            drops->dataRxBadLlc++;
        }
        return emitted;
    }

    // Case B: Single MSDU (with optional 2-byte HW QoS alignment padding and/or 8B outer RFC-1042 SNAP+Len)
    uint32_t outerInnerLen = 0u;
    bool usedOuterSnap = false;
    if (hasRfc1042OuterSnap(raw + hdrLen, rawLen - hdrLen, &outerInnerLen)) {
        hdrLen += 8u;
        usedOuterSnap = true;
        if (drops) drops->dataRxOuterSnap++;
    } else if (fsub == 8u && rawLen >= hdrLen + 2u + 16u &&
               memcmp(raw + hdrLen, kAwdlLlcSnap, 8u) != 0) {
        if (memcmp(raw + hdrLen + 2u, kAwdlLlcSnap, 8u) == 0) {
            hdrLen += 2u;
            if (drops) drops->dataRxQosPad++;
        } else if (hasRfc1042OuterSnap(raw + hdrLen + 2u, rawLen - hdrLen - 2u, &outerInnerLen)) {
            hdrLen += 10u;
            usedOuterSnap = true;
            if (drops) { drops->dataRxQosPad++; drops->dataRxOuterSnap++; }
        }
    }
    const uint8_t *llc = raw + hdrLen;
    if (memcmp(llc, kAwdlLlcSnap, 8u) != 0) {
        if (drops) drops->dataRxBadLlc++;
        return 0u;
    }
    const uint8_t *awdlHdr = llc + 8u;
    // Apple AWDL data header: le16 0x0403 -> wire bytes 0x03, 0x04 (accept version byte 0x03)
    if (awdlHdr[0] != 0x03u) {
        if (drops) drops->dataRxBadMagic++;
        return 0u;
    }
    const uint32_t payloadOff = hdrLen + 16u;
    uint32_t payloadLen = usedOuterSnap ? (outerInnerLen - 16u) : (rawLen - payloadOff);
    // WCN7750 RX_DECAP_TYPE=0 (RAW) appends 4-byte 802.11 FCS to msduLen; trim exact 4B FCS on IPv6
    // when outer SNAP length was not present so full-MTU 1500B IPv6 frames stay <= 1514B Ethernet.
    if (!usedOuterSnap && awdlHdr[6] == 0x86u && awdlHdr[7] == 0xddu && payloadLen >= 44u) {
        const uint8_t *ip6 = raw + payloadOff;
        if ((ip6[0] >> 4) == 6u) {
            uint32_t ip6Total = 40u + ((static_cast<uint32_t>(ip6[4]) << 8) | ip6[5]);
            if (payloadLen == ip6Total + 4u) {
                payloadLen = ip6Total;
                if (drops) drops->dataRxFcsTrim++;
            }
        }
    }
    const uint32_t ethLen = 14u + payloadLen;
    if (!outEth || outCap < ethLen) {
        if (drops) drops->dataRxCap++;
        return 0u;
    }
    memcpy(outEth + 0u, raw + 4u, 6u);      // DA = Addr1
    memcpy(outEth + 6u, raw + 10u, 6u);     // SA = Addr2
    outEth[12] = awdlHdr[6];                // EtherType BE16
    outEth[13] = awdlHdr[7];
    if (payloadLen > 0u) memcpy(outEth + 14u, raw + payloadOff, payloadLen);
    emit(outEth, ethLen);
    return 1u;
}

inline uint32_t decapAwdlRaw80211ToEth(const uint8_t *raw, uint32_t rawLen,
                                       uint8_t *outEth, uint32_t outCap,
                                       AwdlDropCounters *drops = nullptr) {
    uint32_t lastLen = 0u;
    (void)decapAwdlRaw80211Multi(raw, rawLen, outEth, outCap, drops,
                                 [&](const uint8_t *, uint32_t ethLen) { lastLen = ethLen; });
    return lastLen;
}

// ---- 3. Calibrated TSF Clock & 16-Slot Schedule ----
struct AwdlTsfClock {
    bool     calibrated = false;
    uint64_t tsfAtCalUs = 0u;
    uint64_t cntvctAtCal = 0u;
    uint64_t cntfrqHz = 19200000ULL;

    void calibrate(uint64_t tsfUs, uint64_t cntvct, uint64_t cntfrq) {
        tsfAtCalUs  = tsfUs;
        cntvctAtCal = cntvct;
        cntfrqHz    = cntfrq ? cntfrq : 19200000ULL;
        calibrated  = true;
    }

    uint64_t nowTsfUs(uint64_t cntvct) const {
        if (!calibrated) return 0u;
        int64_t dticks = static_cast<int64_t>(cntvct - cntvctAtCal);
        // Avoid overflow: split integer seconds + remainder ticks
        int64_t sec = dticks / static_cast<int64_t>(cntfrqHz);
        int64_t rem = dticks % static_cast<int64_t>(cntfrqHz);
        int64_t dus = sec * 1000000LL + (rem * 1000000LL) / static_cast<int64_t>(cntfrqHz);
        return static_cast<uint64_t>(static_cast<int64_t>(tsfAtCalUs) + dus);
    }

    // Reconstruct 64-bit RX TSF from WMI_MGMT_RX 32-bit tsf_l32 using signed wrap delta (~71.58 min window).
    static uint64_t reconstructRxTsf64(uint32_t rxTsfL32, uint64_t refTsf64) {
        int32_t delta = static_cast<int32_t>(rxTsfL32 - static_cast<uint32_t>(refTsf64));
        return static_cast<uint64_t>(static_cast<int64_t>(refTsf64) + static_cast<int64_t>(delta));
    }

    static uint32_t awIndex(uint64_t tsfUs) {
        return static_cast<uint32_t>((tsfUs / kAwdlAwUs) & 0xffffu);
    }

    static uint32_t slotIndex(uint64_t tsfUs) {
        return static_cast<uint32_t>((tsfUs / kAwdlSlotUs) % kAwdlEawSlots);
    }

    static uint8_t activeChanForTsf(uint64_t tsfUs, const uint8_t chanSeq[16], uint8_t fallbackChan) {
        uint8_t ch = chanSeq[slotIndex(tsfUs)];
        return ch ? ch : fallbackChan;
    }
};

// ---- 4. Master Election & Bounded 16-Slot LRU Peer Table ----
inline int compareMac(const uint8_t a[6], const uint8_t b[6]) {
    return memcmp(a, b, 6u);
}

// Returns true if candidate (metricA, macA) outranks (metricB, macB) in AWDL master election.
inline bool electionOutranks(uint32_t metricA, const uint8_t macA[6],
                             uint32_t metricB, const uint8_t macB[6]) {
    if (metricA != metricB) return metricA > metricB;
    return compareMac(macA, macB) > 0;
}

struct AwdlPeerEntry {
    bool     inUse = false;
    uint8_t  mac[6] = {};
    uint64_t lastSeenMs = 0u;
    uint32_t rxPsfCount = 0u;
    uint32_t rxMifCount = 0u;
    int32_t  lastRssi = -50;
    uint32_t lastFreqMhz = 0u;
    uint8_t  masterChan = 0u;
    bool     hasChanSeq = false;
    uint8_t  chanSeq[16] = {};
    uint8_t  topMaster[6] = {};
    uint32_t topMasterMetric = 0u;
    uint32_t selfMetric = 0u;
    uint32_t distToMaster = 0u;
    uint64_t lastRxTsfUs = 0u;
    uint32_t lastPhyTxTime = 0u;
    uint8_t  peerVer = 0u;
    uint8_t  devClass = 0u;
    bool     hwPeerCreated = false;
};

struct AwdlEngineState {
    uint8_t  selfMac[6] = {};
    char     country[2] = {'C', 'N'};
    uint8_t  masterChan = 149u;
    uint8_t  secMasterChan = 6u;
    uint8_t  chanSeq[16] = {};
    uint32_t selfMetric = 60u;

    // Current election result
    bool     isMaster = true;
    uint8_t  topMaster[6] = {};
    uint8_t  syncAddr[6] = {};
    uint32_t topMasterMetric = 60u;
    uint32_t distToMaster = 0u;
    uint32_t masterCounter = 0u;
    int64_t  masterTsfOffsetUs = 0; // master_tsf - local_tsf (for sync drift tracking)
    bool     hasMasterSyncPhase = false;
    uint64_t masterAwAnchorLocalUs = 0u; // local TSF when master's anchor AW started
    uint16_t masterAwAnchorSeq = 0u;
    uint16_t masterAwPeriodTu = 16u;
    uint8_t  masterPresenceMode = 4u;

    // Counters
    uint32_t rxPsfTotal = 0u;
    uint32_t rxMifTotal = 0u;
    uint32_t txPsfTotal = 0u;
    uint32_t txMifTotal = 0u;
    uint32_t txDataTotal = 0u;
    uint32_t rxDataTotal = 0u;
    uint16_t nextAwSeq = 0u;
    uint16_t tx80211Seq = 1u;
    uint16_t txDataSeq = 1u;

    AwdlTsfClock     clock = {};
    AwdlDropCounters drops = {};
    AwdlPeerEntry    peers[kAwdlMaxPeers] = {};

    void init(const uint8_t mac[6], const char cc[2] = "CN", uint32_t metric = 60u) {
        memset(this, 0, sizeof(*this));
        country[0] = (cc && cc[0]) ? cc[0] : 'C';
        country[1] = (cc && cc[1]) ? cc[1] : 'N';
        masterChan = 149u;
        secMasterChan = 6u;
        selfMetric = metric;
        tx80211Seq = 1u;
        txDataSeq = 1u;
        clock.cntfrqHz = 19200000ULL;
        if (mac) memcpy(selfMac, mac, 6u);
        fillCountryChanSeq(country, chanSeq, &masterChan, &secMasterChan);
        resetElectionToSelf();
    }

    void resetElectionToSelf() {
        isMaster        = true;
        memcpy(topMaster, selfMac, 6u);
        memcpy(syncAddr, selfMac, 6u);
        topMasterMetric = selfMetric;
        distToMaster    = 0u;
        masterTsfOffsetUs = 0;
        hasMasterSyncPhase = false;
    }

    // Compute phase-aligned nextAwSeq, txDownCounter (TUs), remainingAwLen (TUs), and phyTxTimeUs.
    // Verified against live macOS 27 MIF/PSF captures:
    //   - nextAwSeq advances by 1 per AW (awPeriodTu = 16 TU = 16384 us), NOT per EAW (64 TU).
    //   - txDownCounter counts down in TUs to the next EAW boundary (eawTu = awPeriodTu * presenceMode = 64 TU).
    void computeSyncFields(uint64_t nowLocalTsfUs,
                           uint16_t *outAwSeq, uint16_t *outTxDownTu,
                           uint16_t *outRemAwTu, uint32_t *outPhyTxUs) const {
        const uint32_t awPeriodTu = masterAwPeriodTu ? masterAwPeriodTu : kAwdlAwPeriodTu;
        const uint32_t presMode   = masterPresenceMode ? masterPresenceMode : 4u;
        const uint32_t eawTu      = awPeriodTu * presMode; // typically 64 TU
        const uint64_t awUs       = static_cast<uint64_t>(awPeriodTu) * kAwdlTuUs;
        const uint64_t eawUs      = static_cast<uint64_t>(eawTu) * kAwdlTuUs;
        if (!isMaster && hasMasterSyncPhase && eawUs > 0u && awUs > 0u) {
            int64_t elapsedUs  = static_cast<int64_t>(nowLocalTsfUs - masterAwAnchorLocalUs);
            int64_t awSteps    = elapsedUs / static_cast<int64_t>(awUs);
            int64_t remAwUs    = elapsedUs % static_cast<int64_t>(awUs);
            if (remAwUs < 0) { awSteps -= 1; }
            int64_t remEawUs   = elapsedUs % static_cast<int64_t>(eawUs);
            if (remEawUs < 0) { remEawUs += static_cast<int64_t>(eawUs); }
            uint32_t elapsedTu = static_cast<uint32_t>(remEawUs / kAwdlTuUs);
            uint16_t txDown    = (elapsedTu < eawTu) ? static_cast<uint16_t>(eawTu - elapsedTu) : 0u;
            uint16_t awSeq     = static_cast<uint16_t>(masterAwAnchorSeq + static_cast<int32_t>(awSteps) + 1);
            uint16_t remAw     = (elapsedTu < awPeriodTu) ? static_cast<uint16_t>(awPeriodTu - elapsedTu) : 0u;
            uint32_t phyTx     = static_cast<uint32_t>(static_cast<int64_t>(nowLocalTsfUs) + masterTsfOffsetUs);
            if (outAwSeq)    *outAwSeq    = awSeq;
            if (outTxDownTu) *outTxDownTu = txDown;
            if (outRemAwTu)  *outRemAwTu  = remAw;
            if (outPhyTxUs)  *outPhyTxUs  = phyTx;
            return;
        }
        uint32_t elapsedTu = static_cast<uint32_t>((nowLocalTsfUs % eawUs) / kAwdlTuUs);
        uint16_t txDown    = (elapsedTu < eawTu) ? static_cast<uint16_t>(eawTu - elapsedTu) : 0u;
        uint16_t awSeq     = static_cast<uint16_t>(((nowLocalTsfUs / awUs) + 1u) & 0xffffu);
        uint16_t remAw     = (elapsedTu < awPeriodTu) ? static_cast<uint16_t>(awPeriodTu - elapsedTu) : 0u;
        if (outAwSeq)    *outAwSeq    = awSeq;
        if (outTxDownTu) *outTxDownTu = txDown;
        if (outRemAwTu)  *outRemAwTu  = remAw;
        if (outPhyTxUs)  *outPhyTxUs  = static_cast<uint32_t>(nowLocalTsfUs);
    }

    // Current 16-slot ChanSeq index (0..15) aligned with Master's AW sequence:
    // Verified against 4 live macOS 27 Boot #135/#136 MIF/PSF captures:
    //   slot = (nextAwSeq >> 2) & 0x0f (step_count=3 -> 4 AWs per slot).
    uint8_t currentChanSeqSlot(uint64_t nowLocalTsfUs, uint16_t *outTxDownTu = nullptr) const {
        uint16_t awSeq = 0u, txDown = 0u;
        computeSyncFields(nowLocalTsfUs, &awSeq, &txDown, nullptr, nullptr);
        if (outTxDownTu) *outTxDownTu = txDown;
        return static_cast<uint8_t>((awSeq >> 2) & 0x0fu);
    }

    // Returns true if peerMac is expected to be tuned to `curChan` right now (or unknown/multicast).
    // When false (peer is away on infra Ch 56 / Ch 6), caller defers unicast TX until peer enters `curChan`!
    bool isPeerOnChanNow(const uint8_t peerMac[6], uint64_t nowLocalTsfUs, uint8_t curChan) const {
        if (!peerMac || (peerMac[0] & 1u) != 0u || curChan == 0u) return true;
        if (!hasMasterSyncPhase) return true;
        const AwdlPeerEntry *peer = nullptr;
        for (uint32_t i = 0; i < kAwdlMaxPeers; ++i) {
            if (peers[i].inUse && memcmp(peers[i].mac, peerMac, 6u) == 0) {
                peer = &peers[i];
                break;
            }
        }
        if (!peer || !peer->hasChanSeq) return true;
        bool hasCurChanAnywhere = false;
        for (uint32_t s = 0; s < 16u; ++s) {
            if (peer->chanSeq[s] == curChan) { hasCurChanAnywhere = true; break; }
        }
        if (!hasCurChanAnywhere) return true; // never stall forever if peer doesn't advertise curChan
        uint16_t txDownTu = 0u;
        uint8_t slot = currentChanSeqSlot(nowLocalTsfUs, &txDownTu);
        if (peer->chanSeq[slot] != curChan) return false;
        // Avoid transmitting in the final 3 TU of a single-slot curChan window if the next slot hops away
        uint8_t nextSlot = static_cast<uint8_t>((slot + 1u) & 0x0fu);
        if (txDownTu <= 3u && peer->chanSeq[nextSlot] != curChan) return false;
        return true;
    }

    uint32_t activePeerCount() const {
        uint32_t n = 0u;
        for (uint32_t i = 0; i < kAwdlMaxPeers; ++i) {
            if (peers[i].inUse) n++;
        }
        return n;
    }

    AwdlPeerEntry *findPeer(const uint8_t mac[6]) {
        for (uint32_t i = 0; i < kAwdlMaxPeers; ++i) {
            if (peers[i].inUse && memcmp(peers[i].mac, mac, 6u) == 0) return &peers[i];
        }
        return nullptr;
    }

    static constexpr int32_t kAwdlMinElectionRssi = -72;

    void recomputeElection() {
        const bool oldIsMaster = isMaster;
        uint8_t oldTopMaster[6];
        memcpy(oldTopMaster, topMaster, 6u);

        bool     bestIsMaster = true;
        uint8_t  bestTop[6];
        uint8_t  bestSync[6];
        uint32_t bestMetric = selfMetric;
        uint32_t bestDist = 0u;
        memcpy(bestTop, selfMac, 6u);
        memcpy(bestSync, selfMac, 6u);

        // Pass 1: prefer nearby peers (>= -72 dBm) so distant weak neighbors (-87..-89 dBm)
        // never hijack our master election and cause SameTree=No / STALE RLFC.
        bool foundNearby = false;
        for (uint32_t i = 0; i < kAwdlMaxPeers; ++i) {
            const AwdlPeerEntry &p = peers[i];
            if (!p.inUse || p.topMasterMetric == 0u) continue;
            if (p.lastRssi < kAwdlMinElectionRssi) continue;
            if (electionOutranks(p.topMasterMetric, p.topMaster, bestMetric, bestTop)) {
                bestIsMaster = false;
                memcpy(bestTop, p.topMaster, 6u);
                memcpy(bestSync, p.mac, 6u);
                bestMetric = p.topMasterMetric;
                bestDist   = p.distToMaster + 1u;
                foundNearby = true;
            }
        }
        // Pass 2: fallback to weaker peers only if zero nearby peers outrank us.
        if (!foundNearby) {
            for (uint32_t i = 0; i < kAwdlMaxPeers; ++i) {
                const AwdlPeerEntry &p = peers[i];
                if (!p.inUse || p.topMasterMetric == 0u) continue;
                if (electionOutranks(p.topMasterMetric, p.topMaster, bestMetric, bestTop)) {
                    bestIsMaster = false;
                    memcpy(bestTop, p.topMaster, 6u);
                    memcpy(bestSync, p.mac, 6u);
                    bestMetric = p.topMasterMetric;
                    bestDist   = p.distToMaster + 1u;
                }
            }
        }

        isMaster        = bestIsMaster;
        memcpy(topMaster, bestTop, 6u);
        memcpy(syncAddr, bestSync, 6u);
        topMasterMetric = bestMetric;
        distToMaster    = bestDist;

        // Preserve masterTsfOffsetUs & hasMasterSyncPhase when topMaster did NOT change!
        if (isMaster != oldIsMaster || memcmp(topMaster, oldTopMaster, 6u) != 0) {
            masterTsfOffsetUs  = 0;
            hasMasterSyncPhase = false;
        }
    }

    // Ingest a received AWDL Action body (already stripped of 24B 802.11 header).
    // Returns pointer to updated peer entry, or nullptr on drop/self-loop.
    AwdlPeerEntry *onRxActionBody(const uint8_t *body, uint32_t len,
                                  const uint8_t srcMac[6], const uint8_t bssid[6],
                                  int32_t rssiDbm, uint32_t freqMhz,
                                  uint64_t rxTsfUs, uint64_t nowMs,
                                  ParsedAwdlAction *outParsed = nullptr,
                                  bool *outWasNew = nullptr,
                                  uint8_t evictedMac[6] = nullptr,
                                  bool *outEvicted = nullptr) {
        if (outWasNew) *outWasNew = false;
        if (outEvicted) *outEvicted = false;
        if (srcMac && memcmp(srcMac, selfMac, 6u) == 0) {
            drops.afSelfLoop++;
            return nullptr;
        }
        ParsedAwdlAction pa = {};
        if (!parseAwdlActionBody(body, len, srcMac, bssid, &pa, &drops)) return nullptr;
        if (outParsed) *outParsed = pa;

        if (pa.subtype == kAwdlSubtypePsf) rxPsfTotal++;
        else if (pa.subtype == kAwdlSubtypeMif) rxMifTotal++;

        AwdlPeerEntry *slot = findPeer(srcMac);
        if (!slot) {
            // Find free slot or evict oldest (LRU)
            uint32_t victim = 0u;
            uint64_t oldest = ~0ULL;
            for (uint32_t i = 0; i < kAwdlMaxPeers; ++i) {
                if (!peers[i].inUse) {
                    slot = &peers[i];
                    break;
                }
                if (peers[i].lastSeenMs < oldest) {
                    oldest = peers[i].lastSeenMs;
                    victim = i;
                }
            }
            if (!slot) {
                slot = &peers[victim];
                drops.peerTableEvict++;
                if (evictedMac) memcpy(evictedMac, slot->mac, 6u);
                if (outEvicted) *outEvicted = true;
            }
            memset(slot, 0, sizeof(*slot));
            slot->inUse = true;
            slot->lastRssi = -50;
            memcpy(slot->mac, srcMac, 6u);
            if (outWasNew) *outWasNew = true;
        }

        slot->lastSeenMs    = nowMs;
        slot->lastRssi      = rssiDbm;
        slot->lastFreqMhz   = freqMhz;
        slot->lastRxTsfUs   = rxTsfUs;
        slot->lastPhyTxTime = pa.phyTxTime;
        if (pa.subtype == kAwdlSubtypePsf) slot->rxPsfCount++;
        else if (pa.subtype == kAwdlSubtypeMif) slot->rxMifCount++;
        if (pa.hasSyncParams) {
            slot->masterChan = pa.masterChan;
        }
        if (pa.hasChanSeq) {
            slot->hasChanSeq = true;
            memcpy(slot->chanSeq, pa.chanSeq, 16u);
        }
        if (pa.hasElection) {
            memcpy(slot->topMaster, pa.topMaster, 6u);
            slot->topMasterMetric = pa.topMasterMetric;
            slot->selfMetric      = pa.selfMetric;
            slot->distToMaster    = pa.distToMaster;
        } else if (pa.hasSyncParams) {
            // Fallback: use sync params masterAddr with default metric 60
            memcpy(slot->topMaster, pa.masterAddr, 6u);
            if (slot->topMasterMetric == 0u) slot->topMasterMetric = 60u;
        }
        if (pa.hasVersion) {
            slot->peerVer  = pa.peerVer;
            slot->devClass = pa.devClass;
        }

        recomputeElection();
        if (!isMaster && memcmp(slot->mac, topMaster, 6u) == 0) {
            memcpy(syncAddr, slot->mac, 6u);
            if (rxTsfUs != 0u && pa.phyTxTime != 0u) {
                int32_t d = static_cast<int32_t>(pa.phyTxTime - static_cast<uint32_t>(rxTsfUs));
                masterTsfOffsetUs = static_cast<int64_t>(d);
                if (pa.hasSyncParams) {
                    const uint32_t awP = pa.awPeriod ? pa.awPeriod : kAwdlAwPeriodTu;
                    const uint32_t pm  = pa.presenceMode ? pa.presenceMode : 4u;
                    const uint32_t eawTu = awP * pm;
                    masterAwPeriodTu   = static_cast<uint16_t>(awP);
                    masterPresenceMode = static_cast<uint8_t>(pm);
                    // Anchor = local TSF when the current EAW cycle started (rxTsf - (eawTu - txDownCounter) * 1024)
                    uint32_t intoCycleTu = (pa.txDownCounter <= eawTu) ? (eawTu - pa.txDownCounter) : 0u;
                    uint32_t intoCycleAws = awP ? (intoCycleTu / awP) : 0u;
                    masterAwAnchorLocalUs = rxTsfUs - static_cast<uint64_t>(intoCycleTu) * kAwdlTuUs;
                    // pa.nextAwSeq is the sequence of the NEXT AW (intoCycleAws + 1 after EAW start),
                    // so normalize anchorSeq back to the EAW start boundary.
                    masterAwAnchorSeq     = static_cast<uint16_t>(pa.nextAwSeq - static_cast<uint16_t>(intoCycleAws + 1u));
                    hasMasterSyncPhase    = true;
                }
            }
            if (pa.hasElection && pa.masterCounter != 0u) {
                masterCounter = pa.masterCounter;
            }
        }
        return slot;
    }

    // Age out inactive peers; returns number of expired peers written to evictedMacs.
    uint32_t expirePeers(uint64_t nowMs, uint32_t timeoutMs,
                         uint8_t evictedMacs[][6], uint32_t maxEvict) {
        uint32_t n = 0u;
        bool changed = false;
        for (uint32_t i = 0; i < kAwdlMaxPeers; ++i) {
            if (!peers[i].inUse) continue;
            if (nowMs >= peers[i].lastSeenMs && (nowMs - peers[i].lastSeenMs) >= timeoutMs) {
                if (evictedMacs && n < maxEvict) memcpy(evictedMacs[n], peers[i].mac, 6u);
                n++;
                memset(&peers[i], 0, sizeof(peers[i]));
                changed = true;
            }
        }
        if (changed) recomputeElection();
        return n;
    }
};

} // namespace opd2515_awdl
