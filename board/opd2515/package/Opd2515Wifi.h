// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// Hardware context exported by Opd2515Stage6.cpp after WCN7750 enters MISSION mode.
struct Opd2515WifiHwInfo {
    uint64_t barPhys;
    uint32_t barSize;
    uint8_t *dmaVa;
    uint64_t dmaIova;
    uint32_t dmaSize;
    bool     inMission;
};

enum Opd2515StaState {
    OPD_STA_OFF      = 0,
    OPD_STA_IDLE     = 1,
    OPD_STA_SCANNING = 2,
    OPD_STA_AUTH     = 3,
    OPD_STA_ASSOC    = 4,
    OPD_STA_KEYS     = 5,
    OPD_STA_UP       = 6,
};

enum Opd2515WifiResult {
    OPD_WIFI_RES_OK      = 0,
    OPD_WIFI_RES_FAIL    = 1,
    OPD_WIFI_RES_TIMEOUT = 2,
    OPD_WIFI_RES_BAD_KEY = 3,
};

struct Opd2515WifiBss {
    uint8_t  bssid[6];
    uint8_t  ssid[32];
    uint8_t  ssidLen;
    uint8_t  channel;
    uint16_t freqMhz;
    int16_t  rssiDbm;
    uint16_t beaconInt;
    uint16_t caps;
    uint8_t  secFlags; // bit0:priv, bit1:WPA1, bit2:WPA2/RSN, bit3:SAE/WPA3
    uint8_t  pad0;
    uint16_t ieLen;
    uint64_t lastSeenMs;
    uint8_t  ie[1024];
};

struct Opd2515WifiStatus {
    uint32_t state;
    uint8_t  bssid[6];
    uint8_t  ssid[32];
    uint8_t  ssidLen;
    uint16_t freqMhz;
    int16_t  rssiDbm;
    uint32_t txRate100k;
    uint64_t txPackets;
    uint64_t rxPackets;
    bool     inMission;
    bool     dpReady;
    bool     eapolDone;
    uint8_t  akmSuite;   // 0=Open, 2=WPA2-PSK, 6=WPA2-SHA256, 8=WPA3-SAE
    uint8_t  pmfActive;  // 1 if 802.11w PMF active
    uint8_t  phyMode;    // 0=legacy, 1=11n, 2=11ac, 3=11ax(HE)
    uint8_t  bwMhz;      // 20, 40, 80, 160
};

struct Opd2515WifiNetCallbacks {
    void (*onScanDone)(bool cacheUpdated);
    void (*onConnectDone)(int result);
    void (*onLinkLost)(int reason);
    void (*onRxEth)(const uint8_t *frame, uint32_t len);
    void (*onFlushRx)(void);
};

// Implemented in Opd2515Stage6.cpp:
bool opd2515_wifi_get_hw(struct Opd2515WifiHwInfo *out);
bool opd2515_wifi_ensure_mission(void);
void opd2515_wifi_invalidate_mission(void);
void opd2515_stage6_get_wifi_diag(void *outDiag);
void opd2515_wifi_dump_smmu_status(const char *tag);

// Implemented in Opd2515Ethernet.cpp:
bool  opd2515_ethernet_get_mac(uint8_t out[6]);
bool  opd2515_ethernet_wifi_attach(int (*output)(void *mbuf),
                                   int (*request)(unsigned long, void *),
                                   int (*kernelRequest)(unsigned long, void *, void *, uint32_t));
void  opd2515_ethernet_wifi_link(bool up);
void  opd2515_ethernet_wifi_speed(uint64_t bps);
void *opd2515_ethernet_ifnet(void);
void  opd2515_ethernet_publish_ready(void);

// Implemented in Opd2515WifiNet.cpp:
void opd2515_wifi_net_attach(void);
bool opd2515_wifi_net_is_attached(void);
void opd2515_wifi_net_dump_stats(void);
void opd2515_wifi_net_on_client_opened(void);
void opd2515_wifi_net_note_manual_join(void);
void opd2515_wifi_net_on_manual_leave(void);

// Implemented in Opd2515Wifi.cpp:
void opd2515_wifi_autostart(void);
void opd2515_wifi_set_callbacks(const struct Opd2515WifiNetCallbacks *cb);
void opd2515_wifi_get_status(struct Opd2515WifiStatus *out);
void opd2515_wifi_get_mac(uint8_t out[6]);
bool opd2515_wifi_get_country(char out[3]);
int  opd2515_wifi_bss_count(void);
bool opd2515_wifi_bss_get(int idx, struct Opd2515WifiBss *out);
int  opd2515_wifi_req_scan(const uint8_t *ssid, uint8_t ssidLen, const uint32_t *freqs, uint32_t numFreqs);
int  opd2515_wifi_req_scan_multi(const uint8_t (*ssids)[32], const uint8_t *ssidLens, uint32_t numSsids,
                                 bool wildcard, const uint32_t *freqs, uint32_t numFreqs);
bool opd2515_wifi_scan_covers(const uint32_t *freqs, uint32_t count, uint64_t now);
void opd2515_wifi_forget_scan_coverage(void);
void opd2515_wifi_req_abort_scan(void);
int  opd2515_wifi_req_connect(const uint8_t *ssid, uint8_t ssidLen, const uint8_t *bssid,
                              const char *pass, uint32_t passLen);
int  opd2515_wifi_req_connect_ex(const uint8_t *ssid, uint8_t ssidLen, const uint8_t *bssid,
                                 const char *pass, uint32_t passLen, bool isRawPmk);
bool opd2515_wifi_has_pending_connect(void);
uint32_t opd2515_wifi_get_queued_join_gen(void);
uint32_t opd2515_wifi_get_done_join_gen(void);
void opd2515_wifi_req_disconnect(void);
bool opd2515_wifi_teardown_pending(void);
int  opd2515_wifi_tx_eth(const uint8_t *frame, uint32_t len);
void opd2515_wifi_run_cmd(const char *subcmd);
void opd2515_wifi_reset_state(void);
bool opd2515_wifi_claim_recovery(void);
void opd2515_wifi_release_recovery(void);
void opd2515_wifi_format_diag(char *buf, uint32_t bufCap);

#ifdef __cplusplus
}
#endif
