/*
 * Xiaomi yuechu (Civi 3, MT6895) OLED Brightness UAPI
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#pragma once

#include <stdint.h>

#define MTKBL_DEVICE_PATH_W     L"\\\\.\\MtkBl0"

#define MTKBL_MAX_RAW           4095u
#define MTKBL_DEFAULT_RAW       2047u

/* CTL_CODE(FILE_DEVICE_UNKNOWN=0x22, fn, METHOD_BUFFERED=0, FILE_ANY_ACCESS=0) */
#define MTKBL_IOCTL_GET_STATUS  0x00222000u
#define MTKBL_IOCTL_SET_RAW     0x00222004u

typedef struct _MTKBL_STATUS {
    uint32_t current_raw;       /* Last set 12-bit brightness (0..4095) */
    uint32_t max_raw;           /* 4095 */
    uint32_t gce_thr_enable;    /* GCE thread 3 ENABLE_TASK */
    uint32_t gce_thr_cnt;       /* GCE thread 3 completed frame count */
    uint32_t gce_thr_wait;      /* GCE thread 3 WAIT_TOKEN */
    uint32_t dsi_intsta;        /* DSI0 INTSTA */
    uint32_t last_waited_te;    /* 1 if last set caught TE window */
    uint32_t last_suspend_ok;   /* 1 if GCE suspend acked */
    uint32_t last_dsi_ok;       /* 1 if DSI DCS 0x51 completed idle */
    uint32_t set_count;         /* Total successful sets */
} MTKBL_STATUS;

typedef struct _MTKBL_SET_REQ {
    uint32_t raw;               /* 0..4095 */
} MTKBL_SET_REQ;
