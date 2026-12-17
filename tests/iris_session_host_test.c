/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Gate C real-source Mac host ASan+UBSan unit test for Iris 4 (vpu40_1v)
 * AV1/VP9 decode & H.264/HEVC encode buffer sizing + HFI Gen2 session state machine.
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "QcomIrisBuffers.h"
#include "QcomIrisColor.h"
#include "QcomIrisHfi.h"
#include "QcomIrisSession.h"

struct mock_ctx {
    uint32_t sent_pkts;
    uint32_t saw_codec;
    bool saw_partial_buf;
    bool saw_av1_fg;
    bool saw_av1_sb;
    bool saw_prefix_sps_pps;
    uint32_t alloc_cnt;
    uint32_t release_cnt;
    uint64_t next_iova;
    uint32_t out_done_cnt;
    bool last_out_err;
    uint32_t last_out_size;
};

static void mock_out_done(void *c, struct qcom_iris_session *s, const struct qcom_iris_frame *f) {
    (void)s;
    struct mock_ctx *m = (struct mock_ctx *)c;
    m->out_done_cnt++;
    m->last_out_err = f->error;
    m->last_out_size = f->data_size;
}

static int mock_send(void *c, const void *msg, uint32_t size) {
    struct mock_ctx *m = (struct mock_ctx *)c;
    assert(size >= sizeof(struct qcom_iris_hfi_header));
    m->sent_pkts++;
    for (const struct qcom_iris_hfi_packet *p = qcom_iris_hfi_next(msg, NULL); p;
         p = qcom_iris_hfi_next(msg, p)) {
        if (p->type == HFI_PROP_CODEC && p->size >= sizeof(*p) + 4) {
            m->saw_codec = p->payload[0];
        } else if (p->type == HFI_PROP_AV1_FILM_GRAIN_PRESENT) {
            m->saw_av1_fg = true;
        } else if (p->type == HFI_PROP_AV1_SUPER_BLOCK_ENABLED) {
            m->saw_av1_sb = true;
        } else if (p->type == HFI_PROP_SEQ_HEADER_MODE && p->size >= sizeof(*p) + 4) {
            if (p->payload[0] == HFI_SEQ_HEADER_PREFIX_WITH_SYNC_FRAME) {
                m->saw_prefix_sps_pps = true;
            }
        } else if (p->type == HFI_CMD_BUFFER && p->size >= sizeof(*p) + sizeof(struct qcom_iris_hfi_buffer)) {
            struct qcom_iris_hfi_buffer b;
            memcpy(&b, p->payload, sizeof(b));
            if (b.type == HFI_BUFFER_PARTIAL_DATA) {
                m->saw_partial_buf = true;
            }
        }
    }
    return 0;
}

static int mock_alloc(void *c, uint32_t bytes, uint64_t *addr, void **handle) {
    struct mock_ctx *m = (struct mock_ctx *)c;
    assert(bytes > 0);
    m->alloc_cnt++;
    *addr = m->next_iova;
    *handle = (void *)(uintptr_t)m->next_iova;
    m->next_iova += (uint64_t)((bytes + 4095u) & ~4095u);
    return 0;
}

static void mock_release(void *c, void *handle) {
    struct mock_ctx *m = (struct mock_ctx *)c;
    assert(handle != NULL);
    m->release_cnt++;
}

static bool mock_wait(void *c, struct qcom_iris_session *s, unsigned ms) {
    (void)c; (void)ms;
    s->responded = true;
    return true;
}

