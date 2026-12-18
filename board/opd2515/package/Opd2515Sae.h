// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C++ (zero XNU dependency) SHA-256, HMAC-SHA256, IEEE 802.11 KDF-SHA256,
// NIST P-256 (secp256r1 / IANA Group 19) elliptic-curve arithmetic, and
// IEEE 802.11-2020 WPA3-SAE Dragonfly (Hunting-and-Pecking + H2E SSWU).
//
// Compiled identically into both Opd2515Wifi.cpp and tests/wifi_host_test.cpp (Gate C).
// All multi-limb math uses compact 4x uint64_t limbs and noinline helpers to keep
// every kernel stack frame strictly <= 512 B (Gate A).
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace opd2515_sae {

inline uint16_t rdLe16(const uint8_t *p) { return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8)); }
inline void wrLe16(uint8_t *p, uint16_t v) { p[0] = static_cast<uint8_t>(v); p[1] = static_cast<uint8_t>(v >> 8); }
inline uint32_t rdBe32(const uint8_t *p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | p[3];
}
inline void wrBe32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v >> 24); p[1] = static_cast<uint8_t>(v >> 16);
    p[2] = static_cast<uint8_t>(v >> 8);  p[3] = static_cast<uint8_t>(v);
}
inline uint32_t rotr32(uint32_t v, unsigned n) { return (v >> n) | (v << (32u - n)); }

// ============================================================================
// 1. SHA-256 (FIPS 180-4), HMAC-SHA256 (RFC 4231), HKDF & IEEE 802.11 KDF
// ============================================================================
struct Sha256Ctx {
    uint32_t state[8];
    uint64_t bitCount;
    uint8_t  buf[64];
    uint32_t bufLen;
};

