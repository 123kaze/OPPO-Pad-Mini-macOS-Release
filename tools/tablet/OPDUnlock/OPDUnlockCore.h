// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): Zero-dependency Cryptographic Vault, PIN/Pattern Normalization,
// and Persistent Anti-Bruteforce Lockout Core.
//
// Shared header compiled identically by:
//   - tests/unlock_host_test.cpp (Gate C Mac host ASan+UBSan unit tests)
//   - tools/tablet/OPDUnlock/opd-unlockd.mm (root helper daemon)
//   - tools/tablet/OPDUnlock/opd-unlock-ctl.mm (CLI management tool)
//   - tools/tablet/OPDUnlock/Plugin/OPDUnlockMechanism.mm (SecurityAgent plugin)

#pragma once

#ifndef __STDC_WANT_LIB_EXT1__
#define __STDC_WANT_LIB_EXT1__ 1
#endif
#include <string.h>
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#if defined(__APPLE__)
extern "C" int memset_s(void *s, size_t smax, int c, size_t n);
#endif

namespace opd_unlock {

// -----------------------------------------------------------------------------
// Constants
// -----------------------------------------------------------------------------
constexpr uint32_t kVaultVersion           = 1u;
constexpr uint32_t kDefaultPbkdf2Iters     = 150000u;
constexpr uint32_t kMinPbkdf2Iters         = 10000u;
constexpr size_t   kSaltLen                = 16u;
constexpr size_t   kIvLen                  = 12u;
constexpr size_t   kTagLen                 = 16u;
constexpr size_t   kKeyLen                 = 32u;

constexpr size_t   kMinPinLen              = 4u;
constexpr size_t   kMaxPinLen              = 8u;
constexpr size_t   kMinPatternNodes        = 4u;
constexpr size_t   kMaxPatternNodes        = 9u;

constexpr uint32_t kLockoutTier1Fails      = 5u;
constexpr uint32_t kLockoutTier1Sec        = 30u;
constexpr uint32_t kLockoutTier2Fails      = 8u;
constexpr uint32_t kLockoutTier2Sec        = 300u;
constexpr uint32_t kLockoutForceNativeFails = 10u;

// -----------------------------------------------------------------------------
// Secure memory wiping & constant-time comparison
// -----------------------------------------------------------------------------
inline void secureZero(void *ptr, size_t len) {
    if (!ptr || len == 0) return;
#if defined(__APPLE__) || defined(__STDC_LIB_EXT1__)
    (void)memset_s(ptr, len, 0, len);
#else
    volatile uint8_t *p = static_cast<volatile uint8_t *>(ptr);
    while (len--) *p++ = 0u;
#endif
}

inline void secureZeroString(std::string &s) {
    if (!s.empty()) {
        secureZero(&s[0], s.size());
        s.clear();
    }
}

inline bool constantTimeEqual(const uint8_t *a, const uint8_t *b, size_t len) {
    uint8_t diff = 0u;
    for (size_t i = 0; i < len; ++i) {
        diff |= static_cast<uint8_t>(a[i] ^ b[i]);
    }
    return diff == 0u;
}

// -----------------------------------------------------------------------------
// SHA-256 (FIPS 180-4)
// -----------------------------------------------------------------------------
namespace detail {

inline uint32_t rotr32(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32u - n));
}

inline uint32_t loadBe32(const uint8_t *p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8)  |
           (static_cast<uint32_t>(p[3]));
}

inline void storeBe32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xffu);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xffu);
    p[2] = static_cast<uint8_t>((v >> 8)  & 0xffu);
    p[3] = static_cast<uint8_t>(v & 0xffu);
}

inline void storeBe64(uint8_t *p, uint64_t v) {
    for (int i = 7; i >= 0; --i) {
        p[i] = static_cast<uint8_t>(v & 0xffu);
        v >>= 8;
    }
}

struct Sha256Ctx {
    uint32_t h[8];
    uint8_t  buf[64];
    size_t   bufLen;
    uint64_t totalBits;
};

inline void sha256Init(Sha256Ctx &c) {
    c.h[0] = 0x6a09e667u; c.h[1] = 0xbb67ae85u;
    c.h[2] = 0x3c6ef372u; c.h[3] = 0xa54ff53au;
    c.h[4] = 0x510e527fu; c.h[5] = 0x9b05688cu;
    c.h[6] = 0x1f83d9abu; c.h[7] = 0x5be0cd19u;
    c.bufLen = 0;
    c.totalBits = 0;
}

inline void sha256Compress(Sha256Ctx &c, const uint8_t block[64]) {
    static constexpr uint32_t K[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
        0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
        0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
        0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
        0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
        0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
        0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
        0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
        0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
    };
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) w[i] = loadBe32(block + i * 4);
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = c.h[0], b = c.h[1], cc = c.h[2], d = c.h[3];
    uint32_t e = c.h[4], f = c.h[5], g = c.h[6], hh = c.h[7];
    for (int i = 0; i < 64; ++i) {
        uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = hh + S1 + ch + K[i] + w[i];
        uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = S0 + maj;
        hh = g; g = f; f = e; e = d + t1;
        d = cc; cc = b; b = a; a = t1 + t2;
    }
    c.h[0] += a; c.h[1] += b; c.h[2] += cc; c.h[3] += d;
    c.h[4] += e; c.h[5] += f; c.h[6] += g;  c.h[7] += hh;
    secureZero(w, sizeof(w));
}

inline void sha256Update(Sha256Ctx &c, const uint8_t *data, size_t len) {
    if (!data || len == 0) return;
    c.totalBits += static_cast<uint64_t>(len) * 8ULL;
    size_t off = 0;
    if (c.bufLen > 0) {
        size_t take = std::min(64u - c.bufLen, len);
        std::memcpy(c.buf + c.bufLen, data, take);
        c.bufLen += take;
        off += take;
        if (c.bufLen == 64) {
            sha256Compress(c, c.buf);
            c.bufLen = 0;
        }
    }
    while (off + 64 <= len) {
        sha256Compress(c, data + off);
        off += 64;
    }
    if (off < len) {
        c.bufLen = len - off;
        std::memcpy(c.buf, data + off, c.bufLen);
    }
}

inline void sha256Final(Sha256Ctx &c, uint8_t out[32]) {
    c.buf[c.bufLen++] = 0x80u;
    if (c.bufLen > 56) {
        std::memset(c.buf + c.bufLen, 0, 64 - c.bufLen);
        sha256Compress(c, c.buf);
        c.bufLen = 0;
    }
    std::memset(c.buf + c.bufLen, 0, 56 - c.bufLen);
    storeBe64(c.buf + 56, c.totalBits);
    sha256Compress(c, c.buf);
    for (int i = 0; i < 8; ++i) storeBe32(out + i * 4, c.h[i]);
    secureZero(&c, sizeof(c));
}

} // namespace detail

