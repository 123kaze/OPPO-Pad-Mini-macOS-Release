// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): Zero-kernel-dependency ADSP SSC Sensors, FastRPC,
// QRTR/QMI SERVLOC & SNS_CLIENT_SVC (0x190), RO Registry Archive, and iPadOS-grade
// 4-way Auto-Rotation Debounce Protocol Header.
//
// Shared verbatim between kernel driver (`Opd2515Sensors.cpp`) and Mac host
// ASan+UBSan unit tests (`tests/orient_host_test.cpp` -> Gate C).
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace opd2515_orient {

// ---------------------------------------------------------------------------
// 1. SMMU Context Bank Conflict Guard (apps-smmu@0x15000000, nCB = 80)
// ---------------------------------------------------------------------------
// Forbidden CBs:
//   CB0  = UFS (UEFI)
//   CB3  = DPU13 Display
//   CB7  = ADSP Audio
//   CB8  = Iris 4 VPU
//   CB78 = WCN7750 SNOC Wi-Fi
//   CB79 = Goodix GT9966 Touch
static inline bool isForbiddenSmmuBank(uint32_t bank) {
    return bank == 0u || bank == 3u || bank == 7u || bank == 8u ||
           bank == 78u || bank == 79u || bank >= 80u;
}

static inline bool isValidFastRpcSmrStart(uint32_t smr, uint32_t numSmr) {
    // Reserve SMR[0..13] (UFS=0, DPU=3, Touch=5, Audio, Wi-Fi, Iris=10..13)
    return smr >= 14u && (smr + 1u) < numSmr && (smr + 1u) < 128u;
}

// ---------------------------------------------------------------------------
// 2. Little-endian helpers
// ---------------------------------------------------------------------------
static inline uint16_t rdLe16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t rdLe32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t rdLe64(const uint8_t *p) {
    return (uint64_t)rdLe32(p) | ((uint64_t)rdLe32(p + 4) << 32);
}

static inline void wrLe16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static inline void wrLe32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static inline void wrLe64(uint8_t *p, uint64_t v) {
    wrLe32(p, (uint32_t)(v & 0xffffffffu));
    wrLe32(p + 4, (uint32_t)(v >> 32));
}

// ---------------------------------------------------------------------------
// 3. Flat Read-Only Sensor Registry Archive (`OPDSNSR1`) & Path Mapper
// ---------------------------------------------------------------------------
static constexpr uint32_t kRegHeaderSize = 16u;
static constexpr uint32_t kRegEntrySize  = 104u; // 96B path + 4B off + 4B size
static constexpr uint32_t kRegPathCap    = 96u;

static inline int cstrCmp(const char *a, const char *b) {
    while (*a && (*a == *b)) { ++a; ++b; }
    return (int)(uint8_t)(*a) - (int)(uint8_t)(*b);
}

static inline size_t cstrLen(const char *s) {
    size_t n = 0;
    while (s && s[n]) ++n;
    return n;
}

static inline bool cstrStartsWith(const char *s, const char *prefix) {
    if (!s || !prefix) return false;
    while (*prefix) {
        if (*s++ != *prefix++) return false;
    }
    return true;
}

static inline bool cstrEq(const char *a, const char *b) {
    return a && b && cstrCmp(a, b) == 0;
}

static inline bool cstrJoin(char *dst, size_t cap, const char *a, const char *b) {
    size_t la = cstrLen(a), lb = cstrLen(b);
    if (la + lb + 1u > cap) return false;
    if (la) memcpy(dst, a, la);
    if (lb) memcpy(dst + la, b, lb);
    dst[la + lb] = '\0';
    return true;
}

static inline bool mapDspPathToVirtual(const char *env, const char *dspPath,
                                       char *outVpath, size_t outCap, bool *outIsDir) {
    if (outIsDir) *outIsDir = false;
    if (!dspPath || dspPath[0] == '\0' || !outVpath || outCap < 4u) return false;

    // Reject path traversal
    for (const char *c = dspPath; *c; ++c) {
        if (c[0] == '.' && c[1] == '.') return false;
    }

    // Strip trailing slashes for directory check (except root "/")
    char norm[224];
    size_t len = cstrLen(dspPath);
    if (len >= sizeof(norm)) return false;
    memcpy(norm, dspPath, len + 1u);
    while (len > 1u && norm[len - 1u] == '/') {
        norm[--len] = '\0';
    }

    // Directory paths that sensor_pd stats
    static const char *const kDirs[] = {
        "/vendor/etc/sensors",
        "/vendor/etc/sensors/config",
        "/mnt/vendor/persist/sensors",
        "/mnt/vendor/persist/sensors/registry",
        "/mnt/vendor/persist/sensors/registry/registry",
        "/persist/sensors",
        "/persist/sensors/registry",
        "/persist/sensors/registry/registry",
        "/odm/etc/sensor",
        "/odm/etc/sensor/config",
        "/sys/devices/soc0",
    };
    for (size_t i = 0; i < sizeof(kDirs) / sizeof(kDirs[0]); ++i) {
        if (cstrEq(norm, kDirs[i])) {
            if (outIsDir) *outIsDir = true;
            return cstrJoin(outVpath, outCap, "dir:", norm);
        }
    }

    // Exact file: /vendor/etc/sensors/sns_reg_config
    if (cstrEq(norm, "/vendor/etc/sensors/sns_reg_config") ||
        cstrEq(norm, "/vendor/etc/sensors/sns_reg.conf")) {
        return cstrJoin(outVpath, outCap, "sensors/sns_reg.conf", "");
    }

    // Relative name via env (e.g. ADSP_LIBRARY_PATH / SNS_REG_CONFIG_PATH)
    if (norm[0] != '/') {
        if (env && cstrEq(env, "ADSP_LIBRARY_PATH")) {
            return cstrJoin(outVpath, outCap, "dsp/adsp/", norm);
        }
        return false;
    }

    static const struct {
        const char *dspPrefix;
        const char *virtPrefix;
    } kMap[] = {
        { "/mnt/vendor/persist/sensors/registry/registry/", "sensors/registry/" },
        { "/persist/sensors/registry/registry/",            "sensors/registry/" },
        { "/mnt/vendor/persist/sensors/registry/",          "sensors/regroot/"  },
        { "/persist/sensors/registry/",                     "sensors/regroot/"  },
        { "/vendor/etc/sensors/config/",                    "sensors/config/"   },
        { "/sys/devices/soc0/",                             "socinfo/"          },
        { "/odm/etc/sensor/config/",                        "odm/config/"       },
        { "/odm/etc/sensor/",                               "odm/sensor/"       },
    };
    for (size_t i = 0; i < sizeof(kMap) / sizeof(kMap[0]); ++i) {
        if (cstrStartsWith(norm, kMap[i].dspPrefix)) {
            const char *tail = norm + cstrLen(kMap[i].dspPrefix);
            if (*tail == '\0') return false;
            return cstrJoin(outVpath, outCap, kMap[i].virtPrefix, tail);
        }
    }
    return false;
}

static inline bool lookupSensorRegFile(const uint8_t *blob, uint64_t blobSize,
                                       const char *vpath,
                                       const uint8_t **outData, uint32_t *outSize) {
    if (outData) *outData = nullptr;
    if (outSize) *outSize = 0u;
    if (!blob || blobSize < kRegHeaderSize || !vpath || vpath[0] == '\0') return false;
    if (memcmp(blob, "OPDSNSR1", 8) != 0) return false;

    const uint32_t count = rdLe32(blob + 8u);
    const uint32_t total = rdLe32(blob + 12u);
    if (total > blobSize || count == 0u || count > 4096u) return false;
    const uint64_t tableEnd = (uint64_t)kRegHeaderSize + (uint64_t)count * kRegEntrySize;
    if (tableEnd > total) return false;

    uint32_t lo = 0u, hi = count;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        const uint8_t *ent = blob + kRegHeaderSize + (uint64_t)mid * kRegEntrySize;
        // Guarantee NUL-termination within 96 bytes
        char name[kRegPathCap];
        memcpy(name, ent, kRegPathCap);
        name[kRegPathCap - 1u] = '\0';
        int cmp = cstrCmp(vpath, name);
        if (cmp == 0) {
            uint32_t off = rdLe32(ent + 96u);
            uint32_t sz  = rdLe32(ent + 100u);
            if ((uint64_t)off + (uint64_t)sz > total) return false;
            if (outData) *outData = blob + off;
            if (outSize) *outSize = sz;
            return true;
        }
        if (cmp < 0) hi = mid;
        else lo = mid + 1u;
    }
    return false;
}