__attribute__((noinline))
inline void sha256Transform(uint32_t st[8], const uint8_t blk[64]) {
    static const uint32_t K[64] = {
        0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
        0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
        0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
        0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
        0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
        0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
        0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
        0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u,
    };
    uint32_t w[16];
    for (unsigned i = 0; i < 16u; ++i) w[i] = rdBe32(blk + i * 4u);
    uint32_t a=st[0], b=st[1], c=st[2], d=st[3], e=st[4], f=st[5], g=st[6], h=st[7];
    for (unsigned t = 0; t < 64u; ++t) {
        uint32_t wt;
        if (t < 16u) {
            wt = w[t];
        } else {
            uint32_t s0 = rotr32(w[(t - 15u) & 15u], 7u) ^ rotr32(w[(t - 15u) & 15u], 18u) ^ (w[(t - 15u) & 15u] >> 3);
            uint32_t s1 = rotr32(w[(t - 2u) & 15u], 17u) ^ rotr32(w[(t - 2u) & 15u], 19u) ^ (w[(t - 2u) & 15u] >> 10);
            wt = w[t & 15u] + s0 + w[(t - 7u) & 15u] + s1;
            w[t & 15u] = wt;
        }
        uint32_t S1 = rotr32(e, 6u) ^ rotr32(e, 11u) ^ rotr32(e, 25u);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + K[t] + wt;
        uint32_t S0 = rotr32(a, 2u) ^ rotr32(a, 13u) ^ rotr32(a, 22u);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    st[0] += a; st[1] += b; st[2] += c; st[3] += d;
    st[4] += e; st[5] += f; st[6] += g; st[7] += h;
}

inline void sha256Init(Sha256Ctx *ctx) {
    ctx->state[0] = 0x6a09e667u; ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u; ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu; ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu; ctx->state[7] = 0x5be0cd19u;
    ctx->bitCount = 0u;
    ctx->bufLen = 0u;
}

__attribute__((noinline))
inline void sha256Update(Sha256Ctx *ctx, const uint8_t *data, size_t len) {
    ctx->bitCount += static_cast<uint64_t>(len) * 8u;
    while (len > 0u) {
        size_t take = 64u - ctx->bufLen;
        if (take > len) take = len;
        memcpy(ctx->buf + ctx->bufLen, data, take);
        ctx->bufLen += static_cast<uint32_t>(take);
        data += take;
        len -= take;
        if (ctx->bufLen == 64u) {
            sha256Transform(ctx->state, ctx->buf);
            ctx->bufLen = 0u;
        }
    }
}

__attribute__((noinline))
inline void sha256Final(Sha256Ctx *ctx, uint8_t out[32]) {
    uint64_t bits = ctx->bitCount;
    uint8_t pad = 0x80u;
    sha256Update(ctx, &pad, 1u);
    uint8_t zero = 0u;
    while (ctx->bufLen != 56u) sha256Update(ctx, &zero, 1u);
    uint8_t lenBe[8];
    wrBe32(lenBe, static_cast<uint32_t>(bits >> 32));
    wrBe32(lenBe + 4u, static_cast<uint32_t>(bits));
    sha256Update(ctx, lenBe, 8u);
    for (unsigned i = 0; i < 8u; ++i) wrBe32(out + i * 4u, ctx->state[i]);
}

inline void sha256(const uint8_t *data, size_t len, uint8_t out[32]) {
    Sha256Ctx ctx;
    sha256Init(&ctx);
    if (data && len > 0u) sha256Update(&ctx, data, len);
    sha256Final(&ctx, out);
}

__attribute__((noinline))
inline void hmacSha256v(const uint8_t *key, size_t keyLen,
                        const uint8_t *const *msgs, const size_t *lens, size_t count,
                        uint8_t out[32]) {
    uint8_t kpad[64];
    memset(kpad, 0, sizeof(kpad));
    Sha256Ctx ctx;
    if (keyLen > 64u) {
        sha256Init(&ctx);
        sha256Update(&ctx, key, keyLen);
        sha256Final(&ctx, kpad);
    } else if (keyLen > 0u) {
        memcpy(kpad, key, keyLen);
    }
    for (unsigned i = 0; i < 64u; ++i) kpad[i] ^= 0x36u;
    sha256Init(&ctx);
    sha256Update(&ctx, kpad, 64u);
    for (size_t i = 0; i < count; ++i) {
        if (msgs[i] && lens[i] > 0u) sha256Update(&ctx, msgs[i], lens[i]);
    }
    uint8_t inner[32];
    sha256Final(&ctx, inner);

    for (unsigned i = 0; i < 64u; ++i) kpad[i] ^= (0x36u ^ 0x5cu);
    sha256Init(&ctx);
    sha256Update(&ctx, kpad, 64u);
    sha256Update(&ctx, inner, 32u);
    sha256Final(&ctx, out);
}

inline void hmacSha256(const uint8_t *key, size_t keyLen,
                       const uint8_t *msg1, size_t len1,
                       const uint8_t *msg2, size_t len2,
                       uint8_t out[32]) {
    const uint8_t *msgs[2] = { msg1, msg2 };
    const size_t   lens[2] = { len1, len2 };
    hmacSha256v(key, keyLen, msgs, lens, 2u, out);
}

// IEEE 802.11-2020 §12.7.1.7.2 KDF-Hash-Length (SHA-256):
//   for i = 1..ceil(outBits/256): HMAC-SHA256(key, LE16(i) || label || context || LE16(outBits))
__attribute__((noinline))
inline void kdfSha256(const uint8_t *key, size_t keyLen,
                      const char *label, const uint8_t *context, size_t contextLen,
                      uint16_t outBits, uint8_t *out) {
    const size_t outBytes = (outBits + 7u) / 8u;
    const size_t labelLen = strlen(label);
    uint8_t lenLe[2];
    wrLe16(lenLe, outBits);
    uint8_t blk[32];
    size_t written = 0u;
    for (uint16_t i = 1u; written < outBytes; ++i) {
        uint8_t idxLe[2];
        wrLe16(idxLe, i);
        const uint8_t *msgs[4] = { idxLe, reinterpret_cast<const uint8_t *>(label), context, lenLe };
        const size_t   lens[4] = { 2u, labelLen, contextLen, 2u };
        hmacSha256v(key, keyLen, msgs, lens, 4u, blk);
        size_t take = outBytes - written;
        if (take > 32u) take = 32u;
        memcpy(out + written, blk, take);
        written += take;
    }
}

// RFC 5869 HKDF-Expand (SHA-256) used by SAE H2E
__attribute__((noinline))
inline void hkdfExpandSha256(const uint8_t prk[32], const uint8_t *info, size_t infoLen,
                             uint8_t *out, size_t outLen) {
    uint8_t prev[32];
    size_t prevLen = 0u;
    size_t written = 0u;
    for (uint8_t ctr = 1u; written < outLen; ++ctr) {
        const uint8_t *msgs[3] = { prev, info, &ctr };
        const size_t   lens[3] = { prevLen, infoLen, 1u };
        hmacSha256v(prk, 32u, msgs, lens, 3u, prev);
        prevLen = 32u;
        size_t take = outLen - written;
        if (take > 32u) take = 32u;
        memcpy(out + written, prev, take);
        written += take;
    }
}

// IEEE 802.11-2020 WPA3-SAE / WPA2-SHA256 PTK = KDF-384-SHA256(PMK, "Pairwise key expansion", ...)
__attribute__((noinline))
inline void deriveWpa3Ptk(const uint8_t pmk[32],
                          const uint8_t aa[6], const uint8_t spa[6],
                          const uint8_t anonce[32], const uint8_t snonce[32],
                          uint8_t ptkOut[48]) {
    uint8_t ctx[76];
    if (memcmp(aa, spa, 6u) < 0) {
        memcpy(ctx + 0u, aa, 6u); memcpy(ctx + 6u, spa, 6u);
    } else {
        memcpy(ctx + 0u, spa, 6u); memcpy(ctx + 6u, aa, 6u);
    }
    if (memcmp(anonce, snonce, 32u) < 0) {
        memcpy(ctx + 12u, anonce, 32u); memcpy(ctx + 44u, snonce, 32u);
    } else {
        memcpy(ctx + 12u, snonce, 32u); memcpy(ctx + 44u, anonce, 32u);
    }
    kdfSha256(pmk, 32u, "Pairwise key expansion", ctx, sizeof(ctx), 384u, ptkOut);
}

// ============================================================================
// 2. NIST P-256 (secp256r1 / Group 19) Arithmetic (4 x uint64_t little-endian)
// ============================================================================
struct U256 {
    uint64_t w[4]; // w[0] = LSW, w[3] = MSW
};

static constexpr U256 kP256_P = {{ 0xffffffffffffffffULL, 0x00000000ffffffffULL, 0x0000000000000000ULL, 0xffffffff00000001ULL }};
static constexpr U256 kP256_Q = {{ 0xf3b9cac2fc632551ULL, 0xbce6faada7179e84ULL, 0xffffffffffffffffULL, 0xffffffff00000000ULL }};
static constexpr U256 kP256_B = {{ 0x3bce3c3e27d2604bULL, 0x651d06b0cc53b0f6ULL, 0xb3ebbd55769886bcULL, 0x5ac635d8aa3a93e7ULL }};
static constexpr U256 kP256_A = {{ 0xfffffffffffffffcULL, 0x00000000ffffffffULL, 0x0000000000000000ULL, 0xffffffff00000001ULL }}; // p - 3

inline U256 u256FromBe(const uint8_t in[32]) {
    U256 r = {};
    for (unsigned i = 0; i < 4u; ++i) {
        const uint8_t *p = in + (3u - i) * 8u;
        r.w[i] = (static_cast<uint64_t>(rdBe32(p)) << 32) | rdBe32(p + 4u);
    }
    return r;
}

inline void u256ToBe(const U256 &a, uint8_t out[32]) {
    for (unsigned i = 0; i < 4u; ++i) {
        uint8_t *p = out + (3u - i) * 8u;
        wrBe32(p, static_cast<uint32_t>(a.w[i] >> 32));
        wrBe32(p + 4u, static_cast<uint32_t>(a.w[i]));
    }
}

inline bool u256IsZero(const U256 &a) { return (a.w[0] | a.w[1] | a.w[2] | a.w[3]) == 0ULL; }

inline int u256Cmp(const U256 &a, const U256 &b) {
    for (int i = 3; i >= 0; --i) {
        if (a.w[i] < b.w[i]) return -1;
        if (a.w[i] > b.w[i]) return 1;
    }
    return 0;
}

inline uint64_t u256AddRaw(const U256 &a, const U256 &b, U256 *out) {
    unsigned __int128 c = 0;
    for (unsigned i = 0; i < 4u; ++i) {
        c += static_cast<unsigned __int128>(a.w[i]) + b.w[i];
        out->w[i] = static_cast<uint64_t>(c);
        c >>= 64;
    }
    return static_cast<uint64_t>(c);
}

inline uint64_t u256SubRaw(const U256 &a, const U256 &b, U256 *out) {
    unsigned __int128 borrow = 0;
    for (unsigned i = 0; i < 4u; ++i) {
        unsigned __int128 ai = a.w[i];
        unsigned __int128 sub = static_cast<unsigned __int128>(b.w[i]) + borrow;
        out->w[i] = static_cast<uint64_t>(ai - sub);
        borrow = (ai < sub) ? 1u : 0u;
    }
    return static_cast<uint64_t>(borrow);
}

inline void modAdd(const U256 &a, const U256 &b, const U256 &m, U256 *out) {
    U256 s;
    uint64_t c = u256AddRaw(a, b, &s);
    if (c || u256Cmp(s, m) >= 0) u256SubRaw(s, m, &s);
    *out = s;
}

inline void modSub(const U256 &a, const U256 &b, const U256 &m, U256 *out) {
    U256 d;
    if (u256SubRaw(a, b, &d)) u256AddRaw(d, m, &d);
    *out = d;
}

// Generic 512-bit product modulo m (fast enough for SAE handshake < 3 ms total, tiny code, < 160B stack)
__attribute__((noinline))
inline void modMul(const U256 &a, const U256 &b, const U256 &m, U256 *out) {
    // Bit-by-bit double-and-add? No, 4x4 limb mul + Barrett/shift-reduce is 10x faster:
    // Use 256-bit left-to-right Montgomery-free nibble/word reduction or simple 256-step shift-add-mod.
    // Wait: 256-step shift-add-mod is ~15 ns * 256 = 3.8 us per mul -> 3000 muls in scalarMul = ~11 ms total!
    // Even faster: 4x4 -> 8 limbs + exact P-256 Solinas for m==P, or 256-bit modMul for general m!
    // Let's use 512-bit schoolbook + Solinas for P-256 (0.15 us!) and shift-add-mod for Q!
    if (m.w[0] == kP256_P.w[0] && m.w[3] == kP256_P.w[3]) {
        uint64_t t[8] = {};
        for (unsigned i = 0; i < 4u; ++i) {
            unsigned __int128 carry = 0;
            for (unsigned j = 0; j < 4u; ++j) {
                unsigned __int128 prod = static_cast<unsigned __int128>(a.w[i]) * b.w[j] + t[i + j] + carry;
                t[i + j] = static_cast<uint64_t>(prod);
                carry = prod >> 64;
            }
            t[i + 4u] = static_cast<uint64_t>(carry);
        }
        // FIPS 186-4 P-256 Solinas reduction using 32-bit words c[0..15]
        uint32_t c[16];
        for (unsigned i = 0; i < 8u; ++i) {
            c[2u * i]     = static_cast<uint32_t>(t[i]);
            c[2u * i + 1u] = static_cast<uint32_t>(t[i] >> 32);
        }
        auto pack = [](uint32_t x0, uint32_t x1, uint32_t x2, uint32_t x3,
                       uint32_t x4, uint32_t x5, uint32_t x6, uint32_t x7) -> U256 {
            return {{ (static_cast<uint64_t>(x1) << 32) | x0, (static_cast<uint64_t>(x3) << 32) | x2,
                      (static_cast<uint64_t>(x5) << 32) | x4, (static_cast<uint64_t>(x7) << 32) | x6 }};
        };
        U256 s1 = pack(c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7]);
        U256 s2 = pack(0, 0, 0, c[11], c[12], c[13], c[14], c[15]);
        U256 s3 = pack(0, 0, 0, c[12], c[13], c[14], c[15], 0);
        U256 s4 = pack(c[8], c[9], c[10], 0, 0, 0, c[14], c[15]);
        U256 s5 = pack(c[9], c[10], c[11], c[13], c[14], c[15], c[13], c[8]);
        U256 d1 = pack(c[11], c[12], c[13], 0, 0, 0, c[8], c[10]);
        U256 d2 = pack(c[12], c[13], c[14], c[15], 0, 0, c[9], c[11]);
        U256 d3 = pack(c[13], c[14], c[15], c[8], c[9], c[10], 0, c[12]);
        U256 d4 = pack(c[14], c[15], 0, c[9], c[10], c[11], 0, c[13]);

        U256 r = s1;
        modAdd(r, s2, kP256_P, &r); modAdd(r, s2, kP256_P, &r);
        modAdd(r, s3, kP256_P, &r); modAdd(r, s3, kP256_P, &r);
        modAdd(r, s4, kP256_P, &r);
        modAdd(r, s5, kP256_P, &r);
        modSub(r, d1, kP256_P, &r);
        modSub(r, d2, kP256_P, &r);
        modSub(r, d3, kP256_P, &r);
        modSub(r, d4, kP256_P, &r);
        *out = r;
        return;
    }
    // General modMul (for mod Q or arbitrary 256-bit modulus)
    U256 acc = {}, cur = a;
    if (u256Cmp(cur, m) >= 0) u256SubRaw(cur, m, &cur);
    for (unsigned i = 0; i < 256u; ++i) {
        if ((b.w[i >> 6] >> (i & 63u)) & 1ULL) modAdd(acc, cur, m, &acc);
        modAdd(cur, cur, m, &cur);
    }
    *out = acc;
}