inline void sha256(const uint8_t *data, size_t len, uint8_t out[32]) {
    detail::Sha256Ctx c;
    detail::sha256Init(c);
    detail::sha256Update(c, data, len);
    detail::sha256Final(c, out);
}

inline void hmacSha256(const uint8_t *key, size_t keyLen,
                       const uint8_t *msg, size_t msgLen,
                       uint8_t out[32]) {
    uint8_t kPad[64];
    std::memset(kPad, 0, sizeof(kPad));
    if (keyLen > 64) {
        sha256(key, keyLen, kPad);
    } else if (keyLen > 0) {
        std::memcpy(kPad, key, keyLen);
    }
    uint8_t iPad[64], oPad[64];
    for (size_t i = 0; i < 64; ++i) {
        iPad[i] = static_cast<uint8_t>(kPad[i] ^ 0x36u);
        oPad[i] = static_cast<uint8_t>(kPad[i] ^ 0x5cu);
    }
    uint8_t innerHash[32];
    detail::Sha256Ctx ci;
    detail::sha256Init(ci);
    detail::sha256Update(ci, iPad, 64);
    detail::sha256Update(ci, msg, msgLen);
    detail::sha256Final(ci, innerHash);

    detail::Sha256Ctx co;
    detail::sha256Init(co);
    detail::sha256Update(co, oPad, 64);
    detail::sha256Update(co, innerHash, 32);
    detail::sha256Final(co, out);

    secureZero(kPad, sizeof(kPad));
    secureZero(iPad, sizeof(iPad));
    secureZero(oPad, sizeof(oPad));
    secureZero(innerHash, sizeof(innerHash));
}

// PBKDF2-HMAC-SHA256 (RFC 2898 / RFC 6070), pre-hashed inner/outer pad optimization
inline void pbkdf2HmacSha256(const uint8_t *password, size_t passLen,
                             const uint8_t *salt, size_t saltLen,
                             uint32_t iterations,
                             uint8_t *outKey, size_t outLen) {
    if (iterations == 0 || outLen == 0) return;

    uint8_t kPad[64];
    std::memset(kPad, 0, sizeof(kPad));
    if (passLen > 64) {
        sha256(password, passLen, kPad);
    } else if (passLen > 0) {
        std::memcpy(kPad, password, passLen);
    }
    uint8_t iPad[64], oPad[64];
    for (size_t i = 0; i < 64; ++i) {
        iPad[i] = static_cast<uint8_t>(kPad[i] ^ 0x36u);
        oPad[i] = static_cast<uint8_t>(kPad[i] ^ 0x5cu);
    }
    // Precompute SHA256 state after 64-byte iPad / oPad blocks for 2x speedup
    detail::Sha256Ctx baseInner, baseOuter;
    detail::sha256Init(baseInner);
    detail::sha256Update(baseInner, iPad, 64);
    detail::sha256Init(baseOuter);
    detail::sha256Update(baseOuter, oPad, 64);

    auto fastHmac = [&](const uint8_t *m, size_t mLen, uint8_t dst[32]) {
        uint8_t tmp[32];
        detail::Sha256Ctx ci = baseInner;
        detail::sha256Update(ci, m, mLen);
        detail::sha256Final(ci, tmp);
        detail::Sha256Ctx co = baseOuter;
        detail::sha256Update(co, tmp, 32);
        detail::sha256Final(co, dst);
        secureZero(tmp, sizeof(tmp));
    };

    uint32_t blockIndex = 1u;
    size_t produced = 0;
    std::vector<uint8_t> saltBlock(saltLen + 4u);
    if (saltLen > 0) std::memcpy(saltBlock.data(), salt, saltLen);

    uint8_t u[32], t[32];
    while (produced < outLen) {
        detail::storeBe32(saltBlock.data() + saltLen, blockIndex);
        fastHmac(saltBlock.data(), saltBlock.size(), u);
        std::memcpy(t, u, 32);
        for (uint32_t it = 1; it < iterations; ++it) {
            fastHmac(u, 32, u);
            for (size_t j = 0; j < 32; ++j) t[j] ^= u[j];
        }
        size_t take = std::min<size_t>(32u, outLen - produced);
        std::memcpy(outKey + produced, t, take);
        produced += take;
        ++blockIndex;
    }

    secureZero(u, sizeof(u));
    secureZero(t, sizeof(t));
    secureZero(kPad, sizeof(kPad));
    secureZero(iPad, sizeof(iPad));
    secureZero(oPad, sizeof(oPad));
    secureZero(&baseInner, sizeof(baseInner));
    secureZero(&baseOuter, sizeof(baseOuter));
    if (!saltBlock.empty()) secureZero(saltBlock.data(), saltBlock.size());
}

// -----------------------------------------------------------------------------
// AES-256 (FIPS 197) + AES-256-GCM (NIST SP 800-38D)
// -----------------------------------------------------------------------------
namespace detail {

static constexpr uint8_t kAesSbox[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
};

inline uint8_t xtime(uint8_t x) {
    return static_cast<uint8_t>((x << 1) ^ ((x & 0x80u) ? 0x1bu : 0x00u));
}

struct Aes256Key {
    uint32_t rk[60]; // 15 round keys * 4 words
};

inline void aes256ExpandKey(const uint8_t key[32], Aes256Key &out) {
    static constexpr uint8_t rcon[8] = { 0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80 };
    for (int i = 0; i < 8; ++i) {
        out.rk[i] = loadBe32(key + i * 4);
    }
    for (int i = 8; i < 60; ++i) {
        uint32_t t = out.rk[i - 1];
        if ((i % 8) == 0) {
            t = (static_cast<uint32_t>(kAesSbox[(t >> 16) & 0xffu]) << 24) |
                (static_cast<uint32_t>(kAesSbox[(t >> 8)  & 0xffu]) << 16) |
                (static_cast<uint32_t>(kAesSbox[t & 0xffu])         << 8)  |
                (static_cast<uint32_t>(kAesSbox[(t >> 24) & 0xffu]));
            t ^= static_cast<uint32_t>(rcon[(i / 8) - 1]) << 24;
        } else if ((i % 8) == 4) {
            t = (static_cast<uint32_t>(kAesSbox[(t >> 24) & 0xffu]) << 24) |
                (static_cast<uint32_t>(kAesSbox[(t >> 16) & 0xffu]) << 16) |
                (static_cast<uint32_t>(kAesSbox[(t >> 8)  & 0xffu]) << 8)  |
                (static_cast<uint32_t>(kAesSbox[t & 0xffu]));
        }
        out.rk[i] = out.rk[i - 8] ^ t;
    }
}

inline void aes256EncryptBlock(const Aes256Key &k, const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16];
    std::memcpy(s, in, 16);