// ---------------------------------------------------------------------------
// 4. FastRPC Reverse-Tunnel Buffer Marshalling (`frpcEnc` / `frpcDec`)
// ---------------------------------------------------------------------------
static constexpr uint32_t kFrpcPdSensors       = 2u;
static constexpr uint32_t kFrpcSessionSid      = 3u;
static constexpr uint32_t kFrpcSidPos          = 56u;
static constexpr uint32_t kFrpcHandleInit      = 1u;
static constexpr uint32_t kFrpcHandleListener  = 3u;
static constexpr uint32_t kFrpcRmidAttach      = 0u;
static constexpr uint32_t kFrpcRmidRelease     = 1u;
static constexpr uint32_t kFrpcReadMax         = 32768u;
static constexpr uint32_t kAeeSuccess          = 0u;
static constexpr uint32_t kAeeEFailed          = 1u;
static constexpr uint32_t kAeeEBadParm         = 14u;
static constexpr uint32_t kAeeEUnsupported     = 20u;

static inline uint32_t frpcEnc(uint8_t *out, uint32_t cap,
                               const void *const *ptrs, const uint32_t *sizes,
                               uint32_t n) {
    uint32_t at = 0u;
    for (uint32_t i = 0u; i < n; ++i) {
        if (at + 4u > cap) return 0u;
        wrLe32(out + at, sizes[i]);
        at += 4u;
        if (sizes[i] != 0u) {
            uint32_t aligned = (at + 7u) & ~7u;
            if (aligned + sizes[i] > cap) return 0u;
            while (at < aligned) out[at++] = 0u;
            if (ptrs[i]) memcpy(out + at, ptrs[i], sizes[i]);
            else memset(out + at, 0, sizes[i]);
            at += sizes[i];
        }
    }
    return at;
}

static inline uint32_t frpcDec(const uint8_t *buf, uint32_t len, uint32_t want,
                               const uint8_t **outPtrs, uint32_t *outSizes) {
    uint32_t at = 0u, n = 0u;
    while (n < want && n < 8u && at + 4u <= len) {
        uint32_t sz = rdLe32(buf + at);
        at += 4u;
        if (sz != 0u) {
            at = (at + 7u) & ~7u;
            if (at + sz > len) break;
        }
        outSizes[n] = sz;
        outPtrs[n]  = buf + at;
        at += sz;
        ++n;
    }
    return n;
}

