// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C++ (zero XNU dependency) IEEE 802.11i WPA2-PSK crypto, EAPOL-Key 4-way
// handshake, and 802.11 Auth/Assoc management frame codec.
//
// Compiled identically into both the OPD2515 kernel driver and Mac host unit tests
// (tests/wifi_host_test.cpp) per AGENTS.md Iron Rule #4.5.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "Opd2515Sae.h"

namespace opd2515_wpa2 {

// ---- Endian helpers ----
inline uint16_t rdBe16(const uint8_t *p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}
inline uint32_t rdBe32(const uint8_t *p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | p[3];
}
inline void wrBe16(uint8_t *p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v >> 8);
    p[1] = static_cast<uint8_t>(v);
}
inline void wrBe32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v >> 24);
    p[1] = static_cast<uint8_t>(v >> 16);
    p[2] = static_cast<uint8_t>(v >> 8);
    p[3] = static_cast<uint8_t>(v);
}
inline uint16_t rdLe16(const uint8_t *p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}
inline void wrLe16(uint8_t *p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
}

// ============================================================================
// SHA-1 (FIPS 180-4) — compact, < 160 B stack
// ============================================================================
struct Sha1Ctx {
    uint32_t state[5];
    uint64_t bitCount;
    uint8_t  buf[64];
    uint32_t bufLen;
};

inline uint32_t rol32(uint32_t v, unsigned n) { return (v << n) | (v >> (32u - n)); }

inline void sha1Transform(uint32_t state[5], const uint8_t block[64]) {
    uint32_t w[16];
    for (unsigned i = 0; i < 16u; ++i) w[i] = rdBe32(block + i * 4u);
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3], e = state[4];
    for (unsigned t = 0; t < 80u; ++t) {
        uint32_t wt;
        if (t < 16u) {
            wt = w[t];
        } else {
            wt = rol32(w[(t - 3u) & 15u] ^ w[(t - 8u) & 15u] ^ w[(t - 14u) & 15u] ^ w[t & 15u], 1u);
            w[t & 15u] = wt;
        }
        uint32_t f, k;
        if (t < 20u)      { f = (b & c) | ((~b) & d);           k = 0x5a827999u; }
        else if (t < 40u) { f = b ^ c ^ d;                      k = 0x6ed9eba1u; }
        else if (t < 60u) { f = (b & c) | (b & d) | (c & d);    k = 0x8f1bbcdcu; }
        else              { f = b ^ c ^ d;                      k = 0xca62c1d6u; }
        uint32_t tmp = rol32(a, 5u) + f + e + k + wt;
        e = d; d = c; c = rol32(b, 30u); b = a; a = tmp;
    }
    state[0] += a; state[1] += b; state[2] += c; state[3] += d; state[4] += e;
}

inline void sha1Init(Sha1Ctx *ctx) {
    ctx->state[0] = 0x67452301u;
    ctx->state[1] = 0xefcdab89u;
    ctx->state[2] = 0x98badcfeu;
    ctx->state[3] = 0x10325476u;
    ctx->state[4] = 0xc3d2e1f0u;
    ctx->bitCount = 0u;
    ctx->bufLen = 0u;
}

inline void sha1Update(Sha1Ctx *ctx, const uint8_t *data, size_t len) {
    ctx->bitCount += static_cast<uint64_t>(len) * 8u;
    while (len > 0u) {
        size_t take = 64u - ctx->bufLen;
        if (take > len) take = len;
        memcpy(ctx->buf + ctx->bufLen, data, take);
        ctx->bufLen += static_cast<uint32_t>(take);
        data += take;
        len -= take;
        if (ctx->bufLen == 64u) {
            sha1Transform(ctx->state, ctx->buf);
            ctx->bufLen = 0u;
        }
    }
}

inline void sha1Final(Sha1Ctx *ctx, uint8_t digest[20]) {
    uint64_t bits = ctx->bitCount;
    uint8_t pad = 0x80u;
    sha1Update(ctx, &pad, 1u);
    uint8_t zero = 0u;
    while (ctx->bufLen != 56u) sha1Update(ctx, &zero, 1u);
    uint8_t lenBe[8];
    wrBe32(lenBe, static_cast<uint32_t>(bits >> 32));
    wrBe32(lenBe + 4u, static_cast<uint32_t>(bits));
    sha1Update(ctx, lenBe, 8u);
    for (unsigned i = 0; i < 5u; ++i) wrBe32(digest + i * 4u, ctx->state[i]);
}

// ============================================================================
// HMAC-SHA1 (RFC 2104) & PBKDF2-HMAC-SHA1 (RFC 2898 / WPA2-PSK 4096 iters)
// ============================================================================
inline void hmacSha1(const uint8_t *key, size_t keyLen,
                     const uint8_t *msg1, size_t len1,
                     const uint8_t *msg2, size_t len2,
                     uint8_t out[20]) {
    uint8_t kpad[64];
    memset(kpad, 0, sizeof(kpad));
    Sha1Ctx ctx;
    if (keyLen > 64u) {
        sha1Init(&ctx);
        sha1Update(&ctx, key, keyLen);
        sha1Final(&ctx, kpad);
    } else if (keyLen > 0u) {
        memcpy(kpad, key, keyLen);
    }
    for (unsigned i = 0; i < 64u; ++i) kpad[i] ^= 0x36u;
    sha1Init(&ctx);
    sha1Update(&ctx, kpad, 64u);
    if (len1 > 0u) sha1Update(&ctx, msg1, len1);
    if (len2 > 0u) sha1Update(&ctx, msg2, len2);
    uint8_t inner[20];
    sha1Final(&ctx, inner);

    for (unsigned i = 0; i < 64u; ++i) kpad[i] ^= (0x36u ^ 0x5cu);
    sha1Init(&ctx);
    sha1Update(&ctx, kpad, 64u);
    sha1Update(&ctx, inner, 20u);
    sha1Final(&ctx, out);
}

inline void pbkdf2Sha1(const uint8_t *pass, size_t passLen,
                       const uint8_t *salt, size_t saltLen,
                       uint32_t iterations, uint8_t *out, size_t outLen) {
    uint32_t blockIdx = 1u;
    size_t written = 0u;
    uint8_t u[20], t[20], idxBe[4];
    while (written < outLen) {
        wrBe32(idxBe, blockIdx++);
        hmacSha1(pass, passLen, salt, saltLen, idxBe, 4u, u);
        memcpy(t, u, 20u);
        for (uint32_t it = 1u; it < iterations; ++it) {
            hmacSha1(pass, passLen, u, 20u, nullptr, 0u, u);
            for (unsigned j = 0; j < 20u; ++j) t[j] ^= u[j];
        }
        size_t take = outLen - written;
        if (take > 20u) take = 20u;
        memcpy(out + written, t, take);
        written += take;
    }
}

