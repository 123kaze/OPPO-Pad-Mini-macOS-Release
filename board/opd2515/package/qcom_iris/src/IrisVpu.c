/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2026, UniXNU contributors. All rights reserved. */
/* OPD2515 (SM8845P alor / Iris 4 1-pipe / vpu40_1v) VPU register sequences verified against
 * stock msm_video.ko (iris4_ops + alor_reg_preset_table) and Boot #106 hardware bring-up. */
#include "QcomIrisVpu.h"
#include "QcomIrisHfi.h"

#define VCODEC_SS_IDLE_STATUSN          0x00070u
#define VCODEC_IDLE_MASK_ALOR           0x00007101u
#define AON_MVP_NOC_RESET               0x1f000u
#define AON_WRAPPER_MVP_NOC_RESET_REQ   (AON_MVP_NOC_RESET + 0x000)
#define AON_WRAPPER_MVP_NOC_RESET_ACK   (AON_MVP_NOC_RESET + 0x004)
#define AON_WRAPPER_MVP_NOC_SYNCRST     (AON_MVP_NOC_RESET + 0x008)
#define VIDEO_NOC_RESET_ALOR            0x00050003u

#define CPU_CS                          0xa0000u
#define CPU_CS_A2HSOFTINTCLR            (CPU_CS + 0x1c)
#define CTRL_INIT                       (CPU_CS + 0x48)
#define CTRL_STATUS                     (CPU_CS + 0x4c)
#define CTRL_ERROR_STATUS_ALOR          0x0eu
#define CTRL_STATUS_PC_READY            0x100u
#define CTRL_INIT_IDLE_MSG_BMSK         0x40000000u
#define QTBL_INFO                       (CPU_CS + 0x50)
#define QTBL_ADDR                       (CPU_CS + 0x54)
#define SFR_ADDR                        (CPU_CS + 0x5c)
#define CPU_CS_MMAP_ADDR                (CPU_CS + 0x60)
#define UC_REGION_ADDR                  (CPU_CS + 0x64)
#define UC_REGION_SIZE                  (CPU_CS + 0x68)
#define CPU_CS_H2XSOFTINTEN             (CPU_CS + 0x148)
#define CPU_IC_SOFTINT                  (CPU_CS + 0x150)
#define CPU_CS_AHB_BRIDGE_SYNC_RESET    (CPU_CS + 0x160)
#define CORE_BRIDGE_SW_RESET            1u
#define CORE_BRIDGE_HW_RESET_DISABLE    2u
#define CPU_CS_X2RPMH                   (CPU_CS + 0x168)
#define MSK_SIGNAL_FROM_TENSILICA       1u
#define MSK_CORE_POWER_ON               2u

#define WRAPPER                         0xb0000u
#define WRAPPER_INTR_STATUS             (WRAPPER + 0x0c)
#define WRAPPER_INTR_STATUS_A2HWD       (1u << 3)
#define WRAPPER_INTR_STATUS_A2H         (1u << 2)
#define WRAPPER_INTR_MASK               (WRAPPER + 0x10)
#define WRAPPER_INTR_MASK_A2HWD         (1u << 3)
#define WRAPPER_INTR_MASK_A2HCPU        (1u << 2)
#define WRAPPER_DEBUG_BRIDGE_LPI_CTRL   (WRAPPER + 0x54)
#define WRAPPER_DEBUG_BRIDGE_LPI_STAT   (WRAPPER + 0x58)
#define WRAPPER_IRIS_CPU_NOC_LPI_CTRL   (WRAPPER + 0x5c)
#define WRAPPER_IRIS_CPU_NOC_LPI_STAT   (WRAPPER + 0x60)
#define WRAPPER_CANOE_V2_FLAG           (WRAPPER + 0x78)
#define WRAPPER_CORE_POWER_STATUS       (WRAPPER + 0x80)
#define WRAPPER_CORE_CLOCK_CONFIG       (WRAPPER + 0x88)
#define CORE_CLK_RUN                    0u

#define WRAPPER_TZ                      0xc0000u
#define WRAPPER_TZ_CPU_STATUS           (WRAPPER_TZ + 0x10)