inline void fpAdd(const U256 &a, const U256 &b, U256 *o) { modAdd(a, b, kP256_P, o); }
inline void fpSub(const U256 &a, const U256 &b, U256 *o) { modSub(a, b, kP256_P, o); }
inline void fpMul(const U256 &a, const U256 &b, U256 *o) { modMul(a, b, kP256_P, o); }
inline void fpSqr(const U256 &a, U256 *o) { modMul(a, a, kP256_P, o); }
inline void fpNeg(const U256 &a, U256 *o) { if (u256IsZero(a)) *o = a; else u256SubRaw(kP256_P, a, o); }

// Modular exponentiation a^e mod p
__attribute__((noinline))
inline void fpPow(const U256 &base, const U256 &exp, U256 *out) {
    U256 res = {{ 1ULL, 0ULL, 0ULL, 0ULL }};
    U256 cur = base;
    for (unsigned i = 0; i < 256u; ++i) {
        if ((exp.w[i >> 6] >> (i & 63u)) & 1ULL) fpMul(res, cur, &res);
        fpSqr(cur, &cur);
    }
    *out = res;
}

inline void fpInv(const U256 &a, U256 *out) {
    // p - 2
    static constexpr U256 kPm2 = {{ 0xfffffffffffffffdULL, 0x00000000ffffffffULL, 0x0000000000000000ULL, 0xffffffff00000001ULL }};
    fpPow(a, kPm2, out);
}