    auto addRoundKey = [&](int r) {
        for (int c = 0; c < 4; ++c) {
            uint32_t w = k.rk[r * 4 + c];
            s[c * 4 + 0] ^= static_cast<uint8_t>((w >> 24) & 0xffu);
            s[c * 4 + 1] ^= static_cast<uint8_t>((w >> 16) & 0xffu);
            s[c * 4 + 2] ^= static_cast<uint8_t>((w >> 8)  & 0xffu);
            s[c * 4 + 3] ^= static_cast<uint8_t>(w & 0xffu);
        }
    };

    addRoundKey(0);
    for (int round = 1; round <= 14; ++round) {
        // SubBytes
        for (int i = 0; i < 16; ++i) s[i] = kAesSbox[s[i]];
        // ShiftRows (column-major state)
        uint8_t t;
        t = s[1];  s[1]  = s[5];  s[5]  = s[9];  s[9]  = s[13]; s[13] = t;
        t = s[2];  s[2]  = s[10]; s[10] = t;
        t = s[6];  s[6]  = s[14]; s[14] = t;
        t = s[15]; s[15] = s[11]; s[11] = s[7];  s[7]  = s[3];  s[3]  = t;
        // MixColumns (rounds 1..13)
        if (round < 14) {
            for (int c = 0; c < 4; ++c) {
                uint8_t a0 = s[c * 4 + 0], a1 = s[c * 4 + 1];
                uint8_t a2 = s[c * 4 + 2], a3 = s[c * 4 + 3];
                uint8_t x = static_cast<uint8_t>(a0 ^ a1 ^ a2 ^ a3);
                s[c * 4 + 0] ^= static_cast<uint8_t>(x ^ xtime(static_cast<uint8_t>(a0 ^ a1)));
                s[c * 4 + 1] ^= static_cast<uint8_t>(x ^ xtime(static_cast<uint8_t>(a1 ^ a2)));
                s[c * 4 + 2] ^= static_cast<uint8_t>(x ^ xtime(static_cast<uint8_t>(a2 ^ a3)));
                s[c * 4 + 3] ^= static_cast<uint8_t>(x ^ xtime(static_cast<uint8_t>(a3 ^ a0)));
            }
        }
        addRoundKey(round);
    }
    std::memcpy(out, s, 16);
    secureZero(s, sizeof(s));
}

// Multiply in GF(2^128) per NIST SP 800-38D Algorithm 1
inline void ghashMul(uint8_t x[16], const uint8_t h[16]) {
    uint8_t z[16] = {};
    uint8_t v[16];
    std::memcpy(v, h, 16);
    for (int i = 0; i < 128; ++i) {
        if ((x[i >> 3] >> (7 - (i & 7))) & 1u) {
            for (int j = 0; j < 16; ++j) z[j] ^= v[j];
        }
        uint8_t lsb = v[15] & 1u;
        for (int j = 15; j > 0; --j) {
            v[j] = static_cast<uint8_t>((v[j] >> 1) | ((v[j - 1] & 1u) << 7));
        }
        v[0] >>= 1;
        if (lsb) v[0] ^= 0xe1u;
    }
    std::memcpy(x, z, 16);
}

inline void ghashUpdate(uint8_t y[16], const uint8_t h[16], const uint8_t *data, size_t len) {
    size_t off = 0;
    while (off < len) {
        size_t take = std::min<size_t>(16u, len - off);
        for (size_t i = 0; i < take; ++i) y[i] ^= data[off + i];
        ghashMul(y, h);
        off += take;
    }
}

inline void gcmInc32(uint8_t ctr[16]) {
    uint32_t v = loadBe32(ctr + 12) + 1u;
    storeBe32(ctr + 12, v);
}

} // namespace detail

inline bool aes256GcmEncrypt(const uint8_t key[32],
                             const uint8_t iv[12],
                             const uint8_t *aad, size_t aadLen,
                             const uint8_t *plain, size_t plainLen,
                             std::vector<uint8_t> &outCipher,
                             uint8_t outTag[16]) {
    detail::Aes256Key ak;
    detail::aes256ExpandKey(key, ak);

    uint8_t zero[16] = {};
    uint8_t h[16] = {};
    detail::aes256EncryptBlock(ak, zero, h);

    uint8_t j0[16] = {};
    std::memcpy(j0, iv, 12);
    j0[15] = 1u;

    uint8_t ctr[16];
    std::memcpy(ctr, j0, 16);

    outCipher.resize(plainLen);
    size_t off = 0;
    uint8_t ks[16];
    while (off < plainLen) {
        detail::gcmInc32(ctr);
        detail::aes256EncryptBlock(ak, ctr, ks);
        size_t take = std::min<size_t>(16u, plainLen - off);
        for (size_t i = 0; i < take; ++i) {
            outCipher[off + i] = static_cast<uint8_t>(plain[off + i] ^ ks[i]);
        }
        off += take;
    }

    uint8_t s[16] = {};
    if (aad && aadLen > 0) detail::ghashUpdate(s, h, aad, aadLen);
    if (!outCipher.empty()) detail::ghashUpdate(s, h, outCipher.data(), outCipher.size());
    uint8_t lenBlock[16];
    detail::storeBe64(lenBlock,     static_cast<uint64_t>(aadLen) * 8ULL);
    detail::storeBe64(lenBlock + 8, static_cast<uint64_t>(plainLen) * 8ULL);
    detail::ghashUpdate(s, h, lenBlock, 16);

    uint8_t eJ0[16];
    detail::aes256EncryptBlock(ak, j0, eJ0);
    for (int i = 0; i < 16; ++i) outTag[i] = static_cast<uint8_t>(s[i] ^ eJ0[i]);

    secureZero(&ak, sizeof(ak));
    secureZero(h, sizeof(h));
    secureZero(ks, sizeof(ks));
    secureZero(eJ0, sizeof(eJ0));
    return true;
}

