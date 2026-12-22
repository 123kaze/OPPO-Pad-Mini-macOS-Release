/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * OPPO Pad Mini (OPD2515 / SM8845P / Alor): Native macOS WCN7750 "Orne" Bluetooth Driver.
 *
 * Verified live hardware truth (Boots #62..#94 + capture/runtime-diff/bt-stage6):
 *   - UART:    QUP2 SE6 @ 0x00898000 (QUP2 @ 0x008c0000, hwver=0x40030000, os=16, proto=2, FIFO 48/48)
 *   - Clocks:  GCC 0x00100000, vote=0x52010 (core=0, s_ahb=1, m_ahb=2, core_2x=3, s6=10),
 *              CBCR=0x1e76c, RCG=0x1e77c (7.3728 MHz/div4 @ 115200,
 *              51.2 MHz [src=6 GPLL0_EVEN 300MHz, M=64, N=375] / div1 @ 3.2 Mbaud)
 *   - Pads:    TLMM GPIO 24 (CTS), 25 (RTS), 26 (TX), 27 (RX), func=1 (qup2_se6) +
 *              TLMM GPIO 18 (wcn_sw_ctrl, func=1, pull-down, shared with WCN7750 Wi-Fi)
 *   - bt_en:   SPMI v8 Bus 0 PM8550VE-D (SID 3) GPIO 3, PPID 0x38a (APID=630, EE=0, DIG_VIN=2)
 *   - Power:   RPMh L3D_E0 (1.2V/7), L2D_E0 (1.8V/7), S2D_E0 (0.976V/0), S4D_E0 (1.856V/0),
 *              S4F_E0 (1.304V/7), S3D_E0 (2.156V/0) + refcounted rfclka1 (OPD_CLK_CLIENT_BT)
 *   - FW:      UFS LUN4 FAT12 bluetooth_<slot>:image/ornbtfw10.tlv (.mbn if absent or rejected) + ornnv10.bin
 *   - Protocol: Opd2515BtProto.h (H4 4400B + symmetric QCA IBS + Orne NVM + macOS 27.3 shims
 *              + BLE 5.0+ lerdy + BLE silent-peripheral lesec) shared with Gate C host tests.
 */
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/proc.h>
#include <sys/select.h>
#include <sys/sysctl.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <miscfs/devfs/devfs.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>

#include "Opd2515Rproc.h"
#include "Opd2515BtProto.h"

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void IOSleep(unsigned int milliseconds);
extern int  opd2515_lpm_is_sleeping(void);
extern void IODelay(unsigned int microseconds);
extern void *IOMallocData(vm_size_t size);
extern void IOFreeData(void *address, vm_size_t size);
extern void sm8845_usbcon_printf(const char *fmt, ...) __printflike(1, 2);
extern void sm8845_usbcon_register_cmd(int (*fn)(const char *line));
extern int opd2515_fw_read_slot_file(const char *part_base, const char *path,
                                     uint8_t **out_buf, uint32_t *out_size,
                                     char *out_part_used, size_t out_part_cap);
extern void opd2515_fw_free_buf(uint8_t *buf, uint32_t size);
extern void opd2515_bt_publish_service(const uint8_t mac[6], uint32_t speed);
extern void opd2515_bt_default_mac(uint8_t out[6]);

extern struct sysctl_oid_list sysctl__kern_children;

/* ---- Hardware addresses ---- */
#define BT_GCC_PA        0x00100000UL
#define BT_QUP2_PA       0x008c0000UL
#define BT_SE6_PA        0x00898000UL
#define BT_TLMM_PA       0x0f100000UL
#define BT_SPMI_CORE_PA  0x0c400000UL
#define BT_SPMI_MAP_PA   0x0c403000UL
#define BT_SPMI_OWN0_PA  0x0c42a000UL
#define BT_SPMI_CHN_PA   0x0c900000UL

#define BT_GCC_VOTE      0x52010u
#define BT_S6_CBCR       0x1e76cu
#define BT_S6_RCG        0x1e77cu
#define BT_EN_PPID       0x38au

/* ---- Gunyah EL2 ISV=1 single-instruction MMIO ---- */
__attribute__((noinline))
static uint32_t bt_rd32(vm_offset_t base, uint32_t off) {
    uint32_t v = 0;
    uintptr_t a = (uintptr_t)base + (uintptr_t)off;
    __asm__ volatile("ldr %w0, [%1]\n\tdsb ld" : "=r"(v) : "r"(a) : "memory");
    return v;
}

__attribute__((noinline))
static void bt_wr32(vm_offset_t base, uint32_t off, uint32_t v) {
    uintptr_t a = (uintptr_t)base + (uintptr_t)off;
    __asm__ volatile("dsb st\n\tstr %w0, [%1]\n\tdsb sy" : : "r"(v), "r"(a) : "memory");
}

static uint32_t bt_now_ms(void) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return (uint32_t)(ns / 1000000ULL);
}

/* ---- Driver state ---- */
static uint8_t gActiveMac[6]   = { 0x02, 0x25, 0x15, 0x07, 0x75, 0x01 };

static vm_offset_t gGcc, gQup2, gSe, gPads[4], gPadSwCtrl;
static vm_offset_t gSpmiCore, gSpmiMap, gSpmiOwn, gSpmiChn;
static int32_t gBtApid = -1;
static uint32_t gTxDepth = 48u, gRxDepth = 48u, gOversamp = 16u;
static bool gHwReady = false;
static bool gVerOk = false;
static uint8_t gHciVer = 0u, gLmpVer = 0u;
static uint16_t gMfr = 0u;
static char gFwLabel[64] = "BTFW.ORNE.1.0";
static bool gIbsEnable = true;

/* /dev/cu.BLTH state */
static lck_grp_t *gBtLckGrp = NULL;
static lck_mtx_t *gBtLock = NULL;
static struct selinfo gRsel, gWsel;
static void *gDevNode = NULL;
static int gDevMajor = -1;
static int gWorkerWake = 0;

static uint8_t *gRxBuf = NULL, *gTxBuf = NULL;
static uint8_t *gHpBuf = NULL, *gCpBuf = NULL;
static uint32_t gRxHead, gRxLen, gTxHead, gTxLen;
static uint8_t gTermios[72];
static bool gDevOpen = false;
static bool gFreshClient = false;
static volatile bool gCtrlUp = false;
static volatile bool gCtrlFailed = false;
static volatile bool gBootReq = false;
static volatile bool gStopReq = false;
static volatile bool gResetReq = false;
static volatile bool gNvmDumpReq = false;
static volatile bool gScanReq = false;
static volatile bool gLeTestReq = false;
static volatile uint32_t gLeTestMask = 0u;
static bool gUseMbn = false;
static bool gFwRejected = false; /* controller refused the rampatch in the last bring-up attempt */
static uint32_t gRxH4Cnt[6];
static volatile int gScoFcReq = -1;
static bool gScoNvmTag28 = false;
static volatile uint32_t gTraceMode = 0u;
static volatile uint32_t gTraceBudget = 0u;

/* Protocol engine + framers + IBS + TX self-heal guard (pump thread owns these once up) */
static OpdBtEngine      gEngine;
static OpdBtIbs         gIbs;
static OpdBtHostFramer  gHostFramer;
static OpdBtChipFramer  gChipFramer;
static OpdBtTxGuard     gTxGuard;

/* Bring-up & SCO scratch (static so bt_hw_bringup/bt_xchg/pump stay << 512 B stack) */
static uint8_t          gXchgFramerBuf[512];
static uint8_t          gBringupResp[512];
static uint8_t          gScoEnhBuf[64];
static uint8_t          gScoSplitBuf[64];

/* Transport / cdev statistics */
static volatile uint32_t gStatOpens = 0u, gStatQbtReads = 0u;
static volatile uint32_t gStatRxBytes = 0u, gStatTxBytes = 0u;
static volatile uint32_t gStatRxDrops = 0u, gStatRfrHold = 0u, gStatTxFail = 0u;
static uint32_t gLastActivityMs = 0u;

/* ---- Ring helpers ---- */
static void rx_push_locked(const uint8_t *b, uint32_t n) {
    if (!gRxBuf || !gDevOpen || !n) return;
    if (gRxLen + n > OPD_BT_FIFO_SZ) {
        gStatRxDrops += n;
        return;
    }
    for (uint32_t i = 0; i < n; ++i) {
        gRxBuf[(gRxHead + gRxLen) % OPD_BT_FIFO_SZ] = b[i];
        gRxLen++;
    }
    wakeup(&gRxLen);
    selwakeup(&gRsel);
}

static void rx_push_cb(void *ctx, const uint8_t *b, uint32_t n) {
#pragma unused(ctx)
    lck_mtx_lock(gBtLock);
    rx_push_locked(b, n);
    lck_mtx_unlock(gBtLock);
}

static uint32_t rx_free_space(void) {
    lck_mtx_lock(gBtLock);
    uint32_t free_sp = (!gDevOpen) ? OPD_BT_FIFO_SZ : (OPD_BT_FIFO_SZ - gRxLen);
    lck_mtx_unlock(gBtLock);
    return free_sp;
}

static bool tx_peek_first(uint8_t *out) {
    bool has = false;
    lck_mtx_lock(gBtLock);
    if (gTxLen > 0u) {
        if (out) *out = gTxBuf[gTxHead];
        has = true;
    }
    lck_mtx_unlock(gBtLock);
    return has;
}

static uint32_t tx_pop(uint8_t *out, uint32_t maxn) {
    lck_mtx_lock(gBtLock);
    uint32_t n = gTxLen < maxn ? gTxLen : maxn;
    for (uint32_t i = 0; i < n; ++i) {
        out[i] = gTxBuf[gTxHead];
        gTxHead = (gTxHead + 1u) % OPD_BT_FIFO_SZ;
        gTxLen--;
    }
    if (n) {
        wakeup(&gTxLen);
        selwakeup(&gWsel);
    }
    lck_mtx_unlock(gBtLock);
    return n;
}

/* ---- SPMI v8 Bus 0 helpers ---- */
static bool spmi_map_once(void) {
    if (gSpmiCore) return true;
    gSpmiCore = ml_io_map(BT_SPMI_CORE_PA, 0x1000);
    gSpmiMap  = ml_io_map(BT_SPMI_MAP_PA,  0x8000);
    gSpmiOwn  = ml_io_map(BT_SPMI_OWN0_PA, 0x8000);
    return gSpmiCore && gSpmiMap && gSpmiOwn;
}

static int32_t spmi_find_apid(uint32_t ppid, uint32_t *outOwn) {
    if (!spmi_map_once()) return -1;
    uint32_t ver = bt_rd32(gSpmiCore, 0x00u);
    uint32_t feat = bt_rd32(gSpmiCore, 0x04u);
    uint32_t maxApids = (((ver >> 28) & 0xfu) >= 8u) ? (feat & 0x1fffu) : (feat & 0x7ffu);
    if (!maxApids || maxApids > 4096u) maxApids = 2048u;
    for (uint32_t a = 0; a < maxApids; ++a) {
        uint32_t m = bt_rd32(gSpmiMap, a * 4u);
        if ((m & 0xfffu) == ppid && (m >> 31)) {
            if (outOwn) *outOwn = bt_rd32(gSpmiOwn, a * 4u);
            return (int32_t)a;
        }
    }
    return -1;
}

static bool spmi_wr8(int32_t apid, uint8_t reg, uint8_t val) {
    if (apid < 0) return false;
    if (!gSpmiChn) {
        uint64_t pa = BT_SPMI_CHN_PA + (uint64_t)(uint32_t)apid * 0x200ULL;
        gSpmiChn = ml_io_map(pa & ~0xfffULL, 0x1000);
        if (!gSpmiChn) return false;
    }
    uint32_t off = (uint32_t)(((uint64_t)(uint32_t)apid * 0x200ULL) & 0xfffULL);
    bt_wr32(gSpmiChn, off + 0x10u, val);
    bt_wr32(gSpmiChn, off + 0x00u, (uint32_t)reg << 4);
    uint32_t st = 0;
    for (unsigned t = 0; t < 500u; ++t) {
        st = bt_rd32(gSpmiChn, off + 0x08u);
        if (st & 1u) break;
        IODelay(2);
    }
    return st == 1u;
}

/* ---- GENI UART FIFO helpers ---- */
static bool se_rcg_set(uint32_t src, uint32_t m, uint32_t n) {
    uint32_t cfg0 = bt_rd32(gGcc, BT_S6_RCG + 0x04u);
    uint32_t cfg = (cfg0 & ~(0x1fu | (7u << 8) | (3u << 12))) | 1u | (src << 8) |
                   ((n && m != n) ? (2u << 12) : 0u);
    if (n) {
        uint32_t d = n;
        if (d < m) d = m;
        if (d > 2u * (n - m)) d = 2u * (n - m);
        bt_wr32(gGcc, BT_S6_RCG + 0x08u, m & 0xffffu);
        bt_wr32(gGcc, BT_S6_RCG + 0x0cu, (~(n - m)) & 0xffffu);
        bt_wr32(gGcc, BT_S6_RCG + 0x10u, (~d) & 0xffffu);
    }
    bt_wr32(gGcc, BT_S6_RCG + 0x04u, cfg);
    bt_wr32(gGcc, BT_S6_RCG + 0x00u, bt_rd32(gGcc, BT_S6_RCG + 0x00u) | 1u);
    for (unsigned i = 0; i < 500u && (bt_rd32(gGcc, BT_S6_RCG + 0x00u) & 1u); ++i) IODelay(2);
    return (bt_rd32(gGcc, BT_S6_RCG + 0x00u) & 1u) == 0u;
}

static bool se_set_baud(uint32_t baud) {
    uint64_t want = (uint64_t)baud * gOversamp;
    uint32_t hz = 0, src = 6u, m = 0, n = 0;
    if (baud == 115200u) {
        hz = 7372800u; src = 6u; m = 384u; n = 15625u;
    } else if (baud == 3200000u) {
        hz = 51200000u; src = 6u; m = 64u; n = 375u;
    } else {
        return false;
    }
    if ((hz % want) != 0u) return false;
    uint32_t div = (uint32_t)(hz / want);
    if (!se_rcg_set(src, m, n)) return false;
    bt_wr32(gSe, 0x7cu, 0u);
    bt_wr32(gSe, 0x48u, (div << 4) | 1u);
    bt_wr32(gSe, 0x4cu, (div << 4) | 1u);
    return true;
}

