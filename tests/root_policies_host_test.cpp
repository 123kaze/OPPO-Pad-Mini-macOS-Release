// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gate C real-source Mac/Linux host ASan+UBSan unit test for
// board/opd2515/package/Opd2515RootPoliciesProto.h (canonical VROOTC01 digest).

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "../board/opd2515/package/Opd2515RootPoliciesProto.h"

namespace {

// Minimal standalone FIPS 180-4 SHA-256 so this host test runs identically on macOS and Linux CI.
struct Sha256Ctx {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t buf[64];
    size_t buflen;
};

constexpr uint32_t kSha256K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

inline uint32_t rotr32(uint32_t x, unsigned n) {
    return (x >> n) | (x << (32u - n));
}

void sha256Transform(Sha256Ctx *ctx, const uint8_t block[64]) {
    uint32_t w[64];
    for (unsigned i = 0; i < 16u; ++i) {
        w[i] = (static_cast<uint32_t>(block[i * 4u]) << 24) |
               (static_cast<uint32_t>(block[i * 4u + 1u]) << 16) |
               (static_cast<uint32_t>(block[i * 4u + 2u]) << 8) |
               static_cast<uint32_t>(block[i * 4u + 3u]);
    }
    for (unsigned i = 16; i < 64u; ++i) {
        const uint32_t s0 = rotr32(w[i - 15u], 7) ^ rotr32(w[i - 15u], 18) ^ (w[i - 15u] >> 3);
        const uint32_t s1 = rotr32(w[i - 2u], 17) ^ rotr32(w[i - 2u], 19) ^ (w[i - 2u] >> 10);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }
    uint32_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2], d = ctx->state[3];
    uint32_t e = ctx->state[4], f = ctx->state[5], g = ctx->state[6], h = ctx->state[7];
    for (unsigned i = 0; i < 64u; ++i) {
        const uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        const uint32_t ch = (e & f) ^ ((~e) & g);
        const uint32_t temp1 = h + S1 + ch + kSha256K[i] + w[i];
        const uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t temp2 = S0 + maj;
        h = g; g = f; f = e; e = d + temp1;
        d = c; c = b; b = a; a = temp1 + temp2;
    }
    ctx->state[0] += a; ctx->state[1] += b; ctx->state[2] += c; ctx->state[3] += d;
    ctx->state[4] += e; ctx->state[5] += f; ctx->state[6] += g; ctx->state[7] += h;
}

int testSha256(const void *data, size_t len, uint8_t out[32]) {
    Sha256Ctx ctx = {
        {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
         0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u},
        0u, {}, 0u,
    };
    const auto *p = static_cast<const uint8_t *>(data);
    for (size_t i = 0; i < len; ++i) {
        ctx.buf[ctx.buflen++] = p[i];
        if (ctx.buflen == 64u) {
            sha256Transform(&ctx, ctx.buf);
            ctx.bitlen += 512u;
            ctx.buflen = 0u;
        }
    }
    ctx.bitlen += static_cast<uint64_t>(ctx.buflen) * 8u;
    ctx.buf[ctx.buflen++] = 0x80u;
    if (ctx.buflen > 56u) {
        while (ctx.buflen < 64u) ctx.buf[ctx.buflen++] = 0u;
        sha256Transform(&ctx, ctx.buf);
        ctx.buflen = 0u;
    }
    while (ctx.buflen < 56u) ctx.buf[ctx.buflen++] = 0u;
    for (unsigned i = 0; i < 8u; ++i) {
        ctx.buf[56u + i] = static_cast<uint8_t>((ctx.bitlen >> (56u - i * 8u)) & 0xffu);
    }
    sha256Transform(&ctx, ctx.buf);
    for (unsigned i = 0; i < 8u; ++i) {
        out[i * 4u]      = static_cast<uint8_t>((ctx.state[i] >> 24) & 0xffu);
        out[i * 4u + 1u] = static_cast<uint8_t>((ctx.state[i] >> 16) & 0xffu);
        out[i * 4u + 2u] = static_cast<uint8_t>((ctx.state[i] >> 8) & 0xffu);
        out[i * 4u + 3u] = static_cast<uint8_t>(ctx.state[i] & 0xffu);
    }
    return 1;
}