inline bool aes256GcmDecrypt(const uint8_t key[32],
                             const uint8_t iv[12],
                             const uint8_t *aad, size_t aadLen,
                             const uint8_t *cipher, size_t cipherLen,
                             const uint8_t tag[16],
                             std::vector<uint8_t> &outPlain) {
    detail::Aes256Key ak;
    detail::aes256ExpandKey(key, ak);

    uint8_t zero[16] = {};
    uint8_t h[16] = {};
    detail::aes256EncryptBlock(ak, zero, h);

    uint8_t j0[16] = {};
    std::memcpy(j0, iv, 12);
    j0[15] = 1u;

    uint8_t s[16] = {};
    if (aad && aadLen > 0) detail::ghashUpdate(s, h, aad, aadLen);
    if (cipher && cipherLen > 0) detail::ghashUpdate(s, h, cipher, cipherLen);
    uint8_t lenBlock[16];
    detail::storeBe64(lenBlock,     static_cast<uint64_t>(aadLen) * 8ULL);
    detail::storeBe64(lenBlock + 8, static_cast<uint64_t>(cipherLen) * 8ULL);
    detail::ghashUpdate(s, h, lenBlock, 16);

    uint8_t eJ0[16];
    detail::aes256EncryptBlock(ak, j0, eJ0);
    uint8_t expectedTag[16];
    for (int i = 0; i < 16; ++i) expectedTag[i] = static_cast<uint8_t>(s[i] ^ eJ0[i]);

    bool tagOk = constantTimeEqual(expectedTag, tag, 16);
    if (!tagOk) {
        outPlain.clear();
        secureZero(&ak, sizeof(ak));
        secureZero(h, sizeof(h));
        secureZero(eJ0, sizeof(eJ0));
        secureZero(expectedTag, sizeof(expectedTag));
        return false;
    }

    uint8_t ctr[16];
    std::memcpy(ctr, j0, 16);
    outPlain.resize(cipherLen);
    size_t off = 0;
    uint8_t ks[16];
    while (off < cipherLen) {
        detail::gcmInc32(ctr);
        detail::aes256EncryptBlock(ak, ctr, ks);
        size_t take = std::min<size_t>(16u, cipherLen - off);
        for (size_t i = 0; i < take; ++i) {
            outPlain[off + i] = static_cast<uint8_t>(cipher[off + i] ^ ks[i]);
        }
        off += take;
    }

    secureZero(&ak, sizeof(ak));
    secureZero(h, sizeof(h));
    secureZero(ks, sizeof(ks));
    secureZero(eJ0, sizeof(eJ0));
    secureZero(expectedTag, sizeof(expectedTag));
    return true;
}

// -----------------------------------------------------------------------------
// Hex Utilities
// -----------------------------------------------------------------------------
inline std::string toHex(const uint8_t *data, size_t len) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2u);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(kHex[(data[i] >> 4) & 0x0fu]);
        out.push_back(kHex[data[i] & 0x0fu]);
    }
    return out;
}

inline int hexNibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

inline bool fromHex(const std::string &hex, std::vector<uint8_t> &out) {
    if ((hex.size() & 1u) != 0u) return false;
    out.clear();
    out.reserve(hex.size() / 2u);
    for (size_t i = 0; i < hex.size(); i += 2u) {
        int hi = hexNibble(hex[i]);
        int lo = hexNibble(hex[i + 1u]);
        if (hi < 0 || lo < 0) {
            out.clear();
            return false;
        }
        out.push_back(static_cast<uint8_t>((hi << 4) | lo));
    }
    return true;
}

// -----------------------------------------------------------------------------
// PIN & 3x3 Pattern Normalization
// -----------------------------------------------------------------------------
inline bool normalizePin(const std::string &in, std::string &out) {
    out.clear();
    if (in.size() < kMinPinLen || in.size() > kMaxPinLen) return false;
    for (char c : in) {
        if (c < '0' || c > '9') return false;
    }
    out = in;
    return true;
}

// Return collinear midpoint node (0..8) between a and b, or -1 if none.
// Grid:
//   0 1 2
//   3 4 5
//   6 7 8
inline int patternMidpoint(uint8_t a, uint8_t b) {
    if (a > 8u || b > 8u || a == b) return -1;
    int ar = static_cast<int>(a / 3u), ac = static_cast<int>(a % 3u);
    int br = static_cast<int>(b / 3u), bc = static_cast<int>(b % 3u);
    int dr = ar - br;
    int dc = ac - bc;
    if ((dr == 0 && (dc == 2 || dc == -2)) ||
        (dc == 0 && (dr == 2 || dr == -2)) ||
        ((dr == 2 || dr == -2) && (dc == 2 || dc == -2))) {
        int mr = (ar + br) / 2;
        int mc = (ac + bc) / 2;
        return mr * 3 + mc;
    }
    return -1;
}

inline bool normalizePattern(const std::vector<uint8_t> &raw, std::vector<uint8_t> &out) {
    out.clear();
    bool visited[9] = {};
    for (uint8_t node : raw) {
        if (node > 8u) {
            out.clear();
            return false;
        }
        if (visited[node]) continue;
        if (!out.empty()) {
            int mid = patternMidpoint(out.back(), node);
            if (mid >= 0 && !visited[mid]) {
                visited[mid] = true;
                out.push_back(static_cast<uint8_t>(mid));
            }
        }
        visited[node] = true;
        out.push_back(node);
    }
    if (out.size() < kMinPatternNodes || out.size() > kMaxPatternNodes) {
        out.clear();
        return false;
    }
    return true;
}

inline std::string patternToCanonicalString(const std::vector<uint8_t> &norm) {
    std::string s;
    for (size_t i = 0; i < norm.size(); ++i) {
        if (i > 0) s.push_back('-');
        s.push_back(static_cast<char>('0' + norm[i]));
    }
    return s;
}

inline bool parsePatternString(const std::string &in, std::vector<uint8_t> &outRaw) {
    outRaw.clear();
    for (char c : in) {
        if (c >= '0' && c <= '8') {
            outRaw.push_back(static_cast<uint8_t>(c - '0'));
        } else if (c == '-' || c == ',' || c == ' ') {
            continue;
        } else {
            outRaw.clear();
            return false;
        }
    }
    return !outRaw.empty();
}

// -----------------------------------------------------------------------------
// Vault v1 Envelope (Dual-slot: PIN + Pattern + UI Prefs)
// -----------------------------------------------------------------------------
struct VaultSlot {
    bool                 enabled    = false;
    uint32_t             iterations = kDefaultPbkdf2Iters;
    uint32_t             pinLength  = 4u; // meaningful for PIN slot (4..8)
    uint8_t              salt[kSaltLen] = {};
    uint8_t              iv[kIvLen]     = {};
    std::vector<uint8_t> ciphertext;
    uint8_t              tag[kTagLen]   = {};
};

struct VaultEnvelope {
    uint32_t    version       = kVaultVersion;
    std::string username;
    std::string defaultMode   = "pin";    // "pin" | "pattern"
    std::string handedness    = "center"; // "center" | "left" | "right"
    bool        hidePattern   = false;
    VaultSlot   pinSlot;
    VaultSlot   patternSlot;
};

inline std::string makeVaultAad(const std::string &username,
                                const std::string &hwUuid,
                                uint32_t version,
                                const char *slotName) {
    return username + "|" + hwUuid + "|v" + std::to_string(version) + "|" + slotName;
}