static bool se_tx_two(const uint8_t *b1, uint32_t n1, const uint8_t *b2, uint32_t n2) {
    uint32_t totLen = n1 + n2;
    if (!totLen || !gSe) return true;
    if (gHwReady && opd_bt_txguard_should_skip_tx(&gTxGuard)) {
        gStatTxFail++;
        return false;
    }
    bt_wr32(gSe, 0x618u, 0xffffffffu);
    bt_wr32(gSe, 0x270u, totLen);
    bt_wr32(gSe, 0x600u, 1u << 27); /* UART_START_TX */
    uint64_t dl = 0;
    uint32_t toMs = gHwReady ? opd_bt_txguard_tx_timeout_ms(&gTxGuard, totLen)
                             : (250u + totLen / 16u);
    clock_interval_to_deadline(toMs, NSEC_PER_MSEC, &dl);
    for (uint32_t i = 0; i < totLen; ++i) {
        while ((bt_rd32(gSe, 0x800u) & 0x0fffffffu) >= gTxDepth) {
            if (mach_absolute_time() > dl) goto stuck;
        }
        bt_wr32(gSe, 0x700u, (i < n1) ? b1[i] : b2[i - n1]);
    }
    while (!(bt_rd32(gSe, 0x610u) & 1u)) {
        if (mach_absolute_time() > dl) goto stuck;
    }
    bt_wr32(gSe, 0x618u, 1u);
    gStatTxBytes += totLen;
    if (gHwReady) opd_bt_txguard_on_ok(&gTxGuard);
    return true;
stuck: {
    uint32_t ios = bt_rd32(gSe, 0x908u);
    uint32_t mirq = bt_rd32(gSe, 0x610u);
    uint32_t txf = bt_rd32(gSe, 0x800u);
    bt_wr32(gSe, 0x604u, 1u << 2);
    IODelay(1000);
    if (!(bt_rd32(gSe, 0x610u) & (1u << 4))) {
        bt_wr32(gSe, 0x604u, 1u << 1);
        IODelay(1000);
    }
    bt_wr32(gSe, 0x618u, 0xffffffffu);
    gStatTxFail++;
    if (gHwReady) {
        bool firstFail = (gTxGuard.consec_fail == 0u);
        bool tripped = opd_bt_txguard_on_fail(&gTxGuard, bt_now_ms());
        if (firstFail) {
            sm8845_usbcon_printf("[bt] UART TX timeout (len=%u to=%ums ios=0x%x mirq=0x%x txf=0x%x)\r\n",
                                 totLen, toMs, ios, mirq, txf);
        }
        if (tripped) {
            sm8845_usbcon_printf("[bt] TX fuse TRIPPED (consec=%u trips=%u rec=%u/%u ios=0x%x)\r\n",
                                 gTxGuard.consec_fail, gTxGuard.trips,
                                 gTxGuard.consec_recoveries, OPD_BT_TXGUARD_MAX_AUTO, ios);
            if (opd_bt_txguard_take_hw_err(&gTxGuard) && gDevOpen) {
                static const uint8_t kHwErr[4] = { 0x04u, 0x10u, 0x01u, 0x01u };
                rx_push_cb(NULL, kHwErr, (uint32_t)sizeof(kHwErr));
            }
        }
    }
    return false;
}
}

static bool se_tx(const uint8_t *b, uint32_t n) {
    return se_tx_two(b, n, NULL, 0u);
}

static bool se_rx_byte(uint8_t *out) {
    if (!gSe || (bt_rd32(gSe, 0x804u) & 0x1ffffffu) == 0u) return false;
    *out = (uint8_t)(bt_rd32(gSe, 0x780u) & 0xffu);
    gStatRxBytes++;
    return true;
}

static void se_drain_ms(uint32_t ms) {
    uint64_t dl = 0;
    clock_interval_to_deadline(ms, NSEC_PER_MSEC, &dl);
    do {
        while (bt_rd32(gSe, 0x804u) & 0x1ffffffu) (void)bt_rd32(gSe, 0x780u);
        IODelay(50);
    } while (mach_absolute_time() < dl);
}

/* ---- IBS transport callbacks ---- */
static void ibs_tx1_cb(void *ctx, uint8_t b) {
#pragma unused(ctx)
    (void)se_tx(&b, 1u);
}
static bool ibs_rx1_cb(void *ctx, uint8_t *out_b) {
#pragma unused(ctx)
    return se_rx_byte(out_b);
}
static uint32_t ibs_now_ms_cb(void *ctx) {
#pragma unused(ctx)
    return bt_now_ms();
}
static void ibs_pause_us_cb(void *ctx, uint32_t us) {
#pragma unused(ctx)
    IODelay(us);
}

/* ---- H4+IBS-aware bring-up command/response exchange (no truncation, ignores 0xFF logs) ---- */
typedef struct {
    OpdBtChipFramer framer;
    uint16_t expect_op;
    int      expect_rtype;
    uint8_t *out_pkt;
    uint32_t out_cap;
    uint32_t out_len;
    bool     found;
    int      status;
    bool     hw_err;
} BtXchgCtx;

static void xchg_on_ibs(void *ctx, uint8_t b);
static void xchg_feed_byte(void *ctx, uint8_t b);

static const OpdBtIbsOps kXchgIbsOps = {
    .tx1      = ibs_tx1_cb,
    .rx1      = ibs_rx1_cb,
    .feed_rx  = xchg_feed_byte,
    .now_ms   = ibs_now_ms_cb,
    .pause_us = ibs_pause_us_cb,
};

static void xchg_on_ibs(void *ctx, uint8_t b) {
    opd_bt_ibs_in(&gIbs, &kXchgIbsOps, ctx, b);
}

static void xchg_on_pkt(void *ctx, uint8_t *p, uint32_t n) {
    BtXchgCtx *x = (BtXchgCtx *)ctx;
    if (p[0] != 0x04u || n < 3u) return;
    if (p[1] == 0xffu) {
        gEngine.soc_logs++;
        return;
    }
    if (p[1] == 0x10u) {
        x->hw_err = true;
        return;
    }
    if (p[1] == 0x0eu && n >= 7u) {
        uint16_t op = opd_bt_rd16(p + 4u);
        if (op == x->expect_op && (x->expect_rtype < 0 || (n >= 8u && p[7] == (uint8_t)x->expect_rtype))) {
            uint32_t cpy = (n < x->out_cap) ? n : x->out_cap;
            if (x->out_pkt && cpy) memcpy(x->out_pkt, p, cpy);
            x->out_len = cpy;
            x->status = (int)p[6];
            x->found = true;
        }
    }
}

static void xchg_feed_byte(void *ctx, uint8_t b) {
    BtXchgCtx *x = (BtXchgCtx *)ctx;
    opd_bt_chip_feed_byte(&x->framer, b, xchg_on_ibs, xchg_on_pkt, x);
}

__attribute__((noinline))
static int bt_xchg(const uint8_t *cmd, uint32_t cmd_len,
                   uint16_t expect_op, int expect_rtype, uint32_t timeout_ms,
                   uint8_t *out_pkt, uint32_t out_cap, uint32_t *out_len) {
    BtXchgCtx x;
    memset(&x, 0, sizeof(x));
    opd_bt_chip_framer_init(&x.framer, gXchgFramerBuf, (uint32_t)sizeof(gXchgFramerBuf));
    x.expect_op = expect_op;
    x.expect_rtype = expect_rtype;
    x.out_pkt = out_pkt;
    x.out_cap = out_cap;
    x.status = -1;

    if (gIbs.on) {
        if (!opd_bt_ibs_wake(&gIbs, &kXchgIbsOps, &x)) {
            sm8845_usbcon_printf("[bt] IBS: no WAKE_ACK to 3 wakes (op=0x%04x) -> IBS OFF\r\n", expect_op);
        }
        x.found = false;
        x.out_len = 0u;
    }
    if (!se_tx(cmd, cmd_len)) return -2;

    uint64_t dl = 0;
    clock_interval_to_deadline(timeout_ms, NSEC_PER_MSEC, &dl);
    while (!x.found && mach_absolute_time() < dl) {
        uint8_t b = 0u;
        if (se_rx_byte(&b)) {
            xchg_feed_byte(&x, b);
        } else {
            IODelay(30);
        }
    }
    if (out_len) *out_len = x.out_len;
    return x.found ? x.status : -1;
}

__attribute__((noinline))
static bool edl_download_blob(const char *tag, const uint8_t *data, uint32_t size, bool ackEach, bool *rejected) {
    uint32_t segs = 0u;
    for (uint32_t off = 0u; off < size; ) {
        uint32_t n = size - off;
        if (n > 243u) n = 243u;
        bool last = (off + n >= size) || (n < 243u);
        uint8_t hdr[6] = { 0x01u, 0x00u, 0xfcu, (uint8_t)(n + 2u), 0x1eu, (uint8_t)n };
        if (!se_tx_two(hdr, sizeof(hdr), data + off, n)) {
            sm8845_usbcon_printf("[bt] %s: TX failed at seg %u (off=%u/%u)\r\n", tag, segs, off, size);
            return false;
        }
        if (ackEach || last) {
            BtXchgCtx x;
            memset(&x, 0, sizeof(x));
            opd_bt_chip_framer_init(&x.framer, gXchgFramerBuf, (uint32_t)sizeof(gXchgFramerBuf));
            x.expect_op = 0xfc00u;
            x.expect_rtype = 0x1eu;
            x.status = -1;
            uint64_t dl = 0;
            clock_interval_to_deadline(last ? 1000u : 100u, NSEC_PER_MSEC, &dl);
            while (!x.found && !x.hw_err && mach_absolute_time() < dl) {
                uint8_t b = 0u;
                if (se_rx_byte(&b)) xchg_feed_byte(&x, b);
                else IODelay(25);
            }
            if (!x.found || x.status != 0) {
                if (rejected) *rejected = opd_bt_fw_rejected(x.found, x.status);
                sm8845_usbcon_printf("[bt] %s: bad CC at seg %u (found=%u st=%d hwErr=%u)\r\n",
                                     tag, segs, x.found ? 1u : 0u, x.status, x.hw_err ? 1u : 0u);
                return false;
            }
        } else {
            IODelay(60);
            uint8_t b = 0u;
            uint32_t seen = 0u;
            uint8_t head2[2] = { 0u, 0u };
            while (se_rx_byte(&b)) {
                if (seen < 2u) head2[seen] = b;
                seen++;
            }
            if (seen >= 2u && head2[0] == 0x04u && head2[1] == 0x10u) {
                sm8845_usbcon_printf("[bt] %s: HW error event at seg %u\r\n", tag, segs);
                return false;
            }
        }
        off += n;
        segs++;
    }
    sm8845_usbcon_printf("[bt] %s downloaded OK (%u B, %u segs, ackEach=%u)\r\n",
                         tag, size, segs, ackEach ? 1u : 0u);
    return true;
}

