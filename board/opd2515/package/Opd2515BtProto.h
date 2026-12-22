/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * OPPO Pad Mini (OPD2515 / SM8845P): Zero-kernel-dependency Bluetooth H4 / QCA IBS /
 * Orne NVM / macOS 27.3 bluetoothd HCI shim & BLE peripheral assist protocol engine.
 *
 * Shared directly between Opd2515Bluetooth.c (XNU kernel) and tests/bt_host_test.cpp
 * (Mac host ASan+UBSan Gate C suite) — single source of truth, zero duplicated logic.
 */
#ifndef OPD2515_BT_PROTO_H
#define OPD2515_BT_PROTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OPD_BT_FIFO_SZ          16384u
#define OPD_BT_PKT_MAX          4400u
#define OPD_BT_LE_HANDLES_MAX   8u
#define OPD_BT_LERDY_LINKS_MAX  8u
#define OPD_BT_LESEC_LINKS_MAX  4u
#define OPD_BT_STRAY_SAMPLE_MAX 16u
#define OPD_BT_VSC_SLOTS        64u
#define OPD_BT_ERR_SLOTS        32u

#define OPD_BT_IBS_WAKE_ACK     0xfcu
#define OPD_BT_IBS_WAKE_IND     0xfdu
#define OPD_BT_IBS_SLEEP_IND    0xfeu

#define OPD_BT_IBS_IDLE_MS      2000u
#define OPD_BT_IBS_RETRY_MS     100u
#define OPD_BT_IBS_MAX_RETRIES  3u

/* ATT client requests that take a response (Core 5.4 Vol 3 Part F 3.4.8) */
#define OPD_BT_ATT_REQ_MASK \
    ((1ULL << 0x02) | (1ULL << 0x04) | (1ULL << 0x06) | (1ULL << 0x08) | \
     (1ULL << 0x0a) | (1ULL << 0x0c) | (1ULL << 0x0e) | (1ULL << 0x10) | \
     (1ULL << 0x12) | (1ULL << 0x16) | (1ULL << 0x18) | (1ULL << 0x20))
#define OPD_BT_ATT_RSP_MASK ((OPD_BT_ATT_REQ_MASK << 1) | (1ULL << 0x01))

static inline uint16_t opd_bt_rd16(const uint8_t *p) {
    return (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8));
}

/* ---- 1. Orne NVM TLV read-only iterator & patcher (Type 2 or Type 4 wrapper) ---- */
typedef void (*OpdBtNvmTagCb)(void *ctx, uint32_t idx, uint16_t tag_id,
                              const uint8_t *data, uint16_t len);

static inline bool opd_bt_nvm_is_audio_tag(uint16_t tag_id) {
    return tag_id == 16u || tag_id == 17u || tag_id == 27u || tag_id == 28u ||
           tag_id == 36u || tag_id == 44u || tag_id == 83u || tag_id == 113u ||
           tag_id == 133u;
}

static inline uint32_t opd_bt_iter_orne_nvm(const uint8_t *nv, uint32_t sz,
                                            uint8_t *out_wrap_type,
                                            OpdBtNvmTagCb cb, void *ctx) {
    if (out_wrap_type) *out_wrap_type = 0u;
    if (!nv || sz < 8u) return 0u;
    uint32_t type = nv[0];
    uint32_t len = (uint32_t)nv[1] | ((uint32_t)nv[2] << 8) | ((uint32_t)nv[3] << 16);
    uint32_t idx = 4u;
    if (out_wrap_type) *out_wrap_type = (uint8_t)type;
    if (type == 4u) {
        if (sz < 12u) return 0u;
        type = nv[4];
        len = (uint32_t)nv[5] | ((uint32_t)nv[6] << 8) | ((uint32_t)nv[7] << 16);
        idx = 8u;
    }
    if (type != 2u || len > sz - idx) return 0u;

    uint32_t end = idx + len;
    uint32_t count = 0u;
    for (uint32_t p = idx; end >= p && (end - p) >= 12u; ) {
        uint16_t tid = opd_bt_rd16(nv + p);
        uint16_t tlen = opd_bt_rd16(nv + p + 2u);
        if ((uint32_t)tlen > end - p - 12u) break;
        if (cb) cb(ctx, count, tid, nv + p + 12u, tlen);
        count++;
        p += 12u + (uint32_t)tlen;
    }
    return count;
}

/*
 * Rampatch container choice across bring-up attempts. WCN7750 ROMs differ in which
 * ornbtfw10 container (.tlv or .mbn) they accept, and report it in the download
 * Command Complete. A non-zero status there selects the other container for the next
 * attempt and grants one extra attempt; timeouts and transport errors retry the same one.
 */
typedef struct {
    bool     use_mbn;
    bool     start_mbn;
    uint32_t attempts;
    uint32_t budget;
} OpdBtFwRetry;

static inline void opd_bt_fw_retry_init(OpdBtFwRetry *r, bool use_mbn) {
    r->use_mbn = use_mbn;
    r->start_mbn = use_mbn;
    r->attempts = 0u;
    r->budget = 2u;
}

static inline bool opd_bt_fw_rejected(bool cc_found, int cc_status) {
    return cc_found && cc_status > 0;
}

/* Record a failed attempt. Returns true if another one is due; otherwise restores the initial choice. */
static inline bool opd_bt_fw_retry_failed(OpdBtFwRetry *r, bool rejected) {
    r->attempts++;
    if (rejected) {
        r->budget = 3u;
        r->use_mbn = !r->use_mbn;
    }
    if (r->attempts < r->budget) return true;
    r->use_mbn = r->start_mbn;
    return false;
}

static inline uint32_t opd_bt_patch_orne_nvm(uint8_t *nv, uint32_t sz,
                                             bool enable_ibs, bool enable_sleep,
                                             uint8_t baud_code, const uint8_t mac_msb[6]) {
    if (!nv || sz < 8u) return 0u;
    uint32_t type = nv[0];
    uint32_t len = (uint32_t)nv[1] | ((uint32_t)nv[2] << 8) | ((uint32_t)nv[3] << 16);
    uint32_t idx = 4u;
    if (type == 4u) {
        if (sz < 12u) return 0u;
        type = nv[4];
        len = (uint32_t)nv[5] | ((uint32_t)nv[6] << 8) | ((uint32_t)nv[7] << 16);
        idx = 8u;
    }
    if (type != 2u || len > sz - idx) return 0u;

    uint32_t end = idx + len;
    uint32_t patched = 0u;
    for (uint32_t p = idx; p + 12u <= end; ) {
        uint16_t tid = opd_bt_rd16(nv + p);
        uint16_t tlen = opd_bt_rd16(nv + p + 2u);
        if ((uint32_t)tlen > end - p - 12u) break;
        uint8_t *d = nv + p + 12u;
        if (tid == 17u && tlen >= 3u) {
            if (enable_ibs) d[0] |= 0x80u;
            else            d[0] &= 0x7fu;
            d[1] = baud_code;
            patched |= 1u;
        } else if (tid == 27u && tlen >= 1u) {
            if (enable_sleep) d[0] |= 0x01u;
            else              d[0] &= (uint8_t)~0x01u;
            patched |= 2u;
        } else if (tid == 2u && tlen == 6u && mac_msb != NULL) {
            for (unsigned i = 0; i < 6u; ++i) d[i] = mac_msb[5u - i];
            patched |= 4u;
        }
        p += 12u + (uint32_t)tlen;
    }
    return patched;
}

/* Optional Tag 28 (0x001C) patch matching WCN6855/WCN7850 PC/HCI NVM (02 02 -> 01 01) */
static inline bool opd_bt_patch_orne_nvm_tag28_hci(uint8_t *nv, uint32_t sz) {
    if (!nv || sz < 8u) return false;
    uint32_t type = nv[0];
    uint32_t len = (uint32_t)nv[1] | ((uint32_t)nv[2] << 8) | ((uint32_t)nv[3] << 16);
    uint32_t idx = 4u;
    if (type == 4u) {
        if (sz < 12u) return false;
        type = nv[4];
        len = (uint32_t)nv[5] | ((uint32_t)nv[6] << 8) | ((uint32_t)nv[7] << 16);
        idx = 8u;
    }
    if (type != 2u || len > sz - idx) return false;
    uint32_t end = idx + len;
    for (uint32_t p = idx; end >= p && (end - p) >= 12u; ) {
        uint16_t tid = opd_bt_rd16(nv + p);
        uint16_t tlen = opd_bt_rd16(nv + p + 2u);
        if ((uint32_t)tlen > end - p - 12u) break;
        if (tid == 28u && tlen >= 2u) {
            nv[p + 12u] = 0x01u;
            nv[p + 13u] = 0x01u;
            return true;
        }
        p += 12u + (uint32_t)tlen;
    }
    return false;
}

/*
 * Translate legacy HCI_Setup_Synchronous_Connection (0x0428, 21B) into
 * HCI_Enhanced_Setup_Synchronous_Connection (0x043D, 63B) with explicit
 * Input_Data_Path=0x00 (HCI) and Output_Data_Path=0x00 (HCI) per Core 5.4 §7.1.45.
 *
 * sco_mode:
 *   1 / 3 = On-chip mSBC (air=0x05) <-> 16kHz 16-bit Linear PCM (host=0x04, 32000 B/s)
 *           for WBS/mSBC, or CVSD (air=0x02) <-> 8kHz Linear PCM (16000 B/s) for NBS
 *           (matches macOS bluetoothd HFPSendThread which expects Linear PCM over HCI!).
 *   2     = Transparent passthrough (air=0x03, host=0x03, 8000 B/s) for raw mSBC debug.
 *   4     = Force CVSD (air=0x02) <-> 8kHz 16-bit Linear PCM (host=0x04, 16000 B/s).
 */
