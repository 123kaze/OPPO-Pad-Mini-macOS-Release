// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adreno Gen8 (A8XX / Adreno 829 gen80900) register word offsets.
// Verified against Mesa freedreno a6xx_gmu.xml, a6xx.xml, and OPD2515 msm_kgsl.ko.
#pragma once

#include <stdint.h>

namespace opd2515_gen8 {

// ---- 3D core registers (dword offsets from GPU base 0x03d00000) ----
constexpr uint32_t RBBM_GBIF_HALT                     = 0x0000a;
constexpr uint32_t RBBM_STATUS                        = 0x00012;
constexpr uint32_t RBBM_STATUS1                       = 0x00013;
constexpr uint32_t RBBM_INTERFACE_HANG_INT_CNTL       = 0x0002f;
constexpr uint32_t RBBM_INT_CLEAR_CMD                 = 0x00061;
constexpr uint32_t RBBM_INT_0_MASK                    = 0x00062;
constexpr uint32_t RBBM_INT_0_STATUS                  = 0x0006a;
constexpr uint32_t RBBM_CLOCK_CNTL_GLOBAL             = 0x0009a;
constexpr uint32_t RBBM_CGC_GLOBAL_LOAD_CMD           = 0x0009b;
constexpr uint32_t RBBM_CGC_P2S_TRIG_CMD              = 0x0009c;
constexpr uint32_t RBBM_CGC_P2S_STATUS                = 0x0009f;
constexpr uint32_t RBBM_PERFCTR_GPU_BUSY_MASKED       = 0x0019e;
constexpr uint32_t RBBM_PERFCTR_CNTL                  = 0x00460;
constexpr uint32_t RBBM_SLICE_PERFCTR_CNTL            = 0x00500;
constexpr uint32_t RBBM_SLICE_INTERFACE_HANG_INT_CNTL = 0x0058f;

constexpr uint32_t CP_RB_BASE                         = 0x00800;
constexpr uint32_t CP_RB_CNTL                         = 0x00802;
constexpr uint32_t CP_RB_RPTR_ADDR                    = 0x00804;
constexpr uint32_t CP_RB_RPTR                         = 0x00806;
constexpr uint32_t CP_RB_WPTR                         = 0x00807;
constexpr uint32_t CP_RB_RPTR_ADDR_BV                 = 0x00808;
constexpr uint32_t CP_SQE_CNTL                        = 0x00815;
constexpr uint32_t CP_SQE_INSTR_BASE                  = 0x00816;
constexpr uint32_t CP_APERTURE_CNTL_HOST              = 0x0081c;
constexpr uint32_t CP_APRIV_CNTL_PIPE                 = 0x0084d;
constexpr uint32_t CP_PROTECT_CNTL_PIPE               = 0x0084e;
constexpr uint32_t CP_PROTECT_STATUS_PIPE             = 0x0084f;
constexpr uint32_t CP_PROTECT_GLOBAL_BASE             = 0x00850;
constexpr uint32_t CP_PROTECT_PIPE_BASE               = 0x008a0;
constexpr uint32_t CP_HW_FAULT_STATUS_PIPE            = 0x008b3;
constexpr uint32_t CP_INTERRUPT_STATUS_GLOBAL         = 0x008b5;
constexpr uint32_t CP_INTERRUPT_STATUS_PIPE           = 0x008b7;
constexpr uint32_t CP_SQE_STATUS_PIPE                 = 0x008bb;
constexpr uint32_t CP_PERFCTR_CP_SEL_BASE             = 0x008d0;

constexpr uint32_t UCHE_WRITE_THRU_BASE               = 0x00e06;
constexpr uint32_t UCHE_TRAP_BASE                     = 0x00e08;
constexpr uint32_t UCHE_CLIENT_PF                     = 0x00e11;
constexpr uint32_t UCHE_GBIF_GX_CONFIG                = 0x00e12;
constexpr uint32_t UCHE_CCHE_WRITE_THRU_BASE          = 0x00f04;
constexpr uint32_t UCHE_CCHE_TRAP_BASE                = 0x00f06;
constexpr uint32_t UCHE_CCHE_GC_GMEM_RANGE_MIN        = 0x00f08;

constexpr uint32_t GBIF_CX_CONFIG                     = 0x03c00;
constexpr uint32_t GBIF_SCACHE_CNTL0                  = 0x03c01;
constexpr uint32_t GBIF_SCACHE_CNTL1                  = 0x03c02;
constexpr uint32_t GBIF_QSB_SIDE0                     = 0x03c03;
constexpr uint32_t GBIF_HALT                          = 0x03c45;
constexpr uint32_t GBIF_HALT_ACK                      = 0x03c46;
// CX-domain GBIF / GBIF_PWR performance counters (IFPC-safe, verified in msm_kgsl.ko)
constexpr uint32_t GBIF_PERF_PWR_CNT_EN               = 0x03cc0;
constexpr uint32_t GBIF_PERF_PWR_CNT_CLR              = 0x03cc1;
constexpr uint32_t GBIF_PERF_CNT_SEL                  = 0x03cc2;
constexpr uint32_t GBIF_PERF_CNT_SEL2                 = 0x03cc3;
constexpr uint32_t GBIF_PWR_CNT_SEL                   = 0x03cc4;
constexpr uint32_t GBIF_PERF_CNT_L0                   = 0x03cc6;
constexpr uint32_t GBIF_PERF_CNT_L1                   = 0x03cc8;
constexpr uint32_t GBIF_PERF_CNT_L2                   = 0x03cca;
constexpr uint32_t GBIF_PERF_CNT_L3                   = 0x03ccc;
constexpr uint32_t GBIF_PWR_CNT_L0                    = 0x03ce0;
constexpr uint32_t GBIF_PWR_CNT_L1                    = 0x03ce1;

constexpr uint32_t GRAS_NC_MODE_CNTL                  = 0x08700;
constexpr uint32_t RB_CCU_NC_MODE_CNTL                = 0x08e08;
constexpr uint32_t RB_GC_GMEM_PROTECT                 = 0x08e09;
constexpr uint32_t RB_CONTEXT_SWITCH_GMEM_SAVE_RESTORE_ENABLE = 0x08e50;
constexpr uint32_t RB_CMP_NC_MODE_CNTL                = 0x08f00;

constexpr uint32_t SP_NC_MODE_CNTL                    = 0x0ae02;
constexpr uint32_t SP_HLSQ_GC_GMEM_RANGE_MIN          = 0x0ae10;
constexpr uint32_t TPL1_NC_MODE_CNTL                  = 0x0b604;
constexpr uint32_t TPL1_BICUBIC_WEIGHTS_TABLE_BASE    = 0x0b606;

constexpr uint32_t RBBM_SECVID_TSB_TRUSTED_BASE       = 0x0f800;
constexpr uint32_t RBBM_SECVID_TSB_TRUSTED_SIZE       = 0x0f802;
constexpr uint32_t RBBM_SECVID_TSB_CNTL               = 0x0f803;

// ---- GMU TCM & CX registers (dword offsets from GPU base 0x03d00000) ----
constexpr uint32_t GMU_CM3_ITCM_START                 = 0x1b400;
constexpr uint32_t GMU_CM3_DTCM_START                 = 0x1c400;
constexpr uint32_t GMU_CORE_FW_VERSION                = 0x1d3f8;
constexpr uint32_t GMU_ICACHE_CONFIG                  = 0x1f400;
constexpr uint32_t GMU_DCACHE_CONFIG                  = 0x1f401;
constexpr uint32_t GMU_SYS_BUS_CONFIG                 = 0x1f40f;
constexpr uint32_t GMU_MRC_GBIF_QOS_CTRL              = 0x1f50b;
constexpr uint32_t GMU_GMU_PWR_COL_KEEPALIVE          = 0x1f7e4;
constexpr uint32_t GMU_PWR_CLK_STATUS                 = 0x1f7e8;
constexpr uint32_t GPU_GMU_CX_GMU_RPMH_POWER_STATE    = 0x1f7e9;
constexpr uint32_t GPU_GMU_CX_GMU_CX_FAL_INTF         = 0x1f7ec;
constexpr uint32_t GPU_GMU_CX_GMU_CX_FALNEXT_INTF     = 0x1f7ed;
constexpr uint32_t GMU_CM3_SYSRESET                   = 0x1f800;
constexpr uint32_t GMU_CM3_BOOT_CONFIG                = 0x1f801;
constexpr uint32_t GMU_CM3_FW_INIT_RESULT             = 0x1f81c;
constexpr uint32_t GMU_CM3_CFG                        = 0x1f82d;
constexpr uint32_t GMU_ALWAYS_ON_COUNTER_L            = 0x1f840;
constexpr uint32_t GMU_ALWAYS_ON_COUNTER_H            = 0x1f841;
constexpr uint32_t GMU_HFI_CTRL_STATUS                = 0x1f980;
constexpr uint32_t GMU_HFI_QTBL_INFO                  = 0x1f984;
constexpr uint32_t GMU_HFI_QTBL_ADDR                  = 0x1f985;
constexpr uint32_t GMU_HFI_CTRL_INIT                  = 0x1f986;
constexpr uint32_t GMU_GMU2HOST_INTR_CLR              = 0x1f991;
constexpr uint32_t GMU_GMU2HOST_INTR_INFO             = 0x1f992;
constexpr uint32_t GMU_GMU2HOST_INTR_MASK             = 0x1f993;
constexpr uint32_t GMU_HOST2GMU_INTR_SET              = 0x1f994;
constexpr uint32_t GMU_GENERAL_8                      = 0x1f9c8;
constexpr uint32_t GMU_GENERAL_9                      = 0x1f9c9;
constexpr uint32_t GMU_GENERAL_10                     = 0x1f9ca;
constexpr uint32_t GMU_CX_GMU_POWER_COUNTER_ENABLE        = 0x1fc10;
constexpr uint32_t GMU_CX_GMU_POWER_COUNTER_SELECT_XOCLK_0 = 0x1fc40;
constexpr uint32_t GMU_CX_GMU_POWER_COUNTER_XOCLK_0_L     = 0x1fca0;
constexpr uint32_t GMU_CX_GMU_POWER_COUNTER_XOCLK_0_H     = 0x1fca1;

// ---- GMU AO registers (dword offsets from GPU base 0x03d00000) ----
constexpr uint32_t GMU_AO_HOST_INTERRUPT_CLR          = 0x23b04;
constexpr uint32_t GMU_AO_HOST_INTERRUPT_STATUS       = 0x23b05;
constexpr uint32_t GMU_AO_HOST_INTERRUPT_MASK         = 0x23b06;
constexpr uint32_t GMU_RSCC_CONTROL_REQ               = 0x23b07;
constexpr uint32_t GMU_RSCC_CONTROL_ACK               = 0x23b08;
constexpr uint32_t GPU_GMU_AO_GMU_CGC_MODE_CNTL       = 0x23b09;
constexpr uint32_t GPU_GMU_AO_GMU_CGC_DELAY_CNTL      = 0x23b0a;
constexpr uint32_t GPU_GMU_AO_GMU_CGC_HYST_CNTL       = 0x23b0b;
constexpr uint32_t GPU_GMU_AO_GPU_CX_BUSY_STATUS      = 0x23b0c;
constexpr uint32_t GPU_GMU_AO_GPU_CX_BUSY_STATUS2     = 0x23b0d;
constexpr uint32_t GPU_GMU_AO_GPU_CX_BUSY_MASK        = 0x23b0e;
constexpr uint32_t GMU_AO_AHB_FENCE_CTRL              = 0x23b10;
constexpr uint32_t GMU_AHB_FENCE_RANGE_0              = 0x23b11;
constexpr uint32_t GMU_AHB_FENCE_STATUS               = 0x23b13;
constexpr uint32_t GMU_AHB_FENCE_STATUS_CLR           = 0x23b14;

// ---- RSCC registers (dword offsets from GPU + 0x50000 = 0x03d50000) ----
constexpr uint32_t GPU_RSCC_RSC_STATUS0_DRV0          = 0x00004;
constexpr uint32_t RSCC_SEQ_BUSY_DRV0                 = 0x00101;

// ---- CX_MISC registers (dword offsets from GPU + 0x9e000 = 0x03d9e000) ----
constexpr uint32_t CX_MISC_TCM_RET_CNTL               = 0x00039;
constexpr uint32_t CX_MISC_GFX_PWR_CLK_STATUS         = 0x00083;
constexpr uint32_t CX_MISC_SLICE_ENABLE_FINAL         = 0x00087;
constexpr uint32_t CX_MISC_SW_FUSE_VALUE              = 0x00400;

}  // namespace opd2515_gen8
