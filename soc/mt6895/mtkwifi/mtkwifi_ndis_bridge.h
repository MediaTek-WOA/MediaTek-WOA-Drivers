/*
 * Bridge between the WDM/hardware core (mtkwifi.c, built against the minimal
 * win_wdm.h ABI) and the NDIS 6.x miniport/control-device module
 * (mtkwifi_ndis.c, built against the WDK ndis.h headers).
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