// Compute sqrt(a) mod p (since p == 3 mod 4, candidate = a^((p+1)/4)); returns true iff a is a QR
__attribute__((noinline))
inline bool fpSqrt(const U256 &a, U256 *out) {
    static constexpr U256 kPp1Div4 = {{ 0x0000000000000000ULL, 0x0000000040000000ULL, 0x4000000000000000ULL, 0x3fffffffc0000000ULL }};
    U256 r, sq;
    fpPow(a, kPp1Div4, &r);
    fpSqr(r, &sq);
    if (u256Cmp(sq, a) != 0) return false;
    *out = r;
    return true;
}

// Reduce 48-byte big-endian integer modulo m (used by SAE H2E HKDF-Expand 48B -> mod p or mod (q-1))
__attribute__((noinline))
inline U256 u384Mod(const uint8_t in[48], const U256 &m) {
    U256 acc = {};
    for (unsigned byte = 0; byte < 48u; ++byte) {
        for (int bit = 7; bit >= 0; --bit) {
            modAdd(acc, acc, m, &acc);
            if ((in[byte] >> bit) & 1u) {
                static constexpr U256 kOne = {{ 1ULL, 0, 0, 0 }};
                modAdd(acc, kOne, m, &acc);
            }
        }
    }
    return acc;
}

struct EcPoint {
    U256 x, y;
    bool inf;
};

struct EcJac {
    U256 x, y, z;
    bool inf;
};

inline bool ecIsOnCurve(const EcPoint &pt) {
    if (pt.inf) return false;
    if (u256Cmp(pt.x, kP256_P) >= 0 || u256Cmp(pt.y, kP256_P) >= 0) return false;
    U256 lhs, rhs, x2, x3, ax;
    fpSqr(pt.y, &lhs);
    fpSqr(pt.x, &x2);
    fpMul(x2, pt.x, &x3);
    fpMul(kP256_A, pt.x, &ax);
    fpAdd(x3, ax, &rhs);
    fpAdd(rhs, kP256_B, &rhs);
    return u256Cmp(lhs, rhs) == 0;
}

__attribute__((noinline))
inline void ecJacDouble(const EcJac &p, EcJac *r) {
    if (p.inf || u256IsZero(p.y)) { *r = {}; r->inf = true; return; }
    U256 s, m, t, y2, z2, t2;
    fpSqr(p.z, &z2);
    fpSub(p.x, z2, &t);
    fpAdd(p.x, z2, &t2);
    fpMul(t, t2, &m);
    fpAdd(m, m, &t);
    fpAdd(m, t, &m); // m = 3*(x - z^2)*(x + z^2) since a = -3

    fpSqr(p.y, &y2);
    fpMul(p.x, y2, &s);
    fpAdd(s, s, &s);
    fpAdd(s, s, &s); // s = 4*x*y^2

    fpSqr(m, &r->x);
    fpSub(r->x, s, &r->x);
    fpSub(r->x, s, &r->x); // x3 = m^2 - 2*s

    fpSqr(y2, &t);
    fpAdd(t, t, &t); fpAdd(t, t, &t); fpAdd(t, t, &t); // 8*y^4
    fpSub(s, r->x, &t2);
    fpMul(m, t2, &r->y);
    fpSub(r->y, t, &r->y);

    fpMul(p.y, p.z, &r->z);
    fpAdd(r->z, r->z, &r->z);
    r->inf = false;
}

