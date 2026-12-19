// Real-source Mac host C++ unit test for OPD2515 Iris4 (vpu40_1v) VideoProto
// Compiled with -fsanitize=address,undefined against production Opd2515VideoProto.h.
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

#include "../board/opd2515/package/Opd2515VideoProto.h"
#include "../board/opd2515/package/qcom_iris/kernel/VtWire.h"

using namespace opd2515_video;

static void testHardwareConstants() {
    assert(kVpuBase == 0x02000000ULL);
    assert(kVideoCcBase == 0x020f0000ULL);
    assert(kCarveoutPhys == 0x9c800000ULL);
    assert(kCarveoutSize == 0x00800000ULL);
    assert(kVpuPasId == 9u);
    assert(kVpuIntId == 206u);
    assert(kVpuNumPipes == 1u);
    assert(kVpuSmmuActlr == 0x103u);
    assert(kAlorProtectRegions[0].cpId == 1u && kAlorProtectRegions[0].start == 0x01000000u && kAlorProtectRegions[0].size == 0x24800000u);
    assert(kAlorProtectRegions[1].cpId == 5u && kAlorProtectRegions[1].start == 0x25800000u && kAlorProtectRegions[1].size == 0xda400000u);
    assert(kAlorPresetRegs[0].offset == 0xb0088u && kAlorPresetRegs[0].value == 0u);
    assert(kAlorPresetRegs[7].offset == 0xa013cu && kAlorPresetRegs[7].value == 0x99u);
}

static void testUcRegionAndQueueWrap() {
    std::vector<uint8_t> uc(kHfiUcRegionBytes, 0x5au);
    initUcRegion(uc.data(), kVpuIovaBase);

    auto *qt = reinterpret_cast<HfiQueueTable *>(uc.data());
    assert(qt->tbl.size == 456u);
    assert(qt->tbl.qhdr0_offset == 0x120u);
    assert(qt->tbl.qhdr_size == 56u);
    assert(qt->tbl.num_q == 3u && qt->tbl.num_active_q == 3u);
    assert(qt->q[0].start_addr == kVpuIovaBase + kHfiQ0Offset);
    assert(qt->q[1].start_addr == kVpuIovaBase + kHfiQ1Offset);
    assert(qt->q[2].start_addr == kVpuIovaBase + kHfiQ2Offset);
    assert(qt->q[0].q_size == kHfiQueueDwords);
    assert(qt->q[0].rx_req == 1u && qt->q[1].rx_req == 1u && qt->q[2].rx_req == 0u);

    uint32_t sfr0 = 0, mmap0 = 0;
    memcpy(&sfr0, uc.data() + kHfiSfrOffset, 4);
    memcpy(&mmap0, uc.data() + kHfiMmapOffset, 4);
    assert(sfr0 == 4096u);
    assert(mmap0 == 1u);

    // Build SYS_INIT & IMAGE_VERSION and verify round-trip through ring including wrap-around
    uint8_t pkt[512];
    uint32_t initLen = buildSysInitPacket(pkt, sizeof(pkt), 1u, 10u);
    assert(initLen == 32u + 8u * 36u);
    assert(hfiQueueWrite(&qt->q[0], uc.data() + kHfiQ0Offset, pkt, initLen));
    assert(qt->q[0].write_idx == initLen / 4u);

    uint8_t rx[512];
    int got = hfiQueueRead(&qt->q[0], uc.data() + kHfiQ0Offset, rx, sizeof(rx));
    assert(got == static_cast<int>(initLen));
    assert(memcmp(pkt, rx, initLen) == 0);
    assert(qt->q[0].read_idx == qt->q[0].write_idx);
    assert(hfiQueueRead(&qt->q[0], uc.data() + kHfiQ0Offset, rx, sizeof(rx)) == 0);

    // Force wrap-around near end of queue
    qt->q[1].read_idx = kHfiQueueDwords - 10u;
    qt->q[1].write_idx = kHfiQueueDwords - 10u;
    uint32_t verLen = buildImageVersionPacket(pkt, sizeof(pkt), 2u, 20u);
    assert(verLen == 64u);
    assert(hfiQueueWrite(&qt->q[1], uc.data() + kHfiQ1Offset, pkt, verLen));
    assert(qt->q[1].write_idx == 6u); // wrapped: (N-10 + 16) % N = 6
    int gotWrap = hfiQueueRead(&qt->q[1], uc.data() + kHfiQ1Offset, rx, sizeof(rx));
    assert(gotWrap == static_cast<int>(verLen));
    assert(memcmp(pkt, rx, verLen) == 0);
    assert(qt->q[1].read_idx == 6u);
}