static inline uint32_t opd_bt_build_enh_sco_from_0428(const uint8_t *in, uint32_t in_len,
                                                      bool wbs_hint, uint8_t sco_mode,
                                                      uint8_t out[63]) {
    if (!in || !out || in_len < 21u || in[0] != 0x01u ||
        opd_bt_rd16(in + 1u) != 0x0428u || in[3] != 17u) {
        return 0u;
    }
    uint16_t vs = opd_bt_rd16(in + 16u);
    bool is_wbs = (((vs & 0x0003u) == 0x0003u) || wbs_hint) && (sco_mode != 4u);
    bool transparent_hci = is_wbs && (sco_mode == 2u);
    memset(out, 0, 63u);
    out[0] = 0x01u;
    out[1] = 0x3du; /* 0x043D Enhanced_Setup_Synchronous_Connection */
    out[2] = 0x04u;
    out[3] = 59u;
    /* Connection_Handle (2B) + Tx/Rx Bandwidth (8B) */
    memcpy(out + 4u, in + 4u, 10u);
    /* Air Coding Format: 0x05=mSBC (on-chip codec), 0x03=Transparent, 0x02=CVSD */
    uint8_t airFmt = transparent_hci ? 0x03u : (is_wbs ? 0x05u : 0x02u);
    out[14] = airFmt;
    out[19] = airFmt;
    /* Tx & Rx Codec Frame Size: 60 bytes */
    out[24] = 60u;
    out[26] = 60u;
    /* Input & Output Bandwidth (host): 32000 B/s (16kHz 16-bit PCM), 8000 B/s (Transparent), 16000 B/s (8kHz CVSD PCM) */
    uint32_t hostBw = transparent_hci ? 8000u : (is_wbs ? 32000u : 16000u);
    out[28] = (uint8_t)(hostBw & 0xffu);       out[29] = (uint8_t)((hostBw >> 8) & 0xffu);
    out[32] = (uint8_t)(hostBw & 0xffu);       out[33] = (uint8_t)((hostBw >> 8) & 0xffu);
    /* Input & Output Coding Format (host): 0x03=Transparent, 0x04=Linear PCM */
    uint8_t hostFmt = transparent_hci ? 0x03u : 0x04u;
    out[36] = hostFmt;
    out[41] = hostFmt;
    /* Input & Output Coded Data Size: 8 bits Transparent, 16 bits Linear PCM */
    uint8_t dataBits = transparent_hci ? 8u : 16u;
    out[46] = dataBits;
    out[48] = dataBits;
    /* Input & Output PCM Data Format: 0x00 N/A (Transparent) or 0x02 2's complement (Linear PCM) */
    uint8_t pcmFmt = transparent_hci ? 0x00u : 0x02u;
    out[50] = pcmFmt;
    out[51] = pcmFmt;
    /* Input_Data_Path = 0x00 (HCI), Output_Data_Path = 0x00 (HCI) */
    out[54] = 0x00u;
    out[55] = 0x00u;
    /* Max_Latency (2B) */
    out[58] = in[14]; out[59] = in[15];
    /* Packet_Type (2B) */
    out[60] = in[19]; out[61] = in[20];
    /* Retransmission_Effort (1B) */
    out[62] = in[18];
    return 63u;
}

/* ---- 2. Symmetric QCA IBS state machine (separate TX & RX sleep directions) ---- */
typedef struct {
    bool     on;
    uint8_t  tx;           /* 0 = asleep, 1 = waking, 2 = awake */
    uint8_t  rx;           /* 0 = asleep, 1 = awake */
    uint8_t  _pad;
    uint32_t last_tx_ms;
    uint32_t wake_out;
    uint32_t wake_retry;
    uint32_t ack_in;
    uint32_t wake_in;
    uint32_t ack_out;
    uint32_t slp_in;
    uint32_t slp_out;
    uint32_t fallback_off;
    uint32_t max_wake_ms;
} OpdBtIbs;

typedef struct {
    void     (*tx1)(void *ctx, uint8_t b);
    bool     (*rx1)(void *ctx, uint8_t *out_b);
    void     (*feed_rx)(void *ctx, uint8_t b);
    uint32_t (*now_ms)(void *ctx);
    void     (*pause_us)(void *ctx, uint32_t us);
} OpdBtIbsOps;

static inline void opd_bt_ibs_reset(OpdBtIbs *s, bool arm, uint32_t now_ms) {
    memset(s, 0, sizeof(*s));
    s->on = arm;
    s->tx = 0u;
    s->rx = 0u;
    s->last_tx_ms = now_ms;
}

static inline void opd_bt_ibs_in(OpdBtIbs *s, const OpdBtIbsOps *ops, void *ctx, uint8_t b) {
    if (b == OPD_BT_IBS_WAKE_IND) {
        s->wake_in++;
        s->rx = 1u;
        if (ops && ops->tx1) ops->tx1(ctx, OPD_BT_IBS_WAKE_ACK);
        s->ack_out++;
    } else if (b == OPD_BT_IBS_SLEEP_IND) {
        s->slp_in++;
        s->rx = 0u;
    } else if (b == OPD_BT_IBS_WAKE_ACK) {
        s->ack_in++;
        if (s->tx == 1u) {
            s->tx = 2u;
            if (ops && ops->now_ms) s->last_tx_ms = ops->now_ms(ctx);
        }
    }
}

static inline bool opd_bt_ibs_wake(OpdBtIbs *s, const OpdBtIbsOps *ops, void *ctx) {
    if (!s->on) return true;
    uint32_t t0 = (ops && ops->now_ms) ? ops->now_ms(ctx) : 0u;
    if (s->tx == 2u) {
        s->last_tx_ms = t0;
        return true;
    }
    s->tx = 1u;
    for (uint32_t k = 0; k < OPD_BT_IBS_MAX_RETRIES && s->tx == 1u; ++k) {
        if (ops && ops->tx1) ops->tx1(ctx, OPD_BT_IBS_WAKE_IND);
        s->wake_out++;
        if (k > 0u) s->wake_retry++;
        uint32_t tk = (ops && ops->now_ms) ? ops->now_ms(ctx) : 0u;
        while (s->tx == 1u) {
            uint8_t b = 0u;
            if (ops && ops->rx1 && ops->rx1(ctx, &b)) {
                if (ops->feed_rx) ops->feed_rx(ctx, b);
                continue;
            }
            uint32_t now = (ops && ops->now_ms) ? ops->now_ms(ctx) : (tk + OPD_BT_IBS_RETRY_MS);
            if ((uint32_t)(now - tk) >= OPD_BT_IBS_RETRY_MS) break;
            if (ops && ops->pause_us) ops->pause_us(ctx, 20u);
        }
    }
    if (s->tx == 2u) {
        uint32_t now = (ops && ops->now_ms) ? ops->now_ms(ctx) : t0;
        uint32_t dt = (uint32_t)(now - t0);
        if (dt > s->max_wake_ms) s->max_wake_ms = dt;
        s->last_tx_ms = now;
        return true;
    }
    s->on = false;
    s->tx = 0u;
    s->fallback_off++;
    return false;
}

static inline void opd_bt_ibs_tick(OpdBtIbs *s, const OpdBtIbsOps *ops, void *ctx) {
    if (!s->on || s->tx != 2u || !ops || !ops->now_ms) return;
    uint32_t now = ops->now_ms(ctx);
    if ((uint32_t)(now - s->last_tx_ms) >= OPD_BT_IBS_IDLE_MS) {
        if (ops->tx1) ops->tx1(ctx, OPD_BT_IBS_SLEEP_IND);
        s->tx = 0u;
        s->slp_out++;
    }
}

    /* Transport TX circuit breaker & self-heal guard (pure state machine) */
#define OPD_BT_TXGUARD_TRIP_FAILS    3u
#define OPD_BT_TXGUARD_COOLDOWN_MS   3000u
#define OPD_BT_TXGUARD_MAX_AUTO      5u
#define OPD_BT_TXGUARD_BASE_TO_MS    250u
#define OPD_BT_TXGUARD_FAST_TO_MS    40u

typedef struct {
    uint32_t consec_fail;
    uint32_t total_fail;
    uint32_t trips;
    uint32_t recoveries;
    uint32_t consec_recoveries;
    uint32_t last_recover_ms;
    bool     wedged;
    bool     recover_pending;
    bool     hw_err_pending;
} OpdBtTxGuard;

static inline void opd_bt_txguard_init(OpdBtTxGuard *g) {
    memset(g, 0, sizeof(*g));
}

static inline void opd_bt_txguard_on_ok(OpdBtTxGuard *g) {
    g->consec_fail = 0u;
    g->consec_recoveries = 0u;
    g->wedged = false;
}

static inline bool opd_bt_txguard_on_fail(OpdBtTxGuard *g, uint32_t now_ms) {
    g->total_fail++;
    g->consec_fail++;
    if (!g->wedged && g->consec_fail >= OPD_BT_TXGUARD_TRIP_FAILS) {
        g->wedged = true;
        g->trips++;
        g->hw_err_pending = true;
        if (g->consec_recoveries < OPD_BT_TXGUARD_MAX_AUTO &&
            (g->last_recover_ms == 0u || (uint32_t)(now_ms - g->last_recover_ms) >= OPD_BT_TXGUARD_COOLDOWN_MS)) {
            g->recover_pending = true;
        }
        return true;
    }
    return false;
}

static inline bool opd_bt_txguard_should_skip_tx(const OpdBtTxGuard *g) {
    return g->wedged || g->recover_pending;
}

static inline uint32_t opd_bt_txguard_tx_timeout_ms(const OpdBtTxGuard *g, uint32_t tot_len) {
    uint32_t base = (g->consec_fail > 0u) ? OPD_BT_TXGUARD_FAST_TO_MS : OPD_BT_TXGUARD_BASE_TO_MS;
    return base + tot_len / 16u;
}

static inline bool opd_bt_txguard_take_hw_err(OpdBtTxGuard *g) {
    if (!g->hw_err_pending) return false;
    g->hw_err_pending = false;
    return true;
}

static inline bool opd_bt_txguard_on_fresh_client(OpdBtTxGuard *g, bool hw_ready, uint32_t now_ms) {
    if (!g->wedged && g->consec_fail == 0u && hw_ready) return false;
    if (g->last_recover_ms == 0u || (uint32_t)(now_ms - g->last_recover_ms) >= OPD_BT_TXGUARD_COOLDOWN_MS) {
        g->consec_recoveries = 0u;
        g->recover_pending = true;
        return true;
    }
    return false;
}

static inline void opd_bt_txguard_begin_recovery(OpdBtTxGuard *g, uint32_t now_ms) {
    g->recover_pending = false;
    g->hw_err_pending = false;
    g->wedged = false;
    g->consec_fail = 0u;
    g->last_recover_ms = now_ms ? now_ms : 1u;
    g->consec_recoveries++;
}

static inline void opd_bt_txguard_end_recovery(OpdBtTxGuard *g, bool ok) {
    if (ok) {
        g->recoveries++;
        g->consec_fail = 0u;
        g->wedged = false;
    } else {
        g->wedged = true;
    }
}

/* ---- 3. H4 framing helpers & stream framers ---- */
static inline uint32_t opd_bt_h4_hdr_len(uint8_t type) {
    switch (type) {
    case 0x01u: return 4u; /* CMD: 1 + op(2) + plen(1) */
    case 0x02u: return 5u; /* ACL: 1 + hdl(2) + dlen(2) */
    case 0x03u: return 4u; /* SCO: 1 + hdl(2) + dlen(1) */
    case 0x04u: return 3u; /* EVT: 1 + code(1) + plen(1) */
    case 0x05u: return 5u; /* ISO: 1 + hdl(2) + dlen14(2) */
    default:    return 0u;
    }
}

static inline uint32_t opd_bt_h4_pkt_len(const uint8_t *p, uint32_t n) {
    if (n == 0u) return 1u;
    uint32_t hdr = opd_bt_h4_hdr_len(p[0]);
    if (!hdr) return 0u;
    if (n < hdr) return hdr;
    switch (p[0]) {
    case 0x01u:
    case 0x03u:
        return 4u + (uint32_t)p[3];
    case 0x02u:
        return 5u + (uint32_t)opd_bt_rd16(p + 3u);
    case 0x04u:
        return 3u + (uint32_t)p[2];
    case 0x05u:
        return 5u + ((uint32_t)opd_bt_rd16(p + 3u) & 0x3fffu);
    default:
        return 0u;
    }
}