static void test_iris4_buffers(void) {
    /* 1. AV1 1080p & 4K decode buffers */
    struct qcom_iris_buffer_query av1 = {
        .encoder = false, .codec = QcomIrisCodecAv1,
        .src_width = 1920, .src_height = 1088, .dst_width = 1920, .dst_height = 1088,
        .crop_width = 1920, .crop_height = 1080, .output_min_count = 11,
        .num_vpp_pipe = 1, .max_mbpf = (8192u * 4352u) / 256u, .stage = 2,
    };
    assert(qcom_iris_buffer_size(&av1, QcomIrisBufPersist) >= 0x1ed800u);
    assert(qcom_iris_buffer_size(&av1, QcomIrisBufPartial) > 0u);
    assert(qcom_iris_buffer_size(&av1, QcomIrisBufLine) > 0u);
    assert(qcom_iris_buffer_size(&av1, QcomIrisBufComv) > 0u);
    assert(qcom_iris_buffer_count(&av1, QcomIrisBufNonComv) == 0u);
    assert(qcom_iris_buffer_count(&av1, QcomIrisBufPartial) == 1u);

    /* 2. VP9 4K decode buffers */
    struct qcom_iris_buffer_query vp9 = av1;
    vp9.codec = QcomIrisCodecVp9;
    vp9.src_width = 3840; vp9.src_height = 2176; vp9.dst_width = 3840; vp9.dst_height = 2176;
    vp9.output_min_count = 9;
    assert(qcom_iris_buffer_size(&vp9, QcomIrisBufPersist) >= 0x1158f00u);
    assert(qcom_iris_buffer_size(&vp9, QcomIrisBufLine) > 0u);

    /* 3. H.264 & HEVC 1080p encoder buffers (verifies VPU4x enc_line fix!) */
    for (int i = 0; i < 2; ++i) {
        struct qcom_iris_buffer_query enc = {
            .encoder = true,
            .codec = (i == 0) ? QcomIrisCodecH264 : QcomIrisCodecHevc,
            .src_width = 1920, .src_height = 1088,
            .dst_width = 1920, .dst_height = 1088,
            .crop_width = 1920, .crop_height = 1080,
            .num_vpp_pipe = 1, .max_mbpf = (8192u * 4352u) / 256u,
            .stage = 2, .bitrate_mode = 0, .frame_rc = 1,
        };
        assert(qcom_iris_buffer_size(&enc, QcomIrisBufInput) > 0u);
        assert(qcom_iris_buffer_size(&enc, QcomIrisBufOutput) > 0u);
        assert(qcom_iris_buffer_size(&enc, QcomIrisBufLine) > 0u);
        assert(qcom_iris_buffer_size(&enc, QcomIrisBufBin) > 0u);
        assert(qcom_iris_buffer_size(&enc, QcomIrisBufComv) > 0u);
        assert(qcom_iris_buffer_size(&enc, QcomIrisBufArp) > 0u);
    }
}

static void test_av1_and_vp9_sessions(void) {
    /* AV1 decode session */
    struct mock_ctx mc = { .next_iova = 0x10000000ULL };
    struct qcom_iris_session_ops ops = {
        .context = &mc, .send = mock_send, .allocate = mock_alloc, .release = mock_release, .wait = mock_wait,
    };
    uint32_t hid = 1, pid = 1;
    struct qcom_iris_session s;
    qcom_iris_session_init(&s, &ops, &hid, &pid, 1, false, QcomIrisCodecAv1, 1);
    assert(qcom_iris_session_open(&s) == 0);
    assert(mc.saw_codec == HFI_CODEC_DECODE_AV1);
    assert(qcom_iris_decoder_set_format(&s, 1920, 1080) == 0);
    assert(qcom_iris_decoder_start_input(&s) == 0);
    assert(mc.saw_partial_buf);
    assert(mc.saw_av1_fg && mc.saw_av1_sb);
    assert(qcom_iris_session_close(&s) == 0);
    assert(mc.alloc_cnt == mc.release_cnt);

    /* VP9 decode session must NOT send PARTIAL_DATA */
    memset(&mc, 0, sizeof(mc));
    mc.next_iova = 0x20000000ULL;
    qcom_iris_session_init(&s, &ops, &hid, &pid, 2, false, QcomIrisCodecVp9, 1);
    assert(qcom_iris_session_open(&s) == 0);
    assert(mc.saw_codec == HFI_CODEC_DECODE_VP9);
    assert(qcom_iris_decoder_set_format(&s, 1280, 720) == 0);
    assert(qcom_iris_decoder_start_input(&s) == 0);
    assert(!mc.saw_partial_buf);
    assert(qcom_iris_session_close(&s) == 0);
    assert(mc.alloc_cnt == mc.release_cnt);
}