// ---------------------------------------------------------------------------
// 5. QRTR v1 + QMI SERVLOC (0x40) + SNS_CLIENT_SVC (0x190 = 400)
// ---------------------------------------------------------------------------
static constexpr uint32_t kQrtrVer1        = 1u;
static constexpr uint32_t kQrtrTypeData    = 1u;
static constexpr uint32_t kQrtrTypeHello   = 2u;
static constexpr uint32_t kQrtrTypeBye     = 3u;
static constexpr uint32_t kQrtrTypeNewSrv  = 4u;
static constexpr uint32_t kQrtrTypeDelSrv  = 5u;
static constexpr uint32_t kQrtrTypeResume  = 7u;
static constexpr uint32_t kQrtrNodeLocal   = 1u;
static constexpr uint32_t kQrtrPortCtrl    = 0xfffffffeu;
static constexpr uint32_t kQrtrHdrSize     = 32u;

static constexpr uint32_t kQmiSvcServloc   = 0x40u;
static constexpr uint32_t kQmiSvcSnsClient = 0x190u; // 400

static constexpr uint8_t  kQmiFlagReq      = 0u;
static constexpr uint8_t  kQmiFlagResp     = 2u;
static constexpr uint8_t  kQmiFlagInd      = 4u;

static constexpr uint16_t kServlocGetDomainList = 0x0021u;
static constexpr uint16_t kSnsMsgControl        = 0x0020u;
static constexpr uint16_t kSnsMsgIndSmall       = 0x0021u;
static constexpr uint16_t kSnsMsgIndLarge       = 0x0022u;

static constexpr uint64_t kSnsSuidLookupUid     = 0xababababababababULL;
static constexpr uint32_t kSnsReqDisable        = 10u;
static constexpr uint32_t kSnsReqSuid           = 512u;
static constexpr uint32_t kSnsReqStream         = 513u;
static constexpr uint32_t kSnsReqOnChange       = 514u;
static constexpr uint32_t kSnsEventConfig       = 768u;
static constexpr uint32_t kSnsEventHall         = 770u; // SNS_HALL_MSGID_SNS_HALL_EVENT
static constexpr uint32_t kSnsEventMeasurement  = 1025u;

struct QrtrHdr {
    uint32_t version;
    uint32_t type;
    uint32_t srcNode;
    uint32_t srcPort;
    uint32_t confirmRx;
    uint32_t size;
    uint32_t dstNode;
    uint32_t dstPort;
};

static inline void encodeQrtrHdr(const QrtrHdr &h, uint8_t out[32]) {
    wrLe32(out + 0,  h.version);
    wrLe32(out + 4,  h.type);
    wrLe32(out + 8,  h.srcNode);
    wrLe32(out + 12, h.srcPort);
    wrLe32(out + 16, h.confirmRx);
    wrLe32(out + 20, h.size);
    wrLe32(out + 24, h.dstNode);
    wrLe32(out + 28, h.dstPort);
}

static inline bool decodeQrtrHdr(const uint8_t *buf, uint32_t len, QrtrHdr &h) {
    if (!buf || len < kQrtrHdrSize) return false;
    h.version   = rdLe32(buf + 0);
    h.type      = rdLe32(buf + 4);
    h.srcNode   = rdLe32(buf + 8);
    h.srcPort   = rdLe32(buf + 12);
    h.confirmRx = rdLe32(buf + 16);
    h.size      = rdLe32(buf + 20);
    h.dstNode   = rdLe32(buf + 24);
    h.dstPort   = rdLe32(buf + 28);
    return h.version == kQrtrVer1 && (uint64_t)kQrtrHdrSize + h.size <= len;
}

// Build QRTR RESUME_TX packet matching stock OPD2515 ipc_logs_all.txt:3759-3760
static inline uint32_t buildQrtrResumeTx(uint32_t srcNode, uint32_t srcPort,
                                         uint32_t dstPort, uint8_t out[52]) {
    QrtrHdr h = { kQrtrVer1, kQrtrTypeResume, kQrtrNodeLocal, dstPort, 0u, 20u, srcNode, srcPort };
    encodeQrtrHdr(h, out);
    wrLe32(out + 32, kQrtrTypeResume);
    wrLe32(out + 36, kQrtrNodeLocal);
    wrLe32(out + 40, dstPort);
    wrLe32(out + 44, 0u);
    wrLe32(out + 48, 0u);
    return 52u;
}

// Build QMI QCOM_SERVLOC (0x40) GET_DOMAIN_LIST (0x0021) response
static inline uint32_t buildServlocDomainListResp(uint16_t txn, uint32_t domainOffset,
                                                  uint8_t *out, uint32_t cap) {
    static const struct {
        const char *domain;
        uint32_t instance;
    } kDomains[] = {
        { "msm/adsp/sensor_pd",  74u },
        { "msm/adsp/audio_pd",   74u },
        { "msm/adsp/root_pd",    74u },
        { "msm/adsp/charger_pd", 74u },
    };
    static constexpr uint32_t kTotal = (uint32_t)(sizeof(kDomains) / sizeof(kDomains[0]));

    if (!out || cap < 24u) return 0u;
    uint32_t at = 7u; // QMI header filled at end

    // TLV 0x02: result { res=0, err=0 }
    out[at++] = 0x02u; wrLe16(out + at, 4u); at += 2u;
    wrLe16(out + at, 0u); at += 2u;
    wrLe16(out + at, 0u); at += 2u;

    // TLV 0x10: u16 total_domains
    out[at++] = 0x10u; wrLe16(out + at, 2u); at += 2u;
    wrLe16(out + at, (uint16_t)kTotal); at += 2u;

    // TLV 0x11: u16 db_rev = 1
    out[at++] = 0x11u; wrLe16(out + at, 2u); at += 2u;
    wrLe16(out + at, 1u); at += 2u;

    // TLV 0x12: domain list starting at domainOffset
    if (domainOffset < kTotal) {
        uint32_t listed = kTotal - domainOffset;
        uint32_t tlvStart = at;
        if (at + 4u > cap) return 0u;
        out[at++] = 0x12u;
        at += 2u; // placeholder length
        out[at++] = (uint8_t)listed;
        for (uint32_t i = domainOffset; i < kTotal; ++i) {
            uint32_t nlen = (uint32_t)cstrLen(kDomains[i].domain);
            if (at + 1u + nlen + 4u + 1u + 4u > cap) return 0u;
            out[at++] = (uint8_t)nlen;
            memcpy(out + at, kDomains[i].domain, nlen);
            at += nlen;
            wrLe32(out + at, kDomains[i].instance); at += 4u;
            out[at++] = 0u; // service_data_valid
            wrLe32(out + at, 0u); at += 4u; // service_data
        }
        wrLe16(out + tlvStart + 1u, (uint16_t)(at - tlvStart - 3u));
    }

    out[0] = kQmiFlagResp;
    wrLe16(out + 1, txn);
    wrLe16(out + 3, kServlocGetDomainList);
    wrLe16(out + 5, (uint16_t)(at - 7u));
    return at;
}

