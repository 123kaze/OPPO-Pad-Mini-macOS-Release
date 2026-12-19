// SPDX-License-Identifier: BSD-2-Clause-Patent
// Zero-kernel-dependency BOE XN254 OLED / DPU 13.0 / DSI0 v2.10 protocol & display capability codec.
// Shared by:
//   - board/opd2515/package/Opd2515DpuProbe.cpp
//   - work/UniXNU/drivers/GopFramebuffer/NativeLegacyDisplay.cpp (patched via build-opd2515-drivers.py)
//   - tests/display_host_test.cpp (Gate C Mac host ASan+UBSan real-source tests)
//
// Ground truth sources:
//   - capture/live.dts:36824-37019 (BOE XN254 dsi_panel_boe_xn254_144/120/90/60hz timing & v2 DCS sequences)
//   - capture/groundtruth/ko/display/msm_drm.ko (dsi_ctrl_hw_cmn_ulps_request/exit/get_lanes_in_ulps)
//   - capture/groundtruth/display_color/qdcm_calib_data_boe_xn254_25928.xml (native DCI-P3 D65 primaries)

#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>

namespace opd2515_disp {

// Pace queued lock-screen frames only. Do not synthesize completions, bypass
// GPU fences or delay the initial blank frame. Timestamps are monotonic us.
constexpr uint32_t kScreenOffFrameGapUs = 500000;
// Re-check wake at least every 100 ms while the queue is held. With no
// pending surface there is no timer and no periodic wakeup.
constexpr uint32_t screenOffTimerUs(uint32_t delayUs) {
    return delayUs > 100000 ? 100000 : delayUs;
}
constexpr uint32_t screenOffDelayUs(bool off, uint64_t retiredUs, uint64_t nowUs) {
    return !off || !retiredUs || nowUs < retiredUs || nowUs - retiredUs >= kScreenOffFrameGapUs
        ? 0u : kScreenOffFrameGapUs - static_cast<uint32_t>(nowUs - retiredUs);
}

// ============================================================================
// 1. Panel Geometry, Physical Size & DCI-P3 D65 Native Chromaticity
// ============================================================================
constexpr uint32_t kPanelWidthPx       = 1680u;
constexpr uint32_t kPanelHeightPx      = 2520u;
constexpr uint32_t kPanelWidthMm       = 124u;  // capture/live.dts panel-width-mm / 8.8" 2:3 OLED
constexpr uint32_t kPanelHeightMm      = 186u;  // 124 x 186 mm (~343.6 PPI)
constexpr uint32_t kPanelWidthCm       = 12u;
constexpr uint32_t kPanelHeightCm      = 19u;

// CIE 1931 DCI-P3 D65 primaries in CoreDisplay Q16 (round(coord * 65536))
// Red (0.680, 0.320), Green (0.265, 0.690), Blue (0.150, 0.060), White D65 (0.3127, 0.3290)
constexpr uint32_t kP3RedX_Q16         = 44564u; // 0.6800
constexpr uint32_t kP3RedY_Q16         = 20972u; // 0.3200
constexpr uint32_t kP3GreenX_Q16       = 17367u; // 0.2650
constexpr uint32_t kP3GreenY_Q16       = 45220u; // 0.6900
constexpr uint32_t kP3BlueX_Q16        =  9830u; // 0.1500
constexpr uint32_t kP3BlueY_Q16        =  3932u; // 0.0600
constexpr uint32_t kD65WhiteX_Q16      = 20493u; // 0.3127
constexpr uint32_t kD65WhiteY_Q16      = 21561u; // 0.3290

// Encode Q16 CIE 1931 chromaticity into 10-byte EDID 1.4 chromaticity block (bytes 25..34)
inline void encodeEdidChromaticityQ16(uint32_t rx, uint32_t ry,
                                      uint32_t gx, uint32_t gy,
                                      uint32_t bx, uint32_t by,
                                      uint32_t wx, uint32_t wy,
                                      uint8_t out[10]) {
    auto to10 = [](uint32_t q16) -> uint32_t {
        uint32_t v = (q16 + 32u) >> 6; // round(q16 / 64) == round(coord * 1024)
        return (v > 1023u) ? 1023u : v;
    };
    const uint32_t r10x = to10(rx), r10y = to10(ry);
    const uint32_t g10x = to10(gx), g10y = to10(gy);
    const uint32_t b10x = to10(bx), b10y = to10(by);
    const uint32_t w10x = to10(wx), w10y = to10(wy);

    out[0] = static_cast<uint8_t>(((r10x & 3u) << 6) | ((r10y & 3u) << 4) |
                                  ((g10x & 3u) << 2) | (g10y & 3u));
    out[1] = static_cast<uint8_t>(((b10x & 3u) << 6) | ((b10y & 3u) << 4) |
                                  ((w10x & 3u) << 2) | (w10y & 3u));
    out[2] = static_cast<uint8_t>(r10x >> 2);
    out[3] = static_cast<uint8_t>(r10y >> 2);
    out[4] = static_cast<uint8_t>(g10x >> 2);
    out[5] = static_cast<uint8_t>(g10y >> 2);
    out[6] = static_cast<uint8_t>(b10x >> 2);
    out[7] = static_cast<uint8_t>(b10y >> 2);
    out[8] = static_cast<uint8_t>(w10x >> 2);
    out[9] = static_cast<uint8_t>(w10y >> 2);
}

// ============================================================================
// 2. BOE XN254 Discrete Refresh Rate Modes (60 / 90 / 120 / 144 Hz)
// ============================================================================
constexpr uint32_t kNumFpsModes        = 4u;
constexpr uint32_t kTimingId120Hz      = 1000u; // Boot default (matches vsync=120)
constexpr uint32_t kTimingId144Hz      = 1001u;
constexpr uint32_t kTimingId90Hz       = 1002u;
constexpr uint32_t kTimingId60Hz       = 1003u;

struct FpsModeSpec {
    uint32_t timingId;
    uint32_t score;
    uint32_t hz;
    uint8_t  dcs2fVal; // DCS 0x2F: 00=144Hz, 01=120Hz, 02=90Hz, 03=60Hz
    uint8_t  dcsBeVal; // Page 0 reg 0xBE (offset 0x41): 4b=144/120, 40=90, 5f=60
    uint8_t  use144Page8; // 1 for 144Hz Page 8 0xB7 lut, 0 for 120/90/60Hz
};

// Ordered with 120 Hz highest score (default boot mode matching UEFI/vsync=120)
static constexpr FpsModeSpec kFpsModes[kNumFpsModes] = {
    { kTimingId120Hz, 4000u, 120u, 0x01u, 0x4bu, 0u },
    { kTimingId144Hz, 3000u, 144u, 0x00u, 0x4bu, 1u },
    { kTimingId90Hz,  2000u,  90u, 0x02u, 0x40u, 0u },
    { kTimingId60Hz,  1000u,  60u, 0x03u, 0x5fu, 0u },
};

inline const FpsModeSpec *findModeByHz(uint32_t hz) {
    for (uint32_t i = 0; i < kNumFpsModes; ++i) {
        if (kFpsModes[i].hz == hz) return &kFpsModes[i];
    }
    return nullptr;
}

inline const FpsModeSpec *findModeByTimingId(uint32_t timingId) {
    for (uint32_t i = 0; i < kNumFpsModes; ++i) {
        if (kFpsModes[i].timingId == timingId) return &kFpsModes[i];
    }
    return nullptr;
}

// ============================================================================
// 3. DSI 6G v2.10 DMA Packet Builder (BOE XN254 v2 Refresh-Switch Sequence)
// ============================================================================
constexpr uint32_t kDsiMaxPktWords     = 8u;
constexpr uint32_t kFpsSwitchMaxCmds   = 9u;

struct DsiDmaPkt {
    uint32_t words[kDsiMaxPktWords];
    uint32_t nWords;
    uint32_t byteLen;
};

struct DsiCmdBatch {
    DsiDmaPkt cmds[kFpsSwitchMaxCmds];
    uint32_t  count;
};

// Encode a single DSI 6G CMD_DMA packet (DT 0x05/0x15 short or 0x39 long, flags=LAST)
inline bool encodeDsiDmaPacket(uint8_t dt, const uint8_t *payload, uint8_t len, DsiDmaPkt *out) {
    if (!out || !payload || len == 0u) return false;
    memset(out, 0, sizeof(*out));
    if (dt == 0x05u) {
        if (len != 1u) return false;
        out->words[0] = (0x80u << 24) | (0x05u << 16) | static_cast<uint32_t>(payload[0]);
        out->nWords   = 1u;
        out->byteLen  = 4u;
        return true;
    }
    if (dt == 0x15u) {
        if (len != 2u) return false;
        out->words[0] = (0x80u << 24) | (0x15u << 16) |
                        (static_cast<uint32_t>(payload[1]) << 8) |
                        static_cast<uint32_t>(payload[0]);
        out->nWords   = 1u;
        out->byteLen  = 4u;
        return true;
    }
    if (dt == 0x39u) {
        const uint32_t payloadWords = (static_cast<uint32_t>(len) + 3u) / 4u;
        if (1u + payloadWords > kDsiMaxPktWords) return false;
        // Header word: [wc_lo, wc_hi, dt=0x39, flags=0xc0 (LAST | LONG)]
        out->words[0] = (0xc0u << 24) | (0x39u << 16) | static_cast<uint32_t>(len);
        for (uint8_t i = 0; i < len; ++i) {
            out->words[1u + (i / 4u)] |= static_cast<uint32_t>(payload[i]) << ((i % 4u) * 8u);
        }
        out->nWords  = 1u + payloadWords;
        out->byteLen = out->nWords * 4u;
        return true;
    }
    return false;
}

// Build complete 8-command BOE XN254 v2 DCS sequence from capture/live.dts:36824-37019
inline bool buildFpsSwitchBatch(uint32_t hz, DsiCmdBatch *batch) {
    if (!batch) return false;
    const FpsModeSpec *spec = findModeByHz(hz);
    if (!spec) return false;
    memset(batch, 0, sizeof(*batch));

    auto push = [&](uint8_t dt, const uint8_t *p, uint8_t n) -> bool {
        if (batch->count >= kFpsSwitchMaxCmds) return false;
        if (!encodeDsiDmaPacket(dt, p, n, &batch->cmds[batch->count])) return false;
        batch->count++;
        return true;
    };

    const uint8_t cmd0[2] = { 0x2fu, spec->dcs2fVal };
    const uint8_t cmd1[6] = { 0xf0u, 0x55u, 0xaau, 0x52u, 0x08u, 0x00u };
    const uint8_t cmd2[2] = { 0x6fu, 0x41u };
    const uint8_t cmd3[2] = { 0xbeu, spec->dcsBeVal };
    const uint8_t cmd4[6] = { 0xf0u, 0x55u, 0xaau, 0x52u, 0x08u, 0x08u };
    const uint8_t cmd5[2] = { 0x6fu, 0x10u };

    static constexpr uint8_t kB7_10_144[17] = {
        0xb7u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x08u, 0xcau, 0x08u, 0xcau
    };
    static constexpr uint8_t kB7_10_Std[17] = {
        0xb7u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u,
        0x00u, 0x00u, 0x00u, 0x00u, 0x05u, 0xdcu, 0x05u, 0xdcu
    };
    const uint8_t cmd7_off[2] = { 0x6fu, 0x20u };
    static constexpr uint8_t kB7_20_144[15] = {
        0xb7u, 0x09u, 0x38u, 0x09u, 0x38u, 0x09u, 0x90u, 0x09u, 0x90u,
        0x09u, 0xe0u, 0x09u, 0xe0u, 0x09u, 0xe0u
    };
    static constexpr uint8_t kB7_20_Std[15] = {
        0xb7u, 0x06u, 0xfeu, 0x06u, 0xfeu, 0x07u, 0x58u, 0x07u, 0x58u,
        0x07u, 0xa8u, 0x07u, 0xa8u, 0x08u, 0x00u
    };

    const uint8_t *b7_10 = spec->use144Page8 ? kB7_10_144 : kB7_10_Std;
    const uint8_t *b7_20 = spec->use144Page8 ? kB7_20_144 : kB7_20_Std;
    return push(0x15u, cmd0, sizeof(cmd0)) &&
           push(0x39u, cmd1, sizeof(cmd1)) &&
           push(0x15u, cmd2, sizeof(cmd2)) &&
           push(0x15u, cmd3, sizeof(cmd3)) &&
           push(0x39u, cmd4, sizeof(cmd4)) &&
           push(0x15u, cmd5, sizeof(cmd5)) &&
           push(0x39u, b7_10, 17u) &&
           push(0x15u, cmd7_off, sizeof(cmd7_off)) &&
           push(0x39u, b7_20, 15u);
}

// ============================================================================
// 4. DSI PHY v7.2 (3nm) & DSI0 ULPS (verified from msm_drm.ko dsi_phy_hw_v7_2_*)
// ============================================================================
constexpr uint32_t kDsiLaneStatusOff   = 0x0a8u;
constexpr uint32_t kDsiLaneCtrlOff     = 0x0acu;
constexpr uint32_t kDsiClkCtrlOff      = 0x118u;
constexpr uint32_t kDsiClkStatusOff    = 0x120u;
constexpr uint64_t kDsiPhy0Phys        = 0x09ac1000ULL;
constexpr uint64_t kDsiPhy0Size        = 0x00001000ULL;

// SM8845P / OPD2515 DSI PHY v7.2 (qcom,dsi-phy-v7.2) ULPS registers @ 0x09ac1000:
constexpr uint32_t kDsiPhyUlpsReqOff   = 0x0a4u; // write lanes (0x1f) to request ULPS
constexpr uint32_t kDsiPhyUlpsExitOff  = 0x0a8u; // write lanes (0x1f) + 1.1 ms T_WAKEUP to exit
constexpr uint32_t kDsiPhyUlpsClrOff   = 0x0acu; // pulse lanes (0x1f) -> 0 to clear ULPS
constexpr uint32_t kDsiPhyUlpsStatOff  = 0x148u; // active-LOW: (val & lanes) == 0 => in ULPS
constexpr uint32_t kDsiPhyIdleStatOff  = 0x14cu; // active-HIGH: (val & lanes) == lanes => idle
constexpr uint32_t kDsiPhyClkLnCfgOff  = 0x414u; // lane 4 (clk) * 0x80 + 0x214 (zero in ULPS, restore on exit)

constexpr uint32_t kDsiLaneData0       = 1u << 0;
constexpr uint32_t kDsiLaneData1       = 1u << 1;
constexpr uint32_t kDsiLaneData2       = 1u << 2;
constexpr uint32_t kDsiLaneData3       = 1u << 3;
constexpr uint32_t kDsiLaneClk         = 1u << 4;
constexpr uint32_t kDsiLanesData4      = 0x0fu;
constexpr uint32_t kDsiLanesAll5       = 0x1fu;
constexpr uint32_t kDsiLaneCtrlKeepBit = 0x01000000u;

// DSI0 controller status (active-LOW bits [12:8])
inline uint32_t dsiLanesInUlps(uint32_t laneStatus) {
    return ((~laneStatus) >> 8) & kDsiLanesAll5;
}

// DSI PHY v7.2 status @ +0x148 (active-LOW bits [4:0], verified dsi_phy_hw_v7_2_is_lanes_in_ulps)
inline uint32_t dsiPhyLanesInUlps(uint32_t phyStat148) {
    return (~phyStat148) & kDsiLanesAll5;
}

// DSI PHY v7.2 idle @ +0x14c (active-HIGH bits [4:0], verified dsi_phy_hw_v7_2_wait_for_lane_idle)
inline bool dsiPhyLanesIdle(uint32_t phyStat14c, uint32_t lanes) {
    return (phyStat14c & lanes) == lanes;
}

inline uint32_t dsiUlpsReqWord(uint32_t curLaneCtrl, uint32_t lanes) {
    return curLaneCtrl | (lanes & kDsiLanesAll5);
}

inline uint32_t dsiUlpsExitWord(uint32_t curLaneCtrl, uint32_t lanes) {
    return (curLaneCtrl & kDsiLaneCtrlKeepBit) | ((lanes & kDsiLanesAll5) << 8);
}

inline uint32_t dsiUlpsClearWord(uint32_t curLaneCtrl, uint32_t lanes) {
    return (curLaneCtrl & kDsiLaneCtrlKeepBit) | ((lanes & kDsiLanesAll5) << 16);
}

inline uint32_t dsiUlpsIdleWord(uint32_t curLaneCtrl) {
    return (curLaneCtrl & kDsiLaneCtrlKeepBit);
}

// ============================================================================
// 5. DPU 13.0 SSPP / INTF1 / Backlight Constants
// ============================================================================
constexpr uint32_t kVigSsppBase[2]     = { 0x2c000u, 0x35000u };
constexpr uint32_t kSsppSrcFormatOff   = 0x30u;
constexpr uint32_t kSsppUnpackPatOff   = 0x34u;
constexpr uint32_t kIntf1TearSyncCfg   = 0x18f288u;
constexpr uint32_t kIntf1TearAutoref   = 0x18f2b4u;

constexpr uint32_t kDsiBlNormalMax     = 0x0dbbu; // 3515 (100% SDR)
constexpr uint32_t kDsiBlHbmMax        = 0x0ffeu; // 4094 (HBM peak)

} // namespace opd2515_disp
