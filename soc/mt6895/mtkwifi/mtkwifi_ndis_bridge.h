/*
 * Bridge between the WDM/hardware core (mtkwifi.c, built against the minimal
 * win_wdm.h ABI) and the NDIS/WDI front-end (built against the WDK headers).
 *
 * Keep this header free of Windows SDK/WDK types so both compilation units
 * can include it without type conflicts.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#pragma once

#include <stdint.h>

/* Append one formatted line to C:\mtkwifi.log (core logger). */
void mtk_wifi_core_logf(const char *fmt, ...);

/* Called by mtkwifi.c DriverEntry. Returns NTSTATUS (32-bit signed). */
int32_t mtk_wifi_ndis_driver_init(void *driver_object, void *registry_path);

/* Called from NDIS unload / halt path. */
int32_t mtk_wifi_core_control_ioctl(uint32_t code, void *buffer,
                                    uint32_t input_len, uint32_t output_len,
                                    uint32_t *info_out);
void mtk_wifi_core_unload(void);

/* Register/clear the NDIS miniport callbacks used by the W5 runtime. */
typedef void (*MTK_WIFI_NDIS_RX_CB)(void *context, const uint8_t *frame,
                                    uint32_t length);
typedef void (*MTK_WIFI_NDIS_LINK_CB)(void *context, int up);

void mtk_wifi_core_set_ndis_hooks(void *context, MTK_WIFI_NDIS_RX_CB rx_cb,
                                  MTK_WIFI_NDIS_LINK_CB link_cb);
int mtk_wifi_core_get_mac(uint8_t mac[6]);
int mtk_wifi_core_w5_link_up(void);
int mtk_wifi_core_w5_active(void);
int mtk_wifi_core_send_frame(const uint8_t *frame, uint32_t length);
void mtk_wifi_core_w5_stop(void);

/* W5B WDI station runtime (persistent boot, scan, connect + data path). */
#define MTK_WIFI_W5B_MAX_BSS   64u
#define MTK_WIFI_W5B_BODY_MAX  1024u
#define MTK_WIFI_W5B_ASSOC_MAX 512u
#define MTK_WIFI_W5B_FRAME_MAX 1600u
#define MTK_WIFI_W5B_TX_SLOTS  64u
#define MTK_WIFI_W5B_RX_SLOTS  64u

typedef struct _MTK_WIFI_W5B_BSS_INFO {
    uint8_t  bssid[6];
    uint8_t  is_probe;      /* 1 = ProbeResponse body, 0 = Beacon body */
    uint8_t  reserved;
    uint32_t channel;
    uint32_t band;          /* 1 = 2.4GHz, 2 = 5GHz */
    int32_t  rssi;
    uint32_t ssid_len;
    uint8_t  ssid[32];
    uint32_t body_len;      /* 802.11 body after the 24-byte MAC header */
} MTK_WIFI_W5B_BSS_INFO;

int mtk_wifi_core_w5b_start(void);
void mtk_wifi_core_w5b_stop(void);
int mtk_wifi_core_w5b_scan(void);
void mtk_wifi_core_w5b_abort_scan(void);
void mtk_wifi_core_w5b_clear_scan_abort(void);
int mtk_wifi_core_w5b_scan_aborted(void);
uint32_t mtk_wifi_core_w5b_bss_count(void);
int mtk_wifi_core_w5b_get_bss(uint32_t index,
                              MTK_WIFI_W5B_BSS_INFO *info,
                              uint8_t *body, uint32_t body_cap,
                              uint32_t *body_len_out);

/* W5B-2 WDI host-supplicant station + 802.3 data path bridge. */
typedef struct _MTK_WIFI_W5B_CONNECT_REQUEST {
    uint8_t  ssid[32];
    uint32_t ssid_len;
    uint8_t  bssid[6];
    uint8_t  pad[2];
    uint32_t channel;
    uint32_t band;              /* 1 = 2.4GHz, 2 = 5GHz */
    int32_t  rssi;
    uint32_t auth_upper;        /* 0 = open, 8 = WPA2-PSK/CCMP */
    uint32_t unicast_cipher;    /* 0 = none, 1 = CCMP */
    uint32_t multicast_cipher;  /* 0 = none, 1 = CCMP */
    const uint8_t *body;        /* Beacon/ProbeResponse body from Timestamp */
    uint32_t body_len;
} MTK_WIFI_W5B_CONNECT_REQUEST;

typedef struct _MTK_WIFI_W5B_CONNECT_RESULT {
    uint32_t success;
    uint32_t phase;             /* 1 = associated/wait keys, 2 = authorized */
    uint32_t authorized;
    uint32_t status_code;       /* 802.11 auth/assoc status */
    uint32_t channel;
    uint32_t band;
    int32_t  rssi;
    uint32_t auth_upper;
    uint8_t  bssid[6];
    uint8_t  pad[2];
    uint32_t assoc_req_len;
    uint32_t assoc_rsp_len;
    uint32_t beacon_body_len;
    uint8_t  assoc_req[MTK_WIFI_W5B_ASSOC_MAX];
    uint8_t  assoc_rsp[MTK_WIFI_W5B_ASSOC_MAX];
    uint8_t  beacon_body[MTK_WIFI_W5B_BODY_MAX];
} MTK_WIFI_W5B_CONNECT_RESULT;

typedef struct _MTK_WIFI_W5B_DISCONNECT_EVENT {
    uint8_t  bssid[6];
    uint8_t  is_deauth;
    uint8_t  by_peer;
    uint32_t reason;
    uint32_t status_code;
} MTK_WIFI_W5B_DISCONNECT_EVENT;

int mtk_wifi_core_w5b_connect(const MTK_WIFI_W5B_CONNECT_REQUEST *req,
                              MTK_WIFI_W5B_CONNECT_RESULT *res);
int mtk_wifi_core_w5b_disconnect(uint32_t reason);
int mtk_wifi_core_w5b_link_phase(void);
int mtk_wifi_core_w5b_service(void);
int mtk_wifi_core_w5b_take_disconnect(MTK_WIFI_W5B_DISCONNECT_EVENT *ev);
int mtk_wifi_core_w5b_install_key(int pairwise, uint32_t key_index,
                                  const uint8_t key[16], const uint8_t rsc[8]);
int mtk_wifi_core_w5b_delete_key(int pairwise, uint32_t key_index);
int mtk_wifi_core_w5b_set_default_key(uint32_t key_index);
uint32_t mtk_wifi_core_w5b_tx_room(void);
int mtk_wifi_core_w5b_tx_enqueue(const uint8_t *eth, uint32_t length);
uint32_t mtk_wifi_core_w5b_rx_count(void);
int mtk_wifi_core_w5b_rx_pop(uint8_t *eth, uint32_t cap, uint32_t *length);
