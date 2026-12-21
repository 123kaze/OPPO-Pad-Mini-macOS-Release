/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026, OPPO Pad Mini (OPD2515) Native macOS Port contributors. All rights reserved. */
/* Zero-kernel-dependency Iris 4 HFI_PROP_SIGNAL_COLOR_INFO <-> V4L2 <-> ISO/MP4 colr(nclx) <-> Apple IOSurface color codec.
 * Shared by:
 *   - board/opd2515/package/qcom_iris/kernel/IrisMedia.cpp
 *   - board/opd2515/package/qcom_iris/kernel/VtHost.cpp
 *   - tests/iris_session_host_test.c (Gate C host unit tests) */
#ifndef QCOM_IRIS_COLOR_H
#define QCOM_IRIS_COLOR_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Linux V4L2 color enums (include/uapi/linux/videodev2.h) */
enum {
    QcomV4l2ColorspaceDefault   = 0,
    QcomV4l2ColorspaceSmpte170m = 1,
    QcomV4l2ColorspaceRec709    = 3,
    QcomV4l2ColorspaceBt2020    = 10,
    QcomV4l2ColorspaceDciP3     = 12,

    QcomV4l2XferDefault         = 0,
    QcomV4l2Xfer709             = 1,
    QcomV4l2XferSrgb            = 2,
    QcomV4l2XferSmpte2084       = 7,
    QcomV4l2XferHlg             = 9,

    QcomV4l2YcbcrDefault        = 0,
    QcomV4l2Ycbcr601            = 1,
    QcomV4l2Ycbcr709            = 2,
    QcomV4l2YcbcrBt2020         = 6,

    QcomV4l2QuantDefault        = 0,
    QcomV4l2QuantFullRange      = 1,
    QcomV4l2QuantLimRange       = 2,
};

/* ISO/IEC 23091-2 (CICP / H.264 / HEVC / AV1 / MP4 colr nclx / Qualcomm HFI_PROP_SIGNAL_COLOR_INFO) */
enum {
    QcomCicpPrimBt709      = 1,
    QcomCicpPrimUnspec     = 2,
    QcomCicpPrimSmpte170m  = 6,
    QcomCicpPrimBt2020     = 9,
    QcomCicpPrimSmpte432   = 12, /* Display P3 (D65) */

    QcomCicpXferBt709      = 1,
    QcomCicpXferUnspec     = 2,
    QcomCicpXferSmpte170m  = 6,
    QcomCicpXferSrgb       = 13,
    QcomCicpXferBt2020_10  = 14,
    QcomCicpXferBt2020_12  = 15,
    QcomCicpXferPq         = 16, /* SMPTE ST 2084 (HDR10) */
    QcomCicpXferHlg        = 18, /* ARIB STD-B67 (HLG) */

    QcomCicpMatrixBt709    = 1,
    QcomCicpMatrixUnspec   = 2,
    QcomCicpMatrixBt470bg  = 5,
    QcomCicpMatrixSmpte170 = 6,
    QcomCicpMatrixBt2020   = 9,
};

struct qcom_iris_color_v4l2 {
    uint32_t colorspace;
    uint8_t  ycbcr;
    uint8_t  quantization;
    uint8_t  xfer;
    uint8_t  valid;
};

struct qcom_iris_apple_color {
    const char *ycbcr_matrix;      /* IOSurfaceYCbCrMatrix or NULL */
    const char *color_primaries;   /* IOSurfaceColorPrimaries or NULL */
    const char *transfer_function; /* IOSurfaceTransferFunction or NULL */
    bool        full_range;
    bool        valid;
};

/* Unpack HFI_PROP_SIGNAL_COLOR_INFO (0x03000155) per Linux iris_hfi_gen2_response.c:
 *   bits[7:0]   = matrix_coeffs (CICP)
 *   bits[15:8]  = transfer_characteristics (CICP)
 *   bits[23:16] = colour_primaries (CICP)
 *   bit 24      = colour_description_present_flag
 *   bit 25      = video_full_range_flag */