inline bool encryptSlot(const std::string &secret,
                        const std::string &password,
                        const std::string &username,
                        const std::string &hwUuid,
                        const char *slotName,
                        const uint8_t salt[kSaltLen],
                        const uint8_t iv[kIvLen],
                        uint32_t iterations,
                        VaultSlot &outSlot) {
    if (secret.empty() || password.empty() || username.empty() || hwUuid.empty()) return false;
    if (iterations < kMinPbkdf2Iters) return false;

    uint8_t kek[kKeyLen];
    pbkdf2HmacSha256(reinterpret_cast<const uint8_t *>(secret.data()), secret.size(),
                     salt, kSaltLen, iterations, kek, kKeyLen);

    std::string aad = makeVaultAad(username, hwUuid, kVaultVersion, slotName);
    outSlot.enabled = true;
    outSlot.iterations = iterations;
    std::memcpy(outSlot.salt, salt, kSaltLen);
    std::memcpy(outSlot.iv, iv, kIvLen);

    bool ok = aes256GcmEncrypt(
        kek, iv,
        reinterpret_cast<const uint8_t *>(aad.data()), aad.size(),
        reinterpret_cast<const uint8_t *>(password.data()), password.size(),
        outSlot.ciphertext, outSlot.tag);
    secureZero(kek, sizeof(kek));
    return ok;
}

inline bool decryptSlot(const VaultSlot &slot,
                        const std::string &secret,
                        const std::string &username,
                        const std::string &hwUuid,
                        uint32_t version,
                        const char *slotName,
                        std::string &outPassword) {
    secureZeroString(outPassword);
    if (!slot.enabled || secret.empty() || slot.ciphertext.empty()) return false;
    if (slot.iterations < kMinPbkdf2Iters) return false;

    uint8_t kek[kKeyLen];
    pbkdf2HmacSha256(reinterpret_cast<const uint8_t *>(secret.data()), secret.size(),
                     slot.salt, kSaltLen, slot.iterations, kek, kKeyLen);

    std::string aad = makeVaultAad(username, hwUuid, version, slotName);
    std::vector<uint8_t> plain;
    bool ok = aes256GcmDecrypt(
        kek, slot.iv,
        reinterpret_cast<const uint8_t *>(aad.data()), aad.size(),
        slot.ciphertext.data(), slot.ciphertext.size(),
        slot.tag, plain);
    secureZero(kek, sizeof(kek));
    if (!ok) return false;

    outPassword.assign(reinterpret_cast<const char *>(plain.data()), plain.size());
    if (!plain.empty()) secureZero(plain.data(), plain.size());
    return true;
}

// -----------------------------------------------------------------------------
// Minimal Strict JSON Serialization / Parsing (zero external dependencies)
// -----------------------------------------------------------------------------
namespace json_detail {

inline std::string escape(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 2);
    for (char c : s) {
        if (c == '"' || c == '\\') { out.push_back('\\'); out.push_back(c); }
        else if (static_cast<unsigned char>(c) >= 0x20u) out.push_back(c);
    }
    return out;
}

inline bool findJsonString(const std::string &json, const std::string &key, std::string &out) {
    std::string pat = "\"" + key + "\"";
    size_t pos = json.find(pat);
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos + pat.size());
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) ++pos;
    if (pos >= json.size() || json[pos] != '"') return false;
    ++pos;
    std::string val;
    while (pos < json.size()) {
        char c = json[pos++];
        if (c == '\\') {
            if (pos >= json.size()) return false;
            val.push_back(json[pos++]);
        } else if (c == '"') {
            out = val;
            return true;
        } else {
            val.push_back(c);
        }
    }
    return false;
}

inline bool findJsonU64(const std::string &json, const std::string &key, uint64_t &out) {
    std::string pat = "\"" + key + "\"";
    size_t pos = json.find(pat);
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos + pat.size());
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) ++pos;
    if (pos >= json.size() || !std::isdigit(static_cast<unsigned char>(json[pos]))) return false;
    char *end = nullptr;
    unsigned long long v = std::strtoull(json.c_str() + pos, &end, 10);
    if (!end || end == json.c_str() + pos) return false;
    out = static_cast<uint64_t>(v);
    return true;
}

inline bool findJsonBool(const std::string &json, const std::string &key, bool &out) {
    std::string pat = "\"" + key + "\"";
    size_t pos = json.find(pat);
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos + pat.size());
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < json.size() && std::isspace(static_cast<unsigned char>(json[pos]))) ++pos;
    if (json.compare(pos, 4, "true") == 0)  { out = true;  return true; }
    if (json.compare(pos, 5, "false") == 0) { out = false; return true; }
    return false;
}

inline bool extractJsonObject(const std::string &json, const std::string &key, std::string &outObj) {
    std::string pat = "\"" + key + "\"";
    size_t pos = json.find(pat);
    if (pos == std::string::npos) return false;
    pos = json.find('{', pos + pat.size());
    if (pos == std::string::npos) return false;
    int depth = 0;
    bool inStr = false;
    for (size_t i = pos; i < json.size(); ++i) {
        char c = json[i];
        if (inStr) {
            if (c == '\\') { ++i; continue; }
            if (c == '"') inStr = false;
        } else {
            if (c == '"') inStr = true;
            else if (c == '{') ++depth;
            else if (c == '}') {
                --depth;
                if (depth == 0) {
                    outObj = json.substr(pos, i - pos + 1u);
                    return true;
                }
            }
        }
    }
    return false;
}

inline std::string serializeSlot(const VaultSlot &s) {
    std::string out = "{\n";
    out += "    \"enabled\": " + std::string(s.enabled ? "true" : "false") + ",\n";
    out += "    \"iterations\": " + std::to_string(s.iterations) + ",\n";
    out += "    \"pinLength\": " + std::to_string(s.pinLength) + ",\n";
    out += "    \"salt\": \"" + toHex(s.salt, kSaltLen) + "\",\n";
    out += "    \"iv\": \"" + toHex(s.iv, kIvLen) + "\",\n";
    out += "    \"ciphertext\": \"" + toHex(s.ciphertext.data(), s.ciphertext.size()) + "\",\n";
    out += "    \"tag\": \"" + toHex(s.tag, kTagLen) + "\"\n";
    out += "  }";
    return out;
}

inline bool parseSlot(const std::string &obj, VaultSlot &out) {
    out = VaultSlot{};
    bool en = false;
    if (!findJsonBool(obj, "enabled", en)) return false;
    out.enabled = en;
    if (!en) return true;

    uint64_t iters = 0, pinLen = 4;
    if (!findJsonU64(obj, "iterations", iters) || iters < kMinPbkdf2Iters || iters > 5000000ULL) return false;
    (void)findJsonU64(obj, "pinLength", pinLen);
    out.iterations = static_cast<uint32_t>(iters);
    out.pinLength = static_cast<uint32_t>(pinLen);

    std::string saltHex, ivHex, ctHex, tagHex;
    if (!findJsonString(obj, "salt", saltHex) ||
        !findJsonString(obj, "iv", ivHex) ||
        !findJsonString(obj, "ciphertext", ctHex) ||
        !findJsonString(obj, "tag", tagHex)) {
        return false;
    }
    std::vector<uint8_t> saltB, ivB, ctB, tagB;
    if (!fromHex(saltHex, saltB) || saltB.size() != kSaltLen) return false;
    if (!fromHex(ivHex, ivB)     || ivB.size()   != kIvLen)   return false;
    if (!fromHex(ctHex, ctB)     || ctB.empty())              return false;
    if (!fromHex(tagHex, tagB)   || tagB.size()  != kTagLen)  return false;

    std::memcpy(out.salt, saltB.data(), kSaltLen);
    std::memcpy(out.iv, ivB.data(), kIvLen);
    out.ciphertext = std::move(ctB);
    std::memcpy(out.tag, tagB.data(), kTagLen);
    return true;
}

} // namespace json_detail

