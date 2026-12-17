// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real-source Mac host unit test suite for Opd2515FbSnapProto.h (Gate C).
// Compiles the EXACT production header shared with LegacyDisplayProbe.cpp under ASan + UBSan.
#include "Opd2515FbSnapProto.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace opd2515_fbsnap;

static void testCrc32AndBase64() {
    const uint8_t vec[] = "123456789";
    uint32_t c = crc32Final(crc32Update(0xffffffffu, vec, 9u));
    assert(c == 0xcbf43926u);

    // Streaming split must match single-shot
    uint32_t s = 0xffffffffu;
    s = crc32Update(s, vec, 4u);
    s = crc32Update(s, vec + 4u, 5u);
    assert(crc32Final(s) == 0xcbf43926u);

    // Base64 round-trip across lengths 0..200 (covers 0, 1, 2 pad bytes and kChunkRawMax=180)
    for (size_t len = 0u; len <= 200u; ++len) {
        std::vector<uint8_t> raw(len);
        for (size_t i = 0u; i < len; ++i) raw[i] = static_cast<uint8_t>((i * 73u + 19u) & 0xffu);
        char b64[320] = {};
        size_t blen = base64Encode(raw.data(), len, b64, sizeof(b64));
        assert(blen == ((len + 2u) / 3u) * 4u);
        uint8_t dec[256] = {};
        int dlen = base64Decode(b64, blen, dec, sizeof(dec));
        assert(dlen == static_cast<int>(len));
        if (len > 0u) assert(memcmp(dec, raw.data(), len) == 0);
    }
}

static void testGeomAndColor() {
    assert(bgra8888ToRgb565(0xff000000u) == 0x0000u);
    assert(bgra8888ToRgb565(0xffffffffu) == 0xffffu);
    assert(bgra8888ToRgb565(0xffff0000u) == 0xf800u); // pure R
    assert(bgra8888ToRgb565(0xff00ff00u) == 0x07e0u); // pure G
    assert(bgra8888ToRgb565(0xff0000ffu) == 0x001fu); // pure B
    assert(rgb565ToBgra8888(0xf800u) == 0xffff0000u);

    SnapGeom g = {};
    // Full screen default scale=4
    assert(computeGeom(1680u, 2520u, 0u, 0u, 0u, 0u, 0u, g));
    assert(g.scale == 4u && g.outW == 420u && g.outH == 630u);

    // Non-aligned ROI clamping past right/bottom edges
    assert(computeGeom(1680u, 2520u, 3u, 951u, 13u, 900u, 901u, g));
    assert(g.x == 951u && g.y == 13u && g.w == 729u && g.h == 901u);
    assert(g.outW == 243u && g.outH == 301u);

    // Exact 1:1 Control Center ROI
    assert(computeGeom(1680u, 2520u, 1u, 950u, 0u, 730u, 900u, g));
    assert(g.outW == 730u && g.outH == 900u);

    // Out-of-bounds x/y rejected
    assert(!computeGeom(1680u, 2520u, 1u, 1680u, 0u, 10u, 10u, g));
    assert(!computeGeom(0u, 0u, 1u, 0u, 0u, 0u, 0u, g));
}