typedef struct {
    uint8_t *buf;
    uint32_t cap;
    uint32_t len;
    uint32_t need;
    uint32_t skip;
    uint32_t stray;
    uint32_t oversize;
} OpdBtHostFramer;

typedef struct {
    uint8_t *buf;
    uint32_t cap;
    uint32_t len;
    uint32_t need;
    uint32_t stray;
    uint32_t oversize;
    uint8_t  stray_sample[OPD_BT_STRAY_SAMPLE_MAX];
    uint32_t stray_sample_n;
} OpdBtChipFramer;

static inline void opd_bt_host_framer_init(OpdBtHostFramer *f, uint8_t *buf, uint32_t cap) {
    memset(f, 0, sizeof(*f));
    f->buf = buf;
    f->cap = cap;
}

static inline void opd_bt_host_framer_reset(OpdBtHostFramer *f) {
    f->len = f->need = f->skip = 0u;
}

static inline void opd_bt_chip_framer_init(OpdBtChipFramer *f, uint8_t *buf, uint32_t cap) {
    memset(f, 0, sizeof(*f));
    f->buf = buf;
    f->cap = cap;
}

static inline void opd_bt_chip_framer_reset(OpdBtChipFramer *f) {
    f->len = f->need = 0u;
}

static inline void opd_bt_host_feed_byte(OpdBtHostFramer *f, uint8_t b,
                                         void (*on_pkt)(void *ctx, uint8_t *p, uint32_t n),
                                         void *ctx) {
    if (f->skip != 0u) {
        f->skip--;
        return;
    }
    if (f->len == 0u) {
        if (b != 0x01u && b != 0x02u && b != 0x03u && b != 0x05u) {
            f->stray++;
            return;
        }
        f->buf[0] = b;
        f->len = 1u;
        f->need = opd_bt_h4_hdr_len(b);
        return;
    }
    if (f->len < f->cap) f->buf[f->len++] = b;
    uint32_t hdr = opd_bt_h4_hdr_len(f->buf[0]);
    if (f->len == hdr) {
        uint32_t want = opd_bt_h4_pkt_len(f->buf, f->len);
        if (want == 0u || want > f->cap) {
            f->oversize++;
            f->skip = (want > f->len) ? (want - f->len) : 0u;
            f->len = 0u;
            f->need = 0u;
            return;
        }
        f->need = want;
    }
    if (f->len >= hdr && f->len == f->need) {
        if (on_pkt) on_pkt(ctx, f->buf, f->len);
        f->len = 0u;
        f->need = 0u;
    }
}

static inline void opd_bt_chip_record_stray(OpdBtChipFramer *f, uint8_t b) {
    f->stray++;
    if (f->stray_sample_n < OPD_BT_STRAY_SAMPLE_MAX) {
        f->stray_sample[f->stray_sample_n++] = b;
    }
}

static inline void opd_bt_chip_feed_byte(OpdBtChipFramer *f, uint8_t b,
                                         void (*on_ibs)(void *ctx, uint8_t b),
                                         void (*on_pkt)(void *ctx, uint8_t *p, uint32_t n),
                                         void *ctx) {
    if (f->len == 0u) {
        if (b >= OPD_BT_IBS_WAKE_ACK && b <= OPD_BT_IBS_SLEEP_IND) {
            if (on_ibs) on_ibs(ctx, b);
            return;
        }
        if (b != 0x02u && b != 0x03u && b != 0x04u && b != 0x05u) {
            opd_bt_chip_record_stray(f, b);
            return;
        }
        f->buf[0] = b;
        f->len = 1u;
        f->need = opd_bt_h4_hdr_len(b);
        return;
    }
    if (f->len == 1u && f->buf[0] == 0x04u) {
        /* Standard HCI event codes 0x01..0x59 (incl. Encryption Change v2) + 0xFF vendor */
        if (b == 0x00u || (b > 0x59u && b != 0xffu)) {
            opd_bt_chip_record_stray(f, 0x04u);
            f->len = 0u;
            f->need = 0u;
            if (b >= OPD_BT_IBS_WAKE_ACK && b <= OPD_BT_IBS_SLEEP_IND) {
                if (on_ibs) on_ibs(ctx, b);
            } else {
                opd_bt_chip_record_stray(f, b);
            }
            return;
        }
    }
    if (f->len < f->cap) f->buf[f->len++] = b;
    uint32_t hdr = opd_bt_h4_hdr_len(f->buf[0]);
    if (f->len == hdr) {
        uint32_t want = opd_bt_h4_pkt_len(f->buf, f->len);
        if (want == 0u || want > f->cap) {
            f->oversize++;
            f->len = 0u;
            f->need = 0u;
            return;
        }
        f->need = want;
    }
    if (f->len >= hdr && f->len == f->need) {
        if (on_pkt) on_pkt(ctx, f->buf, f->len);
        f->len = 0u;
        f->need = 0u;
    }
}

/* ---- 4. Soft-rewrite return parameter length table (after status byte) ---- */
static inline int opd_bt_soft_ret_len(uint16_t op) {
    /* Read commands whose zero-filled return parameter length is known (Core 5.4) */
    switch (op) {
    case 0x0c5au: case 0x2007u: case 0x200fu: case 0x2029u: case 0x203bu:
        return 1;
    case 0x203au: case 0x204au:
        return 2;
    case 0x0c23u: case 0x2002u:
        return 3;
    case 0x2023u: case 0x204bu:
        return 4;
    case 0x1005u:
        return 7;
    case 0x2003u: case 0x201cu: case 0x202fu:
        return 8;
    /* Set / control commands with status-only Command Complete (0 return bytes after status) */
    case 0x0c01u: case 0x0c05u: case 0x0c0au: case 0x0c13u: case 0x0c14u: case 0x0c16u:
    case 0x0c18u: case 0x0c1au: case 0x0c1cu: case 0x0c1eu: case 0x0c20u: case 0x0c24u:
    case 0x0c26u: case 0x0c31u: case 0x0c33u: case 0x0c3au: case 0x0c43u: case 0x0c45u:
    case 0x0c47u: case 0x0c52u: case 0x0c56u: case 0x0c58u: case 0x0c5bu: case 0x0c63u:
    case 0x0c6du: case 0x0c79u: case 0x0c7au: case 0x0c81u: case 0x0c82u:
    case 0x2001u: case 0x2005u: case 0x2006u: case 0x2008u: case 0x2009u: case 0x200au:
    case 0x200bu: case 0x200cu: case 0x2010u: case 0x2011u: case 0x2012u: case 0x2022u:
    case 0x2024u: case 0x2027u: case 0x2028u: case 0x202bu: case 0x202du: case 0x202eu:
    case 0x2031u: case 0x2035u: case 0x2036u: case 0x2037u: case 0x2038u: case 0x2039u:
    case 0x203cu: case 0x203du: case 0x2041u: case 0x2042u: case 0x204du: case 0x204eu:
    case 0x2063u: case 0x2074u: case 0x207du:
        return 0;
    default:
        return -1;
    }
}

/* ---- 5. macOS 27.3 bluetoothd HCI engine (shims + lerdy + lesec) ---- */
typedef struct {
    uint32_t h1;       /* handle + 1 (0 = free) */
    uint32_t feat_ms;  /* ms timestamp when Remote Features arrived (0 = pending) */
    uint32_t flags;    /* b0=DLE, b1=2M, b2=real DLC, b3=real PHY, b4=host GATT/SMP started */
    uint32_t step;     /* 0..3 */
} OpdBtLeRdySlot;

typedef struct {
    uint32_t h1;       /* handle + 1 (0 = free) */
    uint32_t enc;      /* encrypted flag */
    uint32_t in_acl;   /* inbound ACL count on this link */
    uint32_t req;      /* open host ATT request opcode + 1 (0 = none) */
    uint32_t att_h;    /* ATT attribute handle (0 for MTU/Execute) */
    uint32_t req_ms;   /* ms timestamp when ATT request went out */
    uint32_t done;     /* 1 once synthetic ATT Error Response has been injected */
    uint32_t late;     /* refused ATT opcode + 1 while late response may arrive */
} OpdBtLeSecSlot;

typedef struct {
    uint16_t op;           /* 0 = free */
    uint8_t  last_plen;    /* HCI parameter length */
    uint8_t  reply_st;     /* local reply status (0x00, 0x01, ...) */
    uint32_t count;
    uint8_t  first_p4[4];  /* first 4 parameter bytes (p[4..7]) */
} OpdBtVscStat;

typedef struct {
    uint16_t op;           /* 0 = free */
    uint8_t  status;       /* non-zero chip HCI status */
    uint8_t  soft_fixed;   /* 1 if rewritten by soft-fix */
    uint32_t count;
} OpdBtChipErrStat;

/* ---- 4c. Broadcom Multi-Adv VSC (0xFD48..0xFD4E) -> Legacy LE Adv (0x2005..0x200A) ---- */
#define OPD_BT_MULTI_ADV_MAX    8u
#define OPD_BT_CHIP_Q_MAX       16u
#define OPD_BT_CHIP_Q_PKT_MAX   40u
#define OPD_BT_ADV_ROTATE_MS    400u

typedef struct {
    uint8_t  used;
    uint8_t  enabled;
    uint8_t  has_addr;
    uint8_t  adv_type;
    uint8_t  chan_map;
    uint8_t  data_len;
    uint8_t  sr_len;
    uint8_t  pad0;
    uint16_t min_int;
    uint16_t max_int;
    uint8_t  addr[6];
    uint8_t  data[31];
    uint8_t  sr[31];
} OpdBtMultiAdvSlot;

typedef struct {
    uint8_t  len;
    uint8_t  pkt[OPD_BT_CHIP_Q_PKT_MAX];
} OpdBtChipCmdSlot;