/* ---- Full WCN7750 Orne 3.2 Mbaud Bring-up ---- */
__attribute__((noinline))
static bool bt_hw_bringup(void) {
    sm8845_usbcon_printf("\r\n[bt] === WCN7750 Orne 3.2 Mbaud Bring-Up ===\r\n");
    uint32_t own = 0xffffffffu;
    gBtApid = spmi_find_apid(BT_EN_PPID, &own);
    if (gBtApid < 0 || own != 0u) {
        sm8845_usbcon_printf("[bt] REFUSED: bt_en PPID 0x%03x APID=%d own=0x%x\r\n", BT_EN_PPID, gBtApid, own);
        return false;
    }

    /* 1. Map GCC, QUP2, SE6, TLMM GPIO 24..27 + shared GPIO 18 (wcn_sw_ctrl) */
    if (!gGcc)  gGcc  = ml_io_map(BT_GCC_PA,  0xb0000);
    if (!gQup2) gQup2 = ml_io_map(BT_QUP2_PA, 0x1000);
    if (!gSe)   gSe   = ml_io_map(BT_SE6_PA,  0x4000);
    for (unsigned i = 0; i < 4u; ++i) {
        if (!gPads[i]) gPads[i] = ml_io_map(BT_TLMM_PA + (24ULL + i) * 0x1000ULL, 0x1000);
    }
    if (!gPadSwCtrl) gPadSwCtrl = ml_io_map(BT_TLMM_PA + 18ULL * 0x1000ULL, 0x1000);
    if (!gGcc || !gQup2 || !gSe || !gPads[0] || !gPads[1] || !gPads[2] || !gPads[3]) {
        sm8845_usbcon_printf("[bt] MMIO map failed\r\n");
        return false;
    }

    /* 2. Power 6 WCN RPMh rails (max-aggregated across BT/Wi-Fi) + refcounted rfclka1 */
    (void)opd2515_rpmh_vrm_vote_client("L3D_E0", OPD_VRM_CLIENT_BT, 1200u, 7u, 1);
    (void)opd2515_rpmh_vrm_vote_client("L2D_E0", OPD_VRM_CLIENT_BT, 1800u, 7u, 1);
    (void)opd2515_rpmh_vrm_vote_client("S2D_E0", OPD_VRM_CLIENT_BT,  976u, 0u, 1);
    (void)opd2515_rpmh_vrm_vote_client("S4D_E0", OPD_VRM_CLIENT_BT, 1856u, 0u, 1);
    (void)opd2515_rpmh_vrm_vote_client("S4F_E0", OPD_VRM_CLIENT_BT, 1304u, 7u, 1);
    (void)opd2515_rpmh_vrm_vote_client("S3D_E0", OPD_VRM_CLIENT_BT, 2156u, 0u, 1);
    (void)opd2515_rpmh_clk_vote_client("rfclka1", OPD_CLK_CLIENT_BT, 1);

    /* 3. Vote GCC Wrap2 + SE6 clocks */
    bt_wr32(gGcc, BT_GCC_VOTE, bt_rd32(gGcc, BT_GCC_VOTE) | 0x0fu | (1u << 10));
    for (unsigned i = 0; i < 100u; ++i) {
        uint32_t c = bt_rd32(gGcc, 0x232a0u) | bt_rd32(gGcc, 0x232b4u) | bt_rd32(gGcc, BT_S6_CBCR);
        if ((c & (1u << 31)) == 0u) break;
        IODelay(10);
    }
    if (((bt_rd32(gGcc, 0x232a0u) | bt_rd32(gGcc, 0x232b4u) | bt_rd32(gGcc, BT_S6_CBCR)) & (1u << 31)) != 0u) {
        sm8845_usbcon_printf("[bt] Wrap2/SE6 clock stuck OFF\r\n");
        return false;
    }

    uint32_t hwver = bt_rd32(gQup2, 0x04u);
    uint32_t fw = bt_rd32(gSe, 0x68u);
    if (((fw >> 8) & 0xffu) != 2u) {
        sm8845_usbcon_printf("[bt] SE6 proto=%u (not UART)\r\n", (fw >> 8) & 0xffu);
        return false;
    }
    gOversamp = (hwver >= 0x20050000u) ? 16u : 32u;
    gTxDepth = (bt_rd32(gSe, 0xe24u) >> 16) & 0x3fu;
    gRxDepth = (bt_rd32(gSe, 0xe28u) >> 16) & 0x3fu;
    if (!gTxDepth) gTxDepth = 16u;
    if (!gRxDepth) gRxDepth = 16u;

    /* 4. Configure GENI UART FIFO mode @ 115200 8N1 (auto-RFR enabled) */
    bt_wr32(gSe, 0x634u, 1u << 1);
    IODelay(1000);
    bt_wr32(gSe, 0xe18u, 0u);
    bt_wr32(gSe, 0x618u, 0xffffffffu);
    bt_wr32(gSe, 0x648u, 0xffffffffu);
    bt_wr32(gSe, 0xc44u, 0xffffffffu);
    bt_wr32(gSe, 0xd44u, 0xffffffffu);
    bt_wr32(gSe, 0x28u,  bt_rd32(gSe, 0x28u) | 0x7fu);
    bt_wr32(gSe, 0xe30u, bt_rd32(gSe, 0xe30u) | 0xfu);
    bt_wr32(gSe, 0x24u,  0x7fu);
    bt_wr32(gSe, 0x20u,  1u);
    bt_wr32(gSe, 0xe1cu, bt_rd32(gSe, 0xe1cu) | 0xfu);
    bt_wr32(gSe, 0x258u, bt_rd32(gSe, 0x258u) & ~1u);
    bt_wr32(gSe, 0x810u, 2u);
    bt_wr32(gSe, 0x814u, gRxDepth - 4u);
    bt_wr32(gSe, 0x614u, bt_rd32(gSe, 0x614u) | 0x31u);
    bt_wr32(gSe, 0x644u, bt_rd32(gSe, 0x644u) | 0x21u);
    bt_wr32(gSe, 0x260u, 0xfu); bt_wr32(gSe, 0x264u, 0u);
    bt_wr32(gSe, 0x284u, 0xfu); bt_wr32(gSe, 0x288u, 0u);
    bt_wr32(gSe, 0x25cu, 1u << 1); /* ignore CTS at boot */
    bt_wr32(gSe, 0x2a4u, 0u); bt_wr32(gSe, 0x280u, 0u); bt_wr32(gSe, 0x2a8u, 0u);
    bt_wr32(gSe, 0x268u, 8u); bt_wr32(gSe, 0x28cu, 8u);
    bt_wr32(gSe, 0x26cu, 0u); bt_wr32(gSe, 0x294u, 160u);
    bt_wr32(gSe, 0x22cu, 0u);
    bt_wr32(gSe, 0x2acu, 0u); /* auto RFR */
    if (!se_set_baud(115200u)) {
        sm8845_usbcon_printf("[bt] 115200 RCG config failed\r\n");
        return false;
    }
    bt_wr32(gSe, 0x630u, 1u << 27); /* S_START_READ */

    /* 5. Mux GPIO 24..27 (qup2_se6) + GPIO 18 (wcn_sw_ctrl) & power-cycle bt_en */
    static const uint32_t kPulls[4] = { 0u, 1u, 3u, 0u };
    for (unsigned i = 0; i < 4u; ++i) {
        uint32_t nv = (bt_rd32(gPads[i], 0x00u) & ~0x3ffu) | (1u << 2) | kPulls[i];
        if (nv & (1u << 11)) nv |= (1u << 12);
        bt_wr32(gPads[i], 0x00u, nv);
    }
    if (gPadSwCtrl) {
        uint32_t sw = (bt_rd32(gPadSwCtrl, 0x00u) & ~0x3ffu) | (1u << 2) | 1u;
        if (sw & (1u << 11)) sw |= (1u << 12);
        bt_wr32(gPadSwCtrl, 0x00u, sw);
    }
    (void)spmi_wr8(gBtApid, 0x41, 0x02); /* DIG_VIN=2 */
    (void)spmi_wr8(gBtApid, 0x42, 0x05); /* NO_PULL */
    (void)spmi_wr8(gBtApid, 0x40, 0x01); /* DIGITAL_OUTPUT */
    (void)spmi_wr8(gBtApid, 0x44, 0x00); /* LOW first for clean cold reset */
    (void)spmi_wr8(gBtApid, 0x46, 0x80); /* ENABLE */
    IOSleep(60);
    (void)spmi_wr8(gBtApid, 0x44, 0x80); /* HIGH */
    IOSleep(120);
    while (bt_rd32(gSe, 0x804u) & 0x1ffffffu) (void)bt_rd32(gSe, 0x780u);

    /* Keep IBS disarmed during ROM 115200 & rampatch/NVM download */
    opd_bt_ibs_reset(&gIbs, false, bt_now_ms());

    /* 6. Ping ROM at 115200 */
    static const uint8_t kHciReset[] = { 0x01, 0x03, 0x0c, 0x00 };
    static const uint8_t kEdlVer[]   = { 0x01, 0x00, 0xfc, 0x01, 0x19 };
    static const uint8_t kEdlBuild[] = { 0x01, 0x00, 0xfc, 0x01, 0x20 };
    static const uint8_t kSet32M[]   = { 0x01, 0x48, 0xfc, 0x01, 0x11 };
    uint32_t rlen = 0u;

    int st = bt_xchg(kHciReset, sizeof(kHciReset), 0x0c03u, -1, 400u, gBringupResp, sizeof(gBringupResp), &rlen);
    if (st < 0) {
        static const uint8_t kFd[1] = { 0xfdu };
        (void)se_tx(kFd, 1u);
        IOSleep(20);
        st = bt_xchg(kHciReset, sizeof(kHciReset), 0x0c03u, -1, 400u, gBringupResp, sizeof(gBringupResp), &rlen);
        if (st < 0) {
            sm8845_usbcon_printf("[bt] ROM HCI_Reset failed at 115200 (st=%d)\r\n", st);
            return false;
        }
    }
    (void)bt_xchg(kEdlVer, sizeof(kEdlVer), 0xfc00u, 0x19, 300u, gBringupResp, sizeof(gBringupResp), &rlen);
    sm8845_usbcon_printf("[bt] ROM alive @ 115200 (EDL_VER rx=%uB)\r\n", rlen);

    /* 7. Switch to 3.2 Mbaud (0xFC48 0x11 -> RCG 51.2MHz / div1) */
    bt_wr32(gSe, 0x2acu, (1u << 31) | (1u << 1)); /* deassert RFR */
    if (!se_tx(kSet32M, sizeof(kSet32M))) return false;
    IOSleep(5);
    if (!se_set_baud(3200000u)) {
        sm8845_usbcon_printf("[bt] 3.2 Mbaud RCG config failed\r\n");
        return false;
    }
    bt_wr32(gSe, 0x2acu, 0u); /* auto RFR */
    se_drain_ms(20u);
    uint32_t ios = bt_rd32(gSe, 0x908u);
    if (((ios >> 1) & 1u) == 0u) {
        bt_wr32(gSe, 0x25cu, 0u); /* enable HW CTS flow control */
    }
    st = bt_xchg(kEdlVer, sizeof(kEdlVer), 0xfc00u, 0x19, 300u, gBringupResp, sizeof(gBringupResp), &rlen);
    if (st != 0) {
        sm8845_usbcon_printf("[bt] 3.2 Mbaud probe failed (st=%d rx=%uB ios=0x%x)\r\n", st, rlen, ios);
        return false;
    }
    sm8845_usbcon_printf("[bt] 3.2 Mbaud link UP (CTS flow=%s)\r\n", (((ios >> 1) & 1u) == 0u) ? "ON" : "ign");

    /* 8. Load & download rampatch (ornbtfw10.tlv -> fallback ornbtfw10.mbn) + ornnv10.bin */
    uint8_t *fwBuf = NULL, *nvBuf = NULL;
    uint32_t fwSz = 0u, nvSz = 0u;
    char fwPart[32], nvPart[32];
    const char *fwPath = gUseMbn ? "image/ornbtfw10.mbn" : "image/ornbtfw10.tlv";
    const char *fwAlt  = gUseMbn ? "image/ornbtfw10.tlv" : "image/ornbtfw10.mbn";
    bool isMbn = gUseMbn;
    if (opd2515_fw_read_slot_file("bluetooth", fwPath, &fwBuf, &fwSz, fwPart, sizeof(fwPart)) != 0) {
        fwPath = fwAlt;
        isMbn = !gUseMbn;
        if (opd2515_fw_read_slot_file("bluetooth", fwPath, &fwBuf, &fwSz, fwPart, sizeof(fwPart)) != 0) {
            sm8845_usbcon_printf("[bt] failed to read %s:%s\r\n",
                                 fwPart[0] ? fwPart : "bluetooth", fwPath);
            return false;
        }
    }
    bool ackFw = false;
    if (!isMbn && fwSz > 15u && !(fwBuf[0] == 0x7fu && fwBuf[1] == 'E')) {
        ackFw = (fwBuf[14] == 0u);
    }
    sm8845_usbcon_printf("[bt] loading rampatch from %s:%s (%u B)\r\n", fwPart, fwPath, fwSz);
    bool ok = edl_download_blob(fwPath, fwBuf, fwSz, ackFw, &gFwRejected);
    opd2515_fw_free_buf(fwBuf, fwSz);
    if (!ok) return false;
    IOSleep(15);

    if (opd2515_fw_read_slot_file("bluetooth", "image/ornnv10.bin", &nvBuf, &nvSz, nvPart, sizeof(nvPart)) != 0) {
        sm8845_usbcon_printf("[bt] failed to read %s:image/ornnv10.bin\r\n",
                             nvPart[0] ? nvPart : "bluetooth");
        return false;
    }
    uint8_t defMac[6];
    opd2515_bt_default_mac(defMac);
    uint32_t patched = opd_bt_patch_orne_nvm(nvBuf, nvSz, gIbsEnable, gIbsEnable, 0x11u, defMac);
    bool tag28Patched = gScoNvmTag28 && opd_bt_patch_orne_nvm_tag28_hci(nvBuf, nvSz);
    sm8845_usbcon_printf("[bt] NVM patched (flags=0x%x, IBS=%s, sleep=%s, baud=3.2M, tag28=%s)\r\n",
                         patched, gIbsEnable ? "on" : "off", gIbsEnable ? "on" : "off",
                         tag28Patched ? "hci" : "stock");
    ok = edl_download_blob("image/ornnv10.bin", nvBuf, nvSz, true, NULL);
    opd2515_fw_free_buf(nvBuf, nvSz);
    if (!ok) return false;
    IOSleep(10);

    /* 9. Disable SoC logging (0xFC17), post-patch HCI_Reset, then arm symmetric IBS */
    static const uint8_t kNoLog[] = { 0x01, 0x17, 0xfc, 0x02, 0x14, 0x00 };
    int logSt = -1;
    uint32_t logTries = 0u;
    for (logTries = 1u; logTries <= 3u && logSt != 0; ++logTries) {
        if (logTries > 1u) se_drain_ms(40u);
        logSt = bt_xchg(kNoLog, sizeof(kNoLog), 0xfc17u, -1, 250u, gBringupResp, sizeof(gBringupResp), &rlen);
    }
    sm8845_usbcon_printf("[bt] SoC logging off: %s (st=%d tries=%u)\r\n",
                         logSt == 0 ? "CONFIRMED" : "NOT confirmed", logSt, logTries - 1u);

    se_drain_ms(20u);
    st = bt_xchg(kHciReset, sizeof(kHciReset), 0x0c03u, -1, 500u, gBringupResp, sizeof(gBringupResp), &rlen);
    if (st != 0) {
        sm8845_usbcon_printf("[bt] post-patch HCI_Reset failed (st=%d)\r\n", st);
        return false;
    }

    /* Arm symmetric QCA IBS now that patched FW is active at 3.2 Mbaud */
    opd_bt_ibs_reset(&gIbs, gIbsEnable, bt_now_ms());

    /* 10. Full H4-framed EDL_BUILD (512 B buffer -> zero truncation!) */
    st = bt_xchg(kEdlBuild, sizeof(kEdlBuild), 0xfc00u, 0x20, 400u, gBringupResp, sizeof(gBringupResp), &rlen);
    if (st == 0 && rlen > 9u) {
        uint32_t slen = gBringupResp[8];
        if (9u + slen > rlen) slen = rlen - 9u;
        if (slen >= sizeof(gFwLabel)) slen = (uint32_t)sizeof(gFwLabel) - 1u;
        for (uint32_t i = 0; i < slen; ++i) {
            uint8_t c = gBringupResp[9u + i];
            gFwLabel[i] = (c >= 32u && c < 127u) ? (char)c : '\0';
        }
        gFwLabel[slen] = '\0';
    }

    /* 11. Read BD_ADDR (0x1009); program 0xFC14 (MSB-first per btqca) if unset/zero & re-read */
    static const uint8_t kReadAddr[] = { 0x01, 0x09, 0x10, 0x00 };
    static const uint8_t kReadVer[]  = { 0x01, 0x01, 0x10, 0x00 };
    bool haveAddr = false;
    st = bt_xchg(kReadAddr, sizeof(kReadAddr), 0x1009u, -1, 300u, gBringupResp, sizeof(gBringupResp), &rlen);
    if (st == 0 && rlen >= 13u) {
        uint8_t nz = gBringupResp[7] | gBringupResp[8] | gBringupResp[9] |
                     gBringupResp[10] | gBringupResp[11] | gBringupResp[12];
        if (nz != 0u) {
            for (unsigned i = 0; i < 6u; ++i) gActiveMac[i] = gBringupResp[12u - i];
            haveAddr = true;
        }
    }
    if (!haveAddr) {
        uint8_t defMac[6];
        opd2515_bt_default_mac(defMac);
        uint8_t setAddr[10] = { 0x01, 0x14, 0xfc, 0x06,
                                defMac[0], defMac[1], defMac[2], defMac[3], defMac[4], defMac[5] };
        int sst = bt_xchg(setAddr, sizeof(setAddr), 0xfc14u, -1, 300u, gBringupResp, sizeof(gBringupResp), &rlen);
        sm8845_usbcon_printf("[bt] 0xFC14 Set_BD_ADDR: rx=%uB st=%d\r\n", rlen, sst);
        st = bt_xchg(kReadAddr, sizeof(kReadAddr), 0x1009u, -1, 300u, gBringupResp, sizeof(gBringupResp), &rlen);
        if (st == 0 && rlen >= 13u) {
            for (unsigned i = 0; i < 6u; ++i) gActiveMac[i] = gBringupResp[12u - i];
            haveAddr = true;
        } else {
            memcpy(gActiveMac, defMac, 6u);
        }
    }

    /* 12. Verify Read_Local_Version (0x1001) + read-only Read_Local_Supported_Codecs (0x100B) */
    gVerOk = false;
    st = bt_xchg(kReadVer, sizeof(kReadVer), 0x1001u, -1, 300u, gBringupResp, sizeof(gBringupResp), &rlen);
    if (st == 0 && rlen >= 15u) {
        gVerOk = true;
        gHciVer = gBringupResp[7];
        gLmpVer = gBringupResp[10];
        gMfr = opd_bt_rd16(gBringupResp + 11u);
    }
    static const uint8_t kReadCodecs[] = { 0x01, 0x0b, 0x10, 0x00 };
    int cst = bt_xchg(kReadCodecs, sizeof(kReadCodecs), 0x100bu, -1, 300u, gBringupResp, sizeof(gBringupResp), &rlen);
    if (cst == 0 && rlen >= 8u) {
        uint8_t nStd = gBringupResp[7];
        sm8845_usbcon_printf("[bt] local_codecs (st=0, nStd=%u):", nStd);
        for (uint32_t i = 0u; i < (uint32_t)nStd && 8u + i < rlen && i < 16u; ++i) {
            sm8845_usbcon_printf(" 0x%02x", gBringupResp[8u + i]);
        }
        sm8845_usbcon_printf("\r\n");
    } else {
        sm8845_usbcon_printf("[bt] local_codecs (st=%d rx=%uB)\r\n", cst, rlen);
    }

    sm8845_usbcon_printf("[bt] PATCHED FW='%s' BD_ADDR=%02x:%02x:%02x:%02x:%02x:%02x ver=%s(hci=%u lmp=%u mfr=0x%04x) ibs=%u READY!\r\n",
                         gFwLabel,
                         gActiveMac[0], gActiveMac[1], gActiveMac[2],
                         gActiveMac[3], gActiveMac[4], gActiveMac[5],
                         gVerOk ? "OK" : "NO", gHciVer, gLmpVer, gMfr, gIbs.on ? 1u : 0u);
    opd2515_bt_publish_service(gActiveMac, 3200000u);
    gHwReady = true;
    return true;
}