static void testParseSysResponse() {
    // Construct a mock firmware response with HFI_CMD_INIT + HFI_PROP_IMAGE_VERSION string
    uint8_t resp[256] = {};
    auto *hdr = reinterpret_cast<HfiHeader *>(resp);
    hdr->size = sizeof(HfiHeader);
    hdr->num_packets = 0;

    appendHfiPktU32(resp, sizeof(resp), kHfiCmdInit, kHfiFlagIsResponse, kHfiPayloadU32, 1u, 0u, true);

    const char *verStr = "vfw-4.0:rel0050-PROD_IRIS4_1P";
    const uint32_t slen = static_cast<uint32_t>(strlen(verStr) + 1u);
    const uint32_t aligned = (slen + 3u) & ~3u;
    HfiPacket vp = {};
    vp.size = static_cast<uint32_t>(sizeof(HfiPacket)) + aligned;
    vp.type = kHfiPropImageVersion;
    vp.flags = kHfiFlagIsResponse;
    vp.payload_info = kHfiPayloadString;
    memcpy(resp + hdr->size, &vp, sizeof(vp));
    memcpy(resp + hdr->size + sizeof(vp), verStr, slen);
    hdr->size += vp.size;
    hdr->num_packets += 1u;

    SysRespSummary sum = {};
    parseSysResponse(resp, hdr->size, sum);
    assert(sum.gotInitResp);
    assert(sum.gotImgVer);
    assert(sum.sysErrType == 0u);
    assert(sum.totalPackets == 2u);
    assert(strstr(sum.imgVersion, "vfw-4.0:rel0050-PROD_IRIS4_1P") != nullptr);
}