static void testRle16BoundaryCases() {
    auto roundTrip = [](const std::vector<uint16_t> &px) -> size_t {
        std::vector<uint8_t> rle(px.size() * 2u + 64u);
        size_t rn = encodeRle16Row(px.data(), static_cast<uint32_t>(px.size()), rle.data(), rle.size());
        assert(rn > 0u);
        std::vector<uint16_t> out(px.size(), 0xaaaa);
        assert(decodeRle16(rle.data(), rn, out.data(), static_cast<uint32_t>(px.size())));
        assert(out == px);
        return rn;
    };

    // 1. Single pixel
    roundTrip({0x1234u});
    // 2. Solid full 1680px row (compresses dramatically: ceil(1680/129) * 3 = 14 * 3 = 42 bytes)
    {
        std::vector<uint16_t> solid(1680u, 0x39e7u);
        size_t rn = roundTrip(solid);
        assert(rn <= 45u);
    }
    // 3. Worst-case pseudo-random noise (1680px, no repeats, crosses 128-pixel literal boundaries)
    {
        std::vector<uint16_t> noise(1680u);
        uint32_t rng = 0x12345678u;
        for (size_t i = 0u; i < noise.size(); ++i) {
            rng = rng * 1664525u + 1013904223u;
            noise[i] = static_cast<uint16_t>((rng >> 16) ^ i);
        }
        size_t rn = roundTrip(noise);
        assert(rn <= 1680u * 2u + 20u);
    }
    // 4. Exact boundary lengths 127, 128, 129, 130, 258
    for (uint32_t n : {2u, 3u, 127u, 128u, 129u, 130u, 257u, 258u}) {
        std::vector<uint16_t> rep(n, 0x5555u);
        roundTrip(rep);
        std::vector<uint16_t> lit(n);
        for (uint32_t i = 0u; i < n; ++i) lit[i] = static_cast<uint16_t>(i * 3u + 1u);
        roundTrip(lit);
    }
    // 5. Alternating literal + repeat transitions
    {
        std::vector<uint16_t> mix = {1, 2, 3, 4, 4, 5, 6, 7, 7, 7, 8, 9, 9, 10};
        roundTrip(mix);
    }
    // 6. Truncated stream rejected
    {
        uint8_t bad[2] = { 0x80u, 0x11u };
        uint16_t out[4] = {};
        assert(!decodeRle16(bad, sizeof(bad), out, 2u));
    }
}

static void testHashAndSamplePipeline() {
    const uint32_t fbW = 128u, fbH = 96u, stride = fbW * 4u;
    std::vector<uint8_t> fb(stride * fbH, 0u);
    // Fill gradient + bright box
    for (uint32_t y = 0u; y < fbH; ++y) {
        for (uint32_t x = 0u; x < fbW; ++x) {
            uint8_t *p = fb.data() + y * stride + x * 4u;
            p[0] = static_cast<uint8_t>(x * 2u);
            p[1] = static_cast<uint8_t>(y * 2u);
            p[2] = static_cast<uint8_t>((x + y) & 0xffu);
            p[3] = 0xffu;
        }
    }
    HashResult h1 = computeRoiHash(fb.data(), stride, fbW, fbH, 16u, 16u, 32u, 32u);
    HashResult h2 = computeRoiHash(fb.data(), stride, fbW, fbH, 16u, 16u, 32u, 32u);
    assert(h1.hash == h2.hash && h1.luma == h2.luma && h1.samples == 1024u && h1.step == 1u);

    // Flip 1 pixel inside ROI -> hash must change
    fb[20u * stride + 20u * 4u + 2u] ^= 0xffu;
    HashResult h3 = computeRoiHash(fb.data(), stride, fbW, fbH, 16u, 16u, 32u, 32u);
    assert(h3.hash != h1.hash);

    // Full downscale + RLE16 + CRC32 round-trip
    SnapGeom g = {};
    assert(computeGeom(fbW, fbH, 2u, 3u, 5u, 61u, 45u, g));
    assert(g.outW == 31u && g.outH == 23u);
    std::vector<uint16_t> expected;
    std::vector<uint8_t> stream;
    uint32_t crc = 0xffffffffu;
    for (uint32_t oy = 0u; oy < g.outH; ++oy) {
        uint16_t row[64] = {};
        uint8_t rle[256] = {};
        sampleRowToRgb565(fb.data(), stride, g, oy, row);
        expected.insert(expected.end(), row, row + g.outW);
        size_t rn = encodeRle16Row(row, g.outW, rle, sizeof(rle));
        assert(rn > 0u);
        crc = crc32Update(crc, rle, rn);
        stream.insert(stream.end(), rle, rle + rn);
    }
    std::vector<uint16_t> decoded(g.outW * g.outH);
    assert(decodeRle16(stream.data(), stream.size(), decoded.data(), g.outW * g.outH));
    assert(decoded == expected);
    assert(crc32Final(crc) == crc32Final(crc32Update(0xffffffffu, stream.data(), stream.size())));
}

int main() {
    testCrc32AndBase64();
    testGeomAndColor();
    testRle16BoundaryCases();
    testHashAndSamplePipeline();
    std::printf("PASS: fbsnap_host_test (CRC32/Base64/Geom/RLE16/ROI-Hash/Downscale ASan+UBSan 100%% OK)\n");
    return 0;
}