#define AON                             0xe0000u
#define AON_WRAPPER_MVP_NOC_LPI_CTRL    (AON + 0x00)
#define AON_WRAPPER_MVP_NOC_LPI_STAT    (AON + 0x04)
#define AON_WRAPPER_CTL_NOC_LPI_CTRL    (AON + 0x2c)
#define AON_WRAPPER_CTL_NOC_LPI_STAT    (AON + 0x30)
#define SFR_ARCH_OFFSET                 1u

static uint32_t rd(const struct qcom_iris_vpu_io *io, uint32_t o) {return io->read(io->context, o);}
static void wr(const struct qcom_iris_vpu_io *io, uint32_t o, uint32_t v) {io->write(io->context, o, v);}

static bool poll(const struct qcom_iris_vpu_io *io, uint32_t offset, uint32_t mask, uint32_t value, unsigned step, unsigned timeout)
{
    for (unsigned waited = 0;; waited += step) {
        if ((rd(io, offset) & mask) == value) return true;
        if (waited >= timeout) return false;
        io->delay_us(io->context, step);
    }
}

static void lpi_req_retry(const struct qcom_iris_vpu_io *io, uint32_t ctl, uint32_t st, uint32_t retry_mask, uint32_t retry_val)
{
    wr(io, ctl, (rd(io, ctl) & ~1u) | 1u);
    for (unsigned i = 0; i < 200u; ++i) {
        uint32_t s = rd(io, st);
        if (s & 1u) break;
        if ((s & retry_mask) == retry_val) {
            wr(io, ctl, rd(io, ctl) & ~1u);
            io->delay_us(io->context, 20);
            wr(io, ctl, rd(io, ctl) | 1u);
        } else {
            io->delay_us(io->context, 20);
        }
    }
    (void)poll(io, st, 1u, 1u, 200u, 2000u);
    wr(io, ctl, rd(io, ctl) & ~1u);
}

void qcom_iris_vpu_preset(const struct qcom_iris_vpu_io *io)
{
    /* Exact 8-entry alor_reg_preset_table from stock msm_video.ko */
    wr(io, WRAPPER_CORE_CLOCK_CONFIG, 0x00000000u);
    wr(io, 0x013030u, 0x33332211u);
    wr(io, 0x013034u, 0x44444444u);
    wr(io, 0x013038u, 0x00001001u);
    wr(io, 0x013830u, 0x33332211u);
    wr(io, 0x013834u, 0x44444444u);
    wr(io, 0x013838u, 0x00001010u);
    wr(io, 0x0a013cu, 0x00000099u);
    wr(io, WRAPPER_INTR_MASK, rd(io, WRAPPER_INTR_MASK) & ~(WRAPPER_INTR_MASK_A2HWD | WRAPPER_INTR_MASK_A2HCPU));
}

int qcom_iris_vpu_boot(const struct qcom_iris_vpu_io *io, uint32_t queue, uint32_t uc_region_size, uint32_t sfr, uint32_t *status)
{
    wr(io, UC_REGION_ADDR, queue);
    wr(io, UC_REGION_SIZE, uc_region_size);
    wr(io, QTBL_ADDR, queue);
    wr(io, QTBL_INFO, 1u);
    wr(io, CPU_CS_MMAP_ADDR, queue + QCOM_IRIS_MMAP_OFFSET);
    if (sfr) wr(io, SFR_ADDR, sfr + SFR_ARCH_OFFSET);
    wr(io, WRAPPER_CANOE_V2_FLAG, 0u);   /* alor = 0 */
    wr(io, CTRL_INIT, 1u);
    uint32_t s = 0;
    for (unsigned tries = 0; tries < 1000u; ++tries) {
        s = rd(io, CTRL_STATUS);
        if ((s & CTRL_ERROR_STATUS_ALOR) != 0u) {if (status) *status = s; return -1;}
        if ((s & 1u) != 0u) break;
        io->delay_us(io->context, 100u);
    }
    if (status) *status = s;
    if ((s & 1u) == 0u) return -2;
    wr(io, CPU_CS_H2XSOFTINTEN, 1u);
    wr(io, CPU_CS_X2RPMH, 0u);
    return 0;
}

void qcom_iris_vpu_raise(const struct qcom_iris_vpu_io *io) {wr(io, CPU_IC_SOFTINT, 1u);}