typedef struct {
    /* Configuration */
    uint8_t  bcm_chipid;     /* 0x98 = BCM_4378 for 0xFC79 */
    bool     lerdy_enabled;  /* BLE 5.0+ DLC/2M link-ready assist */
    uint32_t lesec_wait_ms;  /* 0 = disabled, default 1500 ms */
    uint8_t  lesec_err;      /* ATT error code, default 0x05 (Insufficient Authentication) */
    uint8_t  lefix_mask;     /* b0=subrate(207d/2074:38), b1=0c31/0c33, b2=0c6d sim=0 (default 7) */
    uint8_t  le_feat_clear;  /* 0x2003 CC clear: b0=LE 2M(bit8), b1=DLE(bit5) */
    uint8_t  madv_disabled;  /* 1 = pause/disable Multi-Adv rotation */
    bool     le_conn_creating; /* true while 0x200d/0x2043 is pending */
    uint8_t  sco_mode;       /* 0 = passthrough 0x0428, 1 = translate 0x0428->0x043D (HCI path), 2 = mode1 + split SCO TX <= 60B */
    bool     sco_wbs_hint;   /* set by Broadcom 0xFD02 (BD_VSC_ENA_WBS) */
    bool     sco_enh_pending;/* rewrite next 0x0F CS for 0x043D back to 0x0428 */
    bool     sco_fc_pending; /* absorb next 0x0E CC for internally-sent 0x0C2F */

    /* Active LE handles */
    uint16_t le_handles[OPD_BT_LE_HANDLES_MAX];
    uint32_t le_handle_count;

    /* BLE 5.0+ link-ready assist (lerdy) */
    OpdBtLeRdySlot lerdy[OPD_BT_LERDY_LINKS_MAX];
    uint32_t lerdy_inj_len;
    uint32_t lerdy_inj_phy;
    uint32_t lerdy_real_len;
    uint32_t lerdy_real_phy;
    uint32_t lerdy_host_started;

    /* BLE security-first assist (lesec) */
    OpdBtLeSecSlot lesec[OPD_BT_LESEC_LINKS_MAX];
    uint32_t lesec_injected;
    uint32_t lesec_dropped_late;

    /* Statistics */
    uint32_t host_cmds;
    uint32_t vsc_local;
    uint32_t soft_fix;
    uint32_t chip_evts;
    uint32_t soc_logs;
    uint32_t acl_tx;
    uint32_t acl_rx;
    uint32_t sco_tx;
    uint32_t sco_rx;
    uint32_t iso_fix;
    uint32_t pb_fix;
    uint32_t conn_evts;
    uint32_t enc_evts;

    /* Read-only HFP/SCO protocol telemetry (`bt status` / `bt trace`) */
    uint32_t sco_setup_cmds;
    uint16_t sco_last_op;
    uint16_t sco_last_voice_setting;
    uint8_t  sco_flow_ctrl_en;
    uint8_t  sco_buf_len;
    uint16_t sco_buf_num;
    uint16_t sco_conn_hdl;    /* 0xffff = none */
    uint8_t  sco_conn_status;
    uint8_t  sco_air_mode;
    uint16_t sco_tx_pkt_len;
    uint16_t sco_rx_pkt_len;
    uint32_t sco_nocp;        /* Number_Of_Completed_Packets matching sco_conn_hdl */

    /* Read-only VSC & chip non-zero status telemetry (`bt vsc`) */
    OpdBtVscStat     vsc_stats[OPD_BT_VSC_SLOTS];
    uint32_t         vsc_stat_count;
    uint32_t         vsc_stat_overflow;
    OpdBtChipErrStat chip_errs[OPD_BT_ERR_SLOTS];
    uint32_t         chip_err_count;
    uint32_t         chip_err_overflow;

    /* BLE Continuity Multi-Adv translator (0xFD48..0xFD4E -> Legacy LE Adv) */
    OpdBtMultiAdvSlot madv[OPD_BT_MULTI_ADV_MAX];
    OpdBtChipCmdSlot  chip_q[OPD_BT_CHIP_Q_MAX];
    uint8_t           chip_q_head;
    uint8_t           chip_q_tail;
    uint8_t           chip_q_count;
    uint8_t           hw_adv_on;
    uint8_t           hw_le_scan_on;
    uint8_t           host_le_scan_on;
    uint8_t           host_le_scan_dup;
    uint8_t           intern_pending_scan_en;
    uint8_t           host_scan_q_bits;
    uint8_t           host_scan_q_cnt;
    uint8_t           madv_scan_paused;
    uint8_t           host_cmd_inflight_cnt;
    uint32_t          host_cmd_inflight_ms;
    uint8_t           hw_rand_addr_valid;
    uint8_t           hw_rand_addr[6];
    uint8_t           madv_dirty;
    uint8_t           madv_active_idx;
    uint16_t          intern_inflight_op;
    uint32_t          intern_inflight_ms;
    uint32_t          madv_last_rot_ms;
    uint32_t          madv_tx_cmds;
    uint32_t          madv_cc_ok;
    uint32_t          madv_cc_err;
} OpdBtEngine;

typedef void (*OpdBtEmitFn)(void *ctx, const uint8_t *pkt, uint32_t len);

static inline void opd_bt_engine_init(OpdBtEngine *e) {
    memset(e, 0, sizeof(*e));
    e->bcm_chipid = 0x98u;
    e->lerdy_enabled = true;
    e->lesec_wait_ms = 1500u;
    e->lesec_err = 0x05u;
    /* b0=subrate, b1=0c31/0c33, b2=0c6d sim=0, b5=clear upper 5B of 0x2001 LE_Set_Event_Mask
     * (WCN7750 Orne silently drops inbound LE ACL if macOS 27.3 0x2001 bits 24..63 are set;
     * proven by Boot #179 10-way letest bisect). */
    e->lefix_mask = 0x27u;
    e->sco_conn_hdl = 0xffffu;
    e->sco_mode = 1u; /* default: explicit HCI data path via 0x043D (hot-toggleable via `bt sco 0|1|2`) */
}

static inline void opd_bt_engine_clear_links(OpdBtEngine *e) {
    e->le_handle_count = 0u;
    e->le_conn_creating = false;
    memset(e->le_handles, 0, sizeof(e->le_handles));
    memset(e->lerdy, 0, sizeof(e->lerdy));
    memset(e->lesec, 0, sizeof(e->lesec));
    memset(e->madv, 0, sizeof(e->madv));
    e->chip_q_head = 0u;
    e->chip_q_tail = 0u;
    e->chip_q_count = 0u;
    e->hw_adv_on = 0u;
    e->hw_le_scan_on = 0u;
    e->host_le_scan_on = 0u;
    e->host_le_scan_dup = 0u;
    e->intern_pending_scan_en = 0u;
    e->host_scan_q_bits = 0u;
    e->host_scan_q_cnt = 0u;
    e->madv_scan_paused = 0u;
    e->host_cmd_inflight_cnt = 0u;
    e->host_cmd_inflight_ms = 0u;
    e->hw_rand_addr_valid = 0u;
    memset(e->hw_rand_addr, 0, sizeof(e->hw_rand_addr));
    e->madv_dirty = 0u;
    e->intern_inflight_op = 0u;
    e->intern_inflight_ms = 0u;
    e->sco_conn_hdl = 0xffffu;
    e->sco_wbs_hint = false;
    e->sco_enh_pending = false;
    e->sco_fc_pending = false;
}

static inline bool opd_bt_is_le_handle(const OpdBtEngine *e, uint16_t h) {
    for (uint32_t i = 0; i < e->le_handle_count; ++i) {
        if (e->le_handles[i] == h) return true;
    }
    return false;
}

static inline void opd_bt_track_le_handle(OpdBtEngine *e, uint16_t h, bool add) {
    if (add) {
        if (!opd_bt_is_le_handle(e, h) && e->le_handle_count < OPD_BT_LE_HANDLES_MAX) {
            e->le_handles[e->le_handle_count++] = h;
        }
    } else {
        for (uint32_t i = 0; i < e->le_handle_count; ++i) {
            if (e->le_handles[i] == h) {
                e->le_handles[i] = e->le_handles[--e->le_handle_count];
                break;
            }
        }
    }
}

/* ---- lerdy helpers ---- */
static inline OpdBtLeRdySlot *opd_bt_lerdy_find(OpdBtEngine *e, uint32_t h1) {
    for (uint32_t i = 0; i < OPD_BT_LERDY_LINKS_MAX; ++i) {
        if (e->lerdy[i].h1 == h1) return &e->lerdy[i];
    }
    return NULL;
}

static inline void opd_bt_lerdy_on_evt(OpdBtEngine *e, const uint8_t *ev, uint32_t len, uint32_t now_ms) {
    if (!e->lerdy_enabled || len < 2u || (uint32_t)ev[1] + 2u != len) return;
    if (ev[0] == 0x05u && len >= 6u) {
        if (ev[2] == 0u) {
            uint32_t h1 = ((uint32_t)opd_bt_rd16(ev + 3u) & 0x0fffu) + 1u;
            OpdBtLeRdySlot *s = opd_bt_lerdy_find(e, h1);
            if (s) memset(s, 0, sizeof(*s));
        }
        return;
    }
    if (ev[0] != 0x3eu || len < 3u) return;
    uint8_t sub = ev[2];
    if ((sub == 0x01u || sub == 0x0au || sub == 0x29u) && len >= 6u) {
        if (ev[3] != 0u) return;
        uint32_t h1 = ((uint32_t)opd_bt_rd16(ev + 4u) & 0x0fffu) + 1u;
        OpdBtLeRdySlot *s = opd_bt_lerdy_find(e, h1);
        if (!s) s = opd_bt_lerdy_find(e, 0u);
        if (!s) return;
        memset(s, 0, sizeof(*s));
        s->h1 = h1;
    } else if (sub == 0x04u && len >= 14u) {
        uint32_t h1 = ((uint32_t)opd_bt_rd16(ev + 4u) & 0x0fffu) + 1u;
        OpdBtLeRdySlot *s = opd_bt_lerdy_find(e, h1);
        if (!s || ev[3] != 0u || s->feat_ms != 0u) return;
        s->feat_ms = now_ms ? now_ms : 1u;
        s->flags |= ((ev[6] & 0x20u) ? 1u : 0u) | ((ev[7] & 0x01u) ? 2u : 0u);
    } else if (sub == 0x07u && len >= 5u) {
        uint32_t h1 = ((uint32_t)opd_bt_rd16(ev + 3u) & 0x0fffu) + 1u;
        OpdBtLeRdySlot *s = opd_bt_lerdy_find(e, h1);
        if (s && !(s->flags & 4u)) {
            s->flags |= 4u;
            e->lerdy_real_len++;
        }
    } else if (sub == 0x0cu && len >= 6u) {
        uint32_t h1 = ((uint32_t)opd_bt_rd16(ev + 4u) & 0x0fffu) + 1u;
        OpdBtLeRdySlot *s = opd_bt_lerdy_find(e, h1);
        if (s && !(s->flags & 8u)) {
            s->flags |= 8u;
            e->lerdy_real_phy++;
        }
    }
}

static inline void opd_bt_lerdy_on_host_acl(OpdBtEngine *e, const uint8_t *acl, uint32_t len) {
    if (!e->lerdy_enabled || len < 9u) return;
    if ((uint32_t)opd_bt_rd16(acl + 2u) != len - 4u) return;
    if ((uint32_t)opd_bt_rd16(acl + 4u) < len - 8u) return;
    uint16_t hf = opd_bt_rd16(acl);
    if (((hf >> 12) & 3u) == 1u) return; /* continuation fragment */
    OpdBtLeRdySlot *s = opd_bt_lerdy_find(e, (uint32_t)(hf & 0x0fffu) + 1u);
    if (!s || (s->flags & 16u)) return;
    uint16_t cid = opd_bt_rd16(acl + 6u);
    uint8_t op = acl[8];
    if ((cid == 4u && op >= 0x02u && op <= 0x12u && !(op & 1u)) || (cid == 6u && op == 0x01u)) {
        s->flags |= 16u;
        e->lerdy_host_started++;
    }
}

static inline bool opd_bt_lerdy_waiting(const OpdBtEngine *e) {
    if (!e->lerdy_enabled) return false;
    for (uint32_t i = 0; i < OPD_BT_LERDY_LINKS_MAX; ++i) {
        const OpdBtLeRdySlot *s = &e->lerdy[i];
        if (s->h1 != 0u && s->feat_ms != 0u && !(s->flags & 16u) && s->step < 3u) return true;
    }
    return false;
}

