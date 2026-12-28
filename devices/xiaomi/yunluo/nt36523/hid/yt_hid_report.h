// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef YUNLUO_TOUCH_HID_REPORT_H
#define YUNLUO_TOUCH_HID_REPORT_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define YT_HID_REPORT_ID 1u
#define YT_HID_CAPS_REPORT_ID 2u
#define YT_HID_CONTACTS 10u
#define YT_HID_REPORT_BYTES 64u
extern const uint8_t YtTouchReportDescriptor[];
extern const size_t YtTouchReportDescriptorBytes;
typedef struct YtHidContact { uint8_t Id; uint16_t X, Y; uint8_t Down; } YtHidContact;
int YtBuildTouchReport(const YtHidContact *, size_t, uint8_t *, size_t);
#ifdef __cplusplus
}
#endif
#endif
