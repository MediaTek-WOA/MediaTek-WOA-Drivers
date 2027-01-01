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

/* W5B WDI station runtime (W5B-1: persistent boot + native scan list). */
#define MTK_WIFI_W5B_MAX_BSS   64u
#define MTK_WIFI_W5B_BODY_MAX  1024u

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
