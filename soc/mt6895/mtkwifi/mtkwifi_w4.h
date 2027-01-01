/*
 * MT6895 / MT6637 Wi-Fi W4: SOC7 legacy station engine, WPA2-PSK/CCMP
 * handshake and wire-format helpers.
 *
 * This module is transport agnostic: the Windows driver supplies command,
 * management/data transmit, random, notify and received-Ethernet callbacks.
 * It contains no external libc or crypto-library dependencies.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#pragma once

#include <stdint.h>
#include <stddef.h>

#define WF4_SSID_MAX        32u
#define WF4_PSK_MAX         64u
#define WF4_RSN_MAX         256u
#define WF4_IE_MAX          1024u
#define WF4_FRAME_MAX       1600u
#define WF4_SAVED_MAX       512u
#define WF4_ASSOC_MAX       512u

/* SOC7_0 / MT6637 hardware WLAN indices used by the station path. */
#define WF4_WLAN_AP         5u
#define WF4_WLAN_BMC        4u

enum wf4_station_phase {
    WF4_PHASE_DOWN = 0,
    WF4_PHASE_CONFIG = 1,
    WF4_PHASE_CHANNEL = 2,
    WF4_PHASE_AUTH = 3,
    WF4_PHASE_ASSOC = 4,
    WF4_PHASE_KEYS = 5,
    WF4_PHASE_INSTALL = 6,
    WF4_PHASE_RUN = 7,
    WF4_PHASE_FAILED = 8,
    WF4_PHASE_DISCONNECTING = 9
};

enum wf4_station_command {
    WF4_CMD_BSS = 0,
    WF4_CMD_PEER = 1,
    WF4_CMD_RX_FILTER = 2,
    WF4_CMD_CH_REQUEST = 3,
    WF4_CMD_CH_RELEASE = 4,
    WF4_CMD_CONNECTED = 5,
    WF4_CMD_PAIRWISE_KEY = 6,
    WF4_CMD_GROUP_KEY = 7,
    WF4_CMD_PEER_AUTH = 8,
    WF4_CMD_PEER_ASSOC = 9,
    WF4_CMD_PORT_OPEN = 10,
    WF4_CMD_PEER_REMOVE = 11,
    WF4_CMD_BSS_IDLE = 12
};

typedef struct _WF4_BSS {
    uint32_t channel;
    uint32_t ssid_len;
    uint32_t ie_len;
    uint32_t rate_count;
    int32_t  rssi;
    uint16_t interval;
    uint16_t capability;
    uint8_t  bssid[6];
    uint8_t  ssid[WF4_SSID_MAX];
    uint8_t  rates[15];
    uint8_t  ies[WF4_IE_MAX];
} WF4_BSS;

typedef struct _WF4_JOIN {
    uint32_t ssid_len;
    uint32_t auth_upper;
    uint32_t pmk_len;
    uint32_t rsn_len;
    uint32_t host_supplicant;
    uint8_t  ssid[WF4_SSID_MAX];
    uint8_t  bssid[6];
    uint8_t  pmk[32];
    uint8_t  rsn[WF4_RSN_MAX];
} WF4_JOIN;

typedef struct _WF4_STATUS {
    uint32_t phase;
    uint32_t result;
    uint32_t channel;
    uint32_t aid;
    uint32_t auth_upper;
    int32_t  error;
    int32_t  rssi;
    uint32_t failed_phase;
    uint32_t failed_command;
    uint32_t channel_ack;
    uint32_t channel_grant;
    uint32_t channel_firmware_status;
    uint32_t tx_pid;
    uint32_t tx_done;
    uint32_t tx_status;
    uint32_t tx_retries;
    uint32_t tx_rate;
    uint32_t rx_packets;
    uint32_t rx_auth;
    uint32_t rx_address_mismatch;
    uint32_t rx_management_status;
    uint32_t rx_reject_code;
    uint32_t rx_reject_rxd[4];
    uint32_t voluntary;
    uint32_t wlan_ap;
    uint32_t wlan_bmc;
    uint32_t tx;
    uint32_t rx;
    uint32_t rejected;
    uint32_t data_tx;
    uint8_t  bssid[6];
    uint8_t  ssid[WF4_SSID_MAX];
    uint32_t ssid_len;
} WF4_STATUS;

typedef struct _WF4_RX_PACKET {
    const uint8_t *data;
    uint32_t bytes;
    uint32_t ethernet;
    uint32_t cipher;
    uint32_t wlan;
    uint32_t tid;
    uint32_t pn_valid;
    uint32_t management_status;
    uint32_t channel;
    int32_t  rssi;
    uint64_t pn;
} WF4_RX_PACKET;

struct _WF4_STATION;