inline std::string serializeVaultJson(const VaultEnvelope &v) {
    std::string out = "{\n";
    out += "  \"version\": " + std::to_string(v.version) + ",\n";
    out += "  \"username\": \"" + json_detail::escape(v.username) + "\",\n";
    out += "  \"defaultMode\": \"" + json_detail::escape(v.defaultMode) + "\",\n";
    out += "  \"handedness\": \"" + json_detail::escape(v.handedness) + "\",\n";
    out += "  \"hidePattern\": " + std::string(v.hidePattern ? "true" : "false") + ",\n";
    out += "  \"pinSlot\": " + json_detail::serializeSlot(v.pinSlot) + ",\n";
    out += "  \"patternSlot\": " + json_detail::serializeSlot(v.patternSlot) + "\n";
    out += "}\n";
    return out;
}

inline bool parseVaultJson(const std::string &json, VaultEnvelope &out) {
    out = VaultEnvelope{};
    uint64_t ver = 0;
    if (!json_detail::findJsonU64(json, "version", ver) || ver != kVaultVersion) return false;
    out.version = static_cast<uint32_t>(ver);
    if (!json_detail::findJsonString(json, "username", out.username) || out.username.empty()) return false;

    std::string mode = "pin";
    if (json_detail::findJsonString(json, "defaultMode", mode)) {
        if (mode == "pin" || mode == "pattern") out.defaultMode = mode;
    }
    std::string hand = "center";
    if (json_detail::findJsonString(json, "handedness", hand)) {
        if (hand == "center" || hand == "left" || hand == "right") out.handedness = hand;
    }
    bool hp = false;
    if (json_detail::findJsonBool(json, "hidePattern", hp)) out.hidePattern = hp;

    std::string pinObj, patObj;
    if (!json_detail::extractJsonObject(json, "pinSlot", pinObj) ||
        !json_detail::parseSlot(pinObj, out.pinSlot)) {
        return false;
    }
    if (!json_detail::extractJsonObject(json, "patternSlot", patObj) ||
        !json_detail::parseSlot(patObj, out.patternSlot)) {
        return false;
    }
    return true;
}

// -----------------------------------------------------------------------------
// Anti-Bruteforce Persistent Lockout State Machine (Clock-Rollback Safe)
// -----------------------------------------------------------------------------
struct LockoutState {
    uint32_t failCount           = 0u;
    int64_t  lockoutUntilEpoch   = 0;
    int64_t  lastAttemptEpoch    = 0;
    uint32_t lastCooldownSec     = 0u;
    bool     forceNativePassword = false;
};

struct LockoutDecision {
    bool     allowed             = true;
    bool     forceNativePassword = false;
    uint32_t cooldownRemaining   = 0u;
    uint32_t failCount           = 0u;
    uint32_t triesUntilNextLock  = kLockoutTier1Fails;
};

inline uint32_t computeTriesUntilNextLock(uint32_t failCount) {
    if (failCount < kLockoutTier1Fails) return kLockoutTier1Fails - failCount;
    if (failCount < kLockoutTier2Fails) return kLockoutTier2Fails - failCount;
    if (failCount < kLockoutForceNativeFails) return kLockoutForceNativeFails - failCount;
    return 0u;
}

inline LockoutDecision evaluateLockout(const LockoutState &st, int64_t nowEpoch) {
    LockoutDecision d;
    d.failCount = st.failCount;
    d.triesUntilNextLock = computeTriesUntilNextLock(st.failCount);
    if (st.forceNativePassword || st.failCount >= kLockoutForceNativeFails) {
        d.allowed = false;
        d.forceNativePassword = true;
        d.cooldownRemaining = 0u;
        return d;
    }
    if (st.lockoutUntilEpoch > 0) {
        // Clock rollback guard: if system clock moved backward before lastAttemptEpoch,
        // never let rollback shorten or bypass an active cooldown!
        int64_t effectiveNow = nowEpoch;
        if (st.lastAttemptEpoch > 0 && nowEpoch < st.lastAttemptEpoch) {
            effectiveNow = st.lastAttemptEpoch;
        }
        if (effectiveNow < st.lockoutUntilEpoch) {
            int64_t rem = st.lockoutUntilEpoch - effectiveNow;
            uint32_t maxCap = (st.failCount >= kLockoutTier2Fails) ? kLockoutTier2Sec : kLockoutTier1Sec;
            if (rem > static_cast<int64_t>(maxCap)) rem = static_cast<int64_t>(maxCap);
            d.allowed = false;
            d.cooldownRemaining = static_cast<uint32_t>(rem);
            return d;
        }
    }
    d.allowed = true;
    return d;
}

inline LockoutDecision recordFailedAttempt(LockoutState &st, int64_t nowEpoch) {
    // Advance effective time monotonically for rollback safety
    int64_t effectiveNow = (st.lastAttemptEpoch > nowEpoch) ? st.lastAttemptEpoch : nowEpoch;
    st.lastAttemptEpoch = effectiveNow;
    st.failCount++;

    if (st.failCount >= kLockoutForceNativeFails) {
        st.forceNativePassword = true;
        st.lockoutUntilEpoch = 0;
        st.lastCooldownSec = 0;
    } else if (st.failCount >= kLockoutTier2Fails) {
        st.lastCooldownSec = kLockoutTier2Sec;
        st.lockoutUntilEpoch = effectiveNow + static_cast<int64_t>(kLockoutTier2Sec);
    } else if (st.failCount >= kLockoutTier1Fails) {
        st.lastCooldownSec = kLockoutTier1Sec;
        st.lockoutUntilEpoch = effectiveNow + static_cast<int64_t>(kLockoutTier1Sec);
    }
    return evaluateLockout(st, effectiveNow);
}

inline void recordSuccessfulAuth(LockoutState &st, int64_t nowEpoch) {
    st.failCount = 0u;
    st.lockoutUntilEpoch = 0;
    st.lastCooldownSec = 0u;
    st.forceNativePassword = false;
    st.lastAttemptEpoch = nowEpoch;
}