__attribute__((noinline))
static bool bt_hw_bringup_with_retry(void) {
    OpdBtFwRetry retry;
    opd_bt_fw_retry_init(&retry, gUseMbn);
    for (;;) {
        gFwRejected = false;
        if (bt_hw_bringup()) return true;
        bool again = opd_bt_fw_retry_failed(&retry, gFwRejected);
        gUseMbn = retry.use_mbn;
        sm8845_usbcon_printf("[bt] bring-up attempt %u/%u failed (rampatch %s)%s\r\n",
                             retry.attempts, retry.budget,
                             gFwRejected ? "rejected by controller" : "not rejected",
                             !again ? "" : (gUseMbn ? ", retrying with .mbn..." : ", retrying with .tlv..."));
        if (gBtApid >= 0) (void)spmi_wr8(gBtApid, 0x44, 0x00);
        if (!again) return false;
        IOSleep(80);
    }
}

__attribute__((noinline))
static void bt_hw_shutdown(void) {
    gHwReady = false;
    gVerOk = false;
    opd_bt_ibs_reset(&gIbs, false, bt_now_ms());
    if (gBtApid >= 0) (void)spmi_wr8(gBtApid, 0x44, 0x00); /* bt_en LOW */
    if (gSe) bt_wr32(gSe, 0x634u, 1u << 1);
    (void)opd2515_rpmh_clk_vote_client("rfclka1", OPD_CLK_CLIENT_BT, 0);
    sm8845_usbcon_printf("[bt] controller powered DOWN\r\n");
}

static void bt_nvm_dump_cb(void *ctx, uint32_t idx, uint16_t tag_id,
                           const uint8_t *data, uint16_t len) {
#pragma unused(ctx)
    uint32_t show = (len < 16u) ? (uint32_t)len : 16u;
    sm8845_usbcon_printf("[bt-nvm] #%02u tag=%-4u(0x%04x) len=%-3u%s:",
                         idx, tag_id, tag_id, len,
                         opd_bt_nvm_is_audio_tag(tag_id) ? " *" : "  ");
    for (uint32_t i = 0u; i < show; ++i) {
        sm8845_usbcon_printf(" %02x", data[i]);
    }
    if (len > show) sm8845_usbcon_printf(" ...");
    sm8845_usbcon_printf("\r\n");
}

__attribute__((noinline))
static void bt_dump_orne_nvm(void) {
    uint8_t *nvBuf = NULL;
    uint32_t nvSz = 0u;
    char nvPart[32];
    if (opd2515_fw_read_slot_file("bluetooth", "image/ornnv10.bin", &nvBuf, &nvSz, nvPart, sizeof(nvPart)) != 0) {
        sm8845_usbcon_printf("\r\n[bt-nvm] failed to read %s:image/ornnv10.bin\r\n",
                             nvPart[0] ? nvPart : "bluetooth");
        return;
    }
    uint8_t wrapType = 0u;
    sm8845_usbcon_printf("\r\n[bt-nvm] === %s:image/ornnv10.bin (%u B) ===\r\n", nvPart, nvSz);
    uint32_t cnt = opd_bt_iter_orne_nvm(nvBuf, nvSz, &wrapType, bt_nvm_dump_cb, NULL);
    sm8845_usbcon_printf("[bt-nvm] END wrapType=%u totalTags=%u (*=audio/hci/sleep candidate)\r\n",
                         wrapType, cnt);
    opd2515_fw_free_buf(nvBuf, nvSz);
}

__attribute__((noinline))
static void bt_hw_recover(const char *reason, bool manual) {
    uint32_t now = bt_now_ms();
    if (manual) gTxGuard.consec_recoveries = 0u;
    opd_bt_txguard_begin_recovery(&gTxGuard, now);
    sm8845_usbcon_printf("\r\n[bt] === WCN7750 Hardware Recovery (%s, trips=%u rec=%u) ===\r\n",
                         reason, gTxGuard.trips, gTxGuard.recoveries);

    lck_mtx_lock(gBtLock);
    gCtrlUp = false;
    gTxHead = gTxLen = 0u;
    wakeup(&gTxLen);
    selwakeup(&gWsel);
    lck_mtx_unlock(gBtLock);

    bt_hw_shutdown();
    IOSleep(80);
    bool ok = bt_hw_bringup_with_retry();
    opd_bt_host_framer_reset(&gHostFramer);
    opd_bt_chip_framer_reset(&gChipFramer);
    opd_bt_engine_clear_links(&gEngine);
    opd_bt_txguard_end_recovery(&gTxGuard, ok);

    lck_mtx_lock(gBtLock);
    gCtrlUp = ok;
    gCtrlFailed = !ok;
    wakeup((void *)&gCtrlUp);
    wakeup(&gRxLen);
    wakeup(&gTxLen);
    selwakeup(&gRsel);
    selwakeup(&gWsel);
    lck_mtx_unlock(gBtLock);
    sm8845_usbcon_printf("[bt] === Recovery %s (totalRec=%u) ===\r\n",
                         ok ? "OK" : "FAILED", gTxGuard.recoveries);
    if (ok && manual && gDevOpen) {
        static const uint8_t kHwErr[4] = { 0x04u, 0x10u, 0x01u, 0x01u };
        rx_push_cb(NULL, kHwErr, (uint32_t)sizeof(kHwErr));
    }
}

/* ---- Runtime H4 pump callbacks ---- */
static void pump_chip_feed_byte(void *ctx, uint8_t b);

static const OpdBtIbsOps kPumpIbsOps = {
    .tx1      = ibs_tx1_cb,
    .rx1      = ibs_rx1_cb,
    .feed_rx  = pump_chip_feed_byte,
    .now_ms   = ibs_now_ms_cb,
    .pause_us = ibs_pause_us_cb,
};

static void pump_on_ibs(void *ctx, uint8_t b) {
    opd_bt_ibs_in(&gIbs, &kPumpIbsOps, ctx, b);
}

static uint32_t gLastAclTxMs = 0u;
static uint16_t gLastAclTxHdl = 0xffffu;

static bool bt_trace_skip_op(uint16_t op) {
    if (gTraceMode != 2u) return false;
    return op == 0x2005u || op == 0x2006u || op == 0x2008u || op == 0x2009u ||
           op == 0x200au || op == 0x200cu || op == 0xfce9u ||
           (op >= 0xfd47u && op <= 0xfd4fu);
}

static bool bt_trace_want_full(uint16_t op) {
    return op == 0x200du || op == 0x2043u || op == 0x2001u || op == 0x2002u ||
           op == 0x2003u || op == 0x2024u || op == 0x2031u || op == 0x2060u ||
           op == 0x0c01u || op == 0x0c31u || op == 0x0c33u || op == 0x0c6du;
}

__attribute__((noinline))
static void bt_trace_print_hex(const uint8_t *p, uint32_t n) {
    uint32_t lim = (n > 32u) ? 32u : n;
    for (uint32_t i = 0u; i < lim; ++i) {
        sm8845_usbcon_printf(" %02x", p[i]);
    }
    if (n > lim) sm8845_usbcon_printf(" ..");
    sm8845_usbcon_printf("\r\n");
}

static void pump_on_chip_pkt(void *ctx, uint8_t *p, uint32_t n) {
#pragma unused(ctx)
    uint32_t now = bt_now_ms();
    if (n > 0u) gRxH4Cnt[(p[0] <= 5u) ? p[0] : 0u]++;
    if (gTraceMode && gTraceBudget > 0u) {
        if (p[0] == 0x05u && n >= 5u) {
            gTraceBudget--;
            sm8845_usbcon_printf("[bt %u] C->H ISO (%uB):", now, n);
            bt_trace_print_hex(p, n);
        } else if (p[0] == 0x04u && n >= 3u && p[1] == 0xffu) {
            if (gTraceBudget > 200u) {
                gTraceBudget--;
                sm8845_usbcon_printf("[bt %u] C->H VSC_EVT (%uB):", now, n);
                bt_trace_print_hex(p, (n > 16u) ? 16u : n);
            }
        } else if (p[0] == 0x02u && n >= 5u) {
            uint16_t hdl = opd_bt_rd16(p + 1u) & 0x0fffu;
            uint16_t cid = (n >= 9u) ? opd_bt_rd16(p + 7u) : 0u;
            uint8_t op1 = (n >= 10u) ? p[9] : 0u;
            gTraceBudget--;
            sm8845_usbcon_printf("[bt %u] C->H ACL h=0x%03x len=%u cid=0x%04x op=0x%02x:", now, hdl, n - 5u, cid, op1);
            bt_trace_print_hex(p, n);
        } else if (p[0] == 0x03u && n >= 4u) {
            uint16_t hf = opd_bt_rd16(p + 1u);
            gTraceBudget--;
            sm8845_usbcon_printf("[bt] C->H SCO h=0x%03x psf=%u len=%u d=%02x %02x %02x %02x %02x %02x %02x %02x\r\n",
                                 hf & 0x0fffu, (hf >> 12) & 3u, p[3],
                                 n > 4u ? p[4] : 0u, n > 5u ? p[5] : 0u,
                                 n > 6u ? p[6] : 0u, n > 7u ? p[7] : 0u,
                                 n > 8u ? p[8] : 0u, n > 9u ? p[9] : 0u,
                                 n > 10u ? p[10] : 0u, n > 11u ? p[11] : 0u);
        } else if (p[0] == 0x04u && n >= 3u && p[1] != 0xffu) {
            if (p[1] == 0x0eu && n >= 7u) {
                uint16_t cop = opd_bt_rd16(p + 4u);
                if (!bt_trace_skip_op(cop)) {
                    gTraceBudget--;
                    sm8845_usbcon_printf("[bt %u] C->H CC 0x%04x st=0x%02x (%uB)", now, cop, p[6], n);
                    if (bt_trace_want_full(cop) && n > 7u) {
                        bt_trace_print_hex(p + 7u, n - 7u);
                    } else {
                        sm8845_usbcon_printf("\r\n");
                    }
                }
            } else {
                bool isAdv = (p[1] == 0x3eu && n >= 4u && (p[3] == 0x02u || p[3] == 0x0du)) ||
                             p[1] == 0x02u || p[1] == 0x22u || p[1] == 0x2fu;
                if (!isAdv) {
                    gTraceBudget--;
                    if (p[1] == 0x13u && n >= 8u && (opd_bt_rd16(p + 4u) & 0x0fffu) == gLastAclTxHdl) {
                        sm8845_usbcon_printf("[bt %u] C->H EVT 0x13 h=0x%03x cnt=%u dt=%ums\r\n",
                                             now, gLastAclTxHdl, (unsigned)opd_bt_rd16(p + 6u),
                                             (unsigned)(now - gLastAclTxMs));
                    } else if (p[1] == 0x3eu && n >= 4u && (p[3] == 0x01u || p[3] == 0x0au || p[3] == 0x29u || p[3] == 0x0cu || p[3] == 0x07u)) {
                        sm8845_usbcon_printf("[bt %u] C->H EVT 0x3e sub=0x%02x (%uB):", now, p[3], n - 3u);
                        bt_trace_print_hex(p + 3u, n - 3u);
                    } else {
                        sm8845_usbcon_printf("[bt %u] C->H EVT 0x%02x len=%u b3=%02x b4=%02x b5=%02x b6=%02x\r\n",
                                             now, p[1], p[2], n > 3u ? p[3] : 0u, n > 4u ? p[4] : 0u,
                                             n > 5u ? p[5] : 0u, n > 6u ? p[6] : 0u);
                    }
                }
            }
        }
    }
    opd_bt_process_chip_pkt(&gEngine, p, n, now, rx_push_cb, NULL);
}

static void pump_chip_feed_byte(void *ctx, uint8_t b) {
    opd_bt_chip_feed_byte(&gChipFramer, b, pump_on_ibs, pump_on_chip_pkt, ctx);
}

__attribute__((noinline))
static void pump_tx_host_pkt(const uint8_t *p, uint32_t n) {
    if (gEngine.sco_mode >= 1u && p[0] == 0x01u && n >= 21u && opd_bt_rd16(p + 1u) == 0x0428u) {
        uint32_t elen = opd_bt_build_enh_sco_from_0428(p, n, gEngine.sco_wbs_hint, gEngine.sco_mode, gScoEnhBuf);
        if (elen == 63u) {
            gEngine.sco_enh_pending = true;
            sm8845_usbcon_printf("[bt] H->C 0x0428 -> 0x043D (mode=%u air=0x%02x host=0x%02x bw=%u wbs=%u vs=0x%04x)\r\n",
                                 gEngine.sco_mode, gScoEnhBuf[14], gScoEnhBuf[36],
                                 (uint32_t)opd_bt_rd16(gScoEnhBuf + 28u),
                                 gEngine.sco_wbs_hint ? 1u : 0u, opd_bt_rd16(p + 16u));
            (void)se_tx(gScoEnhBuf, elen);
            return;
        }
    }
    if (gEngine.sco_mode == 3u && p[0] == 0x03u && n > 64u && (uint32_t)p[3] + 4u == n) {
        uint32_t rem = (uint32_t)p[3];
        const uint8_t *src = p + 4u;
        gScoSplitBuf[0] = 0x03u;
        gScoSplitBuf[1] = p[1];
        gScoSplitBuf[2] = p[2];
        while (rem > 0u) {
            uint32_t chunk = (rem > 60u) ? 60u : rem;
            gScoSplitBuf[3] = (uint8_t)chunk;
            memcpy(gScoSplitBuf + 4u, src, chunk);
            if (!se_tx(gScoSplitBuf, 4u + chunk)) break;
            src += chunk;
            rem -= chunk;
        }
        return;
    }
    (void)se_tx(p, n);
}

__attribute__((noinline))
static void bt_worker_send_sco_fc(int fcVal) {
    uint8_t fcCmd[5] = { 0x01u, 0x2fu, 0x0cu, 0x01u, fcVal ? 1u : 0u };
    /* Route via serialized chip_q without sco_fc_pending so intern_inflight_op absorbs CC cleanly */
    bool ok = opd_bt_push_chip_cmd(&gEngine, fcCmd, (uint32_t)sizeof(fcCmd));
    if (ok) {
        gEngine.sco_flow_ctrl_en = fcVal ? 1u : 0u;
    }
    sm8845_usbcon_printf("[bt] queued 0x0C2F Write_SCO_Flow_Control=%u -> %s\r\n",
                         fcVal ? 1u : 0u, ok ? "q-ok" : "q-full");
}