// ---------------------------------------------------------------------------
// 6. Nanopb Protobuf + IEEE-754 Integer Helpers (Zero FPU for Kernel!)
// ---------------------------------------------------------------------------
static inline uint8_t *pbPutVarint(uint8_t *o, uint8_t *end, uint64_t v) {
    do {
        if (o >= end) return nullptr;
        *o++ = (uint8_t)((v & 0x7fu) | (v > 0x7fu ? 0x80u : 0u));
        v >>= 7;
    } while (v != 0u);
    return o;
}

static inline uint8_t *pbPutFixed(uint8_t *o, uint8_t *end, uint64_t v, uint32_t n) {
    if (o + n > end) return nullptr;
    for (uint32_t i = 0u; i < n; ++i) {
        *o++ = (uint8_t)((v >> (8u * i)) & 0xffu);
    }
    return o;
}

static inline const uint8_t *pbNextField(const uint8_t *p, const uint8_t *end,
                                         uint32_t *field, uint32_t *wire,
                                         uint64_t *val, const uint8_t **bytes,
                                         uint32_t *blen) {
    if (!p || p >= end) return nullptr;
    uint64_t key = 0u;
    unsigned shift = 0u;
    while (p < end && shift < 64u) {
        uint8_t b = *p++;
        key |= (uint64_t)(b & 0x7fu) << shift;
        shift += 7u;
        if (!(b & 0x80u)) break;
    }
    *field = (uint32_t)(key >> 3);
    *wire  = (uint32_t)(key & 7u);
    *val   = 0u;
    *bytes = nullptr;
    *blen  = 0u;

    if (*wire == 0u || *wire == 2u) {
        uint64_t x = 0u;
        shift = 0u;
        while (p < end && shift < 64u) {
            uint8_t b = *p++;
            x |= (uint64_t)(b & 0x7fu) << shift;
            shift += 7u;
            if (!(b & 0x80u)) break;
        }
        if (*wire == 0u) {
            *val = x;
            return p;
        }
        if (x > (uint64_t)(end - p)) return nullptr;
        *bytes = p;
        *blen  = (uint32_t)x;
        return p + x;
    }
    if (*wire == 1u || *wire == 5u) {
        uint32_t n = (*wire == 1u) ? 8u : 4u;
        if ((uint64_t)(end - p) < n) return nullptr;
        uint64_t x = 0u;
        for (uint32_t i = 0u; i < n; ++i) {
            x |= (uint64_t)p[i] << (8u * i);
        }
        *val = x;
        return p + n;
    }
    return nullptr;
}

static inline uint32_t floatBitsFromUint(uint32_t n) {
    if (n == 0u) return 0u;
    int top = 31;
    while (top > 0 && !(n & (1u << top))) --top;
    uint32_t mant = (top > 23) ? (n >> (top - 23)) : (n << (23 - top));
    return ((uint32_t)(top + 127) << 23) | (mant & 0x7fffffu);
}

static inline int32_t floatBitsToMilli(uint32_t bits) {
    uint32_t expRaw = (bits >> 23) & 0xffu;
    int32_t sign = (bits >> 31) ? -1 : 1;
    if (expRaw == 0u) return 0;
    if (expRaw == 0xffu) return 0; // NaN / Inf -> safe 0
    int exp = (int)expRaw - 127;
    if (exp < -20) return 0;
    if (exp > 20) return sign * 2000000000;
    uint64_t m = ((uint64_t)(bits & 0x7fffffu) | 0x800000ULL) * 1000ULL;
    m = (exp >= 23) ? (m << (exp - 23)) : (m >> (23 - exp));
    if (m > 2000000000ULL) m = 2000000000ULL;
    return sign * (int32_t)m;
}