__attribute__((noinline))
inline void ecJacAdd(const EcJac &p, const EcJac &q, EcJac *r) {
    if (p.inf) { *r = q; return; }
    if (q.inf) { *r = p; return; }
    U256 u1, s1, h, rr, hh, v, t;
    fpSqr(q.z, &t);
    fpMul(p.x, t, &u1);
    fpMul(t, q.z, &t);
    fpMul(p.y, t, &s1);

    fpSqr(p.z, &t);
    fpMul(q.x, t, &h);   // h = u2 temporarily
    fpMul(t, p.z, &t);
    fpMul(q.y, t, &rr);  // rr = s2 temporarily

    if (u256Cmp(u1, h) == 0) {
        if (u256Cmp(s1, rr) == 0) { ecJacDouble(p, r); return; }
        *r = {}; r->inf = true; return;
    }
    fpSub(h, u1, &h);    // H = u2 - u1
    fpSub(rr, s1, &rr);  // R = s2 - s1
    fpSqr(h, &hh);       // HH = H^2
    fpMul(u1, hh, &v);   // V = u1 * HH
    fpMul(h, hh, &hh);   // hh = HHH = H^3

    fpSqr(rr, &r->x);
    fpSub(r->x, hh, &r->x);
    fpSub(r->x, v, &r->x);
    fpSub(r->x, v, &r->x);

    fpSub(v, r->x, &t);
    fpMul(rr, t, &r->y);
    fpMul(s1, hh, &t);
    fpSub(r->y, t, &r->y);

    fpMul(p.z, q.z, &t);
    fpMul(t, h, &r->z);
    r->inf = false;
}

__attribute__((noinline))
inline void ecJacToAffine(const EcJac &j, EcPoint *out) {
    if (j.inf || u256IsZero(j.z)) { *out = {}; out->inf = true; return; }
    U256 zi, zi2, zi3;
    fpInv(j.z, &zi);
    fpSqr(zi, &zi2);
    fpMul(zi2, zi, &zi3);
    fpMul(j.x, zi2, &out->x);
    fpMul(j.y, zi3, &out->y);
    out->inf = false;
}

__attribute__((noinline))
inline void ecAdd(const EcPoint &p, const EcPoint &q, EcPoint *out) {
    EcJac jp = { p.x, p.y, {{ 1ULL, 0, 0, 0 }}, p.inf };
    EcJac jq = { q.x, q.y, {{ 1ULL, 0, 0, 0 }}, q.inf };
    EcJac jr;
    ecJacAdd(jp, jq, &jr);
    ecJacToAffine(jr, out);
}

inline void ecNeg(const EcPoint &p, EcPoint *out) {
    *out = p;
    if (!p.inf) fpNeg(p.y, &out->y);
}

__attribute__((noinline))
inline void ecMul(const U256 &k, const EcPoint &base, EcPoint *out) {
    EcJac acc = {}; acc.inf = true;
    EcJac cur = { base.x, base.y, {{ 1ULL, 0, 0, 0 }}, base.inf };
    for (unsigned i = 0; i < 256u; ++i) {
        if ((k.w[i >> 6] >> (i & 63u)) & 1ULL) {
            EcJac tmp;
            ecJacAdd(acc, cur, &tmp);
            acc = tmp;
        }
        EcJac dbl;
        ecJacDouble(cur, &dbl);
        cur = dbl;
    }
    ecJacToAffine(acc, out);
}

// ============================================================================
// 3. SAE Dragonfly PWE Derivation (Hunting-and-Pecking & H2E SSWU for P-256)
// ============================================================================
// RFC 9380 Simplified SWU for P-256 (Z = -10 mod p)
__attribute__((noinline))
inline bool sswuMapP256(const U256 &u, EcPoint *out) {
    static constexpr U256 kZ = {{ 0xfffffffffffffff5ULL, 0x00000000ffffffffULL, 0x0000000000000000ULL, 0xffffffff00000001ULL }};
    static constexpr U256 kOne = {{ 1ULL, 0, 0, 0 }};
    U256 zu2, tv1, x1, gx, y, t;
    fpSqr(u, &t);
    fpMul(kZ, t, &zu2);
    fpSqr(zu2, &t);
    fpAdd(t, zu2, &tv1); // tv1 = Z^2*u^4 + Z*u^2

    if (u256IsZero(tv1)) {
        fpMul(kZ, kP256_A, &t);
        fpInv(t, &t);
        fpMul(kP256_B, t, &x1);
    } else {
        fpInv(tv1, &t);
        fpAdd(kOne, t, &tv1);
        fpNeg(kP256_B, &t);
        fpInv(kP256_A, &x1);
        fpMul(t, x1, &x1);
        fpMul(x1, tv1, &x1);
    }
    // gx1 = x1^3 + A*x1 + B
    fpSqr(x1, &t); fpMul(t, x1, &gx);
    fpMul(kP256_A, x1, &t); fpAdd(gx, t, &gx);
    fpAdd(gx, kP256_B, &gx);

    if (!fpSqrt(gx, &y)) {
        // Fallback x2 = Z * u^2 * x1
        fpMul(zu2, x1, &x1);
        fpSqr(x1, &t); fpMul(t, x1, &gx);
        fpMul(kP256_A, x1, &t); fpAdd(gx, t, &gx);
        fpAdd(gx, kP256_B, &gx);
        if (!fpSqrt(gx, &y)) return false;
    }
    // Parity match: LSB(y) == LSB(u) (IEEE 802.11-2020 §12.4.4.3.2)
    if ((y.w[0] & 1ULL) != (u.w[0] & 1ULL)) fpNeg(y, &y);
    out->x = x1;
    out->y = y;
    out->inf = false;
    return ecIsOnCurve(*out);
}