inline std::string serializeLockoutJson(const LockoutState &st) {
    std::string out = "{\n";
    out += "  \"failCount\": " + std::to_string(st.failCount) + ",\n";
    out += "  \"lockoutUntilEpoch\": " + std::to_string(st.lockoutUntilEpoch) + ",\n";
    out += "  \"lastAttemptEpoch\": " + std::to_string(st.lastAttemptEpoch) + ",\n";
    out += "  \"lastCooldownSec\": " + std::to_string(st.lastCooldownSec) + ",\n";
    out += "  \"forceNativePassword\": " + std::string(st.forceNativePassword ? "true" : "false") + "\n";
    out += "}\n";
    return out;
}

inline bool parseLockoutJson(const std::string &json, LockoutState &out) {
    out = LockoutState{};
    uint64_t fc = 0, lu = 0, la = 0, lc = 0;
    bool fn = false;
    if (!json_detail::findJsonU64(json, "failCount", fc)) return false;
    if (!json_detail::findJsonU64(json, "lockoutUntilEpoch", lu)) return false;
    if (!json_detail::findJsonU64(json, "lastAttemptEpoch", la)) return false;
    (void)json_detail::findJsonU64(json, "lastCooldownSec", lc);
    if (!json_detail::findJsonBool(json, "forceNativePassword", fn)) return false;
    out.failCount = static_cast<uint32_t>(fc);
    out.lockoutUntilEpoch = static_cast<int64_t>(lu);
    out.lastAttemptEpoch = static_cast<int64_t>(la);
    out.lastCooldownSec = static_cast<uint32_t>(lc);
    out.forceNativePassword = fn;
    return true;
}

// -----------------------------------------------------------------------------
// Cold-Boot Dev AutoLogin Helpers (Zero Kernel/Apple-Framework Dependencies)
// -----------------------------------------------------------------------------
// Matches Apple loginwindow's /etc/kcpassword cyclic 11-byte XOR obfuscation
// (verified against work/UniXNU/scripts/make-macos-data-seed.py).
inline bool decodeKcPassword(const uint8_t *raw, size_t len, std::string &outPassword) {
    outPassword.clear();
    if (!raw || len == 0 || len > 4096) return false;
    static constexpr uint8_t kKey[11] = {
        0x7Du, 0x89u, 0x52u, 0x23u, 0xD2u, 0xBCu, 0xDDu, 0xEAu, 0xA3u, 0xB9u, 0x1Fu
    };
    outPassword.reserve(len);
    for (size_t i = 0; i < len; ++i) {
        uint8_t ch = static_cast<uint8_t>(raw[i] ^ kKey[i % sizeof(kKey)]);
        if (ch == 0u) {
            break;
        }
        outPassword.push_back(static_cast<char>(ch));
    }
    if (outPassword.empty()) {
        secureZeroString(outPassword);
        return false;
    }
    return true;
}

// Exact whitespace-delimited boot-arg matcher (e.g. key="autologin", expectedVal="1").
inline bool bootArgsHasFlag(const std::string &bootArgs, const char *key, const char *expectedVal) {
    if (!key || !*key || !expectedVal) return false;
    const std::string needle = std::string(key) + "=" + expectedVal;
    size_t i = 0;
    const size_t n = bootArgs.size();
    while (i < n) {
        while (i < n && (bootArgs[i] == ' ' || bootArgs[i] == '\t' || bootArgs[i] == '\r' || bootArgs[i] == '\n')) {
            ++i;
        }
        size_t start = i;
        while (i < n && bootArgs[i] != ' ' && bootArgs[i] != '\t' && bootArgs[i] != '\r' && bootArgs[i] != '\n') {
            ++i;
        }
        if (i - start == needle.size() && bootArgs.compare(start, needle.size(), needle) == 0) {
            return true;
        }
    }
    return false;
}

// Pure policy gate for cold-boot dev auto-login (all 4 guards must hold).
inline bool shouldAllowColdBootAutoLogin(bool bootArgEnabled,
                                         bool autoLoginEnabled,
                                         bool markerPresent,
                                         bool isSecurityAgentHelper) {
    return bootArgEnabled && autoLoginEnabled && !markerPresent && isSecurityAgentHelper;
}

// -----------------------------------------------------------------------------
// Cross-Session / Cross-Reboot Display Orientation Alignment State
// -----------------------------------------------------------------------------
// Single source of truth persisted by root opd-unlockd and shared between:
//   - OPDTouchControl.app (Aqua desktop session)
//   - OPDUnlockPlugin.bundle (pre-login / lockscreen SecurityAgentHelper)
// Policy: lockscreen ALWAYS strictly follows the last desktop orientation
// (and HiDPI effective scale) from before shutdown or lock.
struct DisplayAlignState {
    uint32_t rotationDeg       = 0u;     // Canonical: 0, 90, 180, 270
    uint32_t scaleMilli        = 2500u;  // Effective HiDPI scale * 1000 (e.g. 2000=2.0x, 2500=2.5x, 2625=2.625x; 0=unspecified)
    bool     autoRotateEnable  = true;
    bool     rotationLocked    = false;
    bool     dynamicVolumeKeys = true;
    bool     hasSaved          = false;  // True once desktop has persisted at least one snapshot
};

inline uint32_t normalizeDisplayRotationDeg(int deg) {
    int m = deg % 360;
    if (m < 0) m += 360;
    int q = ((m + 45) / 90) % 4;
    return static_cast<uint32_t>(q * 90);
}

inline uint32_t clampDisplayScaleMilli(uint32_t scaleMilli) {
    if (scaleMilli == 0u) return 0u;
    if (scaleMilli < 1000u) return 1000u;
    if (scaleMilli > 4000u) return 4000u;
    return scaleMilli;
}

inline uint32_t computeLockscreenTargetRotation(const DisplayAlignState &saved, int liveDisplayDeg) {
    if (saved.hasSaved) {
        return normalizeDisplayRotationDeg(static_cast<int>(saved.rotationDeg));
    }
    return normalizeDisplayRotationDeg(liveDisplayDeg);
}

inline uint32_t computeLockscreenTargetScaleMilli(const DisplayAlignState &saved, uint32_t liveScaleMilli) {
    if (saved.hasSaved && saved.scaleMilli >= 1000u) {
        return clampDisplayScaleMilli(saved.scaleMilli);
    }
    return clampDisplayScaleMilli(liveScaleMilli);
}