// ---------------------------------------------------------------------------
// 7. SNS_CLIENT_SVC (0x190) QMI Request Encoder & Indication Decoder
// ---------------------------------------------------------------------------
static inline uint32_t buildSnsQmiRequest(uint16_t txn, uint64_t suidLow, uint64_t suidHigh,
                                          uint32_t msgId, const uint8_t *msg, uint32_t msgLen,
                                          uint8_t *out, uint32_t cap) {
    if (!out || msgLen > 80u) return 0u;
    uint8_t pb[140];
    uint8_t *o = pb, *pbEnd = pb + sizeof(pb);

    // f1: suid { f1 fixed64 low, f2 fixed64 high }
    *o++ = 0x0au; *o++ = 18u;
    *o++ = 0x09u; o = pbPutFixed(o, pbEnd, suidLow, 8u);
    *o++ = 0x11u; o = pbPutFixed(o, pbEnd, suidHigh, 8u);
    // f2: msg_id (fixed32)
    *o++ = 0x15u; o = pbPutFixed(o, pbEnd, msgId, 4u);
    // f3: susp_config { f1 client_proc=1(APPS), f2 delivery_type=0(WAKEUP) }
    *o++ = 0x1au; *o++ = 4u; *o++ = 0x08u; *o++ = 1u; *o++ = 0x10u; *o++ = 0u;
    // f4: request { f2 payload }
    *o++ = 0x22u;
    if (msgLen != 0u && msg) {
        uint8_t lenBytes = (msgLen < 128u) ? 1u : 2u;
        o = pbPutVarint(o, pbEnd, 1u + lenBytes + msgLen);
        if (!o || o >= pbEnd) return 0u;
        *o++ = 0x12u;
        o = pbPutVarint(o, pbEnd, msgLen);
        if (!o || o + msgLen > pbEnd) return 0u;
        memcpy(o, msg, msgLen);
        o += msgLen;
    } else {
        if (o >= pbEnd) return 0u;
        *o++ = 0u;
    }
    if (!o) return 0u;

    uint32_t pbLen = (uint32_t)(o - pb);
    uint32_t qmiBody = (3u + 2u + pbLen) + (3u + 1u);
    if (7u + qmiBody > cap) return 0u;

    uint8_t *q = out;
    *q++ = kQmiFlagReq;
    wrLe16(q, txn);            q += 2u;
    wrLe16(q, kSnsMsgControl); q += 2u;
    wrLe16(q, (uint16_t)qmiBody); q += 2u;
    // TLV 0x01: payload = { u16 pbLen, pb[pbLen] }
    *q++ = 0x01u;
    wrLe16(q, (uint16_t)(2u + pbLen)); q += 2u;
    wrLe16(q, (uint16_t)pbLen);        q += 2u;
    memcpy(q, pb, pbLen);              q += pbLen;
    // TLV 0x10: report_type = 1 (LARGE)
    *q++ = 0x10u;
    wrLe16(q, 1u); q += 2u;
    *q++ = 1u;
    return (uint32_t)(q - out);
}

static inline uint32_t buildSnsSuidQuery(uint16_t txn, const char *dataType,
                                         uint8_t *out, uint32_t cap, bool defaultOnly = true) {
    uint32_t n = (uint32_t)cstrLen(dataType);
    if (n == 0u || n > 48u) return 0u;
    uint8_t m[64];
    uint32_t at = 0u;
    m[at++] = 0x0au; m[at++] = (uint8_t)n;
    memcpy(m + at, dataType, n); at += n;
    m[at++] = 0x10u; m[at++] = 0u; // register_updates = false
    m[at++] = 0x18u; m[at++] = defaultOnly ? 1u : 0u;
    return buildSnsQmiRequest(txn, kSnsSuidLookupUid, kSnsSuidLookupUid,
                              kSnsReqSuid, m, at, out, cap);
}

static inline uint32_t buildSnsStreamReq(uint16_t txn, uint64_t low, uint64_t high,
                                         uint32_t hz, uint8_t *out, uint32_t cap) {
    uint8_t m[8];
    m[0] = 0x0du;
    wrLe32(m + 1, floatBitsFromUint(hz ? hz : 10u));
    return buildSnsQmiRequest(txn, low, high, kSnsReqStream, m, 5u, out, cap);
}

static inline uint32_t buildSnsOnChangeReq(uint16_t txn, uint64_t low, uint64_t high,
                                           uint8_t *out, uint32_t cap) {
    return buildSnsQmiRequest(txn, low, high, kSnsReqOnChange, nullptr, 0u, out, cap);
}

static inline uint32_t buildSnsDisableReq(uint16_t txn, uint64_t low, uint64_t high,
                                          uint8_t *out, uint32_t cap) {
    return buildSnsQmiRequest(txn, low, high, kSnsReqDisable, nullptr, 0u, out, cap);
}

struct SnsParsedSuid {
    char dataType[32];
    uint64_t low;
    uint64_t high;
    uint32_t count;
};

static constexpr uint32_t kSnsMeasMaxValues = 16u;

struct SnsParsedMeas {
    int32_t milli[kSnsMeasMaxValues];
    uint32_t count;
    uint32_t accuracy;
};

struct SnsIndEvent {
    uint32_t msgId;
    uint64_t ts;
    bool isSuid;
    bool isMeas;
    bool isHall;
    uint32_t hallEventType; // SNS_HALL_EVENT_TYPE_FAR=0, NEAR=1
    uint8_t  rawHead[8];
    uint8_t  rawLen;
    SnsParsedSuid suid;
    SnsParsedMeas meas;
};