static void test_encoder_sessions(void) {
    const enum qcom_iris_codec cs[2] = { QcomIrisCodecH264, QcomIrisCodecHevc };
    const uint32_t expected[2] = { HFI_CODEC_ENCODE_AVC, HFI_CODEC_ENCODE_HEVC };
    for (int i = 0; i < 2; ++i) {
        struct mock_ctx mc = { .next_iova = 0x30000000ULL };
        struct qcom_iris_session_ops ops = {
            .context = &mc, .send = mock_send, .allocate = mock_alloc, .release = mock_release, .wait = mock_wait,
        };
        uint32_t hid = 1, pid = 1;
        struct qcom_iris_session s;
        qcom_iris_session_init(&s, &ops, &hid, &pid, (uint32_t)(10 + i), true, cs[i], 1);
        assert(qcom_iris_session_open(&s) == 0);
        assert(mc.saw_codec == expected[i]);
        /* Tightly-packed 640x360 must be rejected; 128B/32-row aligned 640x384 accepted */
        assert(qcom_iris_encoder_set_format(&s, 640, 360, 640, 360, 30) != 0);
        assert(qcom_iris_encoder_set_format(&s, 640, 360, 640, 384, 30) == 0);
        assert(qcom_iris_session_set_cap(&s, QcomIrisCapHeaderMode, 1) == 0);
        assert(qcom_iris_session_set_cap(&s, QcomIrisCapPrependSpsPpsToIdr, 1) == 0);
        assert(qcom_iris_encoder_start_input(&s) == 0);
        assert(qcom_iris_encoder_start_output(&s) == 0);
        assert(mc.saw_prefix_sps_pps);
        assert(qcom_iris_session_queue_input(&s, 0, 0x40000000ULL, 640 * 384 * 3 / 2, 0, 640 * 384 * 3 / 2, 1000, 0) == 0);
        assert(qcom_iris_session_queue_output(&s, 0, 0x41000000ULL, 512 * 1024) == 0);
        assert(qcom_iris_encoder_drain(&s) == 0);
        assert(qcom_iris_session_close(&s) == 0);
        assert(mc.alloc_cnt == mc.release_cnt);
    }
}

static void test_av1_noshow_handling(void) {
    /* Verify AV1 hidden reference frames (HFI_GEN2_PICTURE_NOSHOW, data_size=0) do NOT set f.error,
     * while real DATA_CORRUPT errors on AV1 and empty output buffers on H.264 STILL set f.error. */
    struct mock_ctx mc = { .next_iova = 0x30000000ULL };
    struct qcom_iris_session_ops ops = {
        .context = &mc, .send = mock_send, .allocate = mock_alloc,
        .release = mock_release, .wait = mock_wait, .output_done = mock_out_done,
    };
    uint32_t hid = 1, pid = 1;
    struct qcom_iris_session s;
    qcom_iris_session_init(&s, &ops, &hid, &pid, 20, false, QcomIrisCodecAv1, 1);
    s.state = QcomIrisStreaming;

    uint8_t msg[256];
    struct qcom_iris_hfi_writer w;
    uint32_t pic_noshow = HFI_GEN2_PICTURE_NOSHOW;
    struct qcom_iris_hfi_buffer b = {0};
    b.type = HFI_BUFFER_RAW;
    b.index = 0;
    b.base_address = 0x40000000ULL;
    b.buffer_size = 640 * 384 * 3 / 2;
    b.data_size = 0;
    b.timestamp = 1;

    /* 1. AV1 hidden NOSHOW sub-frame -> error MUST be false */
    qcom_iris_hfi_begin(&w, msg, sizeof(msg), 20, 1);
    qcom_iris_hfi_add(&w, HFI_PROP_PICTURE_TYPE, HFI_FW_FLAGS_SUCCESS, HFI_PAYLOAD_U32, HFI_PORT_RAW, 1, &pic_noshow, 4);
    qcom_iris_hfi_add(&w, HFI_CMD_BUFFER, HFI_FW_FLAGS_SUCCESS, HFI_PAYLOAD_STRUCTURE, HFI_PORT_RAW, 2, &b, sizeof(b));
    assert(w.ok);
    qcom_iris_session_handle(&s, msg);
    assert(mc.out_done_cnt == 1);
    assert(mc.last_out_err == false);
    assert(mc.last_out_size == 0);

    /* 2. AV1 DATA_CORRUPT even with NOSHOW -> error MUST be true */
    qcom_iris_hfi_begin(&w, msg, sizeof(msg), 20, 2);
    qcom_iris_hfi_add(&w, HFI_INFO_DATA_CORRUPT, HFI_FW_FLAGS_SUCCESS, HFI_PAYLOAD_NONE, HFI_PORT_RAW, 3, NULL, 0);
    qcom_iris_hfi_add(&w, HFI_PROP_PICTURE_TYPE, HFI_FW_FLAGS_SUCCESS, HFI_PAYLOAD_U32, HFI_PORT_RAW, 4, &pic_noshow, 4);
    qcom_iris_hfi_add(&w, HFI_CMD_BUFFER, HFI_FW_FLAGS_SUCCESS, HFI_PAYLOAD_STRUCTURE, HFI_PORT_RAW, 5, &b, sizeof(b));
    assert(w.ok);
    qcom_iris_session_handle(&s, msg);
    assert(mc.out_done_cnt == 2);
    assert(mc.last_out_err == true);

    /* 3. H.264 empty output buffer (not LAST) -> error MUST still be true */
    qcom_iris_session_init(&s, &ops, &hid, &pid, 21, false, QcomIrisCodecH264, 1);
    s.state = QcomIrisStreaming;
    qcom_iris_hfi_begin(&w, msg, sizeof(msg), 21, 3);
    qcom_iris_hfi_add(&w, HFI_CMD_BUFFER, HFI_FW_FLAGS_SUCCESS, HFI_PAYLOAD_STRUCTURE, HFI_PORT_RAW, 6, &b, sizeof(b));
    assert(w.ok);
    qcom_iris_session_handle(&s, msg);
    assert(mc.out_done_cnt == 3);
    assert(mc.last_out_err == true);
}

