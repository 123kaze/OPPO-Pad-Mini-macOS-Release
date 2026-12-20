// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515 / SM8845P): Zero-kernel-dependency Camera Protocol, Hardware Tables & Invariants.
//
// Strictly verified (E3) from OPD2515_16.0.8.310(CN01) capture/camera-groundtruth/ & capture/live.dts:
//   - Front 8MP  (cam-sensor1 / ivyfront): SmartSens SC820CS (0x3107=0xd154), 7-bit I2C 0x10 (8-bit 0x20),
//       TLMM GPIO0(SDA)/GPIO1(SCL)/GPIO3(RST) [all eGPIO!], MCLK4=GPIO93 (cambistmclkcc 0x4070/4074/4088),
//       CSIPHY2 @ 0x09527000 (qcom,csiphy-ivyfront: +0x14=0x20, +0x04=0x2e), orientation=270 deg, BGGR10.
//   - Rear 13MP  (cam-sensor0 / ivymain):  SmartSens SC1320CS (0x3107=0xc658), 7-bit I2C 0x36 (8-bit 0x6c),
//       TLMM GPIO113(SDA)/GPIO114(SCL)/GPIO90(RST), MCLK2=GPIO91 (cambistmclkcc 0x4038/403c/4050),
//       CSIPHY0 @ 0x09523000 (qcom,csiphy-v2.4.1: +0x14=0x60, +0x04=0x0c), orientation=90 deg, BGGR10.
//   - Shared rails: L8B_E0 (1.8V vio), L11B_E0 (1.2V vdig), L14B_E0 (2.8V vaf rear),
//       PM8550VE@6 GPIO5 (PPID 0x68c, cam_vana), L2F_E0 (1.2V csi), L2I_E0 (0.88V csi).
//   - Stream pipeline: CSIPHY -> CSID0 (0x09253000) -> TFE0 (0x09151000, WM[23]=0x2c00)
//       (or CSID-Lite0 0x092d3000 -> IFE-Lite0 0x092dc000, WM[0]=0x9d00),
//       apps-smmu@0x15000000 SID 0x1c00 (mask 0x0, ACTLR=0x01), dynamic free CB [10..77] & SMR [16..127].
#ifndef OPD2515_CAMERA_PROTO_H
#define OPD2515_CAMERA_PROTO_H

#include <stdbool.h>
#include <stdint.h>