static inline void parseSnsSuidEventPayload(const uint8_t *p, uint32_t len, SnsParsedSuid &out) {
    memset(&out, 0, sizeof(out));
    const uint8_t *end = p + len;
    uint32_t f = 0, w = 0, bl = 0;
    uint64_t v = 0;
    const uint8_t *b = nullptr;
    while ((p = pbNextField(p, end, &f, &w, &v, &b, &bl)) != nullptr) {
        if (f == 1u && w == 2u && b) {
            uint32_t n = (bl < sizeof(out.dataType) - 1u) ? bl : (uint32_t)(sizeof(out.dataType) - 1u);
            memcpy(out.dataType, b, n);
            out.dataType[n] = '\0';
        } else if (f == 2u && w == 2u && b) {
            const uint8_t *sp = b, *send = b + bl;
            uint32_t sf = 0, sw = 0, sbl = 0;
            uint64_t sv = 0, lo = 0, hi = 0;
            const uint8_t *sb = nullptr;
            while ((sp = pbNextField(sp, send, &sf, &sw, &sv, &sb, &sbl)) != nullptr) {
                if (sf == 1u && sw == 1u) lo = sv;
                else if (sf == 2u && sw == 1u) hi = sv;
            }
            if (out.count == 0u && (lo != 0u || hi != 0u)) {
                out.low = lo;
                out.high = hi;
            }
            if (lo != 0u || hi != 0u) out.count++;
        }
    }
}

static inline void parseSnsMeasPayload(const uint8_t *p, uint32_t len, SnsParsedMeas &out) {
    memset(&out, 0, sizeof(out));
    const uint8_t *end = p + len;
    uint32_t f = 0, w = 0, bl = 0;
    uint64_t v = 0;
    const uint8_t *b = nullptr;
    while ((p = pbNextField(p, end, &f, &w, &v, &b, &bl)) != nullptr) {
        if (f == 1u && w == 5u) {
            if (out.count < kSnsMeasMaxValues) out.milli[out.count++] = floatBitsToMilli((uint32_t)v);
        } else if (f == 1u && w == 2u && b) {
            for (uint32_t off = 0u; off + 4u <= bl && out.count < kSnsMeasMaxValues; off += 4u) {
                out.milli[out.count++] = floatBitsToMilli(rdLe32(b + off));
            }
        } else if (f == 2u && w == 0u) {
            out.accuracy = (uint32_t)v;
        }
    }
}

// tcs3720 `wise_rgb` event values: [0] colour temperature (K), [1..4] raw R/G/B/C counts,
// [9] illuminance (lux).
static constexpr uint32_t kWiseRgbLuxIndex = 9u;

static inline bool wiseRgbMilliLux(const SnsParsedMeas &meas, int32_t *outMilliLux) {
    if (!outMilliLux || meas.count <= kWiseRgbLuxIndex || meas.milli[kWiseRgbLuxIndex] < 0) return false;
    *outMilliLux = meas.milli[kWiseRgbLuxIndex];
    return true;
}

// Parse SNS_CLIENT_SVC QMI indication (0x0021 small / 0x0022 large)
static inline uint32_t parseSnsQmiIndication(const uint8_t *qmi, uint32_t len,
                                             uint64_t *outSuidLow, uint64_t *outSuidHigh,
                                             SnsIndEvent *outEvents, uint32_t maxEvents) {
    if (outSuidLow)  *outSuidLow  = 0u;
    if (outSuidHigh) *outSuidHigh = 0u;
    if (!qmi || len < 7u) return 0u;
    uint8_t flags = qmi[0];
    uint16_t msgId = rdLe16(qmi + 3u);
    uint16_t bodyLen = rdLe16(qmi + 5u);
    if (flags != kQmiFlagInd) return 0u;
    if (msgId != kSnsMsgIndSmall && msgId != kSnsMsgIndLarge) return 0u;
    if (7u + bodyLen > len) return 0u;

    // Find TLV 0x02 (protobuf payload: { u16 pbLen, pb[pbLen] })
    const uint8_t *pb = nullptr;
    uint32_t pbLen = 0u;
    uint32_t off = 7u, endOff = 7u + bodyLen;
    while (off + 3u <= endOff) {
        uint8_t t = qmi[off];
        uint16_t tl = rdLe16(qmi + off + 1u);
        off += 3u;
        if (off + tl > endOff) break;
        if (t == 0x02u && tl >= 2u) {
            uint16_t n = rdLe16(qmi + off);
            if ((uint32_t)n + 2u <= tl) {
                pb = qmi + off + 2u;
                pbLen = n;
            }
            break;
        }
        off += tl;
    }
    if (!pb || pbLen == 0u) return 0u;

    // Decode outer SscClientResponse { f1 suid, f2 repeated event }
    const uint8_t *p = pb, *pend = pb + pbLen;
    uint32_t f = 0, w = 0, bl = 0, nEv = 0u;
    uint64_t v = 0, suidLo = 0u, suidHi = 0u;
    const uint8_t *b = nullptr;
    while ((p = pbNextField(p, pend, &f, &w, &v, &b, &bl)) != nullptr) {
        if (f == 1u && w == 2u && b) {
            const uint8_t *sp = b, *send = b + bl;
            uint32_t sf = 0, sw = 0, sbl = 0;
            uint64_t sv = 0;
            const uint8_t *sb = nullptr;
            while ((sp = pbNextField(sp, send, &sf, &sw, &sv, &sb, &sbl)) != nullptr) {
                if (sf == 1u && sw == 1u) suidLo = sv;
                else if (sf == 2u && sw == 1u) suidHi = sv;
            }
        } else if (f == 2u && w == 2u && b && nEv < maxEvents) {
            SnsIndEvent &ev = outEvents[nEv];
            memset(&ev, 0, sizeof(ev));
            const uint8_t *ep = b, *eend = b + bl;
            uint32_t ef = 0, ew = 0, ebl = 0;
            uint64_t evv = 0;
            const uint8_t *eb = nullptr, *pay = nullptr;
            uint32_t payLen = 0u;
            while ((ep = pbNextField(ep, eend, &ef, &ew, &evv, &eb, &ebl)) != nullptr) {
                if (ef == 1u && ew == 5u) ev.msgId = (uint32_t)evv;
                else if (ef == 2u && ew == 1u) ev.ts = evv;
                else if (ef == 3u && ew == 2u) { pay = eb; payLen = ebl; }
            }
            if (ev.msgId == kSnsEventConfig && suidLo == kSnsSuidLookupUid &&
                suidHi == kSnsSuidLookupUid && pay) {
                ev.isSuid = true;
                parseSnsSuidEventPayload(pay, payLen, ev.suid);
            } else if (ev.msgId == kSnsEventMeasurement && pay) {
                ev.isMeas = true;
                parseSnsMeasPayload(pay, payLen, ev.meas);
            } else if (ev.msgId == kSnsEventHall && pay) {
                ev.isHall = true;
                ev.rawLen = payLen < 8u ? (uint8_t)payLen : 8u;
                memcpy(ev.rawHead, pay, ev.rawLen);
                // sns_hall_event: field 1 = hall_event_type (enum varint: 0=FAR/OPEN, 1=NEAR/CLOSED)
                const uint8_t *hp = pay, *hend = pay + payLen;
                uint32_t hf = 0, hw = 0, hbl = 0;
                uint64_t hv = 0;
                const uint8_t *hb = nullptr;
                while ((hp = pbNextField(hp, hend, &hf, &hw, &hv, &hb, &hbl)) != nullptr) {
                    if (hf == 1u && hw == 0u) {
                        ev.hallEventType = (uint32_t)hv;
                        break;
                    }
                }
            }
            ++nEv;
        }
    }
    if (outSuidLow)  *outSuidLow  = suidLo;
    if (outSuidHigh) *outSuidHigh = suidHi;
    return nEv;
}