static void pump_on_host_pkt(void *ctx, uint8_t *p, uint32_t n) {
#pragma unused(ctx)
    uint32_t now = bt_now_ms();
    uint32_t vscBefore = gEngine.vsc_local;
    bool forward = opd_bt_process_host_pkt(&gEngine, p, n, now, rx_push_cb, NULL);
    if (!forward) {
        if (gTraceMode && gTraceBudget > 0u && gEngine.vsc_local != vscBefore && p[0] == 0x01u && n >= 4u) {
            uint16_t vop = opd_bt_rd16(p + 1u);
            if (!bt_trace_skip_op(vop)) {
                gTraceBudget--;
                sm8845_usbcon_printf("[bt] local CC 0x%04x\r\n", vop);
            }
        }
        return;
    }
    if (gTraceMode && gTraceBudget > 0u) {
        if (p[0] == 0x01u && n >= 4u) {
            uint16_t hop = opd_bt_rd16(p + 1u);
            if (!bt_trace_skip_op(hop)) {
                gTraceBudget--;
                sm8845_usbcon_printf("[bt %u] H->C cmd 0x%04x (%uB)", now, hop, n);
                if (bt_trace_want_full(hop) && n > 4u) {
                    bt_trace_print_hex(p + 4u, n - 4u);
                } else {
                    sm8845_usbcon_printf(" d=%02x %02x %02x %02x\r\n",
                                         n > 4u ? p[4] : 0u, n > 5u ? p[5] : 0u,
                                         n > 6u ? p[6] : 0u, n > 7u ? p[7] : 0u);
                }
            }
        } else if (p[0] == 0x02u && n >= 5u) {
            uint16_t hf = opd_bt_rd16(p + 1u);
            gLastAclTxHdl = hf & 0x0fffu;
            gLastAclTxMs = now;
            uint16_t cid = (n >= 9u) ? opd_bt_rd16(p + 7u) : 0u;
            uint8_t op1 = (n >= 10u) ? p[9] : 0u;
            gTraceBudget--;
            sm8845_usbcon_printf("[bt %u] H->C ACL h=0x%03x pb=%u len=%u cid=0x%04x op=0x%02x:",
                                 now, hf & 0x0fffu, (hf >> 12) & 3u, n - 5u, cid, op1);
            bt_trace_print_hex(p, n);
        } else if (p[0] == 0x03u && n >= 4u) {
            gTraceBudget--;
            sm8845_usbcon_printf("[bt] H->C SCO h=0x%03x len=%u d=%02x %02x %02x %02x %02x %02x %02x %02x\r\n",
                                 opd_bt_rd16(p + 1u) & 0x0fffu, p[3],
                                 n > 4u ? p[4] : 0u, n > 5u ? p[5] : 0u,
                                 n > 6u ? p[6] : 0u, n > 7u ? p[7] : 0u,
                                 n > 8u ? p[8] : 0u, n > 9u ? p[9] : 0u,
                                 n > 10u ? p[10] : 0u, n > 11u ? p[11] : 0u);
        }
    }
    if (opd_bt_txguard_should_skip_tx(&gTxGuard)) {
        gStatTxFail++;
        return;
    }
    if (gIbs.on) {
        if (!opd_bt_ibs_wake(&gIbs, &kPumpIbsOps, NULL)) {
            sm8845_usbcon_printf("[bt] IBS: no WAKE_ACK to 3 wakes -> IBS OFF for boot\r\n");
        }
    }
    pump_tx_host_pkt(p, n);
}