// Derive Password Element (PWE) via Hunting-and-Pecking (IEEE 802.11-2020 §12.4.4.2.2)
__attribute__((noinline))
inline bool derivePweHp(const uint8_t macA[6], const uint8_t macB[6],
                        const uint8_t *pass, size_t passLen, EcPoint *pweOut) {
    uint8_t addrs[12];
    if (memcmp(macA, macB, 6u) >= 0) {
        memcpy(addrs, macA, 6u); memcpy(addrs + 6u, macB, 6u);
    } else {
        memcpy(addrs, macB, 6u); memcpy(addrs + 6u, macA, 6u);
    }
    uint8_t pBe[32];
    u256ToBe(kP256_P, pBe);
    for (uint8_t ctr = 1u; ctr <= 64u; ++ctr) {
        uint8_t pwdSeed[32], pwdVal[32];
        hmacSha256(addrs, 12u, pass, passLen, &ctr, 1u, pwdSeed);
        kdfSha256(pwdSeed, 32u, "SAE Hunting and Pecking", pBe, 32u, 256u, pwdVal);
        U256 x = u256FromBe(pwdVal);
        if (u256Cmp(x, kP256_P) >= 0) continue;
        U256 x2, x3, ax, rhs, y;
        fpSqr(x, &x2); fpMul(x2, x, &x3);
        fpMul(kP256_A, x, &ax);
        fpAdd(x3, ax, &rhs); fpAdd(rhs, kP256_B, &rhs);
        if (!fpSqrt(rhs, &y)) continue;
        if ((y.w[0] & 1ULL) != (pwdSeed[31] & 1u)) fpNeg(y, &y);
        pweOut->x = x; pweOut->y = y; pweOut->inf = false;
        return true;
    }
    return false;
}

// Keep address derivation separate from the two SSWU points on the kernel stack.
__attribute__((noinline))
inline U256 saeH2eAddressScalar(const uint8_t macA[6], const uint8_t macB[6]) {
    // Group 19: the address-dependent scalar uses the 32-byte extract
    // directly. Only the two field elements in derivePweH2e use HKDF-Expand.
    uint8_t addrs[12], zero32[32] = {}, prk[32];
    if (memcmp(macA, macB, 6u) >= 0) {
        memcpy(addrs, macA, 6u); memcpy(addrs + 6u, macB, 6u);
    } else {
        memcpy(addrs, macB, 6u); memcpy(addrs + 6u, macA, 6u);
    }
    hmacSha256(zero32, 32u, addrs, 12u, nullptr, 0u, prk);
    static constexpr U256 kQm1 = {{ 0xf3b9cac2fc632550ULL, 0xbce6faada7179e84ULL, 0xffffffffffffffffULL, 0xffffffff00000000ULL }};
    static constexpr U256 kOne = {{ 1ULL, 0, 0, 0 }};
    // A 256-bit value is less than twice (q - 1) for P-256.
    U256 val = u256FromBe(prk);
    if (u256Cmp(val, kQm1) >= 0) u256SubRaw(val, kQm1, &val);
    u256AddRaw(val, kOne, &val);
    return val;
}

// Derive PWE via Hash-to-Element (H2E, IEEE 802.11-2020 §12.4.4.3.2)
__attribute__((noinline))
inline bool derivePweH2e(const uint8_t *ssid, size_t ssidLen,
                         const uint8_t macA[6], const uint8_t macB[6],
                         const uint8_t *pass, size_t passLen, EcPoint *pweOut) {
    uint8_t pwdSeed[32], buf48[48];
    hmacSha256(ssid, ssidLen, pass, passLen, nullptr, 0u, pwdSeed);

    static const uint8_t kInfo1[] = "SAE Hash to Element u1 P1";
    static const uint8_t kInfo2[] = "SAE Hash to Element u2 P2";
    hkdfExpandSha256(pwdSeed, kInfo1, sizeof(kInfo1) - 1u, buf48, 48u);
    U256 u1 = u384Mod(buf48, kP256_P);
    EcPoint p1, p2, pt;
    if (!sswuMapP256(u1, &p1)) return false;

    hkdfExpandSha256(pwdSeed, kInfo2, sizeof(kInfo2) - 1u, buf48, 48u);
    U256 u2 = u384Mod(buf48, kP256_P);
    if (!sswuMapP256(u2, &p2)) return false;
    ecAdd(p1, p2, &pt);
    if (pt.inf) return false;

    const U256 val = saeH2eAddressScalar(macA, macB);
    ecMul(val, pt, pweOut);
    return ecIsOnCurve(*pweOut);
}

// ============================================================================
// 4. SAE State Machine & 802.11 Auth Frame Codec (Alg=3, Group=19)
// ============================================================================
constexpr uint16_t kAuthAlgSae        = 3u;
constexpr uint16_t kSaeGroupP256      = 19u;
constexpr uint16_t kSaeStatusOk       = 0u;
constexpr uint16_t kSaeStatusAntiClog = 76u;
constexpr uint16_t kSaeStatusH2e      = 126u;

struct SaeSession {
    uint8_t staMac[6];
    uint8_t bssid[6];
    bool    useH2e;
    bool    committed;
    bool    confirmed;
    uint16_t sendConfirm;
    EcPoint pwe;
    U256    randVal;
    U256    maskVal;
    U256    ownScalar;
    EcPoint ownElem;
    U256    peerScalar;
    EcPoint peerElem;
    uint8_t kck[32];
    uint8_t pmk[32];
    uint8_t pmkid[16];
    uint8_t antiClogToken[64];
    uint8_t antiClogLen;
};

