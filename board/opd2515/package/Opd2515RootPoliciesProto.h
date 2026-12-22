// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): Canonical deterministic VerifiedRoot content digest (VROOTC01).
//
// Pure zero-kernel-dependency header shared between:
//   - board/opd2515/package/Opd2515RootPolicies.cpp (XNU kernel)
//   - tests/root_policies_host_test.cpp (Gate C Mac/Linux host ASan+UBSan unit tests)
//
// Separates p16 root-disk content identity (OS/SystemOS/App image & hash-table invariants)
// from per-installation RSA-3072 owner key & signature identity:
//   canonical = "VROOTC01" (8B) || uint32_le(count) (4B) ||
//               for each policy sorted ascending by volume_uuid (header[40..56)):
//                   header[0..120)
//   where header[0..120) = magic("VROOT01\0", 8) + ver(4) + hdr_size(4) + blk_size(4) +
//                          flags(4) + image_bytes(8) + blocks(8) + volume_uuid(16) +
//                          image_sha256(32) + table_sha256(32) = 120 bytes
//   (excluding per-installation key_sha256[120..152), generation[152..160), signature[160..544)).

#ifndef OPD2515_ROOT_POLICIES_PROTO_H
#define OPD2515_ROOT_POLICIES_PROTO_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace opd2515_vroot {

static constexpr size_t kMaxPolicies = 16u;
static constexpr size_t kHeaderBytes = 160u;
static constexpr size_t kSignatureBytes = 384u;
static constexpr size_t kSignedHeaderBytes = kHeaderBytes + kSignatureBytes;  // 544 B
static constexpr size_t kContentPrefixBytes = 120u;
static constexpr size_t kBlockBytes = 4096u;
static constexpr size_t kVolumeUuidOffset = 40u;
static constexpr size_t kVolumeUuidBytes = 16u;
static constexpr size_t kCanonicalHeaderBytes = 12u;  // "VROOTC01"(8) + uint32_le(count)(4)
static constexpr size_t kMaxCanonicalBytes =
    kCanonicalHeaderBytes + kMaxPolicies * kContentPrefixBytes;  // 1932 B

// Matches vr_crypto::sha256 convention: returns non-zero on success, 0 on failure.
using Sha256Fn = int (*)(const void *data, size_t len, uint8_t out[32]);

static inline uint32_t read32Le(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

static inline uint64_t read64Le(const uint8_t *p) {
    uint64_t n = 0u;
    for (unsigned i = 0u; i < 8u; ++i) {
        n |= static_cast<uint64_t>(p[i]) << (i * 8u);
    }
    return n;
}

static inline void write32Le(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xffu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xffu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xffu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xffu);
}

static inline bool validatePolicyPrefix(const uint8_t *policy, size_t policyLen) {
    static const uint8_t kPolicyMagic[8] = {'V', 'R', 'O', 'O', 'T', '0', '1', 0};
    if (!policy || policyLen < kSignedHeaderBytes) {
        return false;
    }
    if (memcmp(policy, kPolicyMagic, 8u) != 0) {
        return false;
    }
    const uint32_t ver = read32Le(policy + 8u);
    const uint32_t hdrSize = read32Le(policy + 12u);
    const uint32_t blkSize = read32Le(policy + 16u);
    const uint32_t flags = read32Le(policy + 20u);
    if (ver != 1u || hdrSize != kHeaderBytes || blkSize != kBlockBytes || flags != 0u) {
        return false;
    }
    const uint64_t imageBytes = read64Le(policy + 24u);
    const uint64_t blocks = read64Le(policy + 32u);
    if (imageBytes == 0u) {
        return false;
    }
    const uint64_t expectedBlocks =
        (imageBytes / kBlockBytes) + ((imageBytes % kBlockBytes) != 0u ? 1u : 0u);
    if (blocks != expectedBlocks) {
        return false;
    }
    if (policyLen == kSignedHeaderBytes) {
        return true;
    }
    const size_t maxFullBlocks = (static_cast<size_t>(-1) - kSignedHeaderBytes) / 32u;
    if (blocks > static_cast<uint64_t>(maxFullBlocks)) {
        return false;
    }
    return policyLen == kSignedHeaderBytes + static_cast<size_t>(blocks) * 32u;
}

