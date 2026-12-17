/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Clean C ABI bridge between Opd2515WifiAwdl.cpp (macOS awdl0 IOCTL/ND6ALT/IOUC),
 * Opd2515Ethernet.cpp (awdl0 virtual NIC), and Opd2515Wifi.cpp (WCN7750 SNOC vdev 1).
 * Pure C types only so both kernel and host ASan/UBSan tests compile identically. */
#ifndef OPD2515_WIFI_AWDL_BRIDGE_H
#define OPD2515_WIFI_AWDL_BRIDGE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OPD_AWDL_MAX_PEERS 16u

struct opd_awdl_peer_info {
    uint8_t  mac[6];
    int8_t   rssi_dbm;
    uint8_t  version;
    uint16_t last_freq_mhz;
    uint16_t pad0;
    uint32_t age_ms;
};

struct opd_awdl_status {
    uint8_t  enabled;
    uint8_t  sync_enabled;
    uint8_t  is_master;
    uint8_t  dist_to_master;
    uint32_t oper_mode;
    uint32_t current_freq_mhz;
    uint32_t self_metric;
    uint32_t master_metric;
    uint32_t master_counter;
    uint8_t  master_mac[6];
    uint8_t  chanseq[16];
    uint8_t  pad0[2];
    uint32_t tx_psf;
    uint32_t tx_mif;
    uint32_t rx_psf;
    uint32_t rx_mif;
    uint32_t tx_data;
    uint32_t rx_data;
    uint32_t rx_dropped;
    uint32_t peer_count;
    struct opd_awdl_peer_info peers[OPD_AWDL_MAX_PEERS];
};

struct opd_awdl_action_meta {
    uint8_t  src_mac[6];
    uint8_t  bssid[6];
    int8_t   rssi_dbm;
    uint8_t  subtype;
    uint16_t freq_mhz;
    uint64_t rx_ts_us;
};

struct opd_awdl_driver_events {
    void (*on_rx_eth)(const uint8_t *eth, size_t len);
    void (*on_state_changed)(const struct opd_awdl_status *status);
    void (*on_bt_coex_changed)(int ch6_active);
    void (*on_action_rx)(const struct opd_awdl_action_meta *meta,
                         const uint8_t *action_body, size_t len);
};

/* WCN7750 hardware backend entry points (implemented in Opd2515Wifi.cpp). */
void opd2515_wifi_awdl_set_events(const struct opd_awdl_driver_events *events);
int  opd2515_wifi_awdl_configure(int enable, uint32_t oper_mode, const uint8_t *mac);
int  opd2515_wifi_awdl_set_chanseq(const uint16_t *freqs, size_t count);
void opd2515_wifi_awdl_status_get(struct opd_awdl_status *out);
void opd2515_wifi_awdl_country_get(char cc[3]);
void opd2515_wifi_awdl_sleep_quiesce_hw(void);
int  opd2515_wifi_awdl_tx_action(const uint8_t *dst_mac, uint32_t freq_mhz,
                                 const uint8_t *action_body, size_t len);
int  opd2515_wifi_awdl_set_service_tlvs(const uint8_t *tlvs, size_t len);
int  opd2515_wifi_awdl_tx_eth(const uint8_t *eth, size_t len);
void opd2515_wifi_awdl_ensure_peer_hw(const uint8_t mac[6]);
void opd2515_wifi_awdl_set_mac(const uint8_t mac[6]);

/* Opd2515WifiAwdl.cpp lifecycle entry points. */
void opd2515_wifi_awdl_start(const uint8_t primary_mac[6]);
void opd2515_wifi_awdl_sleep_quiesce(void);
void opd2515_wifi_awdl_radio_power(int on);
void opd2515_wifi_awdl_dump_stats(void);
void opd2515_wifi_awdl_on_mac_changed(const uint8_t mac[6]);

/* Opd2515Ethernet.cpp awdl0 virtual NIC hooks. */
bool  opd2515_ethernet_awdl_attach(int (*output)(void *mbuf),
                                   int (*request)(unsigned long, void *),
                                   int (*kernelRequest)(unsigned long, void *, void *, uint32_t));
void  opd2515_ethernet_awdl_link(bool up);
void *opd2515_ethernet_awdl_ifnet(void);
bool  opd2515_ethernet_awdl_mac(uint8_t out[6]);
void  opd2515_ethernet_awdl_set_mac(const uint8_t mac[6]);
void  opd2515_ethernet_awdl_post_event(uint32_t code, const void *payload, size_t length);

#ifdef __cplusplus
}
#endif

#endif /* OPD2515_WIFI_AWDL_BRIDGE_H */