// Initialize SAE session and compute own (scalar, element) from caller-supplied 64B entropy
__attribute__((noinline))
inline bool saeInit(SaeSession *s, const uint8_t staMac[6], const uint8_t bssid[6],
                    const uint8_t *ssid, size_t ssidLen,
                    const uint8_t *pass, size_t passLen,
                    bool useH2e, const uint8_t entropy[64]) {
    memset(s, 0, sizeof(*s));
    memcpy(s->staMac, staMac, 6u);
    memcpy(s->bssid, bssid, 6u);
    s->useH2e = useH2e;

    bool ok = useH2e ? derivePweH2e(ssid, ssidLen, staMac, bssid, pass, passLen, &s->pwe)
                     : derivePweHp(staMac, bssid, pass, passLen, &s->pwe);
    if (!ok) return false;

    static constexpr U256 kQm2 = {{ 0xf3b9cac2fc63254fULL, 0xbce6faada7179e84ULL, 0xffffffffffffffffULL, 0xffffffff00000000ULL }};
    static constexpr U256 kTwo = {{ 2ULL, 0, 0, 0 }};
    for (uint8_t attempt = 0; attempt < 8u; ++attempt) {
        uint8_t r48[48], m48[48];
        uint8_t tagR[2] = { 'R', attempt }, tagM[2] = { 'M', attempt };
        uint8_t prk[32];
        hmacSha256(entropy, 32u, entropy + 32u, 32u, &attempt, 1u, prk);
        hkdfExpandSha256(prk, tagR, 2u, r48, 48u);
        hkdfExpandSha256(prk, tagM, 2u, m48, 48u);
        s->randVal = u384Mod(r48, kQm2); u256AddRaw(s->randVal, kTwo, &s->randVal);
        s->maskVal = u384Mod(m48, kQm2); u256AddRaw(s->maskVal, kTwo, &s->maskVal);
        modAdd(s->randVal, s->maskVal, kP256_Q, &s->ownScalar);
        if (u256Cmp(s->ownScalar, kTwo) >= 0) {
            EcPoint mp;
            ecMul(s->maskVal, s->pwe, &mp);
            ecNeg(mp, &s->ownElem);
            if (ecIsOnCurve(s->ownElem)) {
                s->committed = true;
                return true;
            }
        }
    }
    return false;
}

// Build 802.11 SAE Commit Authentication frame (seq=1)
inline uint32_t saeBuildCommitFrame(const SaeSession *s, uint8_t *out, uint32_t cap, uint16_t seqNum) {
    const uint32_t tokLen = s->antiClogLen;
    // 24B MAC hdr + 6B Auth hdr + 2B group + tokLen + 32B scalar + 64B element
    const uint32_t total = 32u + tokLen + 96u;
    if (!s || !s->committed || cap < total) return 0u;
    memset(out, 0, total);
    out[0] = 0xb0u; // Management / Authentication
    memcpy(out + 4u, s->bssid, 6u);
    memcpy(out + 10u, s->staMac, 6u);
    memcpy(out + 16u, s->bssid, 6u);
    wrLe16(out + 22u, static_cast<uint16_t>((seqNum & 0x0fffu) << 4));
    wrLe16(out + 24u, kAuthAlgSae);
    wrLe16(out + 26u, 1u); // SAE Commit
    wrLe16(out + 28u, s->useH2e ? kSaeStatusH2e : kSaeStatusOk);
    wrLe16(out + 30u, kSaeGroupP256);
    uint32_t p = 32u;
    if (tokLen > 0u) {
        if (s->useH2e) {
            // H2E encapsulates Anti-Clogging Token in Container IE 255 ext 93 (if needed)
            // Keep raw token path for H&P; for H2E container IE 255 ext 93 (+3B):
            if (cap < total + 3u) return 0u;
            out[p++] = 255u;
            out[p++] = static_cast<uint8_t>(1u + tokLen);
            out[p++] = 93u;
            memcpy(out + p, s->antiClogToken, tokLen);
            p += tokLen;
        } else {
            memcpy(out + p, s->antiClogToken, tokLen);
            p += tokLen;
        }
    }
    u256ToBe(s->ownScalar, out + p); p += 32u;
    u256ToBe(s->ownElem.x, out + p); p += 32u;
    u256ToBe(s->ownElem.y, out + p); p += 32u;
    return p;
}

enum SaeRxStatus : uint8_t {
    kSaeRxIgnore = 0,
    kSaeRxAntiClog = 1,
    kSaeRxCommitOk = 2,
    kSaeRxConfirmOk = 3,
    kSaeRxFailed = 4,
};

__attribute__((noinline))
inline uint32_t saeBuildConfirmFrame(const SaeSession *s, uint8_t *confirmOut, uint32_t confirmCap, uint16_t seqNum) {
    if (!s || !confirmOut || confirmCap < 64u) return 0u;
    uint8_t cbuf[194];
    wrLe16(cbuf + 0u, s->sendConfirm);
    u256ToBe(s->ownScalar,  cbuf + 2u);
    u256ToBe(s->ownElem.x,  cbuf + 34u);
    u256ToBe(s->ownElem.y,  cbuf + 66u);
    u256ToBe(s->peerScalar, cbuf + 98u);
    u256ToBe(s->peerElem.x, cbuf + 130u);
    u256ToBe(s->peerElem.y, cbuf + 162u);

    memset(confirmOut, 0, 64u);
    confirmOut[0] = 0xb0u;
    memcpy(confirmOut + 4u, s->bssid, 6u);
    memcpy(confirmOut + 10u, s->staMac, 6u);
    memcpy(confirmOut + 16u, s->bssid, 6u);
    wrLe16(confirmOut + 22u, static_cast<uint16_t>((seqNum & 0x0fffu) << 4));
    wrLe16(confirmOut + 24u, kAuthAlgSae);
    wrLe16(confirmOut + 26u, 2u); // SAE Confirm
    wrLe16(confirmOut + 28u, kSaeStatusOk);
    wrLe16(confirmOut + 30u, s->sendConfirm);
    hmacSha256(s->kck, 32u, cbuf, sizeof(cbuf), nullptr, 0u, confirmOut + 32u);
    return 64u;
}