static inline bool buildCanonicalContentPayload(
    const uint8_t *bundle,
    size_t bundleLen,
    uint8_t *outBuf,
    size_t outCap,
    size_t *outLen
) {
    static const uint8_t kBundleMagic[8] = {'V', 'R', 'O', 'O', 'T', 'B', '0', '1'};
    static const uint8_t kCanonMagic[8] = {'V', 'R', 'O', 'O', 'T', 'C', '0', '1'};

    if (!bundle || !outBuf || !outLen || bundleLen < 32u) {
        return false;
    }
    if (memcmp(bundle, kBundleMagic, 8u) != 0 ||
        read64Le(bundle + 8u) != 1u ||
        read64Le(bundle + 24u) != static_cast<uint64_t>(bundleLen)) {
        return false;
    }
    const uint64_t count64 = read64Le(bundle + 16u);
    if (count64 == 0u || count64 > static_cast<uint64_t>(kMaxPolicies)) {
        return false;
    }
    const size_t count = static_cast<size_t>(count64);
    const size_t tableEnd = 32u + count * 16u;
    if (tableEnd > bundleLen) {
        return false;
    }

    const uint8_t *ptrs[kMaxPolicies] = {};
    size_t cursor = tableEnd;
    for (size_t i = 0u; i < count; ++i) {
        const uint64_t offset64 = read64Le(bundle + 32u + i * 16u);
        const uint64_t size64 = read64Le(bundle + 40u + i * 16u);
        if (offset64 != static_cast<uint64_t>(cursor) ||
            size64 < static_cast<uint64_t>(kSignedHeaderBytes) ||
            size64 > static_cast<uint64_t>(bundleLen - cursor)) {
            return false;
        }
        const size_t size = static_cast<size_t>(size64);
        const uint8_t *policy = bundle + cursor;
        if (!validatePolicyPrefix(policy, size)) {
            return false;
        }
        ptrs[i] = policy;
        cursor += size;
    }
    if (cursor != bundleLen) {
        return false;
    }

    // Insertion-sort policies strictly ascending by 16-byte volume_uuid (zero STL deps).
    for (size_t i = 1u; i < count; ++i) {
        const uint8_t *key = ptrs[i];
        size_t j = i;
        while (j > 0u &&
               memcmp(key + kVolumeUuidOffset, ptrs[j - 1u] + kVolumeUuidOffset, kVolumeUuidBytes) < 0) {
            ptrs[j] = ptrs[j - 1u];
            --j;
        }
        ptrs[j] = key;
    }
    // Reject duplicate volume_uuid entries to guarantee a unique canonical ordering.
    for (size_t i = 1u; i < count; ++i) {
        if (memcmp(ptrs[i - 1u] + kVolumeUuidOffset, ptrs[i] + kVolumeUuidOffset, kVolumeUuidBytes) == 0) {
            return false;
        }
    }

    const size_t needed = kCanonicalHeaderBytes + count * kContentPrefixBytes;
    if (outCap < needed) {
        return false;
    }
    memcpy(outBuf, kCanonMagic, 8u);
    write32Le(outBuf + 8u, static_cast<uint32_t>(count));
    for (size_t i = 0u; i < count; ++i) {
        memcpy(outBuf + kCanonicalHeaderBytes + i * kContentPrefixBytes, ptrs[i], kContentPrefixBytes);
    }
    *outLen = needed;
    return true;
}

static inline bool computeBundleContentSha256(
    const uint8_t *bundle,
    size_t bundleLen,
    uint8_t *scratchBuf,
    size_t scratchCap,
    Sha256Fn sha256Fn,
    uint8_t outDigest[32]
) {
    if (!sha256Fn || !outDigest) {
        return false;
    }
    size_t canonLen = 0u;
    if (!buildCanonicalContentPayload(bundle, bundleLen, scratchBuf, scratchCap, &canonLen)) {
        return false;
    }
    return sha256Fn(scratchBuf, canonLen, outDigest) != 0;
}

static inline void formatSha256Hex(const uint8_t digest[32], char outHex[65]) {
    static const char kHex[] = "0123456789abcdef";
    for (unsigned i = 0u; i < 32u; ++i) {
        outHex[i * 2u] = kHex[digest[i] >> 4];
        outHex[i * 2u + 1u] = kHex[digest[i] & 0x0fu];
    }
    outHex[64] = '\0';
}

}  // namespace opd2515_vroot

#endif  // OPD2515_ROOT_POLICIES_PROTO_H