/* ---- Standalone 4s passive LE scan test (serial command `bt scan`) ---- */
__attribute__((noinline))
static void run_passive_le_scan(void) {
    if (!gHwReady || gDevOpen) {
        sm8845_usbcon_printf("[bt] scan skipped (hwReady=%u devOpen=%u)\r\n",
                             gHwReady ? 1u : 0u, gDevOpen ? 1u : 0u);
        return;
    }
    static const uint8_t kEvtMask[]   = { 0x01, 0x01, 0x0c, 0x08, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x3f };
    static const uint8_t kLeMask[]    = { 0x01, 0x01, 0x20, 0x08, 0xff, 0x0f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
    static const uint8_t kScanParam[] = { 0x01, 0x0b, 0x20, 0x07, 0x00, 0x10, 0x00, 0x10, 0x00, 0x00, 0x00 };
    static const uint8_t kScanOn[]    = { 0x01, 0x0c, 0x20, 0x02, 0x01, 0x00 };
    static const uint8_t kScanOff[]   = { 0x01, 0x0c, 0x20, 0x02, 0x00, 0x00 };
    uint32_t rlen = 0u;
    (void)bt_xchg(kEvtMask, sizeof(kEvtMask), 0x0c01u, -1, 150u, NULL, 0u, &rlen);
    (void)bt_xchg(kLeMask, sizeof(kLeMask), 0x2001u, -1, 150u, NULL, 0u, &rlen);
    (void)bt_xchg(kScanParam, sizeof(kScanParam), 0x200bu, -1, 150u, NULL, 0u, &rlen);
    (void)bt_xchg(kScanOn, sizeof(kScanOn), 0x200cu, -1, 150u, NULL, 0u, &rlen);

    uint32_t advEvts = 0u, totalBytes = 0u;
    uint64_t dl = 0;
    clock_interval_to_deadline(4000u, NSEC_PER_MSEC, &dl);
    uint8_t prev[4] = { 0u, 0u, 0u, 0u };
    while (mach_absolute_time() < dl) {
        uint8_t b = 0u;
        if (se_rx_byte(&b)) {
            totalBytes++;
            prev[0] = prev[1]; prev[1] = prev[2]; prev[2] = prev[3]; prev[3] = b;
            if (prev[0] == 0x04u && prev[1] == 0x3eu && (prev[3] == 0x02u || prev[3] == 0x0du)) advEvts++;
            if (b == OPD_BT_IBS_WAKE_IND) opd_bt_ibs_in(&gIbs, &kPumpIbsOps, NULL, b);
        } else {
            IODelay(100);
        }
    }
    (void)bt_xchg(kScanOff, sizeof(kScanOff), 0x200cu, -1, 150u, NULL, 0u, &rlen);
    sm8845_usbcon_printf("[bt] 4s passive LE scan complete: adv_reports=%u rx_bytes=%u\r\n", advEvts, totalBytes);
}

/* ---- Bare-metal LE ACL RX test (bypasses bluetoothd completely!) ---- */
static uint16_t gLeTestHdl = 0xffffu;
static uint32_t gLeTestAclRx = 0u;
static uint32_t gLeTestTxMs = 0u;

static void letest_on_pkt(void *ctx, uint8_t *p, uint32_t n) {
#pragma unused(ctx)
    uint32_t now = bt_now_ms();
    if (p[0] == 0x02u) {
        gLeTestAclRx++;
        sm8845_usbcon_printf("[letest %u] RX ACL #%u (%uB):", now, gLeTestAclRx, n);
        bt_trace_print_hex(p, n);
    } else if (p[0] == 0x05u) {
        sm8845_usbcon_printf("[letest %u] RX ISO (%uB):", now, n);
        bt_trace_print_hex(p, n);
    } else if (p[0] == 0x04u && n >= 3u) {
        if (p[1] == 0x3eu && n >= 7u && (p[3] == 0x01u || p[3] == 0x0au || p[3] == 0x29u)) {
            if (p[4] == 0u) gLeTestHdl = opd_bt_rd16(p + 5u) & 0x0fffu;
            sm8845_usbcon_printf("[letest %u] LE_CONN_COMPLETE sub=0x%02x st=0x%02x hdl=0x%03x\r\n",
                                 now, p[3], p[4], (unsigned)gLeTestHdl);
        } else if (p[1] == 0x13u && n >= 8u) {
            sm8845_usbcon_printf("[letest %u] NOCP h=0x%03x cnt=%u dt=%ums\r\n",
                                 now, (unsigned)(opd_bt_rd16(p + 4u) & 0x0fffu),
                                 (unsigned)opd_bt_rd16(p + 6u), (unsigned)(now - gLeTestTxMs));
        } else if (p[1] == 0x05u && n >= 7u) {
            sm8845_usbcon_printf("[letest %u] DISCONN h=0x%03x reason=0x%02x\r\n",
                                 now, (unsigned)(opd_bt_rd16(p + 4u) & 0x0fffu), p[6]);
        } else if (p[1] != 0xffu) {
            sm8845_usbcon_printf("[letest %u] EVT 0x%02x (%uB):", now, p[1], n);
            bt_trace_print_hex(p, (n > 20u) ? 20u : n);
        }
    }
}

__attribute__((noinline))
static void run_le_acl_test(uint32_t mask) {
    sm8845_usbcon_printf("\r\n[letest] === mask=0x%03x (target c0:87:06:19:6e:35) ===\r\n", mask);
    gLeTestHdl = 0xffffu;
    gLeTestAclRx = 0u;
    if (gIbs.on) (void)opd_bt_ibs_wake(&gIbs, &kPumpIbsOps, NULL);
    uint32_t rlen = 0u;
    static const uint8_t kRst[]     = { 0x01, 0x03, 0x0c, 0x00 };
    static const uint8_t kEvtMask[] = { 0x01, 0x01, 0x0c, 0x08, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x3f };
    static const uint8_t kLeMask0[] = { 0x01, 0x01, 0x20, 0x08, 0x1f, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
    static const uint8_t kLeMask1[] = { 0x01, 0x01, 0x20, 0x08, 0x7f, 0xfa, 0x86, 0x3f, 0xff, 0xfb, 0x8f, 0x80 };
    static const uint8_t kEvtP2[]   = { 0x01, 0x63, 0x0c, 0x08, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00 };
    static const uint8_t kLeBuf1[]  = { 0x01, 0x02, 0x20, 0x00 };
    static const uint8_t kLeBuf2[]  = { 0x01, 0x60, 0x20, 0x00 };
    static const uint8_t kHf20[]    = { 0x01, 0x74, 0x20, 0x02, 0x20, 0x01 };
    static const uint8_t kHf26[]    = { 0x01, 0x74, 0x20, 0x02, 0x26, 0x01 };
    static const uint8_t kSubr[]    = { 0x01, 0x7d, 0x20, 0x0a, 0x01, 0x00, 0x23, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
    static const uint8_t kHf2f[]    = { 0x01, 0x74, 0x20, 0x02, 0x2f, 0x01 };
    static const uint8_t kHbuf[]    = { 0x01, 0x33, 0x0c, 0x07, 0x04, 0x04, 0xff, 0x01, 0x00, 0x01, 0x00 };
    static const uint8_t kHfc[]     = { 0x01, 0x31, 0x0c, 0x01, 0x00 };
    static const uint8_t kSsp[]     = { 0x01, 0x56, 0x0c, 0x01, 0x01 };
    static const uint8_t kLeHs[]    = { 0x01, 0x6d, 0x0c, 0x02, 0x01, 0x01 };
    static const uint8_t kSc[]      = { 0x01, 0x7a, 0x0c, 0x01, 0x01 };
    static const uint8_t kDphy[]    = { 0x01, 0x31, 0x20, 0x03, 0x00, 0x01, 0x01 };
    static const uint8_t kFalClr[]  = { 0x01, 0x10, 0x20, 0x00 };
    static const uint8_t kFalAdd[]  = { 0x01, 0x11, 0x20, 0x07, 0x01, 0x35, 0x6e, 0x19, 0x06, 0x87, 0xc0 };
    static const uint8_t kConn0[]   = {
        0x01, 0x0d, 0x20, 0x19, 0x30, 0x00, 0x30, 0x00, 0x00, 0x01,
        0x35, 0x6e, 0x19, 0x06, 0x87, 0xc0, 0x00,
        0x0c, 0x00, 0x18, 0x00, 0x00, 0x00, 0xc8, 0x00, 0x00, 0x00, 0x00, 0x00
    };
    static const uint8_t kConn1[]   = {
        0x01, 0x0d, 0x20, 0x19, 0x30, 0x00, 0x30, 0x00, 0x01, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x06, 0x00, 0x0c, 0x00, 0x00, 0x00, 0x24, 0x00, 0x02, 0x00, 0x0c, 0x00
    };
    if (!(mask & 0x400u)) {
        (void)bt_xchg(kRst, sizeof(kRst), 0x0c03u, -1, 500u, NULL, 0u, &rlen);
        (void)bt_xchg(kEvtMask, sizeof(kEvtMask), 0x0c01u, -1, 200u, NULL, 0u, &rlen);
        if (mask & 0x001u) (void)bt_xchg(kLeMask1, sizeof(kLeMask1), 0x2001u, -1, 200u, NULL, 0u, &rlen);
        else               (void)bt_xchg(kLeMask0, sizeof(kLeMask0), 0x2001u, -1, 200u, NULL, 0u, &rlen);
        if (mask & 0x002u) (void)bt_xchg(kEvtP2, sizeof(kEvtP2), 0x0c63u, -1, 200u, NULL, 0u, &rlen);
        if (mask & 0x004u) (void)bt_xchg(kLeBuf2, sizeof(kLeBuf2), 0x2060u, -1, 200u, NULL, 0u, &rlen);
        else               (void)bt_xchg(kLeBuf1, sizeof(kLeBuf1), 0x2002u, -1, 200u, NULL, 0u, &rlen);
        if (mask & 0x008u) (void)bt_xchg(kHf20, sizeof(kHf20), 0x2074u, -1, 200u, NULL, 0u, &rlen);
        if (mask & 0x010u) {
            (void)bt_xchg(kHf26, sizeof(kHf26), 0x2074u, -1, 200u, NULL, 0u, &rlen);
            (void)bt_xchg(kSubr, sizeof(kSubr), 0x207du, -1, 200u, NULL, 0u, &rlen);
        }
        if (mask & 0x020u) (void)bt_xchg(kHf2f, sizeof(kHf2f), 0x2074u, -1, 200u, NULL, 0u, &rlen);
        if (mask & 0x040u) {
            (void)bt_xchg(kHbuf, sizeof(kHbuf), 0x0c33u, -1, 200u, NULL, 0u, &rlen);
            (void)bt_xchg(kHfc, sizeof(kHfc), 0x0c31u, -1, 200u, NULL, 0u, &rlen);
        }
        if (mask & 0x080u) {
            (void)bt_xchg(kSsp, sizeof(kSsp), 0x0c56u, -1, 200u, NULL, 0u, &rlen);
            (void)bt_xchg(kLeHs, sizeof(kLeHs), 0x0c6du, -1, 200u, NULL, 0u, &rlen);
            (void)bt_xchg(kSc, sizeof(kSc), 0x0c7au, -1, 200u, NULL, 0u, &rlen);
        }
        if (mask & 0x100u) (void)bt_xchg(kDphy, sizeof(kDphy), 0x2031u, -1, 200u, NULL, 0u, &rlen);
    }
    if (mask & 0x200u) {
        (void)bt_xchg(kFalClr, sizeof(kFalClr), 0x2010u, -1, 200u, NULL, 0u, &rlen);
        (void)bt_xchg(kFalAdd, sizeof(kFalAdd), 0x2011u, -1, 200u, NULL, 0u, &rlen);
    }
    const uint8_t *ccmd = (mask & 0x200u) ? kConn1 : kConn0;
    uint32_t clen = (mask & 0x200u) ? sizeof(kConn1) : sizeof(kConn0);
    if (!se_tx(ccmd, clen)) {
        sm8845_usbcon_printf("[letest] se_tx kConn FAIL\r\n");
        return;
    }
    opd_bt_chip_framer_init(&gChipFramer, gCpBuf, OPD_BT_PKT_MAX);
    bool sentMtu = false;
    uint32_t rawBytes = 0u;
    uint64_t dl = 0;
    clock_interval_to_deadline(3500u, NSEC_PER_MSEC, &dl);
    uint64_t mtuDl = 0;
    while (mach_absolute_time() < dl) {
        uint8_t b = 0u;
        if (se_rx_byte(&b)) {
            rawBytes++;
            opd_bt_chip_feed_byte(&gChipFramer, b, pump_on_ibs, letest_on_pkt, NULL);
        } else {
            IODelay(100);
        }
        if (gLeTestHdl != 0xffffu && !sentMtu) {
            sentMtu = true;
            uint8_t mtu[12] = {
                0x02u, (uint8_t)gLeTestHdl, (uint8_t)((gLeTestHdl >> 8) & 0x0fu),
                0x07u, 0x00u, 0x03u, 0x00u, 0x04u, 0x00u, 0x02u, 0x17u, 0x00u
            };
            gLeTestTxMs = bt_now_ms();
            (void)se_tx(mtu, sizeof(mtu));
            sm8845_usbcon_printf("[letest %u] TX ATT MTU 23 h=0x%03x\r\n", gLeTestTxMs, (unsigned)gLeTestHdl);
            clock_interval_to_deadline(1200u, NSEC_PER_MSEC, &mtuDl);
        }
        if (sentMtu && (gLeTestAclRx > 0u || mach_absolute_time() >= mtuDl)) break;
    }
    if (gLeTestHdl != 0xffffu) {
        uint8_t disc[7] = { 0x01u, 0x06u, 0x04u, 0x03u, (uint8_t)gLeTestHdl, (uint8_t)((gLeTestHdl >> 8) & 0x0fu), 0x13u };
        (void)se_tx(disc, sizeof(disc));
        se_drain_ms(50u);
    } else {
        static const uint8_t kCancel[4] = { 0x01u, 0x0eu, 0x20u, 0x00u };
        (void)se_tx(kCancel, sizeof(kCancel));
        se_drain_ms(50u);
    }
    sm8845_usbcon_printf("[letest] DONE mask=0x%03x hdl=0x%03x sentMtu=%u aclRx=%u rawBytes=%u stray=%u\r\n",
                         mask, (unsigned)gLeTestHdl, sentMtu ? 1u : 0u, gLeTestAclRx, rawBytes, gChipFramer.stray);
}

/* ---- /dev/cu.BLTH cdevsw callbacks ---- */
static int bt_cdev_open(dev_t dev, int flags, int devtype, struct proc *p) {
#pragma unused(dev, flags, devtype, p)
    struct timespec ts = { 45, 0 };
    int err = 0;
    lck_mtx_lock(gBtLock);
    if (!gCtrlUp && !gBootReq) {
        gCtrlFailed = false;
        gBootReq = true;
        wakeup(&gWorkerWake);
    }
    while (!gCtrlUp && !gCtrlFailed && err == 0) {
        err = msleep((void *)&gCtrlUp, gBtLock, PZERO | PCATCH, "opd2515-bt-open", &ts);
    }
    if (err == EWOULDBLOCK) err = ETIMEDOUT;
    if (!err && !gCtrlUp) err = ENXIO;
    if (!err && gDevOpen) err = EBUSY;
    if (!err) {
        gDevOpen = true;
        gFreshClient = true;
        gRxHead = gRxLen = gTxHead = gTxLen = 0u;
        gStatOpens++;
        bzero(gTermios, sizeof(gTermios));
        wakeup(&gWorkerWake);
    }
    lck_mtx_unlock(gBtLock);
    sm8845_usbcon_printf("[bt] /dev/cu.BLTH open -> rc=%d (opens=%u)\r\n", err, gStatOpens);
    return err;
}

static int bt_cdev_close(dev_t dev, int flags, int devtype, struct proc *p) {
#pragma unused(dev, flags, devtype, p)
    lck_mtx_lock(gBtLock);
    gDevOpen = false;
    gRxHead = gRxLen = gTxHead = gTxLen = 0u;
    wakeup(&gRxLen);
    wakeup(&gTxLen);
    wakeup(&gWorkerWake);
    selwakeup(&gRsel);
    selwakeup(&gWsel);
    lck_mtx_unlock(gBtLock);
    sm8845_usbcon_printf("[bt] /dev/cu.BLTH closed\r\n");
    return 0;
}

static int bt_cdev_read(dev_t dev, struct uio *uio, int ioflag) {
#pragma unused(dev)
    uint8_t tmp[256];
    int err = 0;
    bool moved = false;

    lck_mtx_lock(gBtLock);
    while (gRxLen == 0u && gDevOpen && gCtrlUp) {
        if (ioflag & IO_NDELAY) { err = EAGAIN; break; }
        err = msleep(&gRxLen, gBtLock, PZERO | PCATCH, "opd2515-bt-rd", NULL);
        if (err) break;
    }
    while (!err && gRxLen > 0u && uio_resid(uio) > 0) {
        user_ssize_t resid = uio_resid(uio);
        uint32_t take = gRxLen;
        if ((user_ssize_t)take > resid) take = (uint32_t)resid;
        if (take > (uint32_t)sizeof(tmp)) take = (uint32_t)sizeof(tmp);
        for (uint32_t i = 0; i < take; ++i) {
            tmp[i] = gRxBuf[gRxHead];
            gRxHead = (gRxHead + 1u) % OPD_BT_FIFO_SZ;
            gRxLen--;
        }
        moved = true;
        lck_mtx_unlock(gBtLock);
        err = uiomove((caddr_t)tmp, (int)take, uio);
        lck_mtx_lock(gBtLock);
        if (err) break;
    }
    if (moved) wakeup(&gWorkerWake); /* release GENI auto-RFR promptly */
    lck_mtx_unlock(gBtLock);
    return err;
}

static int bt_cdev_write(dev_t dev, struct uio *uio, int ioflag) {
#pragma unused(dev)
    uint8_t tmp[256];
    int err = 0;
    while (uio_resid(uio) > 0) {
        uint32_t chunk = (uio_resid(uio) > (user_ssize_t)sizeof(tmp)) ?
                         (uint32_t)sizeof(tmp) : (uint32_t)uio_resid(uio);
        lck_mtx_lock(gBtLock);
        while (gTxLen + chunk > OPD_BT_FIFO_SZ && gDevOpen && gCtrlUp) {
            if (ioflag & IO_NDELAY) { lck_mtx_unlock(gBtLock); return EAGAIN; }
            err = msleep(&gTxLen, gBtLock, PZERO | PCATCH, "opd2515-bt-wr", NULL);
            if (err) { lck_mtx_unlock(gBtLock); return err; }
        }
        if (!gDevOpen || !gCtrlUp) { lck_mtx_unlock(gBtLock); return EIO; }
        lck_mtx_unlock(gBtLock);

        err = uiomove((caddr_t)tmp, (int)chunk, uio);
        if (err) return err;

        lck_mtx_lock(gBtLock);
        for (uint32_t i = 0; i < chunk; ++i) {
            gTxBuf[(gTxHead + gTxLen) % OPD_BT_FIFO_SZ] = tmp[i];
            gTxLen++;
        }
        wakeup(&gWorkerWake);
        lck_mtx_unlock(gBtLock);
    }
    return 0;
}

static int bt_cdev_select(dev_t dev, int which, void *wql, struct proc *p) {
#pragma unused(dev)
    int ready = 0;
    lck_mtx_lock(gBtLock);
    if (which == FREAD) {
        if (gRxLen > 0u || !gCtrlUp) ready = 1;
        else selrecord(p, &gRsel, wql);
    } else if (which == FWRITE) {
        if (gTxLen < OPD_BT_FIFO_SZ || !gCtrlUp) ready = 1;
        else selrecord(p, &gWsel, wql);
    }
    lck_mtx_unlock(gBtLock);
    return ready;
}

static int bt_cdev_ioctl(dev_t dev, u_long cmd, caddr_t data, int fflag, struct proc *p) {
#pragma unused(dev, fflag, p)
    int err = 0;
    lck_mtx_lock(gBtLock);
    switch ((uint32_t)cmd) {
    case 0x40487413u: /* TIOCGETA */
        memcpy(data, gTermios, 72u);
        break;
    case 0x80487414u: /* TIOCSETA */
    case 0x80487415u: /* TIOCSETAW */
    case 0x80487416u: /* TIOCSETAF */
        memcpy(gTermios, data, 72u);
        break;
    case 0x80085402u: /* IOSSIOSPEED */
        memcpy(gTermios + 56, data, 8u);
        memcpy(gTermios + 64, data, 8u);
        break;
    case 0x80047410u: { /* TIOCFLUSH */
        int v = 0;
        memcpy(&v, data, sizeof(v));
        if (v == 0 || (v & FREAD)) { gRxHead = gRxLen = 0u; wakeup(&gWorkerWake); }
        if (v == 0 || (v & FWRITE)) { gTxHead = gTxLen = 0u; wakeup(&gTxLen); }
        break;
    }
    case 0x40047473u: { /* TIOCOUTQ */
        int v = (int)gTxLen;
        memcpy(data, &v, sizeof(v));
        break;
    }
    case 0x4004667fu: { /* FIONREAD */
        int v = (int)gRxLen;
        memcpy(data, &v, sizeof(v));
        break;
    }
    case 0x4004746au: { /* TIOCMGET */
        int v = 0x002 | 0x004 | 0x020 | 0x040 | 0x100; /* DTR|RTS|CTS|CAR|DSR */
        memcpy(data, &v, sizeof(v));
        break;
    }
    case 0x2000745eu: { /* TIOCDRAIN */
        struct timespec ts = { 1, 0 };
        while (gTxLen > 0u && gCtrlUp && err == 0) {
            err = msleep(&gTxLen, gBtLock, PZERO | PCATCH, "opd2515-bt-dr", &ts);
        }
        if (err == EWOULDBLOCK) err = 0;
        break;
    }
    case 0x2000740du: case 0x2000740eu:
    case 0x8004746du: case 0x8004746cu: case 0x8004746bu:
    case 0x20007479u: case 0x20007478u:
    case 0x8004667eu: case 0x8004667du:
        break;
    default:
        err = ENOTTY;
        break;
    }
    lck_mtx_unlock(gBtLock);
    return err;
}

static const struct cdevsw gBtCdevsw = {
    .d_open = bt_cdev_open, .d_close = bt_cdev_close,
    .d_read = bt_cdev_read, .d_write = bt_cdev_write,
    .d_ioctl = bt_cdev_ioctl, .d_stop = eno_stop, .d_reset = eno_reset,
    .d_ttys = NULL, .d_select = bt_cdev_select, .d_mmap = eno_mmap,
    .d_strategy = eno_strat, .d_reserved_1 = eno_getc, .d_reserved_2 = eno_putc,
    .d_type = 0,
};

/* ---- Read-only BlueTool sysctls ---- */
static int qbt_sysctl_handler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req) {
#pragma unused(oidp, arg1)
    if (req->newptr) return EPERM;
    int value = 0;
    if (!req->oldptr) return SYSCTL_OUT(req, &value, sizeof(value));

    gStatQbtReads++;
    if (arg2) { /* kern.qbt_power_on */
        struct timespec ts = { 45, 0 };
        int err = 0;
        lck_mtx_lock(gBtLock);
        if (!gCtrlUp) {
            gCtrlFailed = false;
            gBootReq = true;
            wakeup(&gWorkerWake);
        }
        while (!gCtrlUp && !gCtrlFailed && err == 0) {
            err = msleep((void *)&gCtrlUp, gBtLock, PZERO | PCATCH, "opd2515-qbt", &ts);
        }
        value = gCtrlUp ? 0 : (err == EWOULDBLOCK ? EINPROGRESS : ENETDOWN);
        lck_mtx_unlock(gBtLock);
    } else {
        value = gCtrlUp ? 0 : ENETDOWN;
    }
    sm8845_usbcon_printf("[bt] sysctl kern.%s -> %d (reads=%u)\r\n",
                         arg2 ? "qbt_power_on" : "qbt_boot", value, gStatQbtReads);
    return SYSCTL_OUT(req, &value, sizeof(value));
}

static int qbt_fw_sysctl_handler(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req) {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr) return EPERM;
    return sysctl_handle_string(oidp, gFwLabel, sizeof(gFwLabel), req);
}

static struct sysctl_oid gOidQbtBoot = {
    .oid_parent  = &sysctl__kern_children,
    .oid_number  = OID_AUTO,
    .oid_kind    = (int)(CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2),
    .oid_arg1    = NULL, .oid_arg2 = 0,
    .oid_name    = "qbt_boot", .oid_handler = qbt_sysctl_handler,
    .oid_fmt     = "I", .oid_descr = "OPD2515 BT state (0=up)",
    .oid_version = SYSCTL_OID_VERSION,
};
static struct sysctl_oid gOidQbtPowerOn = {
    .oid_parent  = &sysctl__kern_children,
    .oid_number  = OID_AUTO,
    .oid_kind    = (int)(CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2),
    .oid_arg1    = NULL, .oid_arg2 = 1,
    .oid_name    = "qbt_power_on", .oid_handler = qbt_sysctl_handler,
    .oid_fmt     = "I", .oid_descr = "OPD2515 BT power-on wait (0=up)",
    .oid_version = SYSCTL_OID_VERSION,
};
static struct sysctl_oid gOidQbtFirmware = {
    .oid_parent  = &sysctl__kern_children,
    .oid_number  = OID_AUTO,
    .oid_kind    = (int)(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2),
    .oid_arg1    = NULL, .oid_arg2 = 0,
    .oid_name    = "qbt_firmware", .oid_handler = qbt_fw_sysctl_handler,
    .oid_fmt     = "A", .oid_descr = "OPD2515 BT firmware build",
    .oid_version = SYSCTL_OID_VERSION,
};

/* ---- Background worker & H4 pump thread ---- */
static void bt_worker_sleep_ms(uint32_t ms, bool hostTxPaused) {
    struct timespec ts;
    ts.tv_sec = (long)(ms / 1000u);
    ts.tv_nsec = (long)((ms % 1000u) * 1000000u);
    lck_mtx_lock(gBtLock);
    if ((gTxLen == 0u || hostTxPaused) && !gBootReq && !gStopReq && !gResetReq && !gNvmDumpReq &&
        !gScanReq && gScoFcReq < 0 && !gFreshClient && !gTxGuard.recover_pending) {
        (void)msleep(&gWorkerWake, gBtLock, PZERO, "opd2515-bt-w", &ts);
    }
    lck_mtx_unlock(gBtLock);
}

static void bt_worker_thread(void *arg, wait_result_t wr) {
#pragma unused(arg, wr)
    thread_set_thread_name(current_thread(), "opd2515-bt");

    /* Wait for bsd_init + devfs */
    IOSleep(2500);
    for (unsigned tries = 0; tries < 120u && !gDevNode; ++tries) {
        if (gDevMajor < 0) {
            gDevMajor = cdevsw_add(-1, &gBtCdevsw);
            if (gDevMajor >= 0) (void)cdevsw_setkqueueok(gDevMajor, &gBtCdevsw, 0);
        }
        if (gDevMajor >= 0) {
            gDevNode = devfs_make_node(makedev(gDevMajor, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0600, "cu.BLTH");
        }
        if (!gDevNode) IOSleep(200);
    }
    sm8845_usbcon_printf("[bt] /dev/cu.BLTH registered (major=%d node=%p)\r\n", gDevMajor, gDevNode);

    sysctl_register_oid(&gOidQbtBoot);
    sysctl_register_oid(&gOidQbtPowerOn);
    sysctl_register_oid(&gOidQbtFirmware);

    if (gBootReq) {
        uint8_t bootMac[6];
        opd2515_bt_default_mac(bootMac);
        opd2515_bt_publish_service(bootMac, 3200000u);
        for (unsigned w = 0; w < 30u; ++w) {
            uint8_t *probe = NULL; uint32_t psz = 0u;
            if (opd2515_fw_read_slot_file("bluetooth", "image/ornbtfw10.ver", &probe, &psz, NULL, 0u) == 0) {
                opd2515_fw_free_buf(probe, psz);
                break;
            }
            IOSleep(500);
        }
    }

    uint8_t tmp[256];
    for (;;) {
        if (gNvmDumpReq) {
            gNvmDumpReq = false;
            bt_dump_orne_nvm();
        }
        if (gFreshClient) {
            lck_mtx_lock(gBtLock);
            gFreshClient = false;
            lck_mtx_unlock(gBtLock);
            opd_bt_host_framer_reset(&gHostFramer);
            opd_bt_chip_framer_reset(&gChipFramer);
            opd_bt_engine_clear_links(&gEngine);
            (void)opd_bt_txguard_on_fresh_client(&gTxGuard, gHwReady, bt_now_ms());
        }
        if (gResetReq) {
            gResetReq = false;
            bt_hw_recover("manual-reset", true);
            continue;
        }
        if (gTxGuard.recover_pending && !gStopReq) {
            bt_hw_recover("tx-fuse", false);
            continue;
        }
        if (gStopReq && gCtrlUp) {
            gStopReq = false;
            lck_mtx_lock(gBtLock);
            gCtrlUp = false;
            wakeup(&gRxLen);
            wakeup(&gTxLen);
            selwakeup(&gRsel);
            selwakeup(&gWsel);
            lck_mtx_unlock(gBtLock);
            bt_hw_shutdown();
        }
        if (gBootReq && !gCtrlUp) {
            gBootReq = false;
            gCtrlFailed = false;
            opd_bt_txguard_init(&gTxGuard);
            bool ok = bt_hw_bringup_with_retry();
            opd_bt_host_framer_reset(&gHostFramer);
            opd_bt_chip_framer_reset(&gChipFramer);
            opd_bt_engine_clear_links(&gEngine);
            lck_mtx_lock(gBtLock);
            gCtrlUp = ok;
            gCtrlFailed = !ok;
            wakeup((void *)&gCtrlUp);
            lck_mtx_unlock(gBtLock);
        }
        if (gScanReq && gCtrlUp) {
            gScanReq = false;
            run_passive_le_scan();
        }
        if (gLeTestReq && gCtrlUp && gHwReady) {
            uint32_t m = gLeTestMask;
            gLeTestReq = false;
            run_le_acl_test(m);
            continue;
        }
        if (gCtrlUp && gHwReady) {
            bool busy = false;
            bool rfrHeld = false;
            uint32_t now = bt_now_ms();

            /* 1. Drain UART RX FIFO -> chip H4 parser -> /dev/cu.BLTH (with HW RFR backpressure!) */
            if (rx_free_space() >= OPD_BT_PKT_MAX) {
                uint32_t rxn = 0u;
                while (rxn < (uint32_t)sizeof(tmp) && (bt_rd32(gSe, 0x804u) & 0x1ffffffu)) {
                    tmp[rxn++] = (uint8_t)(bt_rd32(gSe, 0x780u) & 0xffu);
                }
                if (rxn) {
                    gStatRxBytes += rxn;
                    for (uint32_t i = 0; i < rxn; ++i) {
                        pump_chip_feed_byte(NULL, tmp[i]);
                        if (opd_bt_txguard_should_skip_tx(&gTxGuard)) break;
                    }
                    gLastActivityMs = now;
                    busy = true;
                }
            } else if (bt_rd32(gSe, 0x804u) & 0x1ffffffu) {
                /* Hold UART RX FIFO full so GENI auto-RFR throttles WCN7750 without dropping frames */
                gStatRfrHold++;
                rfrHeld = true;
            }

            /* 2. Serialize internal Multi-Adv/scan-pause transaction against host 0x01 HCI commands
             * without stalling 0x02 ACL / 0x03 SCO or bleeding into a following 0x01 command. */
            bool deferHostCmd = (gEngine.intern_inflight_op != 0u || gEngine.madv_scan_paused != 0u);
            bool hostTxPaused = false;
            bool poppedInternal = false;
            if (deferHostCmd && !opd_bt_txguard_should_skip_tx(&gTxGuard)) {
                uint8_t madvCmd[OPD_BT_CHIP_Q_PKT_MAX];
                uint32_t madvLen = 0u;
                if (opd_bt_pop_chip_cmd(&gEngine, now, madvCmd, &madvLen)) {
                    if (gIbs.on) {
                        if (!opd_bt_ibs_wake(&gIbs, &kPumpIbsOps, NULL)) {
                            sm8845_usbcon_printf("[bt] IBS: no WAKE_ACK to 3 wakes -> IBS OFF for boot\r\n");
                        }
                    }
                    (void)se_tx(madvCmd, madvLen);
                    gLastActivityMs = now;
                    busy = true;
                    poppedInternal = true;
                }
                deferHostCmd = (gEngine.intern_inflight_op != 0u || gEngine.madv_scan_paused != 0u);
            }

            /* 2b. Drain /dev/cu.BLTH TX FIFO -> host H4 parser -> UART TX */
            if (!opd_bt_txguard_should_skip_tx(&gTxGuard)) {
                if (deferHostCmd) {
                    uint32_t budget = 256u;
                    while (budget > 0u && !opd_bt_txguard_should_skip_tx(&gTxGuard)) {
                        if (gHostFramer.len > 0u && gHostFramer.buf[0] == 0x01u) {
                            hostTxPaused = true;
                            break;
                        }
                        if (gHostFramer.len == 0u && gHostFramer.skip == 0u) {
                            uint8_t b0 = 0u;
                            if (!tx_peek_first(&b0)) break;
                            if (b0 == 0x01u) {
                                hostTxPaused = true;
                                break;
                            }
                        }
                        uint32_t take = 1u;
                        if (gHostFramer.skip > 0u) {
                            take = (gHostFramer.skip < budget) ? gHostFramer.skip : budget;
                        } else if (gHostFramer.len > 0u && gHostFramer.need > gHostFramer.len) {
                            uint32_t rem = gHostFramer.need - gHostFramer.len;
                            take = (rem < budget) ? rem : budget;
                        }
                        if (take > (uint32_t)sizeof(tmp)) take = (uint32_t)sizeof(tmp);
                        uint32_t got = tx_pop(tmp, take);
                        if (got == 0u) break;
                        for (uint32_t i = 0; i < got; ++i) {
                            opd_bt_host_feed_byte(&gHostFramer, tmp[i], pump_on_host_pkt, NULL);
                            if (opd_bt_txguard_should_skip_tx(&gTxGuard)) break;
                        }
                        budget -= got;
                        gLastActivityMs = now;
                        busy = true;
                    }
                } else {
                    uint32_t txn = tx_pop(tmp, (uint32_t)sizeof(tmp));
                    if (txn) {
                        for (uint32_t i = 0; i < txn; ++i) {
                            opd_bt_host_feed_byte(&gHostFramer, tmp[i], pump_on_host_pkt, NULL);
                            if (opd_bt_txguard_should_skip_tx(&gTxGuard)) break;
                        }
                        gLastActivityMs = now;
                        busy = true;
                    }
                }
            }

            /* 3. Tick BLE assists (lerdy + lesec + Multi-Adv->Legacy LE Adv) & QCA IBS */
            if (!opd_bt_txguard_should_skip_tx(&gTxGuard)) {
                if (gScoFcReq >= 0) {
                    int fcVal = gScoFcReq;
                    gScoFcReq = -1;
                    bt_worker_send_sco_fc(fcVal);
                    gLastActivityMs = now;
                    busy = true;
                }
                opd_bt_engine_tick(&gEngine, now, rx_push_cb, NULL);
                if (!poppedInternal) {
                    uint8_t madvCmd[OPD_BT_CHIP_Q_PKT_MAX];
                    uint32_t madvLen = 0u;
                    if (opd_bt_pop_chip_cmd(&gEngine, now, madvCmd, &madvLen)) {
                        if (gIbs.on) {
                            if (!opd_bt_ibs_wake(&gIbs, &kPumpIbsOps, NULL)) {
                                sm8845_usbcon_printf("[bt] IBS: no WAKE_ACK to 3 wakes -> IBS OFF for boot\r\n");
                            }
                        }
                        (void)se_tx(madvCmd, madvLen);
                        gLastActivityMs = now;
                        busy = true;
                    }
                }
                opd_bt_ibs_tick(&gIbs, &kPumpIbsOps, NULL);
            }

            deferHostCmd = (gEngine.intern_inflight_op != 0u || gEngine.madv_scan_paused != 0u);
            if (!busy) {
                uint32_t waitMs = 5u;
                if (hostTxPaused || deferHostCmd) waitMs = 1u;
                else if (rfrHeld) waitMs = 2u;
                else if (gDevOpen && (uint32_t)(now - gLastActivityMs) < 50u) waitMs = 1u;
                else if (opd_bt_lerdy_waiting(&gEngine) || opd_bt_lesec_waiting(&gEngine)) waitMs = 10u;
                else if (!gDevOpen || (gIbs.on && gIbs.tx == 0u && gIbs.rx == 0u)) waitMs = 15u;
                if (opd2515_lpm_is_sleeping() && !rfrHeld && !hostTxPaused && !deferHostCmd &&
                    !opd_bt_lerdy_waiting(&gEngine) && !opd_bt_lesec_waiting(&gEngine)) {
                    waitMs = 100u;
                }
                bt_worker_sleep_ms(waitMs, hostTxPaused);
            }
        } else {
            bt_worker_sleep_ms(100u, false);
        }
    }
}

/* ---- Serial console `bt` command ---- */
static int cmd_bt(const char *line) {
    if (!line || strncmp(line, "bt", 2) != 0 || (line[2] != '\0' && line[2] != ' ')) return 0;
    const char *arg = line + 2;
    while (*arg == ' ') arg++;
    if (!*arg || strcmp(arg, "status") == 0) {
        sm8845_usbcon_printf(
            "\r\n[bt] up=%u failed=%u open=%u(opens=%u) major=%d node=%p qbtReads=%u ver=%s(hci=%u lmp=%u mfr=0x%04x)\r\n",
            gCtrlUp ? 1u : 0u, gCtrlFailed ? 1u : 0u, gDevOpen ? 1u : 0u, gStatOpens,
            gDevMajor, gDevNode, gStatQbtReads, gVerOk ? "OK" : "NO", gHciVer, gLmpVer, gMfr);
        sm8845_usbcon_printf(
            "[bt] fw='%s' mac=%02x:%02x:%02x:%02x:%02x:%02x\r\n",
            gFwLabel, gActiveMac[0], gActiveMac[1], gActiveMac[2],
            gActiveMac[3], gActiveMac[4], gActiveMac[5]);
        sm8845_usbcon_printf(
            "[bt] hci: hostCmds=%u vscLocal=%u softFix=%u chipEvts=%u socLogs=%u tx=%uB rx=%uB txFail=%u drop=%u rfrHold=%u stray=%u/%u big=%u/%u\r\n",
            gEngine.host_cmds, gEngine.vsc_local, gEngine.soft_fix, gEngine.chip_evts, gEngine.soc_logs,
            gStatTxBytes, gStatRxBytes, gStatTxFail, gStatRxDrops, gStatRfrHold,
            gChipFramer.stray, gHostFramer.stray, gChipFramer.oversize, gHostFramer.oversize);
        sm8845_usbcon_printf(
            "[bt] ibs: on=%u tx=%u rx=%u wakeOut=%u(retry=%u) ackIn=%u wakeIn=%u slpIn=%u slpOut=%u fell=%u maxMs=%u\r\n",
            gIbs.on ? 1u : 0u, gIbs.tx, gIbs.rx, gIbs.wake_out, gIbs.wake_retry, gIbs.ack_in,
            gIbs.wake_in, gIbs.slp_in, gIbs.slp_out, gIbs.fallback_off, gIbs.max_wake_ms);
        sm8845_usbcon_printf(
            "[bt] pair: conn=%u enc=%u aclTx=%u aclRx=%u scoTx=%u scoRx=%u isoFix=%u pbFix=%u leHdls=%u\r\n",
            gEngine.conn_evts, gEngine.enc_evts, gEngine.acl_tx, gEngine.acl_rx,
            gEngine.sco_tx, gEngine.sco_rx, gEngine.iso_fix, gEngine.pb_fix, gEngine.le_handle_count);
        sm8845_usbcon_printf(
            "[bt] sco: mode=%u wbs=%u tag28=%u setup=%u(op=0x%04x vs=0x%04x fc=%u) buf=%uB*%u conn=0x%03x(st=0x%02x air=%u txL=%u rxL=%u) nocp=%u\r\n",
            gEngine.sco_mode, gEngine.sco_wbs_hint ? 1u : 0u, gScoNvmTag28 ? 1u : 0u,
            gEngine.sco_setup_cmds, gEngine.sco_last_op, gEngine.sco_last_voice_setting,
            gEngine.sco_flow_ctrl_en, gEngine.sco_buf_len, gEngine.sco_buf_num,
            gEngine.sco_conn_hdl, gEngine.sco_conn_status, gEngine.sco_air_mode,
            gEngine.sco_tx_pkt_len, gEngine.sco_rx_pkt_len, gEngine.sco_nocp);
        sm8845_usbcon_printf(
            "[bt] guard: consecFail=%u trips=%u rec=%u wedged=%u ios=0x%x\r\n",
            gTxGuard.consec_fail, gTxGuard.trips, gTxGuard.recoveries,
            gTxGuard.wedged ? 1u : 0u, gSe ? bt_rd32(gSe, 0x908u) : 0u);
        sm8845_usbcon_printf(
            "[bt] assist: lerdy(on=%u injLen=%u injPhy=%u realLen=%u realPhy=%u host=%u) lesec(ms=%u inj=%u lateDrop=%u) lefix=0x%x lefeat=%u madvDis=%u ibsEn=%u mbn=%u h4rx=(%u,%u,%u,%u,%u,%u)\r\n",
            gEngine.lerdy_enabled ? 1u : 0u, gEngine.lerdy_inj_len, gEngine.lerdy_inj_phy,
            gEngine.lerdy_real_len, gEngine.lerdy_real_phy, gEngine.lerdy_host_started,
            gEngine.lesec_wait_ms, gEngine.lesec_injected, gEngine.lesec_dropped_late,
            (unsigned)gEngine.lefix_mask, (unsigned)gEngine.le_feat_clear,
            (unsigned)gEngine.madv_disabled, gIbsEnable ? 1u : 0u, gUseMbn ? 1u : 0u,
            gRxH4Cnt[0], gRxH4Cnt[1], gRxH4Cnt[2], gRxH4Cnt[3], gRxH4Cnt[4], gRxH4Cnt[5]);
        if (gChipFramer.stray_sample_n) {
            sm8845_usbcon_printf("[bt] stray[0..%u]:", gChipFramer.stray_sample_n - 1u);
            for (uint32_t i = 0; i < gChipFramer.stray_sample_n; ++i) {
                sm8845_usbcon_printf(" %02x", gChipFramer.stray_sample[i]);
            }
            sm8845_usbcon_printf("\r\n");
        }
        return 1;
    } else if (strcmp(arg, "up") == 0) {
        gCtrlFailed = false;
        gBootReq = true;
        wakeup(&gWorkerWake);
        sm8845_usbcon_printf("\r\n[bt] bring-up requested\r\n");
        return 1;
    } else if (strcmp(arg, "down") == 0) {
        gStopReq = true;
        wakeup(&gWorkerWake);
        sm8845_usbcon_printf("\r\n[bt] shutdown requested\r\n");
        return 1;
    } else if (strcmp(arg, "reset") == 0) {
        gResetReq = true;
        wakeup(&gWorkerWake);
        sm8845_usbcon_printf("\r\n[bt] hardware reset requested\r\n");
        return 1;
    } else if (strcmp(arg, "nvm") == 0) {
        gNvmDumpReq = true;
        wakeup(&gWorkerWake);
        sm8845_usbcon_printf("\r\n[bt] ornnv10.bin read-only dump requested\r\n");
        return 1;
    } else if (strcmp(arg, "scan") == 0) {
        gScanReq = true;
        wakeup(&gWorkerWake);
        sm8845_usbcon_printf("\r\n[bt] 4s passive LE scan requested\r\n");
        return 1;
    } else if (strcmp(arg, "vsc") == 0 || strcmp(arg, "vsc clear") == 0) {
        if (strcmp(arg, "vsc clear") == 0) {
            opd_bt_engine_clear_vsc_stats(&gEngine);
            sm8845_usbcon_printf("\r\n[bt] vsc/err counters cleared\r\n");
            return 1;
        }
        uint32_t vc = gEngine.vsc_stat_count;
        if (vc > OPD_BT_VSC_SLOTS) vc = OPD_BT_VSC_SLOTS;
        sm8845_usbcon_printf("\r\n[bt] vsc table: distinct=%u total=%u ovf=%u\r\n",
                             vc, gEngine.vsc_local, gEngine.vsc_stat_overflow);
        for (uint32_t i = 0; i < vc; ++i) {
            const OpdBtVscStat *s = &gEngine.vsc_stats[i];
            sm8845_usbcon_printf("[bt]   vsc[%02u] op=0x%04x cnt=%u plen=%u st=0x%02x p4=%02x %02x %02x %02x\r\n",
                                 i, s->op, s->count, s->last_plen, s->reply_st,
                                 s->first_p4[0], s->first_p4[1], s->first_p4[2], s->first_p4[3]);
        }
        uint32_t ec = gEngine.chip_err_count;
        if (ec > OPD_BT_ERR_SLOTS) ec = OPD_BT_ERR_SLOTS;
        sm8845_usbcon_printf("[bt] chip_err table: distinct=%u ovf=%u\r\n",
                             ec, gEngine.chip_err_overflow);
        for (uint32_t i = 0; i < ec; ++i) {
            const OpdBtChipErrStat *s = &gEngine.chip_errs[i];
            sm8845_usbcon_printf("[bt]   err[%02u] op=0x%04x st=0x%02x cnt=%u softFix=%u\r\n",
                                 i, s->op, s->status, s->count, s->soft_fixed);
        }
        uint32_t madvEn = 0u;
        for (uint32_t i = 0; i < OPD_BT_MULTI_ADV_MAX; ++i) {
            if (gEngine.madv[i].used && gEngine.madv[i].enabled) madvEn++;
        }
        sm8845_usbcon_printf("[bt] ble_madv: enSlots=%u hwOn=%u q=%u inflight=0x%04x tx=%u ccOk=%u ccErr=%u hwScan=%u hostScan=%u madvP=%u hInfl=%u\r\n",
                             madvEn, gEngine.hw_adv_on, gEngine.chip_q_count, gEngine.intern_inflight_op,
                             gEngine.madv_tx_cmds, gEngine.madv_cc_ok, gEngine.madv_cc_err,
                             gEngine.hw_le_scan_on, gEngine.host_le_scan_on,
                             gEngine.madv_scan_paused, gEngine.host_cmd_inflight_cnt);
        return 1;
    } else if (strcmp(arg, "trace") == 0) {
        gTraceMode = gTraceMode ? 0u : 1u;
        gTraceBudget = gTraceMode ? 160u : 0u;
        sm8845_usbcon_printf("\r\n[bt] trace=%u (budget=%u)\r\n", gTraceMode, gTraceBudget);
        return 1;
    } else if (strcmp(arg, "trace conn") == 0) {
        gTraceMode = 2u;
        gTraceBudget = 240u;
        sm8845_usbcon_printf("\r\n[bt] trace=2 (conn-only, budget=240)\r\n");
        return 1;
    } else if (strcmp(arg, "trace off") == 0) {
        gTraceMode = 0u;
        gTraceBudget = 0u;
        sm8845_usbcon_printf("\r\n[bt] trace=0\r\n");
        return 1;
    } else if (strcmp(arg, "lesec 0") == 0 || strcmp(arg, "lesec 1") == 0) {
        gEngine.lesec_wait_ms = (arg[6] == '0') ? 0u : 1500u;
        sm8845_usbcon_printf("\r\n[bt] lesec_wait_ms=%u\r\n", gEngine.lesec_wait_ms);
        return 1;
    } else if (strcmp(arg, "madv 0") == 0 || strcmp(arg, "madv 1") == 0) {
        gEngine.madv_disabled = (arg[5] == '0') ? 1u : 0u;
        gEngine.madv_dirty = 1u;
        wakeup(&gWorkerWake);
        sm8845_usbcon_printf("\r\n[bt] madv_disabled=%u\r\n", (unsigned)gEngine.madv_disabled);
        return 1;
    } else if (strncmp(arg, "lefix ", 6) == 0) {
        unsigned v = 0u;
        const char *p = arg + 6;
        while (*p == ' ') p++;
        if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
            p += 2;
            while (*p) {
                if (*p >= '0' && *p <= '9') v = (v << 4) | (unsigned)(*p - '0');
                else if (*p >= 'a' && *p <= 'f') v = (v << 4) | (unsigned)(*p - 'a' + 10);
                else if (*p >= 'A' && *p <= 'F') v = (v << 4) | (unsigned)(*p - 'A' + 10);
                else break;
                p++;
            }
        } else {
            while (*p >= '0' && *p <= '9') { v = v * 10u + (unsigned)(*p - '0'); p++; }
        }
        gEngine.lefix_mask = (uint8_t)(v & 0xffu);
        sm8845_usbcon_printf("\r\n[bt] lefix_mask=0x%02x (b0=subrate b1=0c31/33 b2=0c6d b3=all2074 b4=0c63 b5=2001lo b7=no2060)\r\n", (unsigned)gEngine.lefix_mask);
        return 1;
    } else if (strcmp(arg, "mbn 0") == 0 || strcmp(arg, "mbn 1") == 0) {
        gUseMbn = (arg[4] == '1');
        sm8845_usbcon_printf("\r\n[bt] gUseMbn=%u (run 'bt reset' to apply)\r\n", gUseMbn ? 1u : 0u);
        return 1;
    } else if (strncmp(arg, "letest", 6) == 0 && (arg[6] == '\0' || arg[6] == ' ')) {
        uint32_t m = 0u;
        const char *p = arg + 6;
        while (*p == ' ') p++;
        if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
        while (*p) {
            if (*p >= '0' && *p <= '9') m = (m << 4) | (uint32_t)(*p - '0');
            else if (*p >= 'a' && *p <= 'f') m = (m << 4) | (uint32_t)(*p - 'a' + 10);
            else if (*p >= 'A' && *p <= 'F') m = (m << 4) | (uint32_t)(*p - 'A' + 10);
            else break;
            p++;
        }
        gLeTestMask = m;
        gLeTestReq = true;
        wakeup(&gWorkerWake);
        sm8845_usbcon_printf("\r\n[bt] letest queued (mask=0x%03x)\r\n", m);
        return 1;
    } else if (strncmp(arg, "lefeat ", 7) == 0 && arg[7] >= '0' && arg[7] <= '3' && arg[8] == '\0') {
        gEngine.le_feat_clear = (uint8_t)(arg[7] - '0');
        sm8845_usbcon_printf("\r\n[bt] le_feat_clear=%u (b0=no2M b1=noDLE)\r\n", (unsigned)gEngine.le_feat_clear);
        return 1;
    } else if (strcmp(arg, "ibs 0") == 0 || strcmp(arg, "ibs 1") == 0) {
        gIbsEnable = (arg[4] == '1');
        sm8845_usbcon_printf("\r\n[bt] gIbsEnable=%u (run 'bt reset' to apply)\r\n", gIbsEnable ? 1u : 0u);
        return 1;
    } else if (strncmp(arg, "sco", 3) == 0 && (arg[3] == '\0' || arg[3] == ' ')) {
        const char *sa = arg + 3;
        while (*sa == ' ') sa++;
        if (sa[0] >= '0' && sa[0] <= '4' && sa[1] == '\0') {
            gEngine.sco_mode = (uint8_t)(sa[0] - '0');
            sm8845_usbcon_printf("\r\n[bt] sco_mode=%u (0=raw0428, 1=043D-mSBC-PCM32k, 2=043D-Trans8k, 3=mSBC-PCM32k+split60, 4=CVSD-PCM16k)\r\n",
                                 gEngine.sco_mode);
            return 1;
        } else if (strcmp(sa, "nvm 0") == 0 || strcmp(sa, "nvm 1") == 0) {
            gScoNvmTag28 = (sa[4] == '1');
            sm8845_usbcon_printf("\r\n[bt] sco tag28=%s (run 'bt reset' to reload NVM)\r\n",
                                 gScoNvmTag28 ? "hci" : "stock");
            return 1;
        } else if (strcmp(sa, "fc 0") == 0 || strcmp(sa, "fc 1") == 0) {
            gScoFcReq = (sa[3] == '1') ? 1 : 0;
            wakeup(&gWorkerWake);
            sm8845_usbcon_printf("\r\n[bt] sco 0x0C2F flow_control=%d queued\r\n", gScoFcReq);
            return 1;
        }
        sm8845_usbcon_printf("\r\n[bt] sco: mode=%u wbs=%u tag28=%u fc=%u (usage: bt sco <0..4|nvm 0|1|fc 0|1>)\r\n",
                             gEngine.sco_mode, gEngine.sco_wbs_hint ? 1u : 0u,
                             gScoNvmTag28 ? 1u : 0u, gEngine.sco_flow_ctrl_en);
        return 1;
    }
    sm8845_usbcon_printf("\r\n[bt] usage: bt [status|up|down|reset|nvm|scan|trace|vsc [clear]|sco <0..4|nvm 0|1|fc 0|1>]\r\n");
    return 1;
}

void opd2515_bt_get_hwmon(uint8_t *outUp, uint8_t *outOpen, uint8_t *outFailed,
                          uint8_t *outIbsOn, uint32_t *outIbsSleepPct,
                          uint32_t *outHostCmds, uint32_t *outChipEvts,
                          uint32_t *outDrops, uint32_t *outScoTx, uint32_t *outScoRx) {
    if (outUp) *outUp = (gHwReady && gCtrlUp) ? 1u : 0u;
    if (outOpen) *outOpen = gDevOpen ? 1u : 0u;
    if (outFailed) *outFailed = (gCtrlFailed || gTxGuard.wedged) ? 1u : 0u;
    if (outIbsOn) *outIbsOn = gIbs.on ? 1u : 0u;
    if (outIbsSleepPct) {
        uint32_t wakes = gIbs.wake_out + gIbs.wake_in;
        uint32_t slps = gIbs.slp_in + gIbs.slp_out;
        uint32_t tot = wakes + slps;
        *outIbsSleepPct = (gIbs.on && tot > 0u) ? ((slps * 100u) / tot) : 0u;
    }
    if (outHostCmds) *outHostCmds = gEngine.host_cmds;
    if (outChipEvts) *outChipEvts = gEngine.chip_evts;
    if (outDrops) *outDrops = gStatRxDrops;
    if (outScoTx) *outScoTx = gEngine.sco_tx;
    if (outScoRx) *outScoRx = gEngine.sco_rx;
}

void opd2515_bt_init(void) {
    static bool sInit = false;
    if (sInit) return;
    sInit = true;

    gBtLckGrp = lck_grp_alloc_init("opd2515-bt", LCK_GRP_ATTR_NULL);
    gBtLock = lck_mtx_alloc_init(gBtLckGrp, LCK_ATTR_NULL);
    gRxBuf = (uint8_t *)IOMallocData(OPD_BT_FIFO_SZ);
    gTxBuf = (uint8_t *)IOMallocData(OPD_BT_FIFO_SZ);
    gHpBuf = (uint8_t *)IOMallocData(OPD_BT_PKT_MAX + 8u);
    gCpBuf = (uint8_t *)IOMallocData(OPD_BT_PKT_MAX + 8u);
    if (!gBtLock || !gRxBuf || !gTxBuf || !gHpBuf || !gCpBuf) return;

    opd_bt_engine_init(&gEngine);
    opd_bt_host_framer_init(&gHostFramer, gHpBuf, OPD_BT_PKT_MAX);
    opd_bt_chip_framer_init(&gChipFramer, gCpBuf, OPD_BT_PKT_MAX);
    opd_bt_ibs_reset(&gIbs, false, 0u);
    opd_bt_txguard_init(&gTxGuard);

    uint32_t ibsArg = 1u;
    if (PE_parse_boot_argn("bt_ibs", &ibsArg, sizeof(ibsArg))) gIbsEnable = (ibsArg != 0u);
    uint32_t lerdyArg = 1u;
    if (PE_parse_boot_argn("bt_lerdy", &lerdyArg, sizeof(lerdyArg))) gEngine.lerdy_enabled = (lerdyArg != 0u);
    uint32_t lesecArg = 1500u;
    if (PE_parse_boot_argn("bt_lesec", &lesecArg, sizeof(lesecArg))) {
        gEngine.lesec_wait_ms = (lesecArg == 0u) ? 0u : (lesecArg < 100u ? 1500u : (lesecArg > 20000u ? 20000u : lesecArg));
    }
    uint32_t scoArg = 1u;
    if (PE_parse_boot_argn("bt_sco", &scoArg, sizeof(scoArg))) {
        gEngine.sco_mode = (scoArg > 4u) ? 4u : (uint8_t)scoArg;
    }
    uint32_t scoNvmArg = 0u;
    if (PE_parse_boot_argn("bt_sco_nvm", &scoNvmArg, sizeof(scoNvmArg))) {
        gScoNvmTag28 = (scoNvmArg != 0u);
    }

    sm8845_usbcon_register_cmd(cmd_bt);

    uint32_t btArg = 0u;
    (void)PE_parse_boot_argn("bt", &btArg, sizeof(btArg));
    if (btArg >= 1u) {
        gBootReq = true;
    }
    thread_t th = NULL;
    if (kernel_thread_start(bt_worker_thread, NULL, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    }
}