typedef struct _WF4_IO {
    void *context;
    int (*command)(void *context, const struct _WF4_STATION *s,
                   uint32_t cmd, uint32_t seq);
    int (*transmit)(void *context, const void *frame, uint32_t bytes,
                    int management, int protect);
    int (*random)(void *context, void *out, uint32_t bytes);
    void (*notify)(void *context, const struct _WF4_STATION *s,
                   const WF4_STATUS *status);
    void (*ethernet)(void *context, const void *frame, uint32_t bytes);
} WF4_IO;

typedef struct _WF4_STATION {
    WF4_IO io;
    WF4_STATUS status;
    WF4_JOIN join;
    WF4_BSS ap;
    uint8_t mac[6];
    uint8_t snonce[32];
    uint8_t anonce[32];
    uint8_t ptk[64];
    uint8_t gtk[16];
    uint8_t rsc[8];
    uint8_t replay[8];
    uint8_t last_m3[8];
    uint8_t saved[WF4_SAVED_MAX];
    uint32_t saved_bytes;
    uint32_t saved_management;
    uint32_t pending;
    uint32_t sequence;
    uint32_t token;
    uint32_t gtk_index;
    uint32_t keys_installed;
    uint32_t retries;
    uint32_t handshake;
    uint64_t deadline;
    uint64_t now;
    uint64_t rx_pn[2][17];
    uint32_t m1_seen;
    uint32_t m2_tx;
    uint32_t m3_seen;
    uint32_t m3_mic_fail;
    uint32_t m4_built;
    uint32_t m4_tx;
    uint32_t gtk_found;
    uint32_t port_open;
    uint32_t host_pair_key;
    uint32_t host_group_key;
    uint32_t host_keys_committed;
    uint32_t assoc_status_code;
    uint32_t assoc_req_len;
    uint32_t assoc_rsp_len;
    uint32_t disconnect_by_peer;
    uint32_t disconnect_is_deauth;
    uint32_t disconnect_reason;
    uint8_t  assoc_req[WF4_ASSOC_MAX];
    uint8_t  assoc_rsp[WF4_ASSOC_MAX];
} WF4_STATION;

int wf4_channel_band(uint32_t channel);
int wf4_rsn_check(const uint8_t *p, uint32_t n, int selected);
int wf4_derive_pmk(const uint8_t *psk, uint32_t psk_len,
                   const uint8_t *ssid, uint32_t ssid_len,
                   uint8_t pmk[32]);
void wf4_hmac_sha1(const void *key, uint32_t key_len,
                   const void *data, uint32_t data_len,
                   uint8_t out[20]);
void wf4_derive_ptk(const uint8_t pmk[32],
                    const uint8_t mac_a[6], const uint8_t mac_b[6],
                    const uint8_t anonce[32], const uint8_t snonce[32],
                    uint8_t ptk[64]);
int wf4_aes_unwrap(const uint8_t key[16], const uint8_t *input,
                   uint32_t bytes, uint8_t *output, uint32_t *used);

int wf4_station_begin_soc7(WF4_STATION *s, const WF4_IO *io,
                           const uint8_t mac[6], const WF4_JOIN *join,
                           const WF4_BSS *ap, uint64_t now_us);
int wf4_station_control_sent(WF4_STATION *s, uint32_t cmd);
void wf4_station_tick(WF4_STATION *s, uint64_t now_us);
int wf4_station_event_legacy(WF4_STATION *s, const uint8_t *event,
                             uint32_t event_len, uint64_t now_us);
int wf4_station_rx_parse(const uint8_t *data, uint32_t size,
                         WF4_RX_PACKET *out);
int wf4_station_receive_parsed(WF4_STATION *s, const WF4_RX_PACKET *packet,
                               uint64_t now_us);
int wf4_station_receive_raw(WF4_STATION *s, const uint8_t *data,
                            uint32_t bytes, uint64_t now_us);
int wf4_station_output(WF4_STATION *s, const void *frame, uint32_t bytes);
void wf4_station_disconnect(WF4_STATION *s, int error);
void wf4_station_disconnect_reason(WF4_STATION *s, int error,
                                    uint32_t reason);
void wf4_station_clear_secrets(WF4_STATION *s);
int wf4_station_host_set_pairwise(WF4_STATION *s, const uint8_t key[16]);
int wf4_station_host_set_group(WF4_STATION *s, const uint8_t key[16],
                               uint32_t key_index, const uint8_t rsc[8]);
int wf4_station_host_commit_keys(WF4_STATION *s);

int wf4_build_command(const WF4_STATION *s, uint32_t cmd, uint32_t seq,
                      uint8_t *out, uint32_t capacity, uint32_t *used);
int wf4_build_management(const uint8_t *frame, uint32_t bytes,
                         uint32_t band, uint8_t *out, uint32_t capacity,
                         uint32_t *used);
