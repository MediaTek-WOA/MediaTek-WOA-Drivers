// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef YUNLUO_TOUCH_SESSION_H
#define YUNLUO_TOUCH_SESSION_H
#include "yt_hid_report.h"
#include "../core/yt_core.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct YT_TOUCH_SESSION {
    YtHidContact Previous[YT_HID_CONTACTS];
    uint64_t LastGoodNs;
    uint32_t StaleMs;
    uint16_t MaxX, MaxY, Rotation;
    uint8_t Initialized;
} YT_TOUCH_SESSION;
int YtSessionInitialize(YT_TOUCH_SESSION *, const YT_FW_INFO *, unsigned rotation, uint32_t staleMs);
// Returns 1 with a report, 0 for a transient failed read, or a negative error.
int YtSessionFrame(YT_TOUCH_SESSION *, const YT_CONTACT *, size_t, int frameStatus,
                   uint64_t nowNs, uint8_t report[YT_HID_REPORT_BYTES]);
int YtSessionRelease(YT_TOUCH_SESSION *, uint64_t nowNs, uint8_t report[YT_HID_REPORT_BYTES]);
#ifdef __cplusplus
}
#endif
#endif