static inline void opd_bt_lerdy_tick(OpdBtEngine *e, uint32_t now_ms, OpdBtEmitFn emit, void *ctx) {
    if (!e->lerdy_enabled || !emit) return;
    for (uint32_t i = 0; i < OPD_BT_LERDY_LINKS_MAX; ++i) {
        OpdBtLeRdySlot *s = &e->lerdy[i];
        if (s->h1 == 0u || s->feat_ms == 0u || (s->flags & 16u)) continue;
        uint32_t h = s->h1 - 1u;
        while (s->step < 3u && (uint32_t)(now_ms - s->feat_ms) >= 750u * (s->step + 1u)) {
            uint32_t step = ++s->step;
            if ((step == 1u || step == 3u) && (s->flags & 1u) && !(s->flags & 4u)) {
                const uint8_t ev[14] = {
                    0x04u, 0x3eu, 0x0bu, 0x07u,
                    (uint8_t)h, (uint8_t)(h >> 8),
                    27u, 0u, 0x48u, 0x01u, 27u, 0u, 0x48u, 0x01u
                };
                emit(ctx, ev, (uint32_t)sizeof(ev));
                e->lerdy_inj_len++;
                return;
            } else if (step == 2u && (s->flags & 2u) && !(s->flags & 8u)) {
                const uint8_t ev[9] = {
                    0x04u, 0x3eu, 0x06u, 0x0cu,
                    0x00u, (uint8_t)h, (uint8_t)(h >> 8), 0x01u, 0x01u
                };
                emit(ctx, ev, (uint32_t)sizeof(ev));
                e->lerdy_inj_phy++;
                return;
            }
        }
    }
}

/* ---- lesec helpers ---- */
static inline OpdBtLeSecSlot *opd_bt_lesec_find(OpdBtEngine *e, uint32_t h, bool fresh) {
    OpdBtLeSecSlot *slot = NULL;
    for (uint32_t i = 0; i < OPD_BT_LESEC_LINKS_MAX; ++i) {
        if (e->lesec[i].h1 == h + 1u) {
            slot = &e->lesec[i];
            break;
        }
        if (fresh && !slot && e->lesec[i].h1 == 0u) {
            slot = &e->lesec[i];
        }
    }
    if (fresh && slot) {
        memset(slot, 0, sizeof(*slot));
        slot->h1 = h + 1u;
    }
    return slot;
}

static inline void opd_bt_lesec_on_host_acl(OpdBtEngine *e, const uint8_t *p, uint32_t n, uint32_t now_ms) {
    if (!e->lesec_wait_ms || n < 10u) return;
    uint16_t hf = opd_bt_rd16(p + 1u);
    if (((hf >> 12) & 3u) == 1u) return;
    if (opd_bt_rd16(p + 7u) != 4u) return; /* CID 4 = ATT */
    uint8_t op = p[9];
    if (op > 0x20u || !((OPD_BT_ATT_REQ_MASK >> op) & 1ULL)) return;
    OpdBtLeSecSlot *k = opd_bt_lesec_find(e, (uint32_t)(hf & 0x0fffu), false);
    if (!k) return;
    k->req = (uint32_t)op + 1u;
    k->att_h = (op == 0x02u || op == 0x18u || n < 12u) ? 0u : (uint32_t)opd_bt_rd16(p + 10u);
    k->req_ms = now_ms;
}

static inline bool opd_bt_lesec_on_chip_acl(OpdBtEngine *e, const uint8_t *p, uint32_t n) {
    if (!e->lesec_wait_ms || n < 5u) return false;
    uint16_t hf = opd_bt_rd16(p + 1u);
    OpdBtLeSecSlot *k = opd_bt_lesec_find(e, (uint32_t)(hf & 0x0fffu), false);
    if (!k) return false;
    k->in_acl++;
    if (n < 10u || ((hf >> 12) & 3u) == 1u || opd_bt_rd16(p + 7u) != 4u) return false;
    uint8_t op = p[9];
    if (op > 0x21u || !((OPD_BT_ATT_RSP_MASK >> op) & 1ULL)) return false;
    if (op == 0x01u && n < 11u) return false;
    uint32_t to = (op == 0x01u) ? (uint32_t)p[10] : ((uint32_t)op - 1u);
    if (k->req == to + 1u) {
        k->req = 0u;
        return false;
    }
    if (k->late == to + 1u && ((uint32_t)opd_bt_rd16(p + 5u) + 4u == (uint32_t)opd_bt_rd16(p + 3u))) {
        k->late = 0u;
        e->lesec_dropped_late++;
        return true; /* drop late duplicate response */
    }
    return false;
}

static inline void opd_bt_lesec_on_evt(OpdBtEngine *e, const uint8_t *p, uint32_t n) {
    if (!e->lesec_wait_ms || n < 4u) return;
    if (p[1] == 0x3eu && n >= 8u && (p[3] == 0x01u || p[3] == 0x0au || p[3] == 0x29u) && p[4] == 0u) {
        uint32_t h = (uint32_t)opd_bt_rd16(p + 5u) & 0x0fffu;
        if (p[7] == 0u) {
            (void)opd_bt_lesec_find(e, h, true); /* central role */
        } else {
            OpdBtLeSecSlot *k = opd_bt_lesec_find(e, h, false);
            if (k) k->h1 = 0u; /* peripheral role */
        }
    } else if ((p[1] == 0x08u || p[1] == 0x59u) && n >= 7u && p[3] == 0u) {
        OpdBtLeSecSlot *k = opd_bt_lesec_find(e, (uint32_t)opd_bt_rd16(p + 4u) & 0x0fffu, false);
        if (k) k->enc = (p[6] != 0u) ? 1u : 0u;
    } else if (p[1] == 0x05u && n >= 7u && p[3] == 0u) {
        OpdBtLeSecSlot *k = opd_bt_lesec_find(e, (uint32_t)opd_bt_rd16(p + 4u) & 0x0fffu, false);
        if (k) k->h1 = 0u;
    }
}

static inline bool opd_bt_lesec_waiting(const OpdBtEngine *e) {
    if (!e->lesec_wait_ms) return false;
    for (uint32_t i = 0; i < OPD_BT_LESEC_LINKS_MAX; ++i) {
        const OpdBtLeSecSlot *k = &e->lesec[i];
        if (k->h1 != 0u && k->req != 0u && !k->enc && k->in_acl == 0u && !k->done) return true;
    }
    return false;
}

static inline void opd_bt_lesec_tick(OpdBtEngine *e, uint32_t now_ms, OpdBtEmitFn emit, void *ctx) {
    if (!e->lesec_wait_ms || !emit) return;
    for (uint32_t i = 0; i < OPD_BT_LESEC_LINKS_MAX; ++i) {
        OpdBtLeSecSlot *k = &e->lesec[i];
        if (k->h1 == 0u || k->req == 0u || k->enc || k->in_acl != 0u || k->done) continue;
        if ((uint32_t)(now_ms - k->req_ms) < e->lesec_wait_ms) continue;
        uint32_t h = k->h1 - 1u;
        uint8_t pkt[14];
        pkt[0]  = 0x02u;
        pkt[1]  = (uint8_t)h;
        pkt[2]  = (uint8_t)(0x20u | ((h >> 8) & 0x0fu)); /* PB=10 first flushable */
        pkt[3]  = 9u;  pkt[4]  = 0u;                      /* ACL len = 9 */
        pkt[5]  = 5u;  pkt[6]  = 0u;                      /* L2CAP len = 5 */
        pkt[7]  = 4u;  pkt[8]  = 0u;                      /* CID = 4 (ATT) */
        pkt[9]  = 0x01u;                                  /* ATT Error_Response */
        pkt[10] = (uint8_t)(k->req - 1u);                 /* Request Opcode in Error */
        pkt[11] = (uint8_t)k->att_h;
        pkt[12] = (uint8_t)(k->att_h >> 8);
        pkt[13] = e->lesec_err;
        k->done = 1u;
        k->late = k->req;
        k->req = 0u;
        e->lesec_injected++;
        emit(ctx, pkt, (uint32_t)sizeof(pkt));
    }
}

static inline void opd_bt_engine_clear_vsc_stats(OpdBtEngine *e) {
    memset(e->vsc_stats, 0, sizeof(e->vsc_stats));
    e->vsc_stat_count = 0u;
    e->vsc_stat_overflow = 0u;
    memset(e->chip_errs, 0, sizeof(e->chip_errs));
    e->chip_err_count = 0u;
    e->chip_err_overflow = 0u;
}

static inline void opd_bt_record_vsc(OpdBtEngine *e, uint16_t op, const uint8_t *p, uint32_t n, uint8_t reply_st) {
    uint8_t plen = (n >= 4u) ? p[3] : 0u;
    for (uint32_t i = 0; i < e->vsc_stat_count; ++i) {
        if (e->vsc_stats[i].op == op) {
            e->vsc_stats[i].count++;
            e->vsc_stats[i].last_plen = plen;
            e->vsc_stats[i].reply_st = reply_st;
            return;
        }
    }
    if (e->vsc_stat_count < OPD_BT_VSC_SLOTS) {
        OpdBtVscStat *s = &e->vsc_stats[e->vsc_stat_count++];
        s->op = op;
        s->last_plen = plen;
        s->reply_st = reply_st;
        s->count = 1u;
        for (uint32_t k = 0; k < 4u; ++k) {
            s->first_p4[k] = (4u + k < n) ? p[4u + k] : 0u;
        }
    } else {
        e->vsc_stat_overflow++;
    }
}

static inline void opd_bt_record_chip_err(OpdBtEngine *e, uint16_t op, uint8_t st, bool soft_fixed) {
    for (uint32_t i = 0; i < e->chip_err_count; ++i) {
        if (e->chip_errs[i].op == op && e->chip_errs[i].status == st) {
            e->chip_errs[i].count++;
            if (soft_fixed) e->chip_errs[i].soft_fixed = 1u;
            return;
        }
    }
    if (e->chip_err_count < OPD_BT_ERR_SLOTS) {
        OpdBtChipErrStat *s = &e->chip_errs[e->chip_err_count++];
        s->op = op;
        s->status = st;
        s->soft_fixed = soft_fixed ? 1u : 0u;
        s->count = 1u;
    } else {
        e->chip_err_overflow++;
    }
}

/* ---- Broadcom Multi-Adv (0xFD48..0xFD4E) -> Standard Legacy LE Adv queue helpers ---- */
static inline bool opd_bt_push_chip_cmd(OpdBtEngine *e, const uint8_t *pkt, uint32_t len) {
    if (!e || !pkt || len < 4u || len > OPD_BT_CHIP_Q_PKT_MAX || e->chip_q_count >= OPD_BT_CHIP_Q_MAX) return false;
    OpdBtChipCmdSlot *s = &e->chip_q[e->chip_q_tail];
    s->len = (uint8_t)len;
    memcpy(s->pkt, pkt, len);
    e->chip_q_tail = (uint8_t)((e->chip_q_tail + 1u) % OPD_BT_CHIP_Q_MAX);
    e->chip_q_count++;
    return true;
}

