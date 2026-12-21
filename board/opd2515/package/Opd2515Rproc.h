// SPDX-License-Identifier: BSD-2-Clause-Patent
// OPPO Pad Mini (OPD2515): Remoteproc (SOCCP / ADSP / WPSS) + GLINK interface.
#ifndef OPD2515_RPROC_H
#define OPD2515_RPROC_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OPD2515_GLINK_MAX_MSG 560u
#define OPD2515_WPSS_QRTR_MAX_MSG 6400u

typedef enum {
    OPD_EDGE_SOCCP = 0, // remote-pid 19 (0x13), IPCC client 13, PMIC_RTR_SOCCP_APPS
    OPD_EDGE_ADSP  = 1, // remote-pid 2,         IPCC client 3,  adsp_apps (AudioReach GPR)
    OPD_EDGE_WPSS  = 2, // remote-pid 13 (0x0d), IPCC client 17, IPCRTR (WCN7750 WPSS QRTR)
} OpdGlinkEdgeId;

typedef struct OpdGlinkHandle OpdGlinkHandle;

typedef struct {
    void (*state)(void *context, int up);
    void (*receive)(void *context, const uint8_t *data, uint32_t length);
} OpdGlinkClient;

// Registers a GLINK channel on the specified remote processor edge (SOCCP or ADSP).
// initiator: 1 if APPS initiates OPEN, 0 if waiting for remote OPEN.
OpdGlinkHandle *opd2515_glink_register(OpdGlinkEdgeId edge, const char *name,
                                       uint32_t intent_size, uint32_t intent_count,
                                       int initiator, const OpdGlinkClient *client, void *context);

// Queues a message to send on an open GLINK channel (0 on success, <0 on full/error).
int opd2515_glink_send(OpdGlinkHandle *h, const void *data, uint32_t length);

// Entry points
void opd2515_rproc_init(void);
void opd2515_battery_init(void);
void opd2515_battery_start_live(void);
void opd2515_battery_dump(void);
void opd2515_battery_scan(void);
void opd2515_stage6_init(void);
void opd2515_stage6_autostart_mic(void);
void opd2515_wifi_autostart(void);
void opd2515_bt_init(void);
void opd2515_video_init(void);

#define OPD_CLK_CLIENT_WIFI (1u << 0)
#define OPD_CLK_CLIENT_BT   (1u << 1)
#define OPD_CLK_CLIENT_MISC (1u << 2)

#define OPD_VRM_CLIENT_WIFI   0u
#define OPD_VRM_CLIENT_BT     1u
#define OPD_VRM_CLIENT_AUDIO  2u
#define OPD_VRM_CLIENT_MISC   3u
#define OPD_VRM_CLIENT_CAMERA 4u

// Shared Stage-6 helpers (thread-safe, backed by Opd2515Rproc)
int  opd2515_cmddb_lookup(const char *name, uint32_t *out_addr);
int  opd2515_rpmh_vrm_vote(const char *name, uint32_t mv, uint32_t mode, int enable);
int  opd2515_rpmh_vrm_vote_client(const char *name, uint32_t client_id, uint32_t mv, uint32_t mode, int enable);
uint32_t opd2515_rpmh_get_done0_count(void);
int  opd2515_rpmh_clk_vote(const char *name, int enable);
int  opd2515_rpmh_clk_vote_client(const char *name, uint32_t client_bit, int enable);
int  opd2515_rpmh_bcm_info(const char *name, uint32_t *out_addr, uint32_t *out_unit, uint32_t *out_width);
int  opd2515_rpmh_bcm_vote(const char *name, uint32_t cmd, int quiet);
int  opd2515_rpmh_arc_vote(const char *name, uint32_t corner_hlvl, uint32_t *out_addr, uint32_t *out_idx);
int  opd2515_wpss_get_wlfw(uint32_t *node, uint32_t *port, uint32_t *inst);
void opd2515_wpss_qrtr_set_cb(void (*cb)(uint32_t src_node, uint32_t src_port, const uint8_t *data, uint32_t len));
int  opd2515_wpss_qrtr_send(uint32_t dst_node, uint32_t dst_port, uint32_t src_port, const void *payload, uint32_t len);
int  opd2515_wpss_trigger_boot(void);
int  opd2515_wpss_trigger_stop(void);
int  opd2515_wpss_restart(void);
void opd2515_wpss_dump_crash_reason(void);
int  opd2515_wpss_is_fatal(void);
int  opd2515_wpss_smp2p_soc_wake(int wake);
void opd2515_wpss_smp2p_dump(void);
int  opd2515_qmp_send(const char *msg);
int  opd2515_adsp_trigger_boot(void);
int  opd2515_adsp_send_gpr_sync(const uint8_t *pkt, uint32_t len, const char *label, uint32_t *out_status, uint32_t *out_op);
int  opd2515_adsp_send_gpr_raw(const uint8_t *pkt, uint32_t len);
int  opd2515_adsp_get_audio_dma(uint8_t **out_dma_va, uint64_t *out_dsp_addr, uint32_t *out_map_handle);
void opd2515_adsp_set_read_done_cb(void (*cb)(uint64_t addr, uint32_t bytes, uint32_t status));
uint32_t opd2515_adsp_get_cb7_fsr(void);

// A6.2 DisplayPort Audio (DISPLAY_PORT-RX-0) bridge on ADSP AudioReach
void opd2515_rproc_dp_audio_allow(int allow);
void opd2515_rproc_dp_audio_get_stats(uint32_t *out_state, uint64_t *out_sent, uint64_t *out_done, uint64_t *out_errs);

#ifdef __cplusplus
}
#endif

#endif // OPD2515_RPROC_H