void write64Le(uint8_t *p, uint64_t v) {
    for (unsigned i = 0; i < 8u; ++i) p[i] = static_cast<uint8_t>((v >> (i * 8u)) & 0xffu);
}

void parseHex(const char *hex, uint8_t *out, size_t n) {
    auto nib = [](char c) -> uint8_t {
        if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
        if (c >= 'a' && c <= 'f') return static_cast<uint8_t>(c - 'a' + 10);
        if (c >= 'A' && c <= 'F') return static_cast<uint8_t>(c - 'A' + 10);
        assert(false);
        return 0;
    };
    size_t idx = 0;
    for (const char *q = hex; *q && idx < n; ++q) {
        if (*q == '-') continue;
        assert(q[1] != '\0');
        out[idx++] = static_cast<uint8_t>((nib(q[0]) << 4) | nib(q[1]));
        ++q;
    }
    assert(idx == n);
}

struct RootWindowSpec {
    const char *uuidStr;
    uint64_t imageBytes;
    uint64_t blocks;
    const char *imageShaHex;
    const char *tableShaHex;
};

// Exact pinned macOS 27.3 (26C5035r) root windows (must match scripts/prepare_runtime_inputs.py)
constexpr RootWindowSpec kPinned26C5035r[3] = {
    {
        "84581E99-85BE-4957-AC53-2947E887B3E4",
        14493417472ULL,
        3538432ULL,
        "40d8282eb8650da9b4d7437a981764c48d47ee4bdc5b8b362248f25ecbce0e70",
        "f10b77a0b2f0475c296a66c69ec3c1d26598dbca3e6b09751a0b1cc31af533b0",
    },
    {
        "6678E466-2F88-4C56-9408-DC7361BAA0BA",
        2917138432ULL,
        712192ULL,
        "14330ed990fe7022114b10718f4defe3049d49b6e5d52fd3ac71a487541cd1f3",
        "48402d8eccea26cd5e226830f97a08fe3c1d8d2265bdd38977c39b761a79d608",
    },
    {
        "F2AEA010-C8EB-4AF8-92A9-4B90781CD668",
        54525952ULL,
        13312ULL,
        "797bb1e07e354e80e75d3be2658d8f586b343dbdc05cb93cb880e772ab0d23d1",
        "8e0bfe4d34f4bda99b8f04fb2dc7af157ebf587631ed093b344023c4a092ec62",
    },
};

constexpr const char *kExpected26C5035rContentSha =
    "01a067531ff2fc3c200718373aabdefb1c64642859e50afa8cb9661c74a3dfd1";

std::vector<uint8_t> makeSignedPolicyHeader(const RootWindowSpec &w, uint8_t keyFill, uint64_t gen, uint8_t sigFill) {
    std::vector<uint8_t> out(opd2515_vroot::kSignedHeaderBytes, 0u);
    memcpy(out.data(), "VROOT01\0", 8u);
    opd2515_vroot::write32Le(out.data() + 8u, 1u);
    opd2515_vroot::write32Le(out.data() + 12u, 160u);
    opd2515_vroot::write32Le(out.data() + 16u, 4096u);
    opd2515_vroot::write32Le(out.data() + 20u, 0u);
    write64Le(out.data() + 24u, w.imageBytes);
    write64Le(out.data() + 32u, w.blocks);
    parseHex(w.uuidStr, out.data() + 40u, 16u);
    parseHex(w.imageShaHex, out.data() + 56u, 32u);
    parseHex(w.tableShaHex, out.data() + 88u, 32u);
    memset(out.data() + 120u, keyFill, 32u);
    write64Le(out.data() + 152u, gen);
    memset(out.data() + 160u, sigFill, 384u);
    return out;
}