static inline void opd_bt_chip_q_purge_scan_on(OpdBtEngine *e) {
    if (!e) return;
    uint8_t kept = 0u;
    uint8_t write_idx = e->chip_q_head;
    for (uint8_t i = 0u; i < e->chip_q_count; ++i) {
        uint8_t read_idx = (uint8_t)((e->chip_q_head + i) % OPD_BT_CHIP_Q_MAX);
        OpdBtChipCmdSlot *s = &e->chip_q[read_idx];
        bool is_scan_on = (s->len >= 5u && s->pkt[0] == 0x01u &&
                           opd_bt_rd16(s->pkt + 1u) == 0x200cu && s->pkt[4] != 0u);
        if (!is_scan_on) {
            if (write_idx != read_idx) {
                e->chip_q[write_idx] = *s;
            }
            write_idx = (uint8_t)((write_idx + 1u) % OPD_BT_CHIP_Q_MAX);
            kept++;
        }
    }
    e->chip_q_count = kept;
    e->chip_q_tail = write_idx;
    if (!(e->intern_inflight_op == 0x200cu && e->intern_pending_scan_en != 0u)) {
        e->madv_scan_paused = 0u;
    }
}

static inline bool opd_bt_pop_chip_cmd(OpdBtEngine *e, uint32_t now_ms, uint8_t *out, uint32_t *out_len) {
    if (!e || !out || !out_len) return false;
    /* Expire stale inflight trackers after 500ms safety timeout */
    if (e->host_cmd_inflight_cnt > 0u && (uint32_t)(now_ms - e->host_cmd_inflight_ms) >= 500u) {
        e->host_cmd_inflight_cnt = 0u;
    }
    if (e->intern_inflight_op != 0u && (uint32_t)(now_ms - e->intern_inflight_ms) >= 500u) {
        e->intern_inflight_op = 0u;
        e->madv_scan_paused = 0u;
    }
    if (e->chip_q_count == 0u) {
        if (e->intern_inflight_op == 0u) e->madv_scan_paused = 0u;
        return false;
    }
    /* Keep strict serialization: never interleave internal cmds with in-flight host or internal cmds */
    if (e->host_cmd_inflight_cnt > 0u || e->intern_inflight_op != 0u) return false;

    while (e->chip_q_count > 0u) {
        OpdBtChipCmdSlot *s = &e->chip_q[e->chip_q_head];
        uint16_t op = (s->len >= 4u && s->pkt[0] == 0x01u) ? opd_bt_rd16(s->pkt + 1u) : 0u;
        bool drop = false;
        if (op == 0x200cu && s->len >= 5u) {
            if (s->pkt[4] != 0u && e->host_le_scan_on == 0u) {
                /* Host stopped LE scan while internal resume was queued -> never re-enable scan behind host's back */
                e->madv_scan_paused = 0u;
                drop = true;
            } else if (s->pkt[4] == 0u && e->hw_le_scan_on == 0u) {
                /* Chip scan is already OFF -> drop redundant internal pause */
                drop = true;
            }
        } else if (op == 0x2005u && e->hw_le_scan_on != 0u) {
            /* Never send 0x2005 while HW scan is ON (returns 0x0C): drop & retry cleanly on next tick */
            e->hw_rand_addr_valid = 0u;
            e->madv_dirty = 1u;
            drop = true;
        }
        if (drop) {
            e->chip_q_head = (uint8_t)((e->chip_q_head + 1u) % OPD_BT_CHIP_Q_MAX);
            e->chip_q_count--;
            continue;
        }
        memcpy(out, s->pkt, s->len);
        *out_len = s->len;
        e->intern_inflight_op = op;
        e->intern_inflight_ms = now_ms;
        if (op == 0x200cu && s->len >= 5u) {
            e->intern_pending_scan_en = (s->pkt[4] != 0u) ? 1u : 0u;
            if (s->pkt[4] == 0u) e->madv_scan_paused = 1u;
        }
        e->chip_q_head = (uint8_t)((e->chip_q_head + 1u) % OPD_BT_CHIP_Q_MAX);
        e->chip_q_count--;
        e->madv_tx_cmds++;
        return true;
    }
    if (e->intern_inflight_op == 0u) e->madv_scan_paused = 0u;
    return false;
}

static inline void opd_bt_madv_program_slot(OpdBtEngine *e, int slot_idx) {
    if (e->hw_adv_on) {
        const uint8_t dis[5] = { 0x01u, 0x0au, 0x20u, 0x01u, 0x00u };
        (void)opd_bt_push_chip_cmd(e, dis, sizeof(dis));
        e->hw_adv_on = 0u;
    }
    if (slot_idx < 0 || slot_idx >= (int)OPD_BT_MULTI_ADV_MAX) return;
    const OpdBtMultiAdvSlot *s = &e->madv[slot_idx];
    if (!s->used || !s->enabled) return;

    /* 1. LE_Set_Random_Address (0x2005) only if instance provided a random address that differs
     * from chip's current random address. Per BT Core 5.4 §7.8.4, 0x2005 fails with 0x0C
     * (Command Disallowed) while LE scanning is enabled — pause/resume scan around 0x2005
     * based on actual chip hw_le_scan_on state! */
    if (s->has_addr && (!e->hw_rand_addr_valid || memcmp(e->hw_rand_addr, s->addr, 6u) != 0)) {
        if (e->hw_le_scan_on) {
            const uint8_t scan_off[6] = { 0x01u, 0x0cu, 0x20u, 0x02u, 0x00u, 0x00u };
            (void)opd_bt_push_chip_cmd(e, scan_off, sizeof(scan_off));
        }
        uint8_t cmd[10] = { 0x01u, 0x05u, 0x20u, 0x06u };
        memcpy(cmd + 4u, s->addr, 6u);
        (void)opd_bt_push_chip_cmd(e, cmd, sizeof(cmd));
        memcpy(e->hw_rand_addr, s->addr, 6u);
        e->hw_rand_addr_valid = 1u;
        if (e->hw_le_scan_on) {
            const uint8_t scan_on[6] = { 0x01u, 0x0cu, 0x20u, 0x02u, 0x01u, e->host_le_scan_dup };
            (void)opd_bt_push_chip_cmd(e, scan_on, sizeof(scan_on));
        }
    }
    /* 2. LE_Set_Advertising_Parameters (0x2006) — compatible with Legacy LE Scan (0x200b/0x200c) */
    uint8_t prm[19];
    memset(prm, 0, sizeof(prm));
    prm[0] = 0x01u; prm[1] = 0x06u; prm[2] = 0x20u; prm[3] = 0x0fu;
    uint16_t minInt = (s->min_int >= 0x0020u && s->min_int <= 0x4000u) ? s->min_int : 0x0030u;
    uint16_t maxInt = (s->max_int >= minInt && s->max_int <= 0x4000u) ? s->max_int : (uint16_t)(minInt + 0x10u);
    prm[4] = (uint8_t)minInt;       prm[5] = (uint8_t)(minInt >> 8);
    prm[6] = (uint8_t)maxInt;       prm[7] = (uint8_t)(maxInt >> 8);
    prm[8] = (s->adv_type <= 3u) ? s->adv_type : 0x03u; /* default ADV_NONCONN_IND for Continuity */
    prm[9] = (s->has_addr && e->hw_rand_addr_valid) ? 0x01u : 0x00u; /* own_addr_type = random if set */
    prm[17] = (s->chan_map & 0x07u) ? (uint8_t)(s->chan_map & 0x07u) : 0x07u;
    prm[18] = 0x00u;
    (void)opd_bt_push_chip_cmd(e, prm, sizeof(prm));

    /* 3. LE_Set_Advertising_Data (0x2008) — 31B Apple Continuity payload */
    uint8_t ad[36];
    memset(ad, 0, sizeof(ad));
    ad[0] = 0x01u; ad[1] = 0x08u; ad[2] = 0x20u; ad[3] = 0x20u;
    ad[4] = (s->data_len <= 31u) ? s->data_len : 31u;
    if (ad[4] > 0u) memcpy(ad + 5u, s->data, ad[4]);
    (void)opd_bt_push_chip_cmd(e, ad, sizeof(ad));

    /* 4. LE_Set_Scan_Response_Data (0x2009) if non-empty */
    if (s->sr_len > 0u) {
        uint8_t sr[36];
        memset(sr, 0, sizeof(sr));
        sr[0] = 0x01u; sr[1] = 0x09u; sr[2] = 0x20u; sr[3] = 0x20u;
        sr[4] = (s->sr_len <= 31u) ? s->sr_len : 31u;
        memcpy(sr + 5u, s->sr, sr[4]);
        (void)opd_bt_push_chip_cmd(e, sr, sizeof(sr));
    }

    /* 5. LE_Set_Advertising_Enable (0x200a = 1) */
    const uint8_t en[5] = { 0x01u, 0x0au, 0x20u, 0x01u, 0x01u };
    (void)opd_bt_push_chip_cmd(e, en, sizeof(en));
    e->hw_adv_on = 1u;
    e->madv_active_idx = (uint8_t)slot_idx;
}

static inline void opd_bt_madv_tick(OpdBtEngine *e, uint32_t now_ms) {
    if (!e || e->chip_q_count > 0u || e->host_cmd_inflight_cnt > 0u || e->intern_inflight_op != 0u) return;
    if (e->madv_disabled) {
        if (e->hw_adv_on) opd_bt_madv_program_slot(e, -1);
        return;
    }
    if (e->le_conn_creating) return;
    uint32_t enCnt = 0u;
    for (uint32_t i = 0; i < OPD_BT_MULTI_ADV_MAX; ++i) {
        if (e->madv[i].used && e->madv[i].enabled) enCnt++;
    }
    bool rotate = (enCnt > 1u && (uint32_t)(now_ms - e->madv_last_rot_ms) >= OPD_BT_ADV_ROTATE_MS);
    if (!e->madv_dirty && !rotate) return;
    e->madv_dirty = 0u;
    e->madv_last_rot_ms = now_ms;
    if (enCnt == 0u) {
        opd_bt_madv_program_slot(e, -1);
        return;
    }
    int pick = -1;
    uint32_t start = rotate ? ((uint32_t)(e->madv_active_idx + 1u) % OPD_BT_MULTI_ADV_MAX) : (uint32_t)e->madv_active_idx;
    for (uint32_t k = 0; k < OPD_BT_MULTI_ADV_MAX; ++k) {
        uint32_t idx = (start + k) % OPD_BT_MULTI_ADV_MAX;
        if (e->madv[idx].used && e->madv[idx].enabled) {
            pick = (int)idx;
            break;
        }
    }
    opd_bt_madv_program_slot(e, pick);
}