static inline struct qcom_iris_color_v4l2 qcom_iris_hfi_color_to_v4l2(uint32_t color_info) {
    struct qcom_iris_color_v4l2 out = {0, 0, 0, 0, 0};
    const uint32_t matrix    = color_info & 0xffu;
    const uint32_t transfer  = (color_info >> 8) & 0xffu;
    const uint32_t primaries = (color_info >> 16) & 0xffu;
    const bool described     = ((color_info >> 24) & 1u) != 0u;
    const bool full_range    = ((color_info >> 25) & 1u) != 0u;

    if (full_range) out.quantization = QcomV4l2QuantFullRange;
    else if (color_info != 0u) out.quantization = QcomV4l2QuantLimRange;

    if (!described && primaries == 0u && transfer == 0u && matrix == 0u) {
        out.valid = full_range ? 1u : 0u;
        return out;
    }

    switch (primaries) {
    case QcomCicpPrimBt2020:    out.colorspace = QcomV4l2ColorspaceBt2020; break;
    case QcomCicpPrimSmpte432:  out.colorspace = QcomV4l2ColorspaceDciP3; break;
    case QcomCicpPrimBt709:     out.colorspace = QcomV4l2ColorspaceRec709; break;
    case QcomCicpPrimSmpte170m: out.colorspace = QcomV4l2ColorspaceSmpte170m; break;
    default:                    out.colorspace = QcomV4l2ColorspaceDefault; break;
    }

    switch (transfer) {
    case QcomCicpXferPq:        out.xfer = QcomV4l2XferSmpte2084; break;
    case QcomCicpXferHlg:       out.xfer = QcomV4l2XferHlg; break;
    case QcomCicpXferSrgb:      out.xfer = QcomV4l2XferSrgb; break;
    case QcomCicpXferBt709:
    case QcomCicpXferSmpte170m:
    case QcomCicpXferBt2020_10:
    case QcomCicpXferBt2020_12: out.xfer = QcomV4l2Xfer709; break;
    default:                    out.xfer = QcomV4l2XferDefault; break;
    }

    switch (matrix) {
    case QcomCicpMatrixBt2020:    out.ycbcr = QcomV4l2YcbcrBt2020; break;
    case QcomCicpMatrixBt709:     out.ycbcr = QcomV4l2Ycbcr709; break;
    case QcomCicpMatrixBt470bg:
    case QcomCicpMatrixSmpte170:  out.ycbcr = QcomV4l2Ycbcr601; break;
    default:                      out.ycbcr = QcomV4l2YcbcrDefault; break;
    }

    out.valid = (out.colorspace || out.xfer || out.ycbcr || out.quantization) ? 1u : 0u;
    return out;
}

/* Convert CICP (e.g. MP4 colr/nclx) to V4L2 color tuple */
static inline struct qcom_iris_color_v4l2 qcom_iris_cicp_to_v4l2(uint16_t primaries, uint16_t transfer,
                                                                 uint16_t matrix, bool full_range) {
    const uint32_t packed = (matrix & 0xffu) | ((transfer & 0xffu) << 8) |
                            ((primaries & 0xffu) << 16) | (1u << 24) |
                            (full_range ? (1u << 25) : 0u);
    return qcom_iris_hfi_color_to_v4l2(packed);
}

/* Map V4L2 color tuple to CoreVideo / IOSurfaceProperties string constants (macOS 27) */
static inline struct qcom_iris_apple_color qcom_iris_v4l2_to_apple_color(uint32_t colorspace, uint8_t ycbcr,
                                                                         uint8_t xfer, uint8_t quantization) {
    struct qcom_iris_apple_color a = {NULL, NULL, NULL, false, false};
    a.full_range = (quantization == QcomV4l2QuantFullRange);

    switch (colorspace) {
    case QcomV4l2ColorspaceBt2020:    a.color_primaries = "ITU_R_2020"; break;
    case QcomV4l2ColorspaceDciP3:     a.color_primaries = "P3_D65"; break;
    case QcomV4l2ColorspaceRec709:    a.color_primaries = "ITU_R_709_2"; break;
    case QcomV4l2ColorspaceSmpte170m: a.color_primaries = "SMPTE_C"; break;
    default: break;
    }

    switch (ycbcr) {
    case QcomV4l2YcbcrBt2020: a.ycbcr_matrix = "ITU_R_2020"; break;
    case QcomV4l2Ycbcr709:    a.ycbcr_matrix = "ITU_R_709_2"; break;
    case QcomV4l2Ycbcr601:    a.ycbcr_matrix = "ITU_R_601_4"; break;
    default: break;
    }

    switch (xfer) {
    case QcomV4l2XferSmpte2084: a.transfer_function = "SMPTE_ST_2084_PQ"; break;
    case QcomV4l2XferHlg:       a.transfer_function = "ITU_R_2100_HLG"; break;
    case QcomV4l2XferSrgb:      a.transfer_function = "IEC_sRGB"; break;
    case QcomV4l2Xfer709:       a.transfer_function = "ITU_R_709_2"; break;
    default: break;
    }

    a.valid = (a.ycbcr_matrix != NULL || a.color_primaries != NULL ||
               a.transfer_function != NULL || a.full_range);
    return a;
}

/* Select CoreVideo FourCC ('x420'/'xf20' for 10-bit, '420v'/'420f' for 8-bit) */
static inline uint32_t qcom_iris_apple_pixel_format(bool ten_bit, bool full_range) {
    if (ten_bit) {
        return full_range ? 0x78663230u /* 'xf20' */ : 0x78343230u /* 'x420' */;
    }
    return full_range ? 0x34323066u /* '420f' */ : 0x34323076u /* '420v' */;
}

#ifdef __cplusplus
}
#endif

#endif /* QCOM_IRIS_COLOR_H */