static void test_hdr_color_metadata(void) {
    /* HDR10: BT.2020 primaries (9), PQ ST.2084 transfer (16), BT.2020 matrix (9), described=1, limited=0 */
    const uint32_t hdr10_hfi = (9u) | (16u << 8) | (9u << 16) | (1u << 24);
    struct qcom_iris_color_v4l2 v = qcom_iris_hfi_color_to_v4l2(hdr10_hfi);
    assert(v.valid == 1);
    assert(v.colorspace == QcomV4l2ColorspaceBt2020);
    assert(v.xfer == QcomV4l2XferSmpte2084);
    assert(v.ycbcr == QcomV4l2YcbcrBt2020);
    assert(v.quantization == QcomV4l2QuantLimRange);

    struct qcom_iris_apple_color ac = qcom_iris_v4l2_to_apple_color(v.colorspace, v.ycbcr, v.xfer, v.quantization);
    assert(ac.valid && !ac.full_range);
    assert(strcmp(ac.ycbcr_matrix, "ITU_R_2020") == 0);
    assert(strcmp(ac.color_primaries, "ITU_R_2020") == 0);
    assert(strcmp(ac.transfer_function, "SMPTE_ST_2084_PQ") == 0);
    assert(qcom_iris_apple_pixel_format(true, ac.full_range) == 0x78343230u); /* 'x420' */

    /* HLG full-range: BT.2020 (9) + ARIB STD-B67 HLG (18) + BT.2020 (9) + full_range=1 */
    struct qcom_iris_color_v4l2 hlg = qcom_iris_cicp_to_v4l2(9, 18, 9, true);
    struct qcom_iris_apple_color ah = qcom_iris_v4l2_to_apple_color(hlg.colorspace, hlg.ycbcr, hlg.xfer, hlg.quantization);
    assert(ah.valid && ah.full_range);
    assert(strcmp(ah.transfer_function, "ITU_R_2100_HLG") == 0);
    assert(qcom_iris_apple_pixel_format(true, ah.full_range) == 0x78663230u);  /* 'xf20' */
    assert(qcom_iris_apple_pixel_format(false, ah.full_range) == 0x34323066u); /* '420f' */

    /* Display P3 D65 (12) + sRGB (13) + BT.709 (1), video range */
    struct qcom_iris_color_v4l2 p3 = qcom_iris_cicp_to_v4l2(12, 13, 1, false);
    struct qcom_iris_apple_color ap = qcom_iris_v4l2_to_apple_color(p3.colorspace, p3.ycbcr, p3.xfer, p3.quantization);
    assert(ap.valid && !ap.full_range);
    assert(strcmp(ap.color_primaries, "P3_D65") == 0);
    assert(strcmp(ap.transfer_function, "IEC_sRGB") == 0);
    assert(strcmp(ap.ycbcr_matrix, "ITU_R_709_2") == 0);
    assert(qcom_iris_apple_pixel_format(false, ap.full_range) == 0x34323076u); /* '420v' */
}

int main(void) {
    test_iris4_buffers();
    test_av1_and_vp9_sessions();
    test_encoder_sessions();
    test_av1_noshow_handling();
    test_hdr_color_metadata();
    printf("PASS: iris_session_host_test (Iris4 VPU4x AV1/VP9 dec + NOSHOW + HDR color metadata + H264/HEVC enc + ASan/UBSan)\n");
    return 0;
}