// Candidate entry extracted from WindowServer DisplayAnyUserSets["Configs"][configIndex]
// for a given display UUID. WindowServer stores Configs in MRU-first order (index 0 is most recent);
// trailing entries often come from older multi-display / virtual-display sessions (including 1x unscaled).
struct DisplayConfigCandidate {
    uint32_t wide         = 0u;  // CurrentInfo["Wide"]
    uint32_t high         = 0u;  // CurrentInfo["High"]
    uint32_t scale        = 0u;  // CurrentInfo["Scale"] (1 = unscaled 1x, 2 = HiDPI 2x)
    uint32_t displayCount = 0u;  // Number of displays in this Config's DisplayConfig array
    uint32_t configIndex  = 0u;  // Position in DisplayAnyUserSets["Configs"] (0 = MRU)
};

// Select the best DisplayAnyUserSets candidate to mirror into system DisplaySets for loginwindow.
// Prevents stale trailing 1x / multi-display entries from overwriting the active desktop HiDPI mode
// (which causes tiny unscaled lockscreen UI and forced mode 0 <-> 4 reconfigures on lock/unlock).
inline int selectPreferredDisplayCandidateIndex(const std::vector<DisplayConfigCandidate> &candidates,
                                                uint32_t targetScaleMilli,
                                                uint32_t nativeShortPx = 1680u) {
    const uint32_t clampedTarget = clampDisplayScaleMilli(targetScaleMilli);
    const bool wantHiDpi = (clampedTarget == 0u || clampedTarget >= 1500u);

    int bestIdx = -1;
    auto isBetter = [&](const DisplayConfigCandidate &cand, const DisplayConfigCandidate &best) -> bool {
        auto effDiff = [&](const DisplayConfigCandidate &c) -> uint32_t {
            if (clampedTarget < 1000u || nativeShortPx == 0u) return 0u;
            const uint32_t shortSide = (c.wide < c.high) ? c.wide : c.high;
            if (shortSide == 0u) return 1000000u;
            const uint32_t effMilli = static_cast<uint32_t>(
                (static_cast<uint64_t>(nativeShortPx) * 1000ULL + (shortSide / 2u)) / shortSide);
            return (effMilli >= clampedTarget) ? (effMilli - clampedTarget) : (clampedTarget - effMilli);
        };

        // 1. Prefer HiDPI (Scale >= 2) when desktop is HiDPI (or unspecified)
        if (wantHiDpi) {
            const bool cHi = (cand.scale >= 2u);
            const bool bHi = (best.scale >= 2u);
            if (cHi != bHi) return cHi;
        } else if (clampedTarget >= 1000u) {
            const bool c1x = (cand.scale <= 1u);
            const bool b1x = (best.scale <= 1u);
            if (c1x != b1x) return c1x;
        }

        // 2. When desktop scaleMilli is known, prefer exact match (within 50/1000), then closest scale
        if (clampedTarget >= 1000u) {
            const uint32_t cDiff = effDiff(cand);
            const uint32_t bDiff = effDiff(best);
            const bool cExact = (cDiff <= 50u);
            const bool bExact = (bDiff <= 50u);
            if (cExact != bExact) return cExact;
            if (!cExact && cDiff != bDiff) return cDiff < bDiff;
        }

        // 3. Prefer single-display desktop config (standalone tablet) over multi-display/virtual configs
        const bool cSingle = (cand.displayCount == 1u);
        const bool bSingle = (best.displayCount == 1u);
        if (cSingle != bSingle) return cSingle;

        // 4. Tie-breaker: MRU-first (smaller configIndex wins; never let trailing stale entries clobber Configs[0])
        return cand.configIndex < best.configIndex;
    };

    for (size_t i = 0; i < candidates.size(); ++i) {
        const auto &c = candidates[i];
        if (c.wide <= 100u || c.high <= 100u) continue;
        if (bestIdx < 0 || isBetter(c, candidates[static_cast<size_t>(bestIdx)])) {
            bestIdx = static_cast<int>(i);
        }
    }
    return bestIdx;
}

// On desktop startup / session resume, if rotation is locked or auto-rotate is disabled,
// reconcile macOS WindowServer back to the persisted desktop angle (covers reboot/session drift).
inline bool shouldReconcileDesktopOnResume(const DisplayAlignState &saved, int liveDisplayDeg) {
    if (!saved.hasSaved) return false;
    if (!saved.rotationLocked && saved.autoRotateEnable) return false;
    return normalizeDisplayRotationDeg(liveDisplayDeg) !=
           normalizeDisplayRotationDeg(static_cast<int>(saved.rotationDeg));
}

inline bool displayAlignStatesEqual(const DisplayAlignState &a, const DisplayAlignState &b) {
    return a.hasSaved == b.hasSaved &&
           normalizeDisplayRotationDeg(static_cast<int>(a.rotationDeg)) ==
               normalizeDisplayRotationDeg(static_cast<int>(b.rotationDeg)) &&
           clampDisplayScaleMilli(a.scaleMilli) == clampDisplayScaleMilli(b.scaleMilli) &&
           a.autoRotateEnable == b.autoRotateEnable &&
           a.rotationLocked == b.rotationLocked &&
           a.dynamicVolumeKeys == b.dynamicVolumeKeys;
}

inline std::string serializeDisplayStateJson(const DisplayAlignState &st) {
    std::string out = "{\n";
    out += "  \"version\": 1,\n";
    out += "  \"rotationDeg\": " + std::to_string(normalizeDisplayRotationDeg(static_cast<int>(st.rotationDeg))) + ",\n";
    out += "  \"scaleMilli\": " + std::to_string(clampDisplayScaleMilli(st.scaleMilli)) + ",\n";
    out += "  \"autoRotateEnable\": " + std::string(st.autoRotateEnable ? "true" : "false") + ",\n";
    out += "  \"rotationLocked\": " + std::string(st.rotationLocked ? "true" : "false") + ",\n";
    out += "  \"dynamicVolumeKeys\": " + std::string(st.dynamicVolumeKeys ? "true" : "false") + "\n";
    out += "}\n";
    return out;
}

inline bool parseDisplayStateJson(const std::string &json, DisplayAlignState &out) {
    out = DisplayAlignState{};
    uint64_t rot = 0;
    if (!json_detail::findJsonU64(json, "rotationDeg", rot)) return false;
    uint64_t sc = 2500u;
    (void)json_detail::findJsonU64(json, "scaleMilli", sc);
    bool autoRot = true, locked = false, dynVol = true;
    (void)json_detail::findJsonBool(json, "autoRotateEnable", autoRot);
    (void)json_detail::findJsonBool(json, "rotationLocked", locked);
    (void)json_detail::findJsonBool(json, "dynamicVolumeKeys", dynVol);

    out.rotationDeg       = normalizeDisplayRotationDeg(static_cast<int>(rot));
    out.scaleMilli        = clampDisplayScaleMilli(static_cast<uint32_t>(sc));
    out.autoRotateEnable  = autoRot;
    out.rotationLocked    = locked;
    out.dynamicVolumeKeys = dynVol;
    out.hasSaved          = true;
    return true;
}

} // namespace opd_unlock