// ---------------------------------------------------------------------------
// 8. iPadOS-Grade 4-Way Orientation Debounce State Machine (Zero FPU)
// ---------------------------------------------------------------------------
// Orient codes match macOS CGDisplayRotation / 90 (hardware-verified on Boot #126 raw fb snaps):
//   0 = 0°   (Portrait upright:     Menu Bar at physical top    py=0)
//   1 = 90°  (Landscape 90° CW:     Menu Bar at physical left   px=0)
//   2 = 180° (Portrait upside-down: Menu Bar at physical bottom py=2519)
//   3 = 270° (Landscape 90° CCW:    Menu Bar at physical right  px=1679)
//
// Android / ADSP accel frame (after icm456xx_0_platform.orient x=+y, y=-x, z=+z):
//   +X points to physical right (px=1679), +Y to physical top (py=0), +Z out of screen.
//   Flat face-up:                        (    0,     0, +9807) -> flat deadzone, hold current
//   Portrait upright (macOS 0°):         (    0, +9807,     0) -> ay > 0 -> q=0 (0°)
//   Portrait upside-down (macOS 180°):   (    0, -9807,     0) -> ay < 0 -> q=2 (180°)
//   Landscape 90° CCW (right edge up):   (+9807,     0,     0) -> ax > 0 -> q=3 (macOS 270°)
//   Landscape 90° CW  (left edge up):    (-9807,     0,     0) -> ax < 0 -> q=1 (macOS 90°)
//
// Because Android CCW orientation (1=90° CCW, 3=270° CCW) and macOS CW CGDisplayRotation
// (90°=left edge up, 270°=right edge up) have opposite landscape signs, `swapLr = 1` is the
// hardware-verified default for OPD2515 (bridging both `device_orient` and `accel`).
//
// Flat deadzone: |az| > 8042 mm/s^2 (0.82g, ~55 deg pitch from vertical)
// Freefall/shake: |a| < 0.70g (6865) or |a| > 1.35g (13239)
// Hysteresis: ±18 deg around 45 deg diagonal: tan(63 deg) ≈ 1.96
// Dwell: 350 ms continuous stability before committing change
struct OrientFilterConfig {
    int32_t  flatAzMaxMilli;     // default 8042 (0.82g)
    int32_t  magMinMilli;        // default 6865 (0.70g)
    int32_t  magMaxMilli;        // default 13239 (1.35g)
    int32_t  hystRatioPct;       // default 196 (tan(45+18) = 1.96)
    uint32_t dwellMs;            // default 350 ms
    uint32_t lpfNum;             // IIR alpha numerator / 8 (default 4 => 0.5)
    uint8_t  swapLr;             // 1 (default, OPD2515): +X/DO=1 -> 270°(3), -X/DO=3 -> 90°(1)
    uint8_t  invertUd;           // 0 (default): +Y->0°(0), -Y->180°(2); 1: inverted
};

static inline OrientFilterConfig defaultOrientFilterConfig() {
    OrientFilterConfig c = {};
    c.flatAzMaxMilli = 8042;
    c.magMinMilli    = 6865;
    c.magMaxMilli    = 13239;
    c.hystRatioPct   = 196;
    c.dwellMs        = 350u;
    c.lpfNum         = 4u;
    c.swapLr         = 1u;
    c.invertUd       = 0u;
    return c;
}

struct OrientFilterState {
    OrientFilterConfig cfg;
    int32_t  filtX, filtY, filtZ;
    bool     hasFilt;
    int32_t  currentOrient;     // -1 unknown, or 0..3
    int32_t  candOrient;        // -1 none, or 0..3
    uint64_t candSinceMs;
    uint32_t seq;
    uint32_t rejectedFlat;
    uint32_t rejectedShake;
    uint32_t rejectedHyst;
};

