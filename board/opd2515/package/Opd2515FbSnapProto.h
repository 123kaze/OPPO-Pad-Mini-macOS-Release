// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C++17 (zero XNU dependency) framebuffer snapshot & visual hash wire protocol
// shared identically between kernel (LegacyDisplayProbe.cpp) and Mac host unit tests
// (tests/fbsnap_host_test.cpp -> Gate C).
//
// Wire format for `fb snap`:
//   [fb-snap] BEGIN ver=1 fmt=rgb565_rle16 w=<outW> h=<outH> scale=<scale> roi=<x>,<y>,<w>,<h> flip=<flips>
//   [fb-snap] D <seq> <base64>
//   [fb-snap] END seqs=<seqs> bytes=<rleBytes> crc32=<8hex> ms=<elapsed>
//
// RLE16 stream format (little-endian RGB565 pixels):
//   ctrl 0x80..0xFF: repeat run of count = (ctrl & 0x7F) + 2 pixels (2..129), followed by 2B RGB565
//   ctrl 0x00..0x7F: literal run of count = ctrl + 1 pixels (1..128), followed by 2*count bytes
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace opd2515_fbsnap {

constexpr uint32_t kProtoVersion = 1u;
constexpr uint32_t kMaxScale     = 8u;
constexpr uint32_t kMaxRowPixels = 1680u;
constexpr uint32_t kChunkRawMax  = 180u; // 180 raw bytes -> 240 base64 chars (fits atomic 320B line)

struct SnapGeom {
    uint32_t fbW;
    uint32_t fbH;
    uint32_t x;
    uint32_t y;
    uint32_t w;
    uint32_t h;
    uint32_t scale;
    uint32_t outW;
    uint32_t outH;
};

struct HashResult {
    uint64_t hash;
    uint32_t luma;
    uint32_t samples;
    uint32_t step;
};

// Convert little-endian BGRA8888 pixel (byte0=B, byte1=G, byte2=R, byte3=A) to RGB565.
static inline uint16_t bgra8888ToRgb565(uint32_t bgra) {
    const uint32_t b = bgra & 0xffu;
    const uint32_t g = (bgra >> 8) & 0xffu;
    const uint32_t r = (bgra >> 16) & 0xffu;
    return static_cast<uint16_t>(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

static inline uint32_t rgb565ToBgra8888(uint16_t px) {
    const uint32_t r5 = (px >> 11) & 0x1fu;
    const uint32_t g6 = (px >> 5) & 0x3fu;
    const uint32_t b5 = px & 0x1fu;
    const uint32_t r = (r5 << 3) | (r5 >> 2);
    const uint32_t g = (g6 << 2) | (g6 >> 4);
    const uint32_t b = (b5 << 3) | (b5 >> 2);
    return 0xff000000u | (r << 16) | (g << 8) | b;
}

static inline bool computeGeom(uint32_t fbW, uint32_t fbH, uint32_t scale,
                               uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                               SnapGeom &g) {
    if (fbW == 0u || fbH == 0u || fbW > 16384u || fbH > 16384u) return false;
    if (scale == 0u) scale = 4u;
    if (scale > kMaxScale) scale = kMaxScale;
    if (w == 0u || h == 0u) {
        x = 0u;
        y = 0u;
        w = fbW;
        h = fbH;
    }
    if (x >= fbW || y >= fbH) return false;
    if (w > fbW - x) w = fbW - x;
    if (h > fbH - y) h = fbH - y;
    if (w == 0u || h == 0u) return false;

    const uint32_t outW = (w + scale - 1u) / scale;
    const uint32_t outH = (h + scale - 1u) / scale;
    if (outW == 0u || outH == 0u || outW > kMaxRowPixels) return false;

    g.fbW = fbW;
    g.fbH = fbH;
    g.x = x;
    g.y = y;
    g.w = w;
    g.h = h;
    g.scale = scale;
    g.outW = outW;
    g.outH = outH;
    return true;
}

// Fast < 2 ms 64-bit FNV-1a visual fingerprint + mean luma (0..255) over ROI.
static inline HashResult computeRoiHash(const uint8_t *fbBase, uint32_t strideBytes,
                                        uint32_t fbW, uint32_t fbH,
                                        uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                        uint32_t step = 0u) {
    HashResult res = { 0xcbf29ce484222325ULL, 0u, 0u, 1u };
    if (!fbBase || fbW == 0u || fbH == 0u || strideBytes < fbW * 4u) return res;
    if (w == 0u || h == 0u) {
        x = 0u; y = 0u; w = fbW; h = fbH;
    }
    if (x >= fbW || y >= fbH) return res;
    if (w > fbW - x) w = fbW - x;
    if (h > fbH - y) h = fbH - y;
    if (w == 0u || h == 0u) return res;

    if (step == 0u) {
        const uint64_t area = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
        if (area > 500000ULL) step = 8u;
        else if (area > 65536ULL) step = 4u;
        else if (area > 4096ULL) step = 2u;
        else step = 1u;
    }
    res.step = step;

    uint64_t hash = 0xcbf29ce484222325ULL;
    uint64_t lumaSum = 0ULL;
    uint32_t samples = 0u;
    for (uint32_t py = y; py < y + h; py += step) {
        const uint8_t *row = fbBase + static_cast<size_t>(py) * strideBytes;
        for (uint32_t px = x; px < x + w; px += step) {
            const uint8_t *p = row + static_cast<size_t>(px) * 4u;
            const uint32_t b = p[0];
            const uint32_t g = p[1];
            const uint32_t r = p[2];
            hash = (hash ^ b) * 0x100000001b3ULL;
            hash = (hash ^ g) * 0x100000001b3ULL;
            hash = (hash ^ r) * 0x100000001b3ULL;
            lumaSum += ((r * 77u + g * 150u + b * 29u) >> 8);
            samples++;
        }
    }
    res.hash = hash;
    res.samples = samples;
    res.luma = samples ? static_cast<uint32_t>(lumaSum / samples) : 0u;
    return res;
}

// Sample a downscaled row of BGRA8888 pixels into RGB565 (nearest-neighbor at center of scale block).
static inline void sampleRowToRgb565(const uint8_t *fbBase, uint32_t strideBytes,
                                     const SnapGeom &g, uint32_t outY, uint16_t *dstRow) {
    uint32_t srcY = g.y + outY * g.scale + (g.scale >> 1);
    if (srcY >= g.y + g.h) srcY = g.y + g.h - 1u;
    const uint8_t *row = fbBase + static_cast<size_t>(srcY) * strideBytes;
    const uint32_t maxSrcX = g.x + g.w - 1u;
    for (uint32_t ox = 0u; ox < g.outW; ++ox) {
        uint32_t srcX = g.x + ox * g.scale + (g.scale >> 1);
        if (srcX > maxSrcX) srcX = maxSrcX;
        uint32_t bgra = 0u;
        memcpy(&bgra, row + static_cast<size_t>(srcX) * 4u, 4u);
        dstRow[ox] = bgra8888ToRgb565(bgra);
    }
}

// IEEE 802.3 CRC32 (matches Python zlib.crc32). Init with 0xffffffffu, finish with crc32Final().
static inline uint32_t crc32Update(uint32_t crc, const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        crc ^= static_cast<uint32_t>(data[i]);
        for (unsigned b = 0; b < 8u; ++b) {
            const uint32_t mask = static_cast<uint32_t>(-static_cast<int32_t>(crc & 1u));
            crc = (crc >> 1) ^ (0xedb88320u & mask);
        }
    }
    return crc;
}

static inline uint32_t crc32Final(uint32_t crc) {
    return crc ^ 0xffffffffu;
}

// PackBits-16 encoder for `count` RGB565 pixels. Returns encoded byte count, or 0 on overflow.
static inline size_t encodeRle16Row(const uint16_t *pixels, uint32_t count,
                                    uint8_t *out, size_t outCap) {
    if (!pixels || !out || count == 0u) return 0u;
    size_t pos = 0u;
    uint32_t i = 0u;
    while (i < count) {
        // Check for repeat run of >= 2 identical pixels
        uint32_t run = 1u;
        while (i + run < count && run < 129u && pixels[i + run] == pixels[i]) {
            run++;
        }
        if (run >= 2u) {
            if (pos + 3u > outCap) return 0u;
            out[pos++] = static_cast<uint8_t>(0x80u | (run - 2u));
            out[pos++] = static_cast<uint8_t>(pixels[i] & 0xffu);
            out[pos++] = static_cast<uint8_t>(pixels[i] >> 8);
            i += run;
            continue;
        }
        // Literal run until next repeat run of >= 2 or max 128 pixels
        uint32_t litStart = i;
        uint32_t lit = 0u;
        while (i < count && lit < 128u) {
            if (i + 1u < count && pixels[i] == pixels[i + 1u]) break;
            lit++;
            i++;
        }
        if (lit == 0u) {
            // Defensive: single pixel fallback
            lit = 1u;
            i++;
        }
        if (pos + 1u + static_cast<size_t>(lit) * 2u > outCap) return 0u;
        out[pos++] = static_cast<uint8_t>(lit - 1u);
        for (uint32_t k = 0u; k < lit; ++k) {
            uint16_t px = pixels[litStart + k];
            out[pos++] = static_cast<uint8_t>(px & 0xffu);
            out[pos++] = static_cast<uint8_t>(px >> 8);
        }
    }
    return pos;
}

// PackBits-16 decoder. Returns true iff exactly `expectedPixels` decoded and entire input consumed.
static inline bool decodeRle16(const uint8_t *in, size_t inLen,
                               uint16_t *outPixels, uint32_t expectedPixels) {
    if (!in || !outPixels) return false;
    size_t pos = 0u;
    uint32_t out = 0u;
    while (pos < inLen) {
        const uint8_t ctrl = in[pos++];
        if (ctrl & 0x80u) {
            const uint32_t count = static_cast<uint32_t>(ctrl & 0x7fu) + 2u;
            if (pos + 2u > inLen || out + count > expectedPixels) return false;
            const uint16_t px = static_cast<uint16_t>(in[pos] | (static_cast<uint16_t>(in[pos + 1u]) << 8));
            pos += 2u;
            for (uint32_t k = 0u; k < count; ++k) outPixels[out++] = px;
        } else {
            const uint32_t count = static_cast<uint32_t>(ctrl) + 1u;
            if (pos + static_cast<size_t>(count) * 2u > inLen || out + count > expectedPixels) return false;
            for (uint32_t k = 0u; k < count; ++k) {
                outPixels[out++] = static_cast<uint16_t>(in[pos] | (static_cast<uint16_t>(in[pos + 1u]) << 8));
                pos += 2u;
            }
        }
    }
    return out == expectedPixels;
}

static inline size_t base64Encode(const uint8_t *in, size_t inLen, char *out, size_t outCap) {
    static const char kTab[65] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const size_t need = ((inLen + 2u) / 3u) * 4u;
    if (!out || outCap < need + 1u) return 0u;
    size_t oi = 0u;
    for (size_t i = 0u; i < inLen; i += 3u) {
        const uint32_t b0 = in[i];
        const uint32_t b1 = (i + 1u < inLen) ? in[i + 1u] : 0u;
        const uint32_t b2 = (i + 2u < inLen) ? in[i + 2u] : 0u;
        const uint32_t v = (b0 << 16) | (b1 << 8) | b2;
        out[oi++] = kTab[(v >> 18) & 0x3fu];
        out[oi++] = kTab[(v >> 12) & 0x3fu];
        out[oi++] = (i + 1u < inLen) ? kTab[(v >> 6) & 0x3fu] : '=';
        out[oi++] = (i + 2u < inLen) ? kTab[v & 0x3fu] : '=';
    }
    out[oi] = '\0';
    return oi;
}

static inline int base64Val(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static inline int base64Decode(const char *in, size_t inLen, uint8_t *out, size_t outCap) {
    if (!in || !out || (inLen & 3u) != 0u) return -1;
    size_t oi = 0u;
    for (size_t i = 0u; i < inLen; i += 4u) {
        const int v0 = base64Val(in[i]);
        const int v1 = base64Val(in[i + 1u]);
        const bool pad2 = (in[i + 2u] == '=');
        const bool pad3 = (in[i + 3u] == '=');
        const int v2 = pad2 ? 0 : base64Val(in[i + 2u]);
        const int v3 = pad3 ? 0 : base64Val(in[i + 3u]);
        if (v0 < 0 || v1 < 0 || v2 < 0 || v3 < 0 || (pad2 && !pad3)) return -1;
        if (oi >= outCap) return -1;
        out[oi++] = static_cast<uint8_t>((v0 << 2) | (v1 >> 4));
        if (!pad2) {
            if (oi >= outCap) return -1;
            out[oi++] = static_cast<uint8_t>(((v1 & 0x0f) << 4) | (v2 >> 2));
        }
        if (!pad3) {
            if (oi >= outCap) return -1;
            out[oi++] = static_cast<uint8_t>(((v2 & 0x03) << 6) | v3);
        }
    }
    return static_cast<int>(oi);
}

}  // namespace opd2515_fbsnap