uint32_t qcom_iris_vpu_clear(const struct qcom_iris_vpu_io *io)
{
    const uint32_t status = rd(io, WRAPPER_INTR_STATUS);
    const uint32_t mask = WRAPPER_INTR_STATUS_A2H | WRAPPER_INTR_STATUS_A2HWD | CTRL_INIT_IDLE_MSG_BMSK;
    wr(io, CPU_CS_A2HSOFTINTCLR, 1u);
    return (status & mask) ? status : 0u;
}

bool qcom_iris_vpu_watchdog(uint32_t status) {return (status & WRAPPER_INTR_STATUS_A2HWD) != 0u;}

enum qcom_iris_pc qcom_iris_vpu_pc_state(const struct qcom_iris_vpu_io *io)
{
    const uint32_t ctrl = rd(io, CTRL_STATUS);
    if (ctrl & CTRL_STATUS_PC_READY) return QcomIrisPcReady;
    const bool wfi = (rd(io, WRAPPER_TZ_CPU_STATUS) & 1u) != 0u;
    const bool idle = (ctrl & CTRL_INIT_IDLE_MSG_BMSK) != 0u;
    return (wfi && idle) ? QcomIrisPcPrepare : QcomIrisPcBusy;
}

bool qcom_iris_vpu_pc_wait(const struct qcom_iris_vpu_io *io)
{
    return poll(io, CTRL_STATUS, CTRL_STATUS_PC_READY, CTRL_STATUS_PC_READY, 250u, 2500u) &&
           poll(io, WRAPPER_TZ_CPU_STATUS, 1u, 1u, 250u, 2500u);
}

void qcom_iris_vpu3_power_off_hardware(const struct qcom_iris_vpu_io *io, unsigned pipes)
{
    (void)pipes;
    if (!(rd(io, WRAPPER_CORE_POWER_STATUS) & 2u)) return;
    if (rd(io, WRAPPER_CORE_CLOCK_CONFIG)) wr(io, WRAPPER_CORE_CLOCK_CONFIG, CORE_CLK_RUN);
    (void)poll(io, VCODEC_SS_IDLE_STATUSN, VCODEC_IDLE_MASK_ALOR, VCODEC_IDLE_MASK_ALOR, 2000u, 20000u);
    lpi_req_retry(io, AON_WRAPPER_MVP_NOC_LPI_CTRL, AON_WRAPPER_MVP_NOC_LPI_STAT, 0x6u, 0x2u);
    wr(io, AON_WRAPPER_MVP_NOC_RESET_REQ, VIDEO_NOC_RESET_ALOR);
    (void)poll(io, AON_WRAPPER_MVP_NOC_RESET_ACK, 0xffffffffu, VIDEO_NOC_RESET_ALOR, 200u, 2000u);
    wr(io, AON_WRAPPER_MVP_NOC_SYNCRST, VIDEO_NOC_RESET_ALOR);
    wr(io, AON_WRAPPER_MVP_NOC_SYNCRST, 0u);
    wr(io, AON_WRAPPER_MVP_NOC_RESET_REQ, 0u);
    (void)poll(io, AON_WRAPPER_MVP_NOC_RESET_ACK, 0xffffffffu, 0u, 200u, 2000u);
    wr(io, CPU_CS_AHB_BRIDGE_SYNC_RESET, CORE_BRIDGE_SW_RESET | CORE_BRIDGE_HW_RESET_DISABLE);
    wr(io, CPU_CS_AHB_BRIDGE_SYNC_RESET, CORE_BRIDGE_HW_RESET_DISABLE);
    wr(io, CPU_CS_AHB_BRIDGE_SYNC_RESET, 0u);
}

void qcom_iris_vpu_power_off_controller(const struct qcom_iris_vpu_io *io)
{
    wr(io, CPU_CS_X2RPMH, MSK_SIGNAL_FROM_TENSILICA | MSK_CORE_POWER_ON);
    lpi_req_retry(io, WRAPPER_IRIS_CPU_NOC_LPI_CTRL, WRAPPER_IRIS_CPU_NOC_LPI_STAT, 0x3u, 0x2u);
    lpi_req_retry(io, AON_WRAPPER_CTL_NOC_LPI_CTRL, AON_WRAPPER_CTL_NOC_LPI_STAT, 0x6u, 0x2u);
    wr(io, WRAPPER_DEBUG_BRIDGE_LPI_CTRL, 0u);
    (void)poll(io, WRAPPER_DEBUG_BRIDGE_LPI_STAT, 0xffffffffu, 0u, 200u, 2000u);
}