namespace opd2515_cam {

enum CamId : uint32_t {
    kCamFront = 0u, // SC820CS 8MP (priority: video conferencing)
    kCamRear  = 1u, // SC1320CS 13MP
    kCamCount = 2u,
};

// Verified physical addresses (capture/live.dts & gcc-alor.ko & regmap_cambistmclkcc.txt).
constexpr uint64_t kTlmmActivePa        = 0x0f100000ULL;
constexpr uint32_t kTlmmStride          = 0x1000u;
constexpr uint32_t kTlmmEgpioPresentBit = 1u << 11;
constexpr uint32_t kTlmmEgpioEnableBit  = 1u << 12;

constexpr uint64_t kGccPa               = 0x00100000ULL;
constexpr uint64_t kGccMapSize          = 0xc0000ULL;
constexpr uint32_t kGccCamAhbCbcr       = 0x26004u; // gcc_camera_ahb_clk (gcc_alor_probe)
constexpr uint32_t kGccCamHfAxiCbcr     = 0x26014u; // verified from gcc-alor.ko!
constexpr uint32_t kGccCamSfAxiCbcr     = 0x26028u;
constexpr uint32_t kGccCamXoCbcr        = 0x2603cu; // gcc_camera_xo_clk (gcc_alor_probe)
constexpr uint32_t kGccCamHfAxiCloneCbcr= 0x26040u;
constexpr uint32_t kGccCamBistMclkAhb   = 0xa0004u; // gcc_cam_bist_mclk_ahb_clk (gcc_alor_probe & kaanapali!)

constexpr uint64_t kCamBistMclkCcPa     = 0x01760000ULL;
constexpr uint32_t kMclk2CmdOff         = 0x4038u; // Rear SC1320CS
constexpr uint32_t kMclk2CfgOff         = 0x403cu; // 0x00100001 (XO 19.2 MHz)
constexpr uint32_t kMclk2CbcrOff        = 0x4050u;
constexpr uint32_t kMclk4CmdOff         = 0x4070u; // Front SC820CS
constexpr uint32_t kMclk4CfgOff         = 0x4074u; // 0x00100001 (XO 19.2 MHz)
constexpr uint32_t kMclk4CbcrOff        = 0x4088u;

constexpr uint64_t kCamCcPa             = 0x0956d000ULL;
constexpr uint64_t kCsiphy0Pa           = 0x09523000ULL; // Rear v2.4.1
constexpr uint64_t kCsiphy2Pa           = 0x09527000ULL; // Front ivyfront
constexpr uint64_t kCsid0Pa             = 0x09253000ULL; // csid1080
constexpr uint64_t kTfe0Pa              = 0x09151000ULL; // mc_tfe1080 (WM[23]=0x2c00)
constexpr uint64_t kCsidLite0Pa         = 0x092d3000ULL; // csid-lite1080 (RDI0=0x3080)
constexpr uint64_t kIfeLite0Pa          = 0x092dc000ULL; // vfe-lite1080 (WM[0]=0x9d00)
constexpr uint64_t kAppsSmmuPa          = 0x15000000ULL;

constexpr uint32_t kVanaGpioPpid        = 0x68cu; // PM8550VE@6 GPIO5 (camera_main_front_avdd_ldo)
constexpr uint32_t kCamSmmuIfeSid       = 0x1c00u;
constexpr uint32_t kCamSmmuIfeMask      = 0x0u;
constexpr uint32_t kCamSmmuIfeActlr     = 0x01u;
constexpr uint32_t kCamIovaBase         = 0x10000000u;

// Sensor identities & 7-bit I2C addresses (verified from sensormodule.*.bin + live dmesg).
constexpr uint16_t kScRegChipId         = 0x3107u;
constexpr uint16_t kSc820csChipId       = 0xd154u; // Front 8MP
constexpr uint16_t kSc1320csChipId      = 0xc658u; // Rear 13MP
constexpr uint8_t  kFrontI2cAddr7       = 0x10u;   // 8-bit 0x20
constexpr uint8_t  kRearI2cAddr7        = 0x36u;   // 8-bit 0x6c
constexpr uint8_t  kFrontEepromAddr7    = 0x50u;

// TLMM pins (verified from live.dts + gpio_pinctrl diff).
constexpr uint32_t kFrontSdaGpio        = 0u;   // eGPIO
constexpr uint32_t kFrontSclGpio        = 1u;   // eGPIO
constexpr uint32_t kFrontResetGpio      = 3u;   // eGPIO, active-LOW
constexpr uint32_t kFrontMclkGpio       = 93u;  // func1 cam_asc_mclk4
constexpr uint32_t kRearResetGpio       = 90u;  // active-LOW
constexpr uint32_t kRearMclkGpio        = 91u;  // func1 cam_mclk
constexpr uint32_t kRearSdaGpio         = 113u; // cci0_sda0
constexpr uint32_t kRearSclGpio         = 114u; // cci0_scl0

// Primary streaming resolutions (from com.qti.sensormodule.{ivyfront,ivymain}.bin).
constexpr uint32_t kFrontBinW           = 1632u;
constexpr uint32_t kFrontBinH           = 1224u;
constexpr uint32_t kFrontFullW          = 3264u;
constexpr uint32_t kFrontFullH          = 2448u;
constexpr uint32_t kFrontDefaultVts     = 2500u;
constexpr uint32_t kFrontBinVts30       = 1666u; // 1666 * 20.0 us/line = 33.32 ms (30.0 fps, >1224+440 blanking)
constexpr uint32_t kRearBinW            = 2104u;
constexpr uint32_t kRearBinH            = 1560u;
constexpr uint32_t kRearFullW           = 4160u;
constexpr uint32_t kRearFullH           = 3120u;
constexpr uint32_t kRearDefaultVts      = 3200u;
constexpr uint32_t kRearBinVts30        = 2132u; // 2132 * 15.625 us/line = 33.31 ms (30.0 fps, >1560+570 blanking)

// Ring buffer geometry
constexpr uint32_t kCamRingSlots        = 4u;
constexpr uint32_t kCamMinSmmuCb        = 10u;
constexpr uint32_t kCamMaxSmmuCb        = 77u;
constexpr uint32_t kCamMinSmmuSmr       = 16u;
constexpr uint32_t kCamMaxSmmuSmr       = 127u;

// Strict SMMU forbidden Context Bank guard (AGENTS.md & docs/11).
// Forbidden: CB0(UFS), CB1(rsv), CB2(USB), CB3(DPU13), CB4..6(UEFI rsv),
//            CB7(Audio), CB8(Iris4), CB9(Sensors), CB78(Wi-Fi), CB79(Touch).
static inline bool isSmmuCbAllowedForCamera(uint32_t cb) {
    return cb >= kCamMinSmmuCb && cb <= kCamMaxSmmuCb;
}

static inline bool isSmmuSmrAllowedForCamera(uint32_t smr) {
    return smr >= kCamMinSmmuSmr && smr <= kCamMaxSmmuSmr;
}

// Never allow S2CR BYPASS (0x10000) on apps-smmu@15000000.
static inline bool isS2crSafe(uint32_t s2cr) {
    const uint32_t type = (s2cr >> 16) & 0x3u;
    return type == 0u; // TYPE=0 (TRANSLATION) only!
}

// MIPI RAW10 packed bytes per line (16-byte aligned for TFE/IFE-Lite FRAME_INCR).
static inline uint32_t raw10BytesPerLine(uint32_t width) {
    return (width * 10u + 7u) / 8u;
}

static inline uint32_t raw10Stride16(uint32_t width) {
    const uint32_t bpl = raw10BytesPerLine(width);
    return (bpl + 15u) & ~15u;
}

static inline uint32_t raw10SlotBytesPageAligned(uint32_t width, uint32_t height) {
    const uint32_t raw = raw10Stride16(width) * height;
    return (raw + 0xfffu) & ~0xfffu;
}

// Unpack one 10-bit pixel from a MIPI RAW10 line (4 pixels = 5 bytes).
static inline uint16_t raw10UnpackPixel(const uint8_t *row, uint32_t x) {
    const uint8_t *g = row + (x >> 2) * 5u;
    const uint32_t lane = x & 3u;
    return static_cast<uint16_t>((static_cast<uint32_t>(g[lane]) << 2) | ((g[4] >> (lane * 2u)) & 3u));
}

// CSIPHY D-PHY settle count formula (verified in phy-qcom-mipi-csi2-3ph-dphy.c & live dmesg):
//   ui_ps     = (1e12 / link_hz) / 2   (where link_hz = datarate_bps / 2, or bit_rate = 2 * link_hz)
//   Wait: in dmesg Datarate = 736 Mbps/lane -> UI = 1e12 / 736e6 = 1358 ps;
//   settle_ps = 85000 + 6 * ui_ps; settle_cnt = settle_ps / timer_ps - 6 (timer=400MHz -> 2500 ps).
//   Check Front 736 Mbps @ 400 MHz: (85000 + 6*1358) / 2500 - 6 = 93148 / 2500 - 6 = 37 - 6 = 31 (stock uses 40 w/ margin).
//   Check Rear 1324.8 Mbps @ 400 MHz: (85000 + 6*755) / 2500 - 6 = 89530 / 2500 - 6 = 35 - 6 = 29 (stock uses 30!).
static inline uint32_t computeCsiphySettleCnt(uint64_t datarateBpsPerLane, uint32_t timerHz) {
    if (datarateBpsPerLane == 0ULL || timerHz == 0u) return 30u;
    const uint64_t uiPs = 1000000000000ULL / datarateBpsPerLane;
    const uint64_t settlePs = 85000ULL + 6ULL * uiPs;
    const uint64_t timerPs = 1000000000000ULL / static_cast<uint64_t>(timerHz);
    if (timerPs == 0ULL) return 30u;
    const uint64_t cnt = settlePs / timerPs;
    return (cnt > 6ULL) ? static_cast<uint32_t>(cnt - 6ULL) : 0u;
}

// CSIPHY v2.4.1 vs ivyfront per-lane differentiator (verified verbatim from camera.ko:
// cam_csiphy_program_lane_settings, oplus_cam_csiphy_config_dev, csiphy_reset_exit_reg_2_4_1).
struct CsiphyVariantParams {
    uint8_t reg00Val;     // 0x8c on SM8845P alor (vs 0x8e on iceland)
    uint8_t reg04Val;     // 0x0c on v2.4.1 (Rear), 0x2e on ivyfront (Front)
    uint8_t reg14Val;     // 0x60 on v2.4.1 (Rear), 0x20 on ivyfront (Front)
    uint8_t reg28Clk;     // 0x04 on primary D-PHY clock lane (data lanes skip 0x28 when non-combo!)
    uint8_t resetExitVal; // 0x02 for 2-phase non-combo D-PHY (csiphy_reset_exit_reg_2_4_1[0])
    uint8_t ctrl7Val;     // 0x7a on SM8845P alor
    uint8_t laneEnable;   // 0xd5 = clk bit7 | data bits 0,2,4,6
    uint16_t reg94DelayUs;// 209 us on SM8845P alor
};

static inline CsiphyVariantParams getCsiphyParams(CamId cam) {
    CsiphyVariantParams p = {};
    p.reg00Val     = 0x8cu;
    p.reg28Clk     = 0x04u; // oplus_cam_csiphy_config_dev.c:273 (type 0x8000, primary clk -> 0x04)
    p.resetExitVal = 0x02u; // csiphy_reset_exit_reg_2_4_1[0] (type 0x10 = 2-phase D-PHY)
    p.ctrl7Val     = 0x7au;
    p.laneEnable   = 0xd5u;
    p.reg94DelayUs = 209u;
    if (cam == kCamFront) {
        p.reg04Val = 0x2eu; // csiphy_2ph_v2_4_1_reg_ivy_front[14]
        p.reg14Val = 0x20u; // csiphy_2ph_v2_4_1_reg_ivy_front[12]
    } else {
        p.reg04Val = 0x0cu; // csiphy_2ph_v2_4_1_reg[14]
        p.reg14Val = 0x60u; // csiphy_2ph_v2_4_1_reg[12]
    }
    return p;
}

// Exact SmartSens SC820CS & SC1320CS exposure & gain register encoding
// (verified verbatim from com.qti.sensor.ivyfront.so disassembly + live logcat).
struct SmartSensExpRegs {
    uint16_t coarseGainAddr; // 0x3e08 (SC820CS Front) or 0x3e09 (SC1320CS Rear)
    uint16_t fineGainAddr;   // coarseGainAddr - 1 (0x3e07 or 0x3e08)
    uint8_t  vtsHi2;         // 0x326d = (fline >> 16) & 0x7f
    uint8_t  vtsHi;          // 0x320e = (fline >> 8) & 0xff
    uint8_t  vtsLo;          // 0x320f = fline & 0xff
    uint8_t  exp20;          // 0x3e20 = (reg_line >> 20) & 0xf
    uint8_t  expHi;          // 0x3e00 = (reg_line >> 12) & 0xff
    uint8_t  expMid;         // 0x3e01 = (reg_line >> 4) & 0xff
    uint8_t  expLo;          // 0x3e02 = (reg_line & 0xf) << 4
    uint8_t  coarseGain;     // gain_A in {0x00, 0x08, 0x09, 0x0b, 0x0f, 0x1f}
    uint8_t  fineGain;       // [0x80..0xff]
};

static inline SmartSensExpRegs encodeSmartSensExposure(CamId cam,
                                                       uint32_t lineCount,
                                                       uint32_t frameLengthLines,
                                                       uint32_t gainQ10) {
    static constexpr uint32_t kThresh[6] = { 0x0400u, 0x0800u, 0x1000u, 0x2000u, 0x4000u, 0x8000u };
    static constexpr uint8_t  kCoarse[6] = { 0x00u,   0x08u,   0x09u,   0x0bu,   0x0fu,   0x1fu   };

    if (frameLengthLines < 64u) frameLengthLines = 64u;
    if (lineCount < 2u) lineCount = 2u;
    if (lineCount > frameLengthLines - 4u) lineCount = frameLengthLines - 4u;
    if (gainQ10 < 0x0400u) gainQ10 = 0x0400u;
    if (gainQ10 > 0x4000u) gainQ10 = 0x4000u; // max 16x analog per CalculateExposure

    const uint32_t regLine = lineCount << 1; // half-line units (verified in logcat)
    int band = 0;
    for (int i = 5; i >= 0; --i) {
        if (gainQ10 >= kThresh[i]) {
            band = i;
            break;
        }
    }
    // Rounded fine gain: ((gainQ10 << 7) + thresh/2) / thresh, clamped [0x80..0xff]
    uint32_t fine = ((gainQ10 << 7) + (kThresh[band] >> 1)) / kThresh[band];
    if (fine < 0x80u) fine = 0x80u;
    if (fine > 0xffu) fine = 0xffu;

    SmartSensExpRegs r = {};
    r.coarseGainAddr = (cam == kCamFront) ? 0x3e08u : 0x3e09u;
    r.fineGainAddr   = static_cast<uint16_t>(r.coarseGainAddr - 1u);
    r.vtsHi2         = static_cast<uint8_t>((frameLengthLines >> 16) & 0x7fu);
    r.vtsHi          = static_cast<uint8_t>((frameLengthLines >> 8) & 0xffu);
    r.vtsLo          = static_cast<uint8_t>(frameLengthLines & 0xffu);
    r.exp20          = static_cast<uint8_t>((regLine >> 20) & 0x0fu);
    r.expHi          = static_cast<uint8_t>((regLine >> 12) & 0xffu);
    r.expMid         = static_cast<uint8_t>((regLine >> 4) & 0xffu);
    r.expLo          = static_cast<uint8_t>((regLine & 0x0fu) << 4);
    r.coarseGain     = kCoarse[band];
    r.fineGain       = static_cast<uint8_t>(fine);
    return r;
}

// Simple AE step (target green mean 56/255, deadband [42..70], exposure-first then analog gain Q10).
static inline bool stepAutoExposure(uint32_t *ioLineCount,
                                    uint32_t *ioGainQ10,
                                    uint32_t vts,
                                    uint32_t greenMean8) {
    if (!ioLineCount || !ioGainQ10 || vts <= 8u) return false;
    if (greenMean8 >= 42u && greenMean8 <= 70u) return false;
    const uint32_t maxLines = vts - 5u;
    const uint64_t cur = static_cast<uint64_t>(*ioLineCount) * static_cast<uint64_t>(*ioGainQ10);
    uint64_t want = (greenMean8 == 0u) ? (cur * 4ULL) : (cur * 56ULL / greenMean8);
    if (want > cur * 4ULL) want = cur * 4ULL;
    if (want < cur / 4ULL) want = cur / 4ULL;

    uint32_t newLines = 0u, newGain = 0x0400u;
    if (want / 0x0400ULL >= maxLines) {
        newLines = maxLines;
        uint64_t g = want / maxLines;
        if (g < 0x0400ULL) g = 0x0400ULL;
        if (g > 0x4000ULL) g = 0x4000ULL;
        newGain = static_cast<uint32_t>(g);
    } else {
        uint64_t l = want / 0x0400ULL;
        if (l < 4ULL) l = 4ULL;
        newLines = static_cast<uint32_t>(l);
        newGain = 0x0400u;
    }
    if (newLines == *ioLineCount && newGain == *ioGainQ10) return false;
    *ioLineCount = newLines;
    *ioGainQ10 = newGain;
    return true;
}

// Compute effective CW rotation (0/90/180/270) to make sensor image upright for current tablet display rotation.
// Live-verified on OPD2515 in both landscape (disp=270) and portrait (disp=0):
//   Front (SC820CS):  (270 + disp) % 360 -> disp=0: 270°, disp=90: 0°,   disp=180: 90°,  disp=270: 180°
//   Rear  (SC1320CS): (90  + disp) % 360 -> disp=0: 90°,  disp=90: 180°, disp=180: 270°, disp=270: 0°
static inline uint32_t computeUprightRotationCw(CamId cam, uint32_t displayRotCwDeg) {
    const uint32_t disp = (displayRotCwDeg / 90u) * 90u % 360u;
    if (cam == kCamFront) {
        return (270u + disp) % 360u;
    }
    return (90u + disp) % 360u;
}

// Ring buffer slot picker: choose next slot that is neither currently armed nor currently held by reader.
static inline uint32_t pickNextRingSlot(uint32_t curArmed, uint32_t curPublished, uint32_t numSlots) {
    if (numSlots == 0u) return 0u;
    for (uint32_t k = 1u; k <= numSlots; ++k) {
        const uint32_t cand = (curArmed + k) % numSlots;
        if (cand != curArmed && cand != curPublished) return cand;
    }
    return (curArmed + 1u) % numSlots;
}

// Sequence-protected ring slot picker (for CSID1080/TFE0 catch-up & 2-address re-arm):
// Advances *ioQueued past `excludeSlot` (or numSlots for none) and any slot announced within the
// last `keepRecent` sequences so active userspace readers never experience frame tearing.
static inline uint32_t pickNextRingSlotProtected(uint32_t *ioQueued,
                                                 uint32_t numSlots,
                                                 const uint64_t *slotSeq,
                                                 uint64_t curSeq,
                                                 uint32_t excludeSlot,
                                                 uint32_t keepRecent) {
    if (!ioQueued || numSlots == 0u) return 0u;
    uint32_t b = (*ioQueued) % numSlots;
    for (uint32_t k = 0u; k + 1u < numSlots; ++k) {
        const bool recent = (slotSeq != nullptr && slotSeq[b] != 0ULL &&
                             curSeq >= slotSeq[b] && (curSeq - slotSeq[b]) < keepRecent);
        if (b != excludeSlot && !recent) break;
        b = (++(*ioQueued)) % numSlots;
    }
    ++(*ioQueued);
    return b;
}

// Check whether TFE0 WM[23] DMA has written both the first 64 bytes and last 64 bytes of a frame slot
// (replacing the 0xa5 sentinel stamped before queueing the buffer).
static inline bool isRingBufferFrameWhole(const uint8_t *slotBase,
                                          uint32_t frameBytes,
                                          uint8_t fillByte) {
    if (!slotBase || frameBytes < 128u) return false;
    bool headWritten = false;
    bool tailWritten = false;
    for (uint32_t i = 0u; i < 64u; ++i) {
        if (slotBase[i] != fillByte) { headWritten = true; break; }
    }
    const uint8_t *tail = slotBase + (frameBytes - 64u);
    for (uint32_t i = 0u; i < 64u; ++i) {
        if (tail[i] != fillByte) { tailWritten = true; break; }
    }
    return headWritten && tailWritten;
}

// Shared ring geometry (Phase 3 DMA + Phase 4 IOUserClient clientMemoryForType(0)).
// Layout in the single IOBufferMemoryDescriptor:
//   [0x0000000 .. 0x0001000) : Opd2515CamShmHeader (4 KiB metadata page)
//   [0x0001000 .. 0x1001000) : 4 x 4 MiB RAW10 DMA slots mapped contiguously at IOVA 0x10000000..0x11000000
constexpr uint32_t kCamShmMagic         = 0x43414d31u; // "CAM1"
constexpr uint32_t kCamShmVersion       = 1u;
constexpr uint32_t kCamShmHeaderBytes   = 0x1000u;     // 4 KiB
constexpr uint32_t kCamSlotBytes        = 0x400000u;   // 4 MiB per slot (covers 2104x1560 RAW10 = 4,118,400 B)
constexpr uint32_t kCamRingDmaBytes     = kCamRingSlots * kCamSlotBytes; // 16 MiB (8 L3 tables)
constexpr uint32_t kCamShmTotalBytes    = kCamShmHeaderBytes + kCamRingDmaBytes;
constexpr uint8_t  kCamBufFillByte      = 0xa5u;

// IOUserClient externalMethod selectors (Phase 4 CMIOExtension <-> Opd2515CameraUserClient).
enum CamUcSelector : uint32_t {
    kCamUcGetCaps   = 0u, // out[0]=flags, out[1]=frontChipId|(rearChipId<<16), out[2]=displayRotDeg, out[3]=shmBytes
    kCamUcStart     = 1u, // in[0]=camId (0=front,1=rear), in[1]=mode (0=binned) -> out[0]=w, out[1]=h, out[2]=stride, out[3]=slotBytes
    kCamUcStop      = 2u, // in[0]=camId
    kCamUcWaitFrame = 3u, // in[0]=lastSeq, in[1]=timeoutMs -> out[0]=seq, out[1]=slotIdx, out[2]=timestampNs, out[3]=displayRotDeg
    kCamUcGetStats  = 4u, // out[0]=frames, out[1]=drops, out[2]=smmuBank, out[3]=smmuFsr
};

struct Opd2515CamShmHeader {
    uint32_t magic;         // kCamShmMagic
    uint32_t version;       // kCamShmVersion
    uint32_t activeCam;     // 0=front, 1=rear, 0xffffffff=idle
    uint32_t streaming;     // 1 while actively capturing
    uint32_t width;         // active frame width (1632 or 2104)
    uint32_t height;        // active frame height (1224 or 1560)
    uint32_t stride;        // RAW10 16-byte aligned row stride (2048 or 2640)
    uint32_t blackLevel;    // 65 (SC820CS) or 64 (SC1320CS)
    uint32_t slotCount;     // kCamRingSlots (4)
    uint32_t slotBytes;     // kCamSlotBytes (0x400000)
    uint32_t dataOffset;    // kCamShmHeaderBytes (0x1000)
    uint32_t latestSlot;    // index [0..3] of newest complete frame
    uint64_t frameSeq;      // monotonically increasing frame sequence number
    uint64_t timestampNs;   // mach_absolute_time -> ns of newest frame
    uint32_t displayRotDeg; // current tablet display CW rotation (0/90/180/270)
    uint32_t sensorMountDeg;// 270 (front) or 90 (rear)
    uint32_t patternMode;   // 1 if software test pattern active
    uint32_t smmuFsr;       // last observed SMMU CB FSR
    uint32_t expLines;      // current exposure lines
    uint32_t gainQ10;       // current analog gain Q10
};

// ARMv8 stage-1 4 KiB L3 page descriptor for apps-smmu@0x15000000 camera DMA:
// Normal Non-Cacheable (AttrIndx=0 -> MAIR0[7:0]=0x44), Outer Shareable (SH=2),
// AF=1, AP=RW(EL0/1=1), nG=1, UXN+PXN=3, valid page (0x3).
static inline uint64_t buildSmmuL3Pte(uint64_t pagePa) {
    return (pagePa & ~0xfffULL) | 3ULL | (1ULL << 10) | (2ULL << 8) | (1ULL << 6) | (1ULL << 11) | (3ULL << 53);
}

struct CamBayerStats {
    uint32_t min[4];
    uint32_t max[4];
    uint32_t mean10[4]; // mean * 10
    uint32_t hist[4][8];
    uint32_t greenMean8; // 8-bit green mean minus black level (for AE)
};

static inline void measureRaw10Frame(const uint8_t *frame,
                                     uint32_t width,
                                     uint32_t height,
                                     uint32_t stride,
                                     uint32_t blackLevel,
                                     uint32_t rowPairStep,
                                     CamBayerStats *out) {
    if (!frame || !out || width < 4u || height < 4u) return;
    if (rowPairStep == 0u) rowPairStep = 1u;
    uint64_t sum[4] = {}, cnt[4] = {};
    for (uint32_t k = 0u; k < 4u; ++k) {
        out->min[k] = 1023u;
        out->max[k] = 0u;
        out->mean10[k] = 0u;
        for (uint32_t b = 0u; b < 8u; ++b) out->hist[k][b] = 0u;
    }
    for (uint32_t y = 0u; y + 1u < height; y += 2u * rowPairStep) {
        for (uint32_t r = 0u; r < 2u; ++r) {
            const uint8_t *row = frame + static_cast<uint64_t>(y + r) * stride;
            for (uint32_t x = 0u; x < width; ++x) {
                const uint32_t v = raw10UnpackPixel(row, x);
                const uint32_t k = r * 2u + (x & 1u);
                sum[k] += v;
                cnt[k]++;
                out->hist[k][(v >> 7) & 7u]++;
                if (v < out->min[k]) out->min[k] = v;
                if (v > out->max[k]) out->max[k] = v;
            }
        }
    }
    for (uint32_t k = 0u; k < 4u; ++k) {
        out->mean10[k] = cnt[k] ? static_cast<uint32_t>((sum[k] * 10ULL) / cnt[k]) : 0u;
    }
    const uint64_t gCnt = cnt[1] + cnt[2];
    const uint32_t gMean10b = gCnt ? static_cast<uint32_t>((sum[1] + sum[2]) / gCnt) : 0u;
    out->greenMean8 = (gMean10b > blackLevel) ? ((gMean10b - blackLevel) >> 2) : 0u;
}

// Ultra-fast subsampled 8-bit green mean (minus black level) for zero-jitter AE (< 0.05 ms).
// Reads top-8-bit Gb/Gr MSBs directly every 16 row-pairs and every 8th 4-pixel RAW10 group.
static inline uint32_t measureRaw10GreenMean8(const uint8_t *frame,
                                              uint32_t width,
                                              uint32_t height,
                                              uint32_t stride,
                                              uint32_t blackLevel) {
    if (!frame || width < 4u || height < 4u) return 0u;
    uint64_t sum = 0ULL;
    uint64_t cnt = 0ULL;
    const uint32_t groups = width >> 2;
    for (uint32_t y = 0u; y + 1u < height; y += 32u) {
        const uint8_t *r0 = frame + static_cast<uint64_t>(y) * stride;
        const uint8_t *r1 = r0 + stride;
        for (uint32_t g = 0u; g < groups; g += 8u) {
            // BGGR: r0[g*5+1] is Gb MSB, r1[g*5+0] is Gr MSB
            sum += static_cast<uint64_t>(r0[g * 5u + 1u]) + static_cast<uint64_t>(r1[g * 5u + 0u]);
            cnt += 2ULL;
        }
    }
    if (cnt == 0ULL) return 0u;
    const uint32_t mean8 = static_cast<uint32_t>(sum / cnt);
    const uint32_t bl8 = blackLevel >> 2;
    return (mean8 > bl8) ? (mean8 - bl8) : 0u;
}

} // namespace opd2515_cam

#endif // OPD2515_CAMERA_PROTO_H