static inline void orientFilterInit(OrientFilterState &st) {
    memset(&st, 0, sizeof(st));
    st.cfg           = defaultOrientFilterConfig();
    st.currentOrient = -1;
    st.candOrient    = -1;
}

static inline int32_t orientAbs32(int32_t v) { return v < 0 ? -v : v; }

// Returns true if currentOrient changed on this sample.
static inline bool orientFilterUpdateAccel(OrientFilterState &st,
                                           int32_t rawX, int32_t rawY, int32_t rawZ,
                                           uint64_t nowMs) {
    // 1. Low-pass filter
    if (!st.hasFilt) {
        st.filtX = rawX;
        st.filtY = rawY;
        st.filtZ = rawZ;
        st.hasFilt = true;
    } else {
        int32_t a = (int32_t)((st.cfg.lpfNum >= 1u && st.cfg.lpfNum <= 8u) ? st.cfg.lpfNum : 4u);
        st.filtX = (st.filtX * (8 - a) + rawX * a) / 8;
        st.filtY = (st.filtY * (8 - a) + rawY * a) / 8;
        st.filtZ = (st.filtZ * (8 - a) + rawZ * a) / 8;
    }

    int64_t fx = st.filtX, fy = st.filtY, fz = st.filtZ;
    int64_t magSq = fx * fx + fy * fy + fz * fz;
    int64_t minSq = (int64_t)st.cfg.magMinMilli * st.cfg.magMinMilli;
    int64_t maxSq = (int64_t)st.cfg.magMaxMilli * st.cfg.magMaxMilli;

    // 2. Freefall / violent shake guard
    if (magSq < minSq || magSq > maxSq) {
        st.candOrient = -1;
        st.rejectedShake++;
        return false;
    }

    // 3. Flat / supine deadzone (|az| > 0.82g)
    int32_t azAbs = orientAbs32(st.filtZ);
    if (azAbs > st.cfg.flatAzMaxMilli) {
        st.candOrient = -1;
        st.rejectedFlat++;
        return false;
    }

    // 4. Determine dominant in-plane axis with ±18° hysteresis around 45° diagonal
    int32_t axAbs = orientAbs32(st.filtX);
    int32_t ayAbs = orientAbs32(st.filtY);
    int32_t cand = -1;
    int32_t ratio = (st.cfg.hystRatioPct >= 100) ? st.cfg.hystRatioPct : 196;

    if (ayAbs >= axAbs) {
        int32_t q = (st.filtY >= 0) ? (st.cfg.invertUd ? 2 : 0) : (st.cfg.invertUd ? 0 : 2);
        if (q == st.currentOrient) {
            cand = q; // Staying in same quadrant
        } else if ((int64_t)ayAbs * 100 >= (int64_t)axAbs * ratio) {
            cand = q;
        }
    } else {
        int32_t q = (st.filtX >= 0) ? (st.cfg.swapLr ? 3 : 1) : (st.cfg.swapLr ? 1 : 3);
        if (q == st.currentOrient) {
            cand = q;
        } else if ((int64_t)axAbs * 100 >= (int64_t)ayAbs * ratio) {
            cand = q;
        }
    }

    if (cand < 0) {
        st.candOrient = -1;
        st.rejectedHyst++;
        return false;
    }

    if (cand == st.currentOrient) {
        st.candOrient = cand;
        return false;
    }

    // 5. Dwell stability check (350 ms)
    if (cand != st.candOrient) {
        st.candOrient  = cand;
        st.candSinceMs = nowMs;
        if (st.currentOrient < 0 && st.cfg.dwellMs == 0u) {
            st.currentOrient = cand;
            st.seq++;
            return true;
        }
        return false;
    }

    if (nowMs >= st.candSinceMs && (nowMs - st.candSinceMs) >= st.cfg.dwellMs) {
        st.currentOrient = cand;
        st.seq++;
        return true;
    }
    return false;
}

// Map ADSP QSH `device_orient` event (milli-units, e.g. 0, 1000, 2000, 3000, 4000)
// to macOS CGDisplayRotation orient code 0..3, or -1 if unknown/flat.
// Verified on OPD2515 hardware (Boot #126 raw fb snaps + Boot #127b + stock Android):
//   QSH `device_orient` emits Android CCW rotation enum in milli-units:
//     0 (0)    = Portrait 0°       (physical top    py=0    at top) -> macOS 0°   (q=0)
//     1 (1000) = Android 90° CCW   (physical right  px=1679 at top) -> macOS 270° (q=3, with swapLr=1)
//     2 (2000) = Portrait 180°     (physical bottom py=2519 at top) -> macOS 180° (q=2)
//     3 (3000) = Android 270° CCW  (physical left   px=0    at top) -> macOS 90°  (q=1, with swapLr=1)
//     4 (4000) = SNS_DEVICE_ORIENT_UNKNOWN / FLAT (lying flat on desk -> return -1, keep current!)
//   (`oneBased=true` is kept only as an optional legacy compatibility mode for 1..4 HALs.)
static inline int32_t mapDeviceOrientMilli(int32_t valMilli, bool oneBased, uint8_t swapLr) {
    if (valMilli < -500) return -1;
    int32_t v = (valMilli + 500) / 1000;
    int32_t q = -1;
    if (oneBased) {
        if (v >= 1 && v <= 4) q = (v - 1) & 3;
    } else {
        if (v >= 0 && v <= 3) q = v & 3;
        // v >= 4 (e.g. 4000 = UNKNOWN/FLAT) intentionally returns -1!
    }
    if (q == 1 && swapLr) q = 3;
    else if (q == 3 && swapLr) q = 1;
    return q;
}

} // namespace opd2515_orient