std::vector<uint8_t> packBundle(const std::vector<std::vector<uint8_t>> &policies) {
    const size_t count = policies.size();
    size_t cursor = 32u + count * 16u;
    size_t total = cursor;
    for (const auto &p : policies) total += p.size();
    std::vector<uint8_t> b(total, 0u);
    memcpy(b.data(), "VROOTB01", 8u);
    write64Le(b.data() + 8u, 1u);
    write64Le(b.data() + 16u, count);
    write64Le(b.data() + 24u, total);
    for (size_t i = 0; i < count; ++i) {
        write64Le(b.data() + 32u + i * 16u, cursor);
        write64Le(b.data() + 40u + i * 16u, policies[i].size());
        memcpy(b.data() + cursor, policies[i].data(), policies[i].size());
        cursor += policies[i].size();
    }
    return b;
}

void testSha256SelfCheck() {
    // NIST FIPS 180-4 test vector: SHA256("abc")
    uint8_t d[32] = {};
    char hex[65] = {};
    assert(testSha256("abc", 3u, d) == 1);
    opd2515_vroot::formatSha256Hex(d, hex);
    assert(strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0);
}

void testPinnedContentDigestAndKeyIndependence() {
    uint8_t scratch[opd2515_vroot::kMaxCanonicalBytes];

    // Bundle A: keyFill=0x11, gen=1, sigFill=0xAA, order=[OS, SystemOS, App]
    auto bA = packBundle({
        makeSignedPolicyHeader(kPinned26C5035r[0], 0x11u, 1u, 0xaau),
        makeSignedPolicyHeader(kPinned26C5035r[1], 0x11u, 1u, 0xaau),
        makeSignedPolicyHeader(kPinned26C5035r[2], 0x11u, 1u, 0xaau),
    });

    // Bundle B: DIFFERENT owner key, DIFFERENT generation, DIFFERENT signature, DIFFERENT order=[App, OS, SystemOS]
    auto bB = packBundle({
        makeSignedPolicyHeader(kPinned26C5035r[2], 0x99u, 7u, 0x55u),
        makeSignedPolicyHeader(kPinned26C5035r[0], 0x99u, 7u, 0x55u),
        makeSignedPolicyHeader(kPinned26C5035r[1], 0x99u, 7u, 0x55u),
    });

    // Full bundle SHA-256 MUST differ (different owner keys/signatures)
    uint8_t fullA[32] = {}, fullB[32] = {};
    assert(testSha256(bA.data(), bA.size(), fullA) == 1);
    assert(testSha256(bB.data(), bB.size(), fullB) == 1);
    assert(memcmp(fullA, fullB, 32u) != 0);

    // Canonical VROOTC01 content SHA-256 MUST be identical and match pinned cross-language value
    uint8_t digA[32] = {}, digB[32] = {};
    char hexA[65] = {}, hexB[65] = {};
    assert(opd2515_vroot::computeBundleContentSha256(
        bA.data(), bA.size(), scratch, sizeof(scratch), testSha256, digA));
    assert(opd2515_vroot::computeBundleContentSha256(
        bB.data(), bB.size(), scratch, sizeof(scratch), testSha256, digB));
    opd2515_vroot::formatSha256Hex(digA, hexA);
    opd2515_vroot::formatSha256Hex(digB, hexB);
    assert(strcmp(hexA, hexB) == 0);
    assert(strcmp(hexA, kExpected26C5035rContentSha) == 0);
}