static inline bool opd_bt_handle_madv_vsc(OpdBtEngine *e, uint16_t op, const uint8_t *p, uint32_t n,
                                          uint8_t *cc_out, uint32_t *cc_len_out) {
    if (op < 0xfd48u || op > 0xfd4eu) return false;
    memset(cc_out, 0, 16u);
    cc_out[0] = 0x04u; cc_out[1] = 0x0eu; cc_out[2] = 0x04u; cc_out[3] = 0x01u;
    cc_out[4] = p[1];  cc_out[5] = p[2];  cc_out[6] = 0x00u;
    *cc_len_out = 7u;

    if (op == 0xfd48u) {
        /* _BCM_CreateMultipleAdvInstance(const LE_Address *) -> plen=7: p[4]=addr_type, p[5..10]=addr[6] */
        int freeSlot = -1;
        for (uint32_t i = 0; i < OPD_BT_MULTI_ADV_MAX; ++i) {
            if (!e->madv[i].used) { freeSlot = (int)i; break; }
        }
        if (freeSlot < 0) freeSlot = 0; /* reuse slot 0 if >8 requested */
        memset(&e->madv[freeSlot], 0, sizeof(e->madv[freeSlot]));
        e->madv[freeSlot].used = 1u;
        e->madv[freeSlot].adv_type = 0x03u;
        e->madv[freeSlot].chan_map = 0x07u;
        e->madv[freeSlot].min_int = 0x0030u;
        e->madv[freeSlot].max_int = 0x0040u;
        if (n >= 11u) {
            memcpy(e->madv[freeSlot].addr, p + 5u, 6u);
            uint8_t nz = e->madv[freeSlot].addr[0] | e->madv[freeSlot].addr[1] | e->madv[freeSlot].addr[2] |
                         e->madv[freeSlot].addr[3] | e->madv[freeSlot].addr[4] | e->madv[freeSlot].addr[5];
            e->madv[freeSlot].has_addr = (p[4] == 1u && nz != 0u) ? 1u : 0u;
        }
        cc_out[2] = 0x05u;
        cc_out[7] = (uint8_t)(freeSlot + 1);
        *cc_len_out = 8u;
        return true;
    }

    uint8_t inst = (n >= 5u) ? p[4] : 0u;
    if (inst == 0u || inst > OPD_BT_MULTI_ADV_MAX) return true;
    OpdBtMultiAdvSlot *s = &e->madv[inst - 1u];
    s->used = 1u;

    if (op == 0xfd49u) {
        /* _BCM_RemoveMultipleAdvInstance */
        memset(s, 0, sizeof(*s));
        e->madv_dirty = 1u;
    } else if (op == 0xfd4au) {
        /* _BCM_SetMultipleAdvInstanceParams(inst, minInt, maxInt, advType, chanMap, txPower) -> plen=8 (n=12) */
        if (n >= 10u) {
            s->min_int = opd_bt_rd16(p + 5u);
            s->max_int = opd_bt_rd16(p + 7u);
            s->adv_type = p[9];
        }
        if (n >= 19u) s->chan_map = p[18];
        else if (n >= 11u) s->chan_map = p[10];
        if (s->enabled) e->madv_dirty = 1u;
    } else if (op == 0xfd4bu) {
        /* _BCM_SetMultipleAdvData: p[4]=inst, p[5]=len(<=31), p[6..]=data */
        if (n >= 6u) {
            uint8_t dl = p[5];
            if (dl > 31u) dl = 31u;
            if ((uint32_t)dl > n - 6u) dl = (uint8_t)(n - 6u);
            s->data_len = dl;
            memset(s->data, 0, sizeof(s->data));
            if (dl > 0u) memcpy(s->data, p + 6u, dl);
            if (s->enabled) e->madv_dirty = 1u;
        }
    } else if (op == 0xfd4cu) {
        /* _BCM_SetMultipleAdvScanRsp: p[4]=inst, p[5]=len(<=31), p[6..]=sr */
        if (n >= 6u) {
            uint8_t sl = p[5];
            if (sl > 31u) sl = 31u;
            if ((uint32_t)sl > n - 6u) sl = (uint8_t)(n - 6u);
            s->sr_len = sl;
            memset(s->sr, 0, sizeof(s->sr));
            if (sl > 0u) memcpy(s->sr, p + 6u, sl);
            if (s->enabled) e->madv_dirty = 1u;
        }
    } else if (op == 0xfd4du) {
        /* _BCM_SetMultipleAdvEnable: p[4]=inst, p[5]=enable(0/1) */
        if (n >= 6u) {
            s->enabled = (p[5] != 0u) ? 1u : 0u;
            e->madv_dirty = 1u;
        }
    } else if (op == 0xfd4eu) {
        /* _BCM_UpdateMultipleAdvAddr: plen=7 -> p[4]=inst, p[5..10]=addr; plen=8 -> p[4]=inst, p[5]=type, p[6..11]=addr */
        const uint8_t *ap = (n >= 12u) ? (p + 6u) : ((n >= 11u) ? (p + 5u) : NULL);
        if (ap) {
            memcpy(s->addr, ap, 6u);
            s->has_addr = (s->addr[0] | s->addr[1] | s->addr[2] | s->addr[3] | s->addr[4] | s->addr[5]) ? 1u : 0u;
            if (s->enabled) e->madv_dirty = 1u;
        }
    }
    return true;
}

/* ---- Core host->chip & chip->host packet hooks ---- */
/* Returns true if packet should be transmitted to the chip, false if answered locally. */
static inline bool opd_bt_process_host_pkt(OpdBtEngine *e, uint8_t *p, uint32_t n,
                                           uint32_t now_ms, OpdBtEmitFn emit_to_host, void *ctx) {
    if (!p || !n) return false;
    if (p[0] == 0x01u && n >= 4u) {
        uint16_t op = opd_bt_rd16(p + 1u);
        uint16_t ogf = op >> 10;
        e->host_cmds++;

        /* 1. Never forward Broadcom OGF 0x3F vendor commands to Qualcomm! */
        if (ogf == 0x3fu) {
            if (op == 0xfd02u && n >= 5u) {
                /* BD_VSC_ENA_WBS: track whether macOS requested Wideband Speech (mSBC) */
                e->sco_wbs_hint = (p[4] != 0u);
            }
            uint8_t cc[16];
            uint32_t cc_len = (uint32_t)sizeof(cc);
            if (!opd_bt_handle_madv_vsc(e, op, p, n, cc, &cc_len)) {
                memset(cc, 0, sizeof(cc));
                cc[0] = 0x04u; cc[1] = 0x0eu; cc[2] = 0x0du; cc[3] = 0x01u;
                cc[4] = p[1];  cc[5] = p[2];  cc[6] = 0x00u;
                cc[7] = (op == 0xfc79u) ? e->bcm_chipid : ((n > 4u) ? p[4] : 0u);
            }
            e->vsc_local++;
            opd_bt_record_vsc(e, op, p, n, cc[6]);
            if (emit_to_host) emit_to_host(ctx, cc, cc_len);
            return false;
        }

        /* 2. Standard local shims (Default Erroneous Data Reporting + iceland icebt_lefix=7) */
        if (op == 0x0c5au) {
            const uint8_t cc[8] = { 0x04u, 0x0eu, 0x05u, 0x01u, 0x5au, 0x0cu, 0x00u, 0x00u };
            e->vsc_local++;
            if (emit_to_host) emit_to_host(ctx, cc, (uint32_t)sizeof(cc));
            return false;
        }
        bool local_zero = (op == 0x0c5bu ||
                           ((e->lefix_mask & 2u) && (op == 0x0c31u || op == 0x0c33u)) ||
                           ((e->lefix_mask & 1u) && (op == 0x207du || (op == 0x2074u && n >= 6u && p[4] == 38u))) ||
                           ((e->lefix_mask & 8u) && op == 0x2074u) ||
                           ((e->lefix_mask & 16u) && op == 0x0c63u));
        if (local_zero) {
            const uint8_t cc[7] = { 0x04u, 0x0eu, 0x04u, 0x01u, p[1], p[2], 0x00u };
            e->vsc_local++;
            if (emit_to_host) emit_to_host(ctx, cc, (uint32_t)sizeof(cc));
            return false;
        }
        if ((e->lefix_mask & 128u) && op == 0x2060u) {
            const uint8_t cc[7] = { 0x04u, 0x0eu, 0x04u, 0x01u, 0x60u, 0x20u, 0x01u };
            e->vsc_local++;
            if (emit_to_host) emit_to_host(ctx, cc, (uint32_t)sizeof(cc));
            return false;
        }

        /* 3. Write_LE_Host_Support (0x0C6D): clear Simultaneous byte (macOS sends 01 01, BlueZ 01 00) */
        if ((e->lefix_mask & 4u) && op == 0x0c6du && n >= 6u) {
            p[5] = 0x00u;
        }

        /* 4. Widen LE_Set_Event_Mask (0x2001) to BLE 4.1-5.1 baseline 0x0086fa7f */
        if (op == 0x2001u && n >= 12u && (p[4] & 0x01u)) {
            if (e->lefix_mask & 32u) {
                p[4] = 0x7fu; p[5] = 0xfau; p[6] = 0x86u;
                p[7] = 0x00u; p[8] = 0x00u; p[9] = 0x00u; p[10] = 0x00u; p[11] = 0x00u;
            } else {
                p[4] |= 0x7fu;
                p[5] |= 0xfau;
                p[6] |= 0x86u;
            }
        }
        if (op == 0x200du || op == 0x2043u) {
            e->le_conn_creating = true;
        }
        /* 5. Track host LE scan / adv / random address state & HFP/SCO control commands */
        if (op == 0x200cu && n >= 6u) {
            uint8_t want_on = (p[4] != 0u) ? 1u : 0u;
            e->host_le_scan_on  = want_on;
            e->host_le_scan_dup = p[5];
            if (want_on == 0u) {
                opd_bt_chip_q_purge_scan_on(e);
                if (e->hw_le_scan_on == 0u && e->host_scan_q_cnt == 0u &&
                    !(e->intern_inflight_op == 0x200cu && e->intern_pending_scan_en != 0u)) {
                    e->madv_scan_paused = 0u;
                    const uint8_t cc[7] = { 0x04u, 0x0eu, 0x04u, 0x01u, 0x0cu, 0x20u, 0x00u };
                    e->vsc_local++;
                    if (emit_to_host) emit_to_host(ctx, cc, (uint32_t)sizeof(cc));
                    return false;
                }
            }
            if (e->host_scan_q_cnt < 8u) {
                if (want_on) e->host_scan_q_bits |= (uint8_t)(1u << e->host_scan_q_cnt);
                else         e->host_scan_q_bits &= (uint8_t)~(1u << e->host_scan_q_cnt);
                e->host_scan_q_cnt++;
            }
        } else if (op == 0x200bu) {
            opd_bt_chip_q_purge_scan_on(e);
        } else if (op == 0x200au && n >= 5u) {
            e->hw_adv_on = (p[4] != 0u) ? 1u : 0u;
        } else if (op == 0x2005u && n >= 10u) {
            memcpy(e->hw_rand_addr, p + 4u, 6u);
            e->hw_rand_addr_valid = 1u;
        } else if (op == 0x0c26u && n >= 6u) { /* Write_Voice_Setting */
            e->sco_last_voice_setting = opd_bt_rd16(p + 4u);
        } else if (op == 0x0c2fu && n >= 5u) { /* Write_Synchronous_Flow_Control_Enable */
            e->sco_flow_ctrl_en = p[4];
        } else if ((op == 0x0428u || op == 0x043du) && n >= 6u) {
            e->sco_setup_cmds++;
            e->sco_last_op = op;
            if (op == 0x0428u && n >= 18u) {
                e->sco_last_voice_setting = opd_bt_rd16(p + 16u);
            }
        }
        if (e->host_cmd_inflight_cnt < 255u) e->host_cmd_inflight_cnt++;
        e->host_cmd_inflight_ms = now_ms;
        return true;
    }
    if (p[0] == 0x02u && n >= 5u) {
        e->acl_tx++;
        uint16_t hf = opd_bt_rd16(p + 1u);
        uint16_t hdl = hf & 0x0fffu;
        uint8_t pb = (uint8_t)((hf >> 12) & 3u);
        /* Core 5.4: host LE-U ACL start must use PB=0b00 (non-flushable) */
        if (opd_bt_is_le_handle(e, hdl) && (pb == 2u || pb == 3u)) {
            p[2] &= 0xcfu;
            e->pb_fix++;
        }
        opd_bt_lerdy_on_host_acl(e, p + 1u, n - 1u);
        opd_bt_lesec_on_host_acl(e, p, n, now_ms);
        return true;
    }
    if (p[0] == 0x03u) {
        e->sco_tx++;
    }
    return true;
}