// Parse either a 64-hex-digit raw PMK or derive PMK = PBKDF2-SHA1(pass, ssid, 4096, 32)
inline bool deriveWpa2Pmk(const uint8_t *pass, size_t passLen,
                          const uint8_t *ssid, size_t ssidLen,
                          uint8_t pmkOut[32]) {
    if (!pass || !ssid || ssidLen == 0u || ssidLen > 32u) return false;
    if (passLen == 64u) {
        auto hexNib = [](uint8_t c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        bool allHex = true;
        for (unsigned i = 0; i < 32u; ++i) {
            int hi = hexNib(pass[2u * i]);
            int lo = hexNib(pass[2u * i + 1u]);
            if (hi < 0 || lo < 0) { allHex = false; break; }
            pmkOut[i] = static_cast<uint8_t>((hi << 4) | lo);
        }
        if (allHex) return true;
        return false;
    }
    if (passLen < 8u || passLen > 63u) return false;
    pbkdf2Sha1(pass, passLen, ssid, ssidLen, 4096u, pmkOut, 32u);
    return true;
}

// ============================================================================
// IEEE 802.11i PRF-384 -> 48B PTK (KCK[16] | KEK[16] | TK[16])
// ============================================================================
inline void deriveWpa2Ptk(const uint8_t pmk[32],
                          const uint8_t aa[6], const uint8_t spa[6],
                          const uint8_t anonce[32], const uint8_t snonce[32],
                          uint8_t ptkOut[48]) {
    // Prefix: "Pairwise key expansion\0" (23B) + min/max MAC (12B) + min/max Nonce (64B) + counter (1B) = 100B
    static const uint8_t kLabel[23] = {
        'P','a','i','r','w','i','s','e',' ','k','e','y',' ','e','x','p','a','n','s','i','o','n', 0
    };
    uint8_t data[100];
    memcpy(data, kLabel, 23u);
    if (memcmp(aa, spa, 6u) < 0) {
        memcpy(data + 23u, aa, 6u);
        memcpy(data + 29u, spa, 6u);
    } else {
        memcpy(data + 23u, spa, 6u);
        memcpy(data + 29u, aa, 6u);
    }
    if (memcmp(anonce, snonce, 32u) < 0) {
        memcpy(data + 35u, anonce, 32u);
        memcpy(data + 67u, snonce, 32u);
    } else {
        memcpy(data + 35u, snonce, 32u);
        memcpy(data + 67u, anonce, 32u);
    }
    uint8_t blk[20];
    size_t written = 0u;
    for (uint8_t ctr = 0u; written < 48u; ++ctr) {
        data[99u] = ctr;
        hmacSha1(pmk, 32u, data, 100u, nullptr, 0u, blk);
        size_t take = 48u - written;
        if (take > 20u) take = 20u;
        memcpy(ptkOut + written, blk, take);
        written += take;
    }
}

// ============================================================================
// AES-128 & RFC 3394 AES Key Unwrap (for EAPOL-Key M3 GTK decryption)
// ============================================================================
inline const uint8_t *aesSbox() {
    static const uint8_t s[256] = {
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
        0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16,
    };
    return s;
}

inline const uint8_t *aesInvSbox() {
    static const uint8_t s[256] = {
        0x52,0x09,0x6a,0xd5,0x30,0x36,0xa5,0x38,0xbf,0x40,0xa3,0x9e,0x81,0xf3,0xd7,0xfb,
        0x7c,0xe3,0x39,0x82,0x9b,0x2f,0xff,0x87,0x34,0x8e,0x43,0x44,0xc4,0xde,0xe9,0xcb,
        0x54,0x7b,0x94,0x32,0xa6,0xc2,0x23,0x3d,0xee,0x4c,0x95,0x0b,0x42,0xfa,0xc3,0x4e,
        0x08,0x2e,0xa1,0x66,0x28,0xd9,0x24,0xb2,0x76,0x5b,0xa2,0x49,0x6d,0x8b,0xd1,0x25,
        0x72,0xf8,0xf6,0x64,0x86,0x68,0x98,0x16,0xd4,0xa4,0x5c,0xcc,0x5d,0x65,0xb6,0x92,
        0x6c,0x70,0x48,0x50,0xfd,0xed,0xb9,0xda,0x5e,0x15,0x46,0x57,0xa7,0x8d,0x9d,0x84,
        0x90,0xd8,0xab,0x00,0x8c,0xbc,0xd3,0x0a,0xf7,0xe4,0x58,0x05,0xb8,0xb3,0x45,0x06,
        0xd0,0x2c,0x1e,0x8f,0xca,0x3f,0x0f,0x02,0xc1,0xaf,0xbd,0x03,0x01,0x13,0x8a,0x6b,
        0x3a,0x91,0x11,0x41,0x4f,0x67,0xdc,0xea,0x97,0xf2,0xcf,0xce,0xf0,0xb4,0xe6,0x73,
        0x96,0xac,0x74,0x22,0xe7,0xad,0x35,0x85,0xe2,0xf9,0x37,0xe8,0x1c,0x75,0xdf,0x6e,
        0x47,0xf1,0x1a,0x71,0x1d,0x29,0xc5,0x89,0x6f,0xb7,0x62,0x0e,0xaa,0x18,0xbe,0x1b,
        0xfc,0x56,0x3e,0x4b,0xc6,0xd2,0x79,0x20,0x9a,0xdb,0xc0,0xfe,0x78,0xcd,0x5a,0xf4,
        0x1f,0xdd,0xa8,0x33,0x88,0x07,0xc7,0x31,0xb1,0x12,0x10,0x59,0x27,0x80,0xec,0x5f,
        0x60,0x51,0x7f,0xa9,0x19,0xb5,0x4a,0x0d,0x2d,0xe5,0x7a,0x9f,0x93,0xc9,0x9c,0xef,
        0xa0,0xe0,0x3b,0x4d,0xae,0x2a,0xf5,0xb0,0xc8,0xeb,0xbb,0x3c,0x83,0x53,0x99,0x61,
        0x17,0x2b,0x04,0x7e,0xba,0x77,0xd6,0x26,0xe1,0x69,0x14,0x63,0x55,0x21,0x0c,0x7d,
    };
    return s;
}

inline uint8_t gfMul(uint8_t a, uint8_t b) {
    uint8_t p = 0;
    for (unsigned i = 0; i < 8u; ++i) {
        if (b & 1u) p ^= a;
        uint8_t hi = a & 0x80u;
        a = static_cast<uint8_t>(a << 1);
        if (hi) a ^= 0x1bu;
        b >>= 1;
    }
    return p;
}

inline void aes128ExpandKey(const uint8_t key[16], uint8_t rk[176]) {
    static const uint8_t rcon[10] = { 0x01,0x02,0x04,0x08,0x10,0x20,0x40,0x80,0x1b,0x36 };
    const uint8_t *sb = aesSbox();
    memcpy(rk, key, 16u);
    for (unsigned i = 4u; i < 44u; ++i) {
        uint8_t t[4] = { rk[(i-1)*4], rk[(i-1)*4+1], rk[(i-1)*4+2], rk[(i-1)*4+3] };
        if ((i & 3u) == 0u) {
            uint8_t tmp = t[0];
            t[0] = sb[t[1]] ^ rcon[(i / 4u) - 1u];
            t[1] = sb[t[2]];
            t[2] = sb[t[3]];
            t[3] = sb[tmp];
        }
        for (unsigned j = 0; j < 4u; ++j) rk[i*4 + j] = rk[(i-4)*4 + j] ^ t[j];
    }
}

inline void aes128EncryptBlock(const uint8_t rk[176], const uint8_t in[16], uint8_t out[16]) {
    const uint8_t *sb = aesSbox();
    uint8_t s[16];
    for (unsigned i = 0; i < 16u; ++i) s[i] = in[i] ^ rk[i];
    for (unsigned r = 1u; r <= 10u; ++r) {
        for (unsigned i = 0; i < 16u; ++i) s[i] = sb[s[i]];
        uint8_t t;
        t = s[1]; s[1] = s[5]; s[5] = s[9];  s[9]  = s[13]; s[13] = t;
        t = s[2]; s[2] = s[10]; s[10] = t; t = s[6]; s[6] = s[14]; s[14] = t;
        t = s[15]; s[15] = s[11]; s[11] = s[7]; s[7] = s[3]; s[3] = t;
        if (r < 10u) {
            for (unsigned c = 0; c < 4u; ++c) {
                uint8_t a0 = s[4*c], a1 = s[4*c+1], a2 = s[4*c+2], a3 = s[4*c+3];
                s[4*c+0] = gfMul(a0,2) ^ gfMul(a1,3) ^ a2 ^ a3;
                s[4*c+1] = a0 ^ gfMul(a1,2) ^ gfMul(a2,3) ^ a3;
                s[4*c+2] = a0 ^ a1 ^ gfMul(a2,2) ^ gfMul(a3,3);
                s[4*c+3] = gfMul(a0,3) ^ a1 ^ a2 ^ gfMul(a3,2);
            }
        }
        for (unsigned i = 0; i < 16u; ++i) s[i] ^= rk[r * 16u + i];
    }
    memcpy(out, s, 16u);
}

inline void aes128DecryptBlock(const uint8_t rk[176], const uint8_t in[16], uint8_t out[16]) {
    const uint8_t *isb = aesInvSbox();
    uint8_t s[16];
    for (unsigned i = 0; i < 16u; ++i) s[i] = in[i] ^ rk[160u + i];
    for (int r = 9; r >= 0; --r) {
        uint8_t t;
        t = s[13]; s[13] = s[9]; s[9] = s[5]; s[5] = s[1]; s[1] = t;
        t = s[2];  s[2] = s[10]; s[10] = t; t = s[6]; s[6] = s[14]; s[14] = t;
        t = s[3];  s[3] = s[7]; s[7] = s[11]; s[11] = s[15]; s[15] = t;
        for (unsigned i = 0; i < 16u; ++i) s[i] = isb[s[i]];
        for (unsigned i = 0; i < 16u; ++i) s[i] ^= rk[static_cast<unsigned>(r) * 16u + i];
        if (r > 0) {
            for (unsigned c = 0; c < 4u; ++c) {
                uint8_t a0 = s[4*c], a1 = s[4*c+1], a2 = s[4*c+2], a3 = s[4*c+3];
                s[4*c+0] = gfMul(a0,14) ^ gfMul(a1,11) ^ gfMul(a2,13) ^ gfMul(a3,9);
                s[4*c+1] = gfMul(a0,9)  ^ gfMul(a1,14) ^ gfMul(a2,11) ^ gfMul(a3,13);
                s[4*c+2] = gfMul(a0,13) ^ gfMul(a1,9)  ^ gfMul(a2,14) ^ gfMul(a3,11);
                s[4*c+3] = gfMul(a0,11) ^ gfMul(a1,13) ^ gfMul(a2,9)  ^ gfMul(a3,14);
            }
        }
    }
    memcpy(out, s, 16u);
}

// RFC 3394 AES-128 Key Unwrap: cipherLen = (n+1)*8, plainOut holds n*8 bytes
inline bool aesKeyUnwrap(const uint8_t kek[16], const uint8_t *cipher, size_t cipherLen, uint8_t *plainOut) {
    if (cipherLen < 24u || (cipherLen & 7u) != 0u) return false;
    const size_t n = (cipherLen / 8u) - 1u;
    uint8_t rk[176];
    aes128ExpandKey(kek, rk);
    uint8_t a[8];
    memcpy(a, cipher, 8u);
    memcpy(plainOut, cipher + 8u, n * 8u);
    uint8_t b[16];
    for (int j = 5; j >= 0; --j) {
        for (size_t i = n; i >= 1u; --i) {
            uint64_t t = static_cast<uint64_t>(n) * static_cast<uint64_t>(j) + static_cast<uint64_t>(i);
            memcpy(b, a, 8u);
            for (unsigned k = 0; k < 8u; ++k) b[7u - k] ^= static_cast<uint8_t>(t >> (8u * k));
            memcpy(b + 8u, plainOut + (i - 1u) * 8u, 8u);
            aes128DecryptBlock(rk, b, b);
            memcpy(a, b, 8u);
            memcpy(plainOut + (i - 1u) * 8u, b + 8u, 8u);
        }
    }
    uint8_t diff = 0u;
    for (unsigned k = 0; k < 8u; ++k) diff |= static_cast<uint8_t>(a[k] ^ 0xa6u);
    return diff == 0u;
}

// RFC 3394 AES-128 Key Wrap (used in host unit tests & verification)
inline bool aesKeyWrap(const uint8_t kek[16], const uint8_t *plain, size_t plainLen, uint8_t *cipherOut) {
    if (plainLen < 16u || (plainLen & 7u) != 0u) return false;
    const size_t n = plainLen / 8u;
    uint8_t rk[176];
    aes128ExpandKey(kek, rk);
    uint8_t a[8];
    memset(a, 0xa6, 8u);
    memcpy(cipherOut + 8u, plain, plainLen);
    uint8_t b[16];
    for (unsigned j = 0; j <= 5u; ++j) {
        for (size_t i = 1u; i <= n; ++i) {
            memcpy(b, a, 8u);
            memcpy(b + 8u, cipherOut + i * 8u, 8u);
            aes128EncryptBlock(rk, b, b);
            uint64_t t = static_cast<uint64_t>(n) * static_cast<uint64_t>(j) + static_cast<uint64_t>(i);
            memcpy(a, b, 8u);
            for (unsigned k = 0; k < 8u; ++k) a[7u - k] ^= static_cast<uint8_t>(t >> (8u * k));
            memcpy(cipherOut + i * 8u, b + 8u, 8u);
        }
    }
    memcpy(cipherOut, a, 8u);
    return true;
}

// ============================================================================
// RSN / RSNXE / HE / VHT AP Capability Parser & RSN IE Builders (WPA2 + WPA3-SAE + PMF)
// ============================================================================
constexpr uint8_t kRsnCipherTkip  = 2u;
constexpr uint8_t kRsnCipherCcmp  = 4u;
constexpr uint8_t kRsnCipherBip   = 6u; // BIP-CMAC-128 (00:0f:ac:06)
constexpr uint8_t kRsnAkmPsk      = 2u; // WPA2-PSK (HMAC-SHA1)
constexpr uint8_t kRsnAkmPskSha256= 6u; // WPA2-PSK-SHA256 (PMF)
constexpr uint8_t kRsnAkmSae      = 8u; // WPA3-SAE (PMF mandatory)

struct ApSecurityInfo {
    uint8_t groupCipher;
    bool    hasRsn;
    bool    hasAkmPsk;
    bool    hasAkmPskSha256;
    bool    hasAkmSae;
    bool    mfpc;
    bool    mfpr;
    bool    hasH2e;
    bool    hasAppleIe;  // Vendor IE 0xdd with Apple OUI 00:17:f2 (iOS Personal Hotspot / Apple AP)
    bool    hasVht80;
    bool     hasHe;
    bool     hasHe160;
    bool     hasHeCap;
    bool     hasHeOp;
    uint32_t heMacCap0;  // AP HE MAC Cap Info bytes 0..3
    uint16_t heMacCap1;  // AP HE MAC Cap Info bytes 4..5
    uint32_t hePhyCap[3];// AP HE PHY Cap Info bytes 0..10 (11B packed LE)
    uint32_t heOps;      // AP HE Operation Parameters (24b) + BSS Color Info (8b)
    uint8_t  vhtCcfs0;
    uint8_t  vhtCcfs1;
};

inline ApSecurityInfo parseApSecurity(const uint8_t *ies, uint32_t ieLen) {
    ApSecurityInfo info = {};
    info.groupCipher = kRsnCipherCcmp;
    if (!ies) return info;
    bool hasVhtCap = false, hasVhtOp80 = false, hasVhtOp160 = false, hasHeCap160 = false;
    for (uint32_t o = 0u; o + 2u <= ieLen; ) {
        const uint8_t tag = ies[o];
        const uint8_t elen = ies[o + 1u];
        if (o + 2u + elen > ieLen) break;
        const uint8_t *b = ies + o + 2u;
        if (tag == 48u && elen >= 6u && b[0] == 0x01u && b[1] == 0x00u) {
            info.hasRsn = true;
            if (b[2] == 0x00u && b[3] == 0x0fu && b[4] == 0xacu) {
                if (b[5] == kRsnCipherTkip || b[5] == kRsnCipherCcmp) info.groupCipher = b[5];
            }
            uint32_t p = 6u;
            if (p + 2u <= elen) {
                uint16_t pc = rdLe16(b + p); p += 2u;
                if (p + 4u * pc <= elen) p += 4u * pc; else p = elen;
            }
            if (p + 2u <= elen) {
                uint16_t ac = rdLe16(b + p); p += 2u;
                for (uint16_t i = 0u; i < ac && p + 4u <= elen; ++i, p += 4u) {
                    if (b[p] == 0x00u && b[p + 1u] == 0x0fu && b[p + 2u] == 0xacu) {
                        if (b[p + 3u] == kRsnAkmPsk)       info.hasAkmPsk = true;
                        if (b[p + 3u] == kRsnAkmPskSha256) info.hasAkmPskSha256 = true;
                        if (b[p + 3u] == kRsnAkmSae)       info.hasAkmSae = true;
                    }
                }
            }
            if (p + 2u <= elen) {
                uint16_t rsnCap = rdLe16(b + p);
                info.mfpr = (rsnCap & 0x0040u) != 0u;
                info.mfpc = (rsnCap & 0x0080u) != 0u;
            }
        } else if (tag == 244u && elen >= 1u) { // RSNXE
            if (b[0] & 0x20u) info.hasH2e = true;
        } else if (tag == 191u && elen >= 12u) {
            hasVhtCap = true;
        } else if (tag == 192u && elen >= 3u) {
            info.vhtCcfs0 = b[1];
            info.vhtCcfs1 = b[2];
            if (b[0] >= 1u) hasVhtOp80 = true;
            if (b[0] == 2u) hasVhtOp160 = true;
            if (b[0] == 1u && b[2] != 0u) {
                int diff = static_cast<int>(b[2]) - static_cast<int>(b[1]);
                if (diff == 8 || diff == -8) hasVhtOp160 = true;
            }
        } else if (tag == 255u && elen >= 1u) {
            if (b[0] == 35u && elen >= 22u) { // HE Capabilities (1B ext + 6B MAC + 11B PHY + >=4B MCS)
                info.hasHe    = true;
                info.hasHeCap = true;
                info.heMacCap0 = static_cast<uint32_t>(b[1]) | (static_cast<uint32_t>(b[2]) << 8) |
                                 (static_cast<uint32_t>(b[3]) << 16) | (static_cast<uint32_t>(b[4]) << 24);
                info.heMacCap1 = static_cast<uint16_t>(static_cast<uint16_t>(b[5]) | (static_cast<uint16_t>(b[6]) << 8));
                info.hePhyCap[0] = static_cast<uint32_t>(b[7]) | (static_cast<uint32_t>(b[8]) << 8) |
                                   (static_cast<uint32_t>(b[9]) << 16) | (static_cast<uint32_t>(b[10]) << 24);
                info.hePhyCap[1] = static_cast<uint32_t>(b[11]) | (static_cast<uint32_t>(b[12]) << 8) |
                                   (static_cast<uint32_t>(b[13]) << 16) | (static_cast<uint32_t>(b[14]) << 24);
                info.hePhyCap[2] = static_cast<uint32_t>(b[15]) | (static_cast<uint32_t>(b[16]) << 8) |
                                   (static_cast<uint32_t>(b[17]) << 16);
                // HE PHY Cap Info byte 0 (at b+7): bit 3 (0x08) = 160 MHz in 5 GHz
                if (b[7] & 0x08u) hasHeCap160 = true;
            } else if (b[0] == 36u && elen >= 7u) { // HE Operation
                info.hasHeOp = true;
                info.heOps = static_cast<uint32_t>(b[1]) | (static_cast<uint32_t>(b[2]) << 8) | (static_cast<uint32_t>(b[3]) << 16) | (static_cast<uint32_t>(b[4]) << 24);
            }
        } else if (tag == 221u && elen >= 3u && b[0] == 0x00u && b[1] == 0x17u && b[2] == 0xf2u) {
            info.hasAppleIe = true;
        }
        o += 2u + elen;
    }
    info.hasVht80 = hasVhtCap && hasVhtOp80;
    info.hasHe160 = info.hasHe && hasHeCap160 && hasVhtOp160;
    return info;
}

inline uint8_t parseRsnGroupCipher(const uint8_t *ies, uint32_t ieLen) {
    return parseApSecurity(ies, ieLen).groupCipher;
}

// Build RSN IE: returns 22 bytes (no PMF) or 28 bytes (PMF: RSN Cap MFPC/MFPR + PMKID cnt=0 + BIP-CMAC-128)
inline uint32_t fillRsnIe(uint8_t *out, uint8_t groupCipher, uint8_t akmSuite,
                          bool pmfCap, bool pmfReq, uint16_t rsnCapOverride = 0xffffu) {
    const uint8_t grp = (groupCipher == kRsnCipherTkip) ? kRsnCipherTkip : kRsnCipherCcmp;
    const uint8_t akm = (akmSuite == kRsnAkmSae || akmSuite == kRsnAkmPskSha256) ? akmSuite : kRsnAkmPsk;
    const bool usePmf = pmfCap || pmfReq || (akm == kRsnAkmSae);
    const uint16_t cap = (rsnCapOverride != 0xffffu)
        ? rsnCapOverride
        : static_cast<uint16_t>((usePmf ? 0x0080u : 0x0000u) | ((pmfReq || akm == kRsnAkmSae) ? 0x0040u : 0x0000u));
    out[0] = 0x30u; // Element ID 48 (RSN)
    out[1] = usePmf ? 26u : 20u;
    out[2] = 0x01u; out[3] = 0x00u; // Version 1
    out[4] = 0x00u; out[5] = 0x0fu; out[6] = 0xacu; out[7] = grp;
    out[8] = 0x01u; out[9] = 0x00u; // Pairwise count = 1
    out[10] = 0x00u; out[11] = 0x0fu; out[12] = 0xacu; out[13] = kRsnCipherCcmp;
    out[14] = 0x01u; out[15] = 0x00u; // AKM count = 1
    out[16] = 0x00u; out[17] = 0x0fu; out[18] = 0xacu; out[19] = akm;
    wrLe16(out + 20u, cap);
    if (!usePmf) return 22u;
    out[22] = 0x00u; out[23] = 0x00u; // PMKID count = 0
    out[24] = 0x00u; out[25] = 0x0fu; out[26] = 0xacu; out[27] = kRsnCipherBip; // Group Mgmt Cipher: BIP-CMAC-128
    return 28u;
}

inline void fillWpa2RsnIe(uint8_t out[22], uint8_t groupCipher = kRsnCipherCcmp) {
    (void)fillRsnIe(out, groupCipher, kRsnAkmPsk, false, false);
}

inline const uint8_t *wpa2RsnIe() {
    static const uint8_t kRsn[22] = {
        0x30, 0x14,
        0x01, 0x00,
        0x00, 0x0f, 0xac, 0x04,
        0x01, 0x00,
        0x00, 0x0f, 0xac, 0x04,
        0x01, 0x00,
        0x00, 0x0f, 0xac, 0x02,
        0x00, 0x00,
    };
    return kRsn;
}

// ============================================================================
// 802.11 Management Frame Builders & Parsers (Open Auth + Assoc Req/Resp)
// ============================================================================
inline uint32_t buildAuthReqFrame(uint8_t *out, uint32_t cap,
                                  const uint8_t staMac[6], const uint8_t bssid[6],
                                  uint16_t seqNum) {
    if (cap < 30u) return 0u;
    memset(out, 0, 30u);
    out[0] = 0xb0u; // Management / Authentication
    out[1] = 0x00u;
    wrLe16(out + 2u, 0u);
    memcpy(out + 4u, bssid, 6u);   // Addr1 = DA (AP)
    memcpy(out + 10u, staMac, 6u); // Addr2 = SA (STA)
    memcpy(out + 16u, bssid, 6u);  // Addr3 = BSSID
    wrLe16(out + 22u, static_cast<uint16_t>(seqNum << 4));
    wrLe16(out + 24u, 0u); // Auth algorithm: Open System (0)
    wrLe16(out + 26u, 1u); // Auth seq: 1
    wrLe16(out + 28u, 0u); // Status code: 0
    return 30u;
}

inline uint32_t buildDeauthFrame(uint8_t *out, uint32_t cap,
                                 const uint8_t staMac[6], const uint8_t bssid[6],
                                 uint16_t reasonCode, uint16_t seqNum,
                                 bool pmfProtected = false) {
    const uint32_t total = pmfProtected ? 42u : 26u; // PMF: 24B hdr + 8B CCMP IV + 2B body + 8B CCMP MIC
    if (cap < total) return 0u;
    memset(out, 0, total);
    out[0] = 0xc0u; // Management / Deauthentication
    out[1] = pmfProtected ? 0x40u : 0x00u;
    wrLe16(out + 2u, 0u);
    memcpy(out + 4u, bssid, 6u);   // Addr1 = DA (AP)
    memcpy(out + 10u, staMac, 6u); // Addr2 = SA (STA)
    memcpy(out + 16u, bssid, 6u);  // Addr3 = BSSID
    wrLe16(out + 22u, static_cast<uint16_t>(seqNum << 4));
    wrLe16(out + (pmfProtected ? 32u : 24u), reasonCode);
    return total;
}

inline bool parseAuthRespFrame(const uint8_t *frm, uint32_t len, uint16_t *outStatus) {
    if (len < 30u || (frm[0] & 0xfcu) != 0xb0u) return false;
    uint16_t alg = rdLe16(frm + 24u);
    uint16_t seq = rdLe16(frm + 26u);
    if (alg != 0u || seq != 2u) return false;
    if (outStatus) *outStatus = rdLe16(frm + 28u);
    return true;
}

// Detect whether an AP Beacon/ProbeResp IE blob advertises 80 MHz VHT (IE 191 + IE 192 chanWidth >= 1).
inline bool apSupportsVht80(const uint8_t *ies, uint32_t ieLen) {
    if (!ies || ieLen < 14u) return false;
    bool hasVhtCap = false;
    bool hasVhtOp80 = false;
    uint32_t off = 0u;
    while (off + 2u <= ieLen) {
        uint8_t id = ies[off];
        uint8_t il = ies[off + 1u];
        off += 2u;
        if (off + il > ieLen) break;
        if (id == 191u && il >= 12u) {
            hasVhtCap = true;
        } else if (id == 192u && il >= 3u) {
            // VHT Operation IE byte 0: Channel Width (0=20/40MHz, 1=80MHz, 2=160MHz, 3=80+80MHz)
            if (ies[off] >= 1u) hasVhtOp80 = true;
        }
        off += il;
    }
    return hasVhtCap && hasVhtOp80;
}

inline uint32_t buildAssocReqFrame(uint8_t *out, uint32_t cap,
                                   const uint8_t staMac[6], const uint8_t bssid[6],
                                   const uint8_t *ssid, uint8_t ssidLen,
                                   bool is5Ghz, bool wpa2, uint16_t seqNum,
                                   uint8_t groupCipher = kRsnCipherCcmp,
                                   bool vht80 = false,
                                   uint8_t akmSuite = kRsnAkmPsk,
                                   bool pmf = false, bool h2e = false,
                                   bool he = false, bool he160 = false,
                                   bool appleHsIe = false,
                                   uint8_t appleHsFlags = 0x02u,
                                   uint16_t rsnCapOverride = 0xffffu) {
    if (cap < 224u || ssidLen > 32u) return 0u;
    const bool useVht80 = vht80 && is5Ghz;
    const bool useHe160 = he && he160 && is5Ghz;
    uint32_t p = 0u;
    out[p++] = 0x00u; // Management / Association Request
    out[p++] = 0x00u;
    wrLe16(out + p, 0u); p += 2u;
    memcpy(out + p, bssid, 6u);  p += 6u;
    memcpy(out + p, staMac, 6u); p += 6u;
    memcpy(out + p, bssid, 6u);  p += 6u;
    wrLe16(out + p, static_cast<uint16_t>(seqNum << 4)); p += 2u;
    uint16_t capInfo = (is5Ghz ? 0x0001u : 0x0421u) | (wpa2 ? 0x0010u : 0x0000u);
    wrLe16(out + p, capInfo); p += 2u;
    wrLe16(out + p, 10u); p += 2u; // Listen interval = 10

    // IE 0: SSID
    out[p++] = 0u;
    out[p++] = ssidLen;
    if (ssidLen > 0u) { memcpy(out + p, ssid, ssidLen); p += ssidLen; }

    // IE 1: Supported Rates (and IE 50 Extended Rates on 2.4 GHz)
    if (is5Ghz) {
        static const uint8_t kRates5g[8] = { 0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c };
        out[p++] = 1u; out[p++] = 8u;
        memcpy(out + p, kRates5g, 8u); p += 8u;
    } else {
        static const uint8_t kRates2g[8] = { 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24 };
        static const uint8_t kExt2g[4]   = { 0x30, 0x48, 0x60, 0x6c };
        out[p++] = 1u; out[p++] = 8u;
        memcpy(out + p, kRates2g, 8u); p += 8u;
        out[p++] = 50u; out[p++] = 4u;
        memcpy(out + p, kExt2g, 4u); p += 4u;
    }

    // IE 45: HT Capabilities
    uint8_t htCap[26] = {
        static_cast<uint8_t>((useVht80 || useHe160) ? 0xefu : 0xadu), 0x01u,
        static_cast<uint8_t>((useVht80 || useHe160) ? 0x13u : 0x1bu),
        0xffu, 0xffu, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
    };
    out[p++] = 45u; out[p++] = 26u;
    memcpy(out + p, htCap, 26u); p += 26u;

    // IE 191 (0xbf): VHT Capabilities (12B; sets Supported Channel Width = 1 (160 MHz) + SGI160 when useHe160)
    if (useVht80 || useHe160) {
        uint8_t vhtCap[12] = {
            static_cast<uint8_t>(useHe160 ? 0xf4u : 0xb0u), // bit2=160MHz, bit6=SGI160
            0x01u, 0xc0u, 0x31u,
            0xfau, 0xffu, 0x0cu, 0x03u,
            0xfau, 0xffu, 0x0cu, 0x03u,
        };
        out[p++] = 191u; out[p++] = 12u;
        memcpy(out + p, vhtCap, 12u); p += 12u;
    }

    // IE 48: RSN IE (WPA2-PSK, WPA2-PSK-SHA256, or WPA3-SAE + PMF) & optional IE 244 RSNXE (H2E)
    if (wpa2) {
        const bool pmfReq = (akmSuite == kRsnAkmSae);
        p += fillRsnIe(out + p, groupCipher, akmSuite, pmf || pmfReq, pmfReq, rsnCapOverride);
        if (akmSuite == kRsnAkmSae && h2e) {
            out[p++] = 244u; // RSNXE
            out[p++] = 1u;
            out[p++] = 0x20u; // SAE H2E supported
        }
    }

    // IE 255 ext 35: HE Capabilities (IEEE 802.11ax Table 9-322b/c, 2x2 MCS 0..11, <=80 MHz + optional 160 MHz)
    if (he) {
        // HE MAC Cap (6B): B0 (+HTC HE) | B19..B20=1 (Max A-MPDU Length Exponent Ext)
        static const uint8_t kHeMac[6] = { 0x01u, 0x00u, 0x08u, 0x00u, 0x00u, 0x00u };
        // HE PHY Cap (11B):
        //   byte 0: B1=40M(2.4G), B2=40/80M(5G), B3=160M(5G)
        //   byte 1: B13 (0x20) = LDPC Coding in Payload (required for >20 MHz / MCS 10..11 HE PPDUs),
        //           B14 (0x40) = HE SU PPDU with 1x HE-LTF + 0.8 us GI
        //   byte 2: B17 (0x02) = NDP with 4x HE-LTF + 3.2 us GI
        //   byte 4: B32 (0x01) = SU Beamformee
        uint8_t hePhy[11] = {
            static_cast<uint8_t>(useHe160 ? 0x0cu : (is5Ghz ? 0x04u : 0x02u)),
            0x60u,
            0x02u,
            0x00u, 0x01u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        };
        const uint8_t mcsBytes = useHe160 ? 8u : 4u;
        out[p++] = 255u;
        out[p++] = static_cast<uint8_t>(1u + 6u + 11u + mcsBytes);
        out[p++] = 35u; // HE Capabilities ext ID
        memcpy(out + p, kHeMac, 6u); p += 6u;
        memcpy(out + p, hePhy, 11u); p += 11u;
        // 2x2 HE MCS 0..11 (0xfffa) for <=80 MHz RX & TX
        out[p++] = 0xfau; out[p++] = 0xffu;
        out[p++] = 0xfau; out[p++] = 0xffu;
        if (useHe160) {
            // 2x2 HE MCS 0..11 (0xfffa) for 160 MHz RX & TX
            out[p++] = 0xfau; out[p++] = 0xffu;
            out[p++] = 0xfau; out[p++] = 0xffu;
        }
    }

    // IE 221: WMM Info Element (9B, required for QoS/HT peers matching kPeerFlagQos)
    static const uint8_t kWmmInfo[9] = { 0xdd, 0x07, 0x00, 0x50, 0xf2, 0x02, 0x00, 0x01, 0x00 };
    memcpy(out + p, kWmmInfo, 9u); p += 9u;
    // IE 221: Apple Instant Hotspot Device IE (OUI 00:17:f2, subtype 0x0b)
    // Verified from AppleBCMWLANJoinAdapter::addInstantHSAppleDeviceIE (0xfffffe0008faf338) and
    // AppleBCMWLANIO80211APSTAInterface::handleEvent/checkForAppleIE (0xfffffe000913ec20):
    // iOS Personal Hotspot in hidden/Instant-Hotspot mode (closednet=1) rejects non-Apple STAs
    // lacking an Apple Vendor IE (00:17:f2 / 00:03:93 / 00:a0:40) in AssocReq.
    if (appleHsIe && p + 13u <= cap) {
        const uint8_t kAppleHsIe[13] = {
            0xdd, 0x0b, 0x00, 0x17, 0xf2, 0x0b, 0x00, 0x01, 0x04, appleHsFlags, 0x00, 0x00, 0x00
        };
        memcpy(out + p, kAppleHsIe, sizeof(kAppleHsIe));
        p += sizeof(kAppleHsIe);
    }
    return p;
}

// ---- IEEE 802.11 Block Ack (Category 3) ADDBA Request/Response & DELBA codecs ----
// Verified byte-for-byte against stock OPD2515 trace seq 1764 (ADDBA_REQ) & seq 1766 (ADDBA_RESP):
//   On WCN7750, WPSS FW delegates incoming RX ADDBA Requests to host via WMI_MGMT_RX_EVENT (0x7001);
//   host MUST reply with ADDBA Response (0x7008) + REO_CMD_UPDATE_RX_QUEUE + WMI 0x6026 (baWinSize).
struct AddbaReqInfo {
    bool     valid;
    uint8_t  dialogToken;
    bool     amsdu;
    bool     immBa;
    uint8_t  tid;
    uint16_t bufSize;
    uint16_t timeout;
    uint16_t ssn;
};

inline AddbaReqInfo parseAddbaReqFrame(const uint8_t *frm, uint32_t len) {
    AddbaReqInfo r = {};
    if (!frm || len < 33u) return r;
    if ((frm[0] & 0xfcu) != 0xd0u) return r; // Management Action
    const uint32_t off = (frm[1] & 0x40u) ? 32u : 24u; // PMF Protected frame has 8B CCMP IV
    if (len < off + 9u) return r;
    if (frm[off] != 0x03u || frm[off + 1u] != 0x00u) return r; // Category=BlockAck(3), Action=ADDBA_REQ(0)
    r.dialogToken = frm[off + 2u];
    uint16_t param = rdLe16(frm + off + 3u);
    r.amsdu   = (param & 0x0001u) != 0u;
    r.immBa   = (param & 0x0002u) != 0u;
    r.tid     = static_cast<uint8_t>((param >> 2) & 0x0fu);
    r.bufSize = static_cast<uint16_t>((param >> 6) & 0x03ffu);
    r.timeout = rdLe16(frm + off + 5u);
    r.ssn     = static_cast<uint16_t>((rdLe16(frm + off + 7u) >> 4) & 0x0fffu);
    r.valid   = true;
    return r;
}

inline uint32_t buildAddbaRespFrame(uint8_t *out, uint32_t cap,
                                    const uint8_t da[6], const uint8_t sa[6], const uint8_t bssid[6],
                                    uint16_t seqNum, uint8_t dialogToken, uint16_t status,
                                    uint8_t tid, uint16_t bufSize, bool amsdu = false,
                                    uint16_t timeout = 0u, bool pmfProtected = false) {
    // Stock OPD2515 seq=1628: PMF Protected ADDBA Resp is 49B (24B hdr + 8B zero CCMP IV + 9B body + 8B zero MIC)
    const uint32_t total = pmfProtected ? 49u : 33u;
    if (!out || cap < total || !da || !sa || !bssid) return 0u;
    memset(out, 0, total);
    out[0] = 0xd0u; // Management / Action
    out[1] = pmfProtected ? 0x40u : 0x00u;
    wrLe16(out + 2u, 0u);
    memcpy(out + 4u, da, 6u);
    memcpy(out + 10u, sa, 6u);
    memcpy(out + 16u, bssid, 6u);
    wrLe16(out + 22u, static_cast<uint16_t>((seqNum & 0x0fffu) << 4));
    const uint32_t off = pmfProtected ? 32u : 24u;
    out[off + 0u] = 0x03u; // Category: Block Ack
    out[off + 1u] = 0x01u; // Action: ADDBA Response
    out[off + 2u] = dialogToken;
    wrLe16(out + off + 3u, status);
    uint16_t param = static_cast<uint16_t>(((bufSize & 0x03ffu) << 6) |
                                           ((static_cast<uint16_t>(tid & 0x0fu)) << 2) |
                                           0x0002u | (amsdu ? 0x0001u : 0x0000u));
    wrLe16(out + off + 5u, param);
    wrLe16(out + off + 7u, timeout);
    return total;
}

struct DelbaInfo {
    bool     valid;
    bool     initiator; // true = originator deleted its TX BA (= our RX BA)
    uint8_t  tid;
    uint16_t reason;
};

inline DelbaInfo parseDelbaFrame(const uint8_t *frm, uint32_t len) {
    DelbaInfo d = {};
    if (!frm || len < 30u) return d;
    if ((frm[0] & 0xfcu) != 0xd0u) return d;
    const uint32_t off = (frm[1] & 0x40u) ? 32u : 24u;
    if (len < off + 6u) return d;
    if (frm[off] != 0x03u || frm[off + 1u] != 0x02u) return d; // Category=BlockAck(3), Action=DELBA(2)
    uint16_t param = rdLe16(frm + off + 2u);
    d.initiator = (param & 0x0800u) != 0u;
    d.tid       = static_cast<uint8_t>((param >> 12) & 0x0fu);
    d.reason    = rdLe16(frm + off + 4u);
    d.valid     = true;
    return d;
}

// IEEE 802.11w SA Query (Category 8: Action 0 = Request, Action 1 = Response)
inline bool parseSaQueryReqFrame(const uint8_t *frm, uint32_t len, uint8_t transIdOut[2]) {
    if (!frm || len < 28u || (frm[0] & 0xfcu) != 0xd0u) return false;
    const uint32_t off = (frm[1] & 0x40u) ? 32u : 24u;
    if (len < off + 4u) return false;
    if (frm[off] != 0x08u || frm[off + 1u] != 0x00u) return false;
    if (transIdOut) { transIdOut[0] = frm[off + 2u]; transIdOut[1] = frm[off + 3u]; }
    return true;
}

inline uint32_t buildSaQueryRespFrame(uint8_t *out, uint32_t cap,
                                      const uint8_t da[6], const uint8_t sa[6], const uint8_t bssid[6],
                                      uint16_t seqNum, const uint8_t transId[2], bool pmfProtected = true) {
    const uint32_t total = pmfProtected ? 44u : 28u;
    if (!out || cap < total || !da || !sa || !bssid || !transId) return 0u;
    memset(out, 0, total);
    out[0] = 0xd0u;
    out[1] = pmfProtected ? 0x40u : 0x00u;
    memcpy(out + 4u, da, 6u);
    memcpy(out + 10u, sa, 6u);
    memcpy(out + 16u, bssid, 6u);
    wrLe16(out + 22u, static_cast<uint16_t>((seqNum & 0x0fffu) << 4));
    const uint32_t off = pmfProtected ? 32u : 24u;
    out[off + 0u] = 0x08u; // Category: SA Query
    out[off + 1u] = 0x01u; // Action: SA Query Response
    out[off + 2u] = transId[0];
    out[off + 3u] = transId[1];
    return total;
}

inline bool parseAssocRespFrame(const uint8_t *frm, uint32_t len, uint16_t *outStatus, uint16_t *outAid) {
    if (len < 30u) return false;
    uint8_t sub = frm[0] & 0xfcu;
    if (sub != 0x10u && sub != 0x30u) return false; // Assoc Resp (0x10) or Reassoc Resp (0x30)
    if (outStatus) *outStatus = rdLe16(frm + 26u);
    if (outAid)    *outAid    = rdLe16(frm + 28u) & 0x3fffu;
    return true;
}

// ============================================================================
// WPA2-PSK 4-Way Handshake + Group Key Handshake State Machine
// ============================================================================
struct Wpa2Session {
    uint8_t staMac[6];
    uint8_t bssid[6];
    uint8_t pmk[32];
    uint8_t anonce[32];
    uint8_t snonce[32];
    uint8_t ptk[48];      // [0..15]=KCK, [16..31]=KEK, [32..47]=TK
    uint8_t gtk[32];      // 16B CCMP or 32B TKIP (16B key + 8B TX MIC + 8B RX MIC)
    uint8_t gtkLen;
    uint8_t gtkKeyIdx;
    uint8_t groupCipher;  // kRsnCipherCcmp (4) or kRsnCipherTkip (2)
    uint8_t akmSuite;     // kRsnAkmPsk (2), kRsnAkmPskSha256 (6), or kRsnAkmSae (8)
    bool    pmfEnabled;
    bool    h2eEnabled;
    bool    useSha256;    // PTK derivation only; the EAPOL MIC is selected by AKM
    uint16_t rsnCapOverride; // 0xffff = auto; else exact 16-bit RSN Cap matching AssocReq
    uint8_t gtkRsc[8];
    uint8_t igtk[16];     // 16B BIP-CMAC-128 IGTK (802.11w PMF)
    uint8_t igtkKeyIdx;   // 4 or 5
    uint8_t igtkIpn[8];   // 6B IPN in [0..5]
    bool    hasPtk;
    bool    hasGtk;
    bool    hasIgtk;
    bool    handshakeDone;
};

struct EapolAction {
    bool     sendReply;
    uint32_t replyLen;       // Written into replyEthBuf (full Ethernet frame incl. 14B hdr)
    bool     installPtk;
    bool     installGtk;
    bool     installIgtk;
    bool     completed;
    bool     micFailed;
};

// Key Info bit definitions (IEEE 802.11i)
constexpr uint16_t kKeyInfoVerMask  = 0x0007u; // 2 = HMAC-SHA1-128, 3 = AES-128-CMAC, 0 = AKM-defined (SAE=AES-128-CMAC)
constexpr uint16_t kKeyInfoPairwise = 0x0008u;
constexpr uint16_t kKeyInfoInstall  = 0x0040u;
constexpr uint16_t kKeyInfoAck      = 0x0080u;
constexpr uint16_t kKeyInfoMic      = 0x0100u;
constexpr uint16_t kKeyInfoSecure   = 0x0200u;
constexpr uint16_t kKeyInfoEncData  = 0x1000u;

inline void wpa2InitSession(Wpa2Session *s, const uint8_t staMac[6], const uint8_t bssid[6],
                            const uint8_t pmk[32], const uint8_t snonce[32],
                            uint8_t groupCipher = kRsnCipherCcmp,
                            uint8_t akmSuite = kRsnAkmPsk,
                            bool pmfEnabled = false, bool h2eEnabled = false) {
    memset(s, 0, sizeof(*s));
    memcpy(s->staMac, staMac, 6u);
    memcpy(s->bssid, bssid, 6u);
    memcpy(s->pmk, pmk, 32u);
    memcpy(s->snonce, snonce, 32u);
    s->groupCipher = (groupCipher == kRsnCipherTkip) ? kRsnCipherTkip : kRsnCipherCcmp;
    s->akmSuite    = (akmSuite == kRsnAkmSae || akmSuite == kRsnAkmPskSha256) ? akmSuite : kRsnAkmPsk;
    s->pmfEnabled  = pmfEnabled || (s->akmSuite == kRsnAkmSae);
    s->h2eEnabled  = h2eEnabled && (s->akmSuite == kRsnAkmSae);
    s->useSha256   = (s->akmSuite == kRsnAkmSae || s->akmSuite == kRsnAkmPskSha256);
    s->rsnCapOverride = 0xffffu;
}

inline bool extractIgtkFromKeyData(const uint8_t *kd, size_t kdLen, uint8_t igtkOut[16],
                                   uint8_t *keyIdxOut, uint8_t ipnOut[8]) {
    // IGTK KDE: dd <len>=28 00 0f ac 09 <keyId_le16> <ipn[6]> <igtk[16]>
    size_t pos = 0u;
    while (pos + 2u <= kdLen) {
        uint8_t tag = kd[pos];
        if (tag == 0xddu) {
            uint8_t elen = kd[pos + 1u];
            if (pos + 2u + elen > kdLen) break;
            if (elen >= 28u && kd[pos + 2u] == 0x00u && kd[pos + 3u] == 0x0fu &&
                kd[pos + 4u] == 0xacu && kd[pos + 5u] == 0x09u) {
                uint16_t kid = rdLe16(kd + pos + 6u);
                if (keyIdxOut) *keyIdxOut = static_cast<uint8_t>(kid & 0xffu);
                if (ipnOut) { memset(ipnOut, 0, 8u); memcpy(ipnOut, kd + pos + 8u, 6u); }
                memcpy(igtkOut, kd + pos + 14u, 16u);
                return true;
            }
            pos += 2u + elen;
        } else if (tag == 0x00u) {
            pos += 1u;
        } else {
            uint8_t elen = kd[pos + 1u];
            if (pos + 2u + elen > kdLen) break;
            pos += 2u + elen;
        }
    }
    return false;
}

// RFC 4493, sections 2.3 and 2.4. Double a big-endian CMAC subkey.
inline void cmacDouble(uint8_t block[16]) {
    unsigned carry = 0;
    for (int i = 15; i >= 0; --i) {
        const unsigned v = (static_cast<unsigned>(block[i]) << 1) | carry;
        block[i] = static_cast<uint8_t>(v);
        carry = v >> 8;
    }
    block[15] ^= static_cast<uint8_t>(0x87u & (0u - carry));
}

__attribute__((noinline))
inline void aes128Cmac(const uint8_t key[16], const uint8_t *data, size_t len, uint8_t out[16]) {
    uint8_t rk[176], subkey[16] = {}, state[16] = {};
    aes128ExpandKey(key, rk);
    aes128EncryptBlock(rk, subkey, subkey);
    cmacDouble(subkey);  // K1
    while (len > 16u) {
        for (unsigned i = 0; i < 16u; ++i) state[i] ^= data[i];
        aes128EncryptBlock(rk, state, state);
        data += 16u;
        len -= 16u;
    }
    for (size_t i = 0; i < len; ++i) state[i] ^= data[i];
    if (len < 16u) {
        state[len] ^= 0x80u;
        cmacDouble(subkey);  // K2 for a padded final block, including empty input
    }
    for (unsigned i = 0; i < 16u; ++i) state[i] ^= subkey[i];
    aes128EncryptBlock(rk, state, out);
}

inline void computeEapolMic(uint8_t akmSuite, const uint8_t kck[16],
                            const uint8_t *eapol, size_t len, uint8_t micOut[16]) {
    // SAE (descriptor version 0) and PSK-SHA256 (version 3) use AES-CMAC.
    if (akmSuite == kRsnAkmSae || akmSuite == kRsnAkmPskSha256) {
        aes128Cmac(kck, eapol, len, micOut);
    } else {
        uint8_t d[20];
        hmacSha1(kck, 16u, eapol, len, nullptr, 0u, d);
        memcpy(micOut, d, 16u);
    }
}

inline bool extractGtkFromKeyData(const uint8_t *kd, size_t kdLen, uint8_t gtkOut[32],
                                  uint8_t *gtkLenOut, uint8_t *keyIdxOut) {
    // Search KDE: dd <len>=22(CCMP)|38(TKIP) 00 0f ac 01 <keyId|tx> <rsvd> <gtk[16|32]>
    size_t pos = 0u;
    while (pos + 2u <= kdLen) {
        uint8_t tag = kd[pos];
        if (tag == 0xddu) {
            uint8_t elen = kd[pos + 1u];
            if (pos + 2u + elen > kdLen) break;
            if (elen >= 22u && kd[pos + 2u] == 0x00u && kd[pos + 3u] == 0x0fu &&
                kd[pos + 4u] == 0xacu && kd[pos + 5u] == 0x01u) {
                const uint8_t klen = (elen >= 38u) ? 32u : 16u;
                if (keyIdxOut) *keyIdxOut = kd[pos + 6u] & 0x03u;
                if (gtkLenOut) *gtkLenOut = klen;
                memset(gtkOut, 0, 32u);
                memcpy(gtkOut, kd + pos + 8u, klen);
                return true;
            }
            pos += 2u + elen;
        } else if (tag == 0x00u) {
            pos += 1u;
        } else {
            uint8_t elen = kd[pos + 1u];
            if (pos + 2u + elen > kdLen) break;
            pos += 2u + elen;
        }
    }
    return false;
}

// IEEE 802.11i GTK KDE lays out a 32-byte TKIP key as [TK 16B][Auth-TX MIC 8B][Auth-RX MIC 8B].
// QCA WMI_VDEV_INSTALL_KEY (target_if_crypto_set_key @ 0x40638) expects [TK 16B][STA-TX MIC 8B][STA-RX MIC 8B],
// so a STA must swap bytes [16..23] <-> [24..31]. Safe when dst == src.
inline void swapTkipMicForSta(uint8_t dst[32], const uint8_t src[32]) {
    if (dst != src) memcpy(dst, src, 16u);
    uint8_t tmp[8];
    memcpy(tmp, src + 16u, 8u);
    memcpy(dst + 16u, src + 24u, 8u);
    memcpy(dst + 24u, tmp, 8u);
}

// Process an incoming Ethernet frame with EtherType 0x888e (EAPOL-Key).
// Uses caller-provided scratch buffer `scratch[512]` (keeps stack < 256 B and handles large M3 KDEs!).
inline EapolAction wpa2ProcessEapol(Wpa2Session *s, const uint8_t *ethIn, uint32_t ethLen,
                                    uint8_t *replyEthOut, uint32_t replyCap, uint8_t scratch[512]) {
    EapolAction act = {};
    // 14B Eth + 4B EAPOL hdr + 95B EAPOL-Key fixed body = 113B minimum
    if (ethLen < 113u || rdBe16(ethIn + 12u) != 0x888eu) return act;
    const uint8_t *eapol = ethIn + 14u;
    const uint32_t eapolAvail = ethLen - 14u;
    if (eapol[1] != 3u) return act; // EAPOL-Key only
    const uint16_t bodyLen = rdBe16(eapol + 2u);
    if (4u + bodyLen > eapolAvail || bodyLen < 95u) return act;

    const uint8_t descType = eapol[4];
    if (descType != 2u && descType != 254u) return act; // RSN (2) or WPA (254)
    const uint16_t keyInfo = rdBe16(eapol + 5u);
    const uint16_t keyDataLen = rdBe16(eapol + 97u);
    if (95u + keyDataLen > bodyLen) return act;

    const bool isPairwise = (keyInfo & kKeyInfoPairwise) != 0u;
    const bool hasAck     = (keyInfo & kKeyInfoAck) != 0u;
    const bool hasMic     = (keyInfo & kKeyInfoMic) != 0u;
    const bool hasSecure  = (keyInfo & kKeyInfoSecure) != 0u;
    const bool hasEncData = (keyInfo & kKeyInfoEncData) != 0u;
    const uint16_t ver    = keyInfo & kKeyInfoVerMask;

    // ---- M1: Pairwise + Ack + !Mic ----
    if (isPairwise && hasAck && !hasMic) {
        memcpy(s->anonce, eapol + 17u, 32u);
        if (s->useSha256) {
            opd2515_sae::deriveWpa3Ptk(s->pmk, s->bssid, s->staMac, s->anonce, s->snonce, s->ptk);
        } else {
            deriveWpa2Ptk(s->pmk, s->bssid, s->staMac, s->anonce, s->snonce, s->ptk);
        }
        s->hasPtk = true;

        // Build RSN IE (+ optional 3B RSNXE for H2E) into scratch[0..31]
        uint32_t ieLen = fillRsnIe(scratch, s->groupCipher, s->akmSuite, s->pmfEnabled,
                                   s->akmSuite == kRsnAkmSae, s->rsnCapOverride);
        if (s->h2eEnabled) {
            scratch[ieLen++] = 244u;
            scratch[ieLen++] = 1u;
            scratch[ieLen++] = 0x20u;
        }
        const uint32_t totalLen = 14u + 4u + 95u + ieLen;
        if (replyCap < totalLen) return act;
        memset(replyEthOut, 0, totalLen);
        memcpy(replyEthOut + 0u, s->bssid, 6u);
        memcpy(replyEthOut + 6u, s->staMac, 6u);
        wrBe16(replyEthOut + 12u, 0x888eu);

        uint8_t *eo = replyEthOut + 14u;
        eo[0] = eapol[0] ? eapol[0] : 1u; // EAPOL version
        eo[1] = 3u;                       // EAPOL-Key
        wrBe16(eo + 2u, static_cast<uint16_t>(95u + ieLen));
        eo[4] = descType;
        wrBe16(eo + 5u, static_cast<uint16_t>(ver | kKeyInfoPairwise | kKeyInfoMic));
        wrBe16(eo + 7u, 0u);              // Key length (0 in M2)
        memcpy(eo + 9u, eapol + 9u, 8u);  // Replay counter copied from M1
        memcpy(eo + 17u, s->snonce, 32u); // SNonce
        wrBe16(eo + 97u, static_cast<uint16_t>(ieLen));
        memcpy(eo + 99u, scratch, ieLen);

        uint8_t mic[16];
        computeEapolMic(s->akmSuite, s->ptk, eo, 4u + 95u + ieLen, mic);
        memcpy(eo + 81u, mic, 16u);

        act.sendReply = true;
        act.replyLen = totalLen;
        return act;
    }

    // ---- M3 (Pairwise + Ack + Mic) or Group Key M1 (!Pairwise + Ack + Mic + Secure) ----
    if (hasAck && hasMic && s->hasPtk) {
        const uint32_t eapolTotal = 4u + bodyLen;
        if (eapolTotal > 512u) return act;
        memcpy(scratch, eapol, eapolTotal);
        memset(scratch + 81u, 0, 16u); // zero MIC field before verifying
        uint8_t expectMic[16];
        computeEapolMic(s->akmSuite, s->ptk, scratch, eapolTotal, expectMic);
        uint8_t diff = 0u;
        for (unsigned k = 0; k < 16u; ++k) diff |= static_cast<uint8_t>(expectMic[k] ^ eapol[81u + k]);
        if (diff != 0u) {
            act.micFailed = true;
            return act;
        }

        // Unwrap encrypted Key Data if present (GTK KDE + optional IGTK KDE for PMF/WPA3)
        if (hasEncData && keyDataLen >= 24u && keyDataLen <= 496u) {
            if (aesKeyUnwrap(s->ptk + 16u, eapol + 99u, keyDataLen, scratch)) {
                const size_t plainLen = keyDataLen - 8u;
                uint8_t gtk[32];
                uint8_t klen = 16u;
                uint8_t idx = 1u;
                if (extractGtkFromKeyData(scratch, plainLen, gtk, &klen, &idx)) {
                    memcpy(s->gtk, gtk, 32u);
                    s->gtkLen = klen;
                    s->gtkKeyIdx = idx;
                    memcpy(s->gtkRsc, eapol + 65u, 8u);
                    s->hasGtk = true;
                    act.installGtk = true;
                }
                uint8_t igtk[16], iIdx = 4u, iIpn[8] = {};
                if (extractIgtkFromKeyData(scratch, plainLen, igtk, &iIdx, iIpn)) {
                    memcpy(s->igtk, igtk, 16u);
                    s->igtkKeyIdx = iIdx;
                    memcpy(s->igtkIpn, iIpn, 8u);
                    s->hasIgtk = true;
                    act.installIgtk = true;
                }
            }
        }

        // Build M4 (or Group M2): 14B Eth + 4B EAPOL + 95B Key = 113B
        const uint32_t totalLen = 14u + 4u + 95u;
        if (replyCap < totalLen) return act;
        memset(replyEthOut, 0, totalLen);
        memcpy(replyEthOut + 0u, s->bssid, 6u);
        memcpy(replyEthOut + 6u, s->staMac, 6u);
        wrBe16(replyEthOut + 12u, 0x888eu);

        uint8_t *eo = replyEthOut + 14u;
        eo[0] = eapol[0] ? eapol[0] : 1u;
        eo[1] = 3u;
        wrBe16(eo + 2u, 95u);
        eo[4] = descType;
        uint16_t respInfo = static_cast<uint16_t>(ver | kKeyInfoMic | (hasSecure ? kKeyInfoSecure : 0u));
        if (isPairwise) respInfo |= kKeyInfoPairwise;
        wrBe16(eo + 5u, respInfo);
        wrBe16(eo + 7u, 0u);
        memcpy(eo + 9u, eapol + 9u, 8u); // Replay counter
        wrBe16(eo + 97u, 0u);            // Key Data Length = 0

        uint8_t mic[16];
        computeEapolMic(s->akmSuite, s->ptk, eo, 4u + 95u, mic);
        memcpy(eo + 81u, mic, 16u);

        act.sendReply = true;
        act.replyLen = totalLen;
        if (isPairwise) {
            act.installPtk = true;
            act.completed = true;
            s->handshakeDone = true;
        }
        return act;
    }

    return act;
}

} // namespace opd2515_wpa2