void testSingleBitContentMutationsChangeDigestOrReject() {
    uint8_t scratch[opd2515_vroot::kMaxCanonicalBytes];
    auto basePolicies = std::vector<std::vector<uint8_t>>{
        makeSignedPolicyHeader(kPinned26C5035r[0], 0x11u, 1u, 0xaau),
        makeSignedPolicyHeader(kPinned26C5035r[1], 0x11u, 1u, 0xaau),
        makeSignedPolicyHeader(kPinned26C5035r[2], 0x11u, 1u, 0xaau),
    };
    uint8_t baseDigest[32] = {};
    auto baseBundle = packBundle(basePolicies);
    assert(opd2515_vroot::computeBundleContentSha256(
        baseBundle.data(), baseBundle.size(), scratch, sizeof(scratch), testSha256, baseDigest));

    // Flip 1 bit in volume_uuid (offset 40), image_sha256 (offset 56), table_sha256 (offset 88)
    for (size_t off : {size_t(40u), size_t(56u), size_t(88u), size_t(119u)}) {
        auto mutated = basePolicies;
        mutated[0][off] ^= 0x01u;
        auto mb = packBundle(mutated);
        uint8_t d[32] = {};
        assert(opd2515_vroot::computeBundleContentSha256(
            mb.data(), mb.size(), scratch, sizeof(scratch), testSha256, d));
        assert(memcmp(d, baseDigest, 32u) != 0);
    }

    // Mutate image_bytes + blocks consistently (add 1 block) -> digest MUST change
    {
        RootWindowSpec modified = kPinned26C5035r[2];
        modified.imageBytes += 4096ULL;
        modified.blocks += 1ULL;
        auto mb = packBundle({
            basePolicies[0],
            basePolicies[1],
            makeSignedPolicyHeader(modified, 0x11u, 1u, 0xaau),
        });
        uint8_t d[32] = {};
        assert(opd2515_vroot::computeBundleContentSha256(
            mb.data(), mb.size(), scratch, sizeof(scratch), testSha256, d));
        assert(memcmp(d, baseDigest, 32u) != 0);
    }

    // Mutate only blocks without image_bytes -> MUST be rejected as invalid header
    {
        auto mutated = basePolicies;
        mutated[0][32u] ^= 0x01u;
        auto mb = packBundle(mutated);
        uint8_t d[32] = {};
        assert(!opd2515_vroot::computeBundleContentSha256(
            mb.data(), mb.size(), scratch, sizeof(scratch), testSha256, d));
    }
}

void testMalformedBundlesRejected() {
    uint8_t scratch[opd2515_vroot::kMaxCanonicalBytes];
    uint8_t d[32] = {};

    // Duplicate volume_uuid must be rejected
    auto dup = packBundle({
        makeSignedPolicyHeader(kPinned26C5035r[0], 0x11u, 1u, 0xaau),
        makeSignedPolicyHeader(kPinned26C5035r[0], 0x11u, 1u, 0xaau),
    });
    assert(!opd2515_vroot::computeBundleContentSha256(
        dup.data(), dup.size(), scratch, sizeof(scratch), testSha256, d));

    // Bad bundle magic
    auto bad = packBundle({makeSignedPolicyHeader(kPinned26C5035r[0], 0x11u, 1u, 0xaau)});
    bad[0] = 'X';
    assert(!opd2515_vroot::computeBundleContentSha256(
        bad.data(), bad.size(), scratch, sizeof(scratch), testSha256, d));

    // Scratch buffer too small
    auto ok = packBundle({makeSignedPolicyHeader(kPinned26C5035r[0], 0x11u, 1u, 0xaau)});
    assert(!opd2515_vroot::computeBundleContentSha256(
        ok.data(), ok.size(), scratch, 100u, testSha256, d));

    // Trailing byte
    ok.push_back(0u);
    assert(!opd2515_vroot::computeBundleContentSha256(
        ok.data(), ok.size(), scratch, sizeof(scratch), testSha256, d));

    // Empty / count=0 bundle
    uint8_t emptyBundle[32] = {};
    memcpy(emptyBundle, "VROOTB01", 8u);
    write64Le(emptyBundle + 8u, 1u);
    write64Le(emptyBundle + 16u, 0u);
    write64Le(emptyBundle + 24u, 32u);
    assert(!opd2515_vroot::computeBundleContentSha256(
        emptyBundle, sizeof(emptyBundle), scratch, sizeof(scratch), testSha256, d));
}

}  // namespace

int main() {
    testSha256SelfCheck();
    testPinnedContentDigestAndKeyIndependence();
    testSingleBitContentMutationsChangeDigestOrReject();
    testMalformedBundlesRejected();
    std::printf(
        "PASS: root_policies_host_test (4/4 suites: SHA-256 vector, VROOTC01=%s key/order invariance, 1-bit mutation sensitivity, malformed rejection + ASan/UBSan)\n",
        kExpected26C5035rContentSha
    );
    return 0;
}