static inline void opd_bt_process_chip_pkt(OpdBtEngine *e, uint8_t *p, uint32_t n,
                                           uint32_t now_ms, OpdBtEmitFn emit_to_host, void *ctx) {
    if (!p || !n) return;
    if (p[0] == 0x05u && n >= 5u) {
        /* iceland icebt_iso2acl: H4 ISO (0x05) on a known LE ACL handle -> ACL (0x02) */
        uint16_t hdl = opd_bt_rd16(p + 1u) & 0x0fffu;
        if (opd_bt_is_le_handle(e, hdl)) {
            p[0] = 0x02u;
            e->iso_fix++;
        }
    }
    if (p[0] == 0x02u) {
        e->acl_rx++;
        if (opd_bt_lesec_on_chip_acl(e, p, n)) return; /* drop late ATT response */
        if (emit_to_host) emit_to_host(ctx, p, n);
        return;
    }
    if (p[0] == 0x03u) {
        e->sco_rx++;
        if (emit_to_host) emit_to_host(ctx, p, n);
        return;
    }
    if (p[0] == 0x04u && n >= 3u) {
        if (p[1] == 0xffu) {
            e->soc_logs++;
            return; /* drop Qualcomm vendor diagnostic events */
        }
        e->chip_evts++;
        opd_bt_lerdy_on_evt(e, p + 1u, n - 1u, now_ms);
        opd_bt_lesec_on_evt(e, p, n);

        /* Track LE handles (add on LE Conn Complete; evict on BR/EDR Conn Complete or Disconnect) */
        if (p[1] == 0x3eu && n >= 7u && (p[3] == 0x01u || p[3] == 0x0au || p[3] == 0x29u)) {
            e->le_conn_creating = false;
            uint16_t hdl = opd_bt_rd16(p + 5u) & 0x0fffu;
            if (p[4] == 0u) opd_bt_track_le_handle(e, hdl, true);
            e->conn_evts++;
        } else if (p[1] == 0x03u && n >= 6u) {
            if (p[3] == 0u) {
                uint16_t hdl = opd_bt_rd16(p + 4u) & 0x0fffu;
                opd_bt_track_le_handle(e, hdl, false);
            }
            e->conn_evts++;
        } else if (p[1] == 0x05u && n >= 6u) {
            if (p[3] == 0u) {
                uint16_t hdl = opd_bt_rd16(p + 4u) & 0x0fffu;
                opd_bt_track_le_handle(e, hdl, false);
                if (hdl == e->sco_conn_hdl) e->sco_conn_hdl = 0xffffu;
            }
        } else if (p[1] == 0x08u || p[1] == 0x59u) {
            e->enc_evts++;
        } else if (p[1] == 0x2cu && n >= 20u) {
            /* Synchronous_Connection_Complete (0x2C): status, hdl(2), bdaddr(6), linkType, txInt, rxWin, rxLen(2), txLen(2), airMode */
            e->sco_conn_status = p[3];
            if (p[3] == 0x00u) {
                e->sco_conn_hdl   = opd_bt_rd16(p + 4u) & 0x0fffu;
                e->sco_rx_pkt_len = opd_bt_rd16(p + 15u);
                e->sco_tx_pkt_len = opd_bt_rd16(p + 17u);
                e->sco_air_mode   = p[19];
            }
        } else if (p[1] == 0x13u && n >= 4u && e->sco_conn_hdl != 0xffffu) {
            /* Number_Of_Completed_Packets (0x13): count completions for active SCO handle */
            uint8_t numH = p[3];
            for (uint32_t i = 0u; i < (uint32_t)numH && 4u + (i + 1u) * 4u <= n; ++i) {
                uint16_t hdl = opd_bt_rd16(p + 4u + i * 4u) & 0x0fffu;
                uint16_t cnt = opd_bt_rd16(p + 6u + i * 4u);
                if (hdl == e->sco_conn_hdl) e->sco_nocp += (uint32_t)cnt;
            }
        }

        /* Command Complete (0x0E) shims */
        if (p[1] == 0x0eu && n >= 7u) {
            uint16_t op = opd_bt_rd16(p + 4u);
            uint8_t st = p[6];
            /* Absorb Command Complete for our internally-generated Legacy LE Adv or SCO FC commands */
            if (op == 0x0c2fu && e->sco_fc_pending) {
                e->sco_fc_pending = false;
                if (st != 0x00u) opd_bt_record_chip_err(e, op, st, false);
                return;
            }
            if (e->intern_inflight_op != 0u && op == e->intern_inflight_op) {
                e->intern_inflight_op = 0u;
                if (op == 0x200cu) {
                    if (st == 0x00u) e->hw_le_scan_on = e->intern_pending_scan_en;
                    if (e->intern_pending_scan_en != 0u || st != 0x00u) {
                        e->madv_scan_paused = 0u;
                    }
                } else if (op == 0x2005u && st != 0x00u) {
                    e->hw_rand_addr_valid = 0u;
                }
                if (st == 0x00u) e->madv_cc_ok++;
                else {
                    e->madv_cc_err++;
                    opd_bt_record_chip_err(e, op, st, false);
                }
                return;
            }
            if (op != 0u && e->host_cmd_inflight_cnt > 0u) {
                e->host_cmd_inflight_cnt--;
            }
            if (op == 0x200cu && e->host_scan_q_cnt > 0u) {
                uint8_t en = e->host_scan_q_bits & 1u;
                e->host_scan_q_bits >>= 1u;
                e->host_scan_q_cnt--;
                if (st == 0x00u) e->hw_le_scan_on = en;
            }
            if (op == 0x0c03u && st == 0u) {
                opd_bt_engine_clear_links(e);
            }
            if (op == 0x200eu) {
                e->le_conn_creating = false;
            }
            if (op == 0x2003u && st == 0u && n >= 15u && e->le_feat_clear != 0u) {
                if (e->le_feat_clear & 1u) p[8] &= (uint8_t)~0x01u; /* clear LE 2M PHY (bit 8) */
                if (e->le_feat_clear & 2u) p[7] &= (uint8_t)~0x20u; /* clear LE DLE (bit 5) */
            }
            if (op == 0x1002u && st == 0u && n >= 7u + 19u) {
                p[7u + 18u] |= 0x0cu; /* advertise 0x0C5A / 0x0C5B */
            }
            if (op == 0x1005u && st == 0u && n >= 14u) {
                /* Read_Buffer_Size: aclLen(2), scoLen(1), aclNum(2), scoNum(2) */
                e->sco_buf_len = p[9];
                e->sco_buf_num = opd_bt_rd16(p + 12u);
            }
            if ((st == 0x01u || st == 0x11u) && (op >> 10) != 0x3fu) {
                int rl = opd_bt_soft_ret_len(op);
                if (rl >= 0 && rl <= 8) {
                    opd_bt_record_chip_err(e, op, st, true);
                    uint8_t fix[16];
                    memset(fix, 0, sizeof(fix));
                    fix[0] = 0x04u; fix[1] = 0x0eu; fix[2] = (uint8_t)(4 + rl); fix[3] = p[3];
                    fix[4] = p[4];  fix[5] = p[5];  fix[6] = 0x00u;
                    e->soft_fix++;
                    if (emit_to_host) emit_to_host(ctx, fix, (uint32_t)(7 + rl));
                    return;
                }
            }
            if (st != 0x00u) {
                opd_bt_record_chip_err(e, op, st, false);
            }
        } else if (p[1] == 0x0fu && n >= 7u) {
            /* Command Status (0x0F): rewrite translated 0x043D CS back to 0x0428 for bluetoothd */
            uint8_t st = p[3];
            uint16_t op = opd_bt_rd16(p + 5u);
            if (op != 0u && e->host_cmd_inflight_cnt > 0u) {
                e->host_cmd_inflight_cnt--;
            }
            if ((op == 0x200du || op == 0x2043u) && st != 0x00u) {
                e->le_conn_creating = false;
            }
            if (op == 0x043du && e->sco_enh_pending) {
                e->sco_enh_pending = false;
                p[5] = 0x28u;
                p[6] = 0x04u;
                if (st != 0x00u) opd_bt_record_chip_err(e, 0x043du, st, false);
                if (emit_to_host) emit_to_host(ctx, p, n);
                return;
            }
            /* Rewrite unknown standard setup command -> CC status 0 */
            if (st == 0x01u && op != 0u && (op >> 10) != 0x3fu && (op >> 10) != 1u) {
                int rl = opd_bt_soft_ret_len(op);
                if (rl >= 0 && rl <= 8) {
                    opd_bt_record_chip_err(e, op, st, true);
                    uint8_t fix[16];
                    memset(fix, 0, sizeof(fix));
                    fix[0] = 0x04u; fix[1] = 0x0eu; fix[2] = (uint8_t)(4 + rl); fix[3] = p[4];
                    fix[4] = p[5];  fix[5] = p[6];  fix[6] = 0x00u;
                    e->soft_fix++;
                    if (emit_to_host) emit_to_host(ctx, fix, (uint32_t)(7 + rl));
                    return;
                }
            }
            if (st != 0x00u) {
                opd_bt_record_chip_err(e, op, st, false);
            }
        }
    }
    if (emit_to_host) emit_to_host(ctx, p, n);
}

static inline void opd_bt_engine_tick(OpdBtEngine *e, uint32_t now_ms,
                                      OpdBtEmitFn emit_to_host, void *ctx) {
    opd_bt_lerdy_tick(e, now_ms, emit_to_host, ctx);
    opd_bt_lesec_tick(e, now_ms, emit_to_host, ctx);
    opd_bt_madv_tick(e, now_ms);
}

#ifdef __cplusplus
}
#endif

#endif /* OPD2515_BT_PROTO_H */