static void testVtWireBplistAndEncoderProps() {
    using namespace vtwire;
    // Independent authoritative Apple bplist00 vectors (NSPropertyListBinaryFormat_v1_0 / plistlib.FMT_BINARY).
    static const uint8_t kBpBitrate8M[] = {
        0x62, 0x70, 0x6c, 0x69, 0x73, 0x74, 0x30, 0x30, 0x12, 0x00, 0x7a, 0x12, 0x00, 0x08, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0d
    };
    static const uint8_t kBpFps2997[] = {
        0x62, 0x70, 0x6c, 0x69, 0x73, 0x74, 0x30, 0x30, 0x23, 0x40, 0x3d, 0xf8, 0x51, 0xeb, 0x85, 0x1e,
        0xb8, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x11
    };
    static const uint8_t kBpDataRateLimits[] = {
        0x62, 0x70, 0x6c, 0x69, 0x73, 0x74, 0x30, 0x30, 0xa2, 0x01, 0x02, 0x12, 0x00, 0x13, 0x12, 0xd0,
        0x23, 0x3f, 0xf0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x08, 0x0b, 0x10, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x19
    };
    static const uint8_t kBpDataRateHalfSec[] = {
        0x62, 0x70, 0x6c, 0x69, 0x73, 0x74, 0x30, 0x30, 0xa2, 0x01, 0x02, 0x12, 0x00, 0x07, 0xa1, 0x20,
        0x23, 0x3f, 0xe0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x08, 0x0b, 0x10, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x19
    };
    static const uint8_t kBpEmulDict[] = {
        0x62, 0x70, 0x6c, 0x69, 0x73, 0x74, 0x30, 0x30, 0xd6, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
        0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x5f, 0x10, 0x14, 0x41, 0x6c, 0x6c, 0x6f, 0x77, 0x46, 0x72, 0x61,
        0x6d, 0x65, 0x52, 0x65, 0x6f, 0x72, 0x64, 0x65, 0x72, 0x69, 0x6e, 0x67, 0x5e, 0x41, 0x76, 0x65,
        0x72, 0x61, 0x67, 0x65, 0x42, 0x69, 0x74, 0x52, 0x61, 0x74, 0x65, 0x5f, 0x10, 0x11, 0x45, 0x78,
        0x70, 0x65, 0x63, 0x74, 0x65, 0x64, 0x46, 0x72, 0x61, 0x6d, 0x65, 0x52, 0x61, 0x74, 0x65, 0x5f,
        0x10, 0x13, 0x4d, 0x61, 0x78, 0x4b, 0x65, 0x79, 0x46, 0x72, 0x61, 0x6d, 0x65, 0x49, 0x6e, 0x74,
        0x65, 0x72, 0x76, 0x61, 0x6c, 0x5f, 0x10, 0x1b, 0x4d, 0x61, 0x78, 0x4b, 0x65, 0x79, 0x46, 0x72,
        0x61, 0x6d, 0x65, 0x49, 0x6e, 0x74, 0x65, 0x72, 0x76, 0x61, 0x6c, 0x44, 0x75, 0x72, 0x61, 0x74,
        0x69, 0x6f, 0x6e, 0x58, 0x52, 0x65, 0x61, 0x6c, 0x54, 0x69, 0x6d, 0x65, 0x08, 0x12, 0x00, 0x5b,
        0x8d, 0x80, 0x23, 0x40, 0x4e, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x78, 0x23, 0x40, 0x04,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x09, 0x08, 0x15, 0x2c, 0x3b, 0x4f, 0x65, 0x83, 0x8c, 0x8d,
        0x92, 0x9b, 0x9d, 0xa6, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x0d, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0xa7
    };
    static const uint8_t kBpForceKeyFrameDict[] = {
        0x62, 0x70, 0x6c, 0x69, 0x73, 0x74, 0x30, 0x30, 0xd1, 0x01, 0x02, 0x5f, 0x10, 0x14, 0x45, 0x6e,
        0x63, 0x6f, 0x64, 0x65, 0x72, 0x46, 0x6f, 0x72, 0x63, 0x65, 0x4b, 0x65, 0x79, 0x66, 0x72, 0x61,
        0x6d, 0x65, 0x09, 0x08, 0x0b, 0x22, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x23
    };
    static const uint8_t kBpForceKeyFrameFalse[] = {
        0x62, 0x70, 0x6c, 0x69, 0x73, 0x74, 0x30, 0x30, 0xd1, 0x01, 0x02, 0x5f, 0x10, 0x14, 0x45, 0x6e,
        0x63, 0x6f, 0x64, 0x65, 0x72, 0x46, 0x6f, 0x72, 0x63, 0x65, 0x4b, 0x65, 0x79, 0x66, 0x72, 0x61,
        0x6d, 0x65, 0x08, 0x08, 0x0b, 0x22, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x23
    };

    // 1. Integer & IEEE-754 float64/float32 decoding without FP instructions
    {
        BplistView bp;
        assert(bp.init(kBpBitrate8M, sizeof(kBpBitrate8M)));
        int64_t v = 0;
        assert(bp.readInt64(bp.top, v) && v == 8000000);
    }
    {
        BplistView bp;
        assert(bp.init(kBpFps2997, sizeof(kBpFps2997)));
        int64_t v = 0, ms = 0;
        assert(bp.readInt64(bp.top, v) && v == 30);
        assert(bp.readScaledNumber(bp.top, 1000, ms) && ms == 29970);
    }
    {
        // IEEE-754 float32 1.5f (0x3fc00000) and NaN/Inf rejection
        int64_t ms = 0;
        assert(BplistView::ieee32ToScaledInt(0x3fc00000u, 1000, ms) && ms == 1500);
        assert(!BplistView::ieee32ToScaledInt(0x7fc00000u, 1000, ms));
        assert(!BplistView::ieee32ToScaledInt(0x7f800000u, 1000, ms));
        assert(!BplistView::ieee64ToScaledInt(0x7ff8000000000000ull, 1, ms));
        assert(!BplistView::ieee64ToScaledInt(0x7ff0000000000000ull, 1, ms));
        assert(BplistView::ieee64ToScaledInt(0x0000000000000000ull, 1000, ms) && ms == 0);
    }

    // 2. DataRateLimits [bytes, seconds] -> bits/s
    {
        BplistView bp;
        assert(bp.init(kBpDataRateLimits, sizeof(kBpDataRateLimits)));
        int64_t bytes = 0, ms = 0;
        assert(bp.readRateLimitPair(bp.top, bytes, ms) && bytes == 1250000 && ms == 1000);
        assert((bytes * 8000) / ms == 10000000);
    }
    {
        BplistView bp;
        assert(bp.init(kBpDataRateHalfSec, sizeof(kBpDataRateHalfSec)));
        int64_t bytes = 0, ms = 0;
        assert(bp.readRateLimitPair(bp.top, bytes, ms) && bytes == 500000 && ms == 500);
        assert((bytes * 8000) / ms == 8000000);
    }

    // 3. emul dictionary (VTSessionSetProperties)
    {
        BplistView bp;
        assert(bp.init(kBpEmulDict, sizeof(kBpEmulDict)));
        int matched = 0;
        assert(bp.forEachDict(bp.top, [&](const char *k, uint64_t vi) {
            if (!strcmp(k, "AverageBitRate")) { int64_t v = 0; assert(bp.readInt64(vi, v) && v == 6000000); matched++; }
            else if (!strcmp(k, "ExpectedFrameRate")) { int64_t v = 0; assert(bp.readInt64(vi, v) && v == 60); matched++; }
            else if (!strcmp(k, "MaxKeyFrameInterval")) { int64_t v = 0; assert(bp.readInt64(vi, v) && v == 120); matched++; }
            else if (!strcmp(k, "MaxKeyFrameIntervalDuration")) { int64_t v = 0; assert(bp.readScaledNumber(vi, 1000, v) && v == 2500); matched++; }
            else if (!strcmp(k, "AllowFrameReordering")) { bool b = true; assert(bp.readBool(vi, b) && !b); matched++; }
            else if (!strcmp(k, "RealTime")) { bool b = false; assert(bp.readBool(vi, b) && b); matched++; }
        }));
        assert(matched == 6);
    }

    // 4. efrm ,fpr EncoderForceKeyframe (true & false)
    {
        BplistView bp;
        assert(bp.init(kBpForceKeyFrameDict, sizeof(kBpForceKeyFrameDict)));
        bool forced = false;
        assert(bp.forEachDict(bp.top, [&](const char *k, uint64_t vi) {
            if (!strcmp(k, "EncoderForceKeyframe")) { bool b = false; if (bp.readBool(vi, b) && b) forced = true; }
        }));
        assert(forced);
    }
    {
        BplistView bp;
        assert(bp.init(kBpForceKeyFrameFalse, sizeof(kBpForceKeyFrameFalse)));
        bool forced = false;
        assert(bp.forEachDict(bp.top, [&](const char *k, uint64_t vi) {
            if (!strcmp(k, "EncoderForceKeyframe")) { bool b = false; if (bp.readBool(vi, b) && b) forced = true; }
        }));
        assert(!forced);
    }

    // 5. Boundary & malformed/0xFF corruption inputs must fail cleanly without OOB reads
    {
        BplistView bp;
        assert(!bp.init(nullptr, 0));
        assert(!bp.init(kBpBitrate8M, 39));
        uint8_t allFF[64];
        memset(allFF, 0xff, sizeof(allFF));
        assert(!bp.init(allFF, sizeof(allFF)));
        memcpy(allFF, "bplist00", 8);
        assert(!bp.init(allFF, sizeof(allFF)));
        // Truncate valid dict by 1 byte -> trailer offset table becomes invalid
        assert(!bp.init(kBpEmulDict, sizeof(kBpEmulDict) - 1));
    }
}

int main() {
    testHardwareConstants();
    testUcRegionAndQueueWrap();
    testParseSysResponse();
    testVtWireBplistAndEncoderProps();
    std::printf("PASS: video_host_test (Iris4 alor regs + HFI Gen2 queues/wrap + SysInit/ImgVer + VtWire bplist00 ASan+UBSan 100%% OK)\n");
    return 0;
}