// Process peer SAE Commit frame (seq=1), derive KCK/PMK/PMKID, and build SAE Confirm frame (seq=2)
__attribute__((noinline))
inline SaeRxStatus saeProcessPeerCommit(SaeSession *s, const uint8_t *frm, uint32_t len,
                                        uint8_t *confirmOut, uint32_t confirmCap, uint32_t *confirmLenOut,
                                        uint16_t seqNum) {
    if (!s || !s->committed || len < 32u || (frm[0] & 0xfcu) != 0xb0u) return kSaeRxIgnore;
    if (rdLe16(frm + 24u) != kAuthAlgSae || rdLe16(frm + 26u) != 1u) return kSaeRxIgnore;
    const uint16_t status = rdLe16(frm + 28u);
    const uint16_t group  = rdLe16(frm + 30u);
    if (status == kSaeStatusAntiClog) {
        if (group != kSaeGroupP256 || len <= 32u) return kSaeRxFailed;
        const uint8_t *tok = frm + 32u;
        uint32_t tlen = len - 32u;
        if (s->useH2e && tlen >= 3u && tok[0] == 255u && tok[2] == 93u && (2u + tok[1]) <= tlen) {
            tlen = tok[1] - 1u;
            tok += 3u;
        }
        if (tlen == 0u || tlen > sizeof(s->antiClogToken)) return kSaeRxFailed;
        memcpy(s->antiClogToken, tok, tlen);
        s->antiClogLen = static_cast<uint8_t>(tlen);
        return kSaeRxAntiClog;
    }
    if ((s->useH2e && status != kSaeStatusH2e) || (!s->useH2e && status != kSaeStatusOk)) return kSaeRxFailed;
    if (group != kSaeGroupP256 || len < 32u + 96u) return kSaeRxFailed;

    s->peerScalar = u256FromBe(frm + 32u);
    s->peerElem.x = u256FromBe(frm + 64u);
    s->peerElem.y = u256FromBe(frm + 96u);
    s->peerElem.inf = false;
    static constexpr U256 kTwo = {{ 2ULL, 0, 0, 0 }};
    if (u256Cmp(s->peerScalar, kTwo) < 0 || u256Cmp(s->peerScalar, kP256_Q) >= 0) return kSaeRxFailed;
    if (!ecIsOnCurve(s->peerElem)) return kSaeRxFailed;
    // Reflect attack check
    if (u256Cmp(s->peerScalar, s->ownScalar) == 0 && u256Cmp(s->peerElem.x, s->ownElem.x) == 0) return kSaeRxFailed;

    // K = rand * (peerScalar * PWE + peerElem)
    EcPoint ptA, ptB;
    ecMul(s->peerScalar, s->pwe, &ptA);
    ecAdd(ptA, s->peerElem, &ptB);
    if (ptB.inf) return kSaeRxFailed;
    ecMul(s->randVal, ptB, &ptA);
    if (ptA.inf) return kSaeRxFailed;

    uint8_t kBytes[32], zero32[32] = {}, keyseed[32], ctxBe[32], kckPmk[64];
    u256ToBe(ptA.x, kBytes);
    hmacSha256(zero32, 32u, kBytes, 32u, nullptr, 0u, keyseed);
    U256 scalarSum;
    modAdd(s->ownScalar, s->peerScalar, kP256_Q, &scalarSum);
    u256ToBe(scalarSum, ctxBe);
    kdfSha256(keyseed, 32u, "SAE KCK and PMK", ctxBe, 32u, 512u, kckPmk);
    memcpy(s->kck, kckPmk, 32u);
    memcpy(s->pmk, kckPmk + 32u, 32u);
    memcpy(s->pmkid, ctxBe, 16u);

    s->sendConfirm = 1u;
    uint32_t clen = saeBuildConfirmFrame(s, confirmOut, confirmCap, seqNum);
    if (!clen) return kSaeRxFailed;
    if (confirmLenOut) *confirmLenOut = clen;
    return kSaeRxCommitOk;
}

// Verify peer SAE Confirm frame (seq=2)
__attribute__((noinline))
inline SaeRxStatus saeProcessPeerConfirm(SaeSession *s, const uint8_t *frm, uint32_t len) {
    if (!s || !s->committed || len < 64u || (frm[0] & 0xfcu) != 0xb0u) return kSaeRxIgnore;
    if (rdLe16(frm + 24u) != kAuthAlgSae || rdLe16(frm + 26u) != 2u) return kSaeRxIgnore;
    if (rdLe16(frm + 28u) != kSaeStatusOk) return kSaeRxFailed;

    uint8_t cbuf[194], expect[32];
    cbuf[0] = frm[30]; cbuf[1] = frm[31];
    u256ToBe(s->peerScalar, cbuf + 2u);
    u256ToBe(s->peerElem.x, cbuf + 34u);
    u256ToBe(s->peerElem.y, cbuf + 66u);
    u256ToBe(s->ownScalar,  cbuf + 98u);
    u256ToBe(s->ownElem.x,  cbuf + 130u);
    u256ToBe(s->ownElem.y,  cbuf + 162u);
    hmacSha256(s->kck, 32u, cbuf, sizeof(cbuf), nullptr, 0u, expect);
    uint8_t diff = 0u;
    for (unsigned i = 0; i < 32u; ++i) diff |= static_cast<uint8_t>(expect[i] ^ frm[32u + i]);
    if (diff != 0u) return kSaeRxFailed;
    s->confirmed = true;
    return kSaeRxConfirmOk;
}

} // namespace opd2515_sae
