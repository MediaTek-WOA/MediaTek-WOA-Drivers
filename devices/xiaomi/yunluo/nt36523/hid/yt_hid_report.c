// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "yt_hid_report.h"
// Each finger is byte-aligned: flags/padding, ID, X, Y = 6 bytes.
#define FINGER \
  0x05,0x0d,0x09,0x22,0xa1,0x02, \
  0x09,0x42,0x09,0x47,0x15,0,0x25,1,0x75,1,0x95,2,0x81,2, \
  0x75,1,0x95,6,0x81,3, \
  0x09,0x51,0x15,0,0x25,10,0x75,8,0x95,1,0x81,2, \
  0x05,1,0x09,0x30,0x16,0,0,0x26,0xff,0x7f,0x75,16,0x95,1,0x81,2, \
  0x09,0x31,0x81,2,0xc0
const uint8_t YtTouchReportDescriptor[] = {
  0x05,0x0d,0x09,0x04,0xa1,0x01,0x85,YT_HID_REPORT_ID,
  FINGER,FINGER,FINGER,FINGER,FINGER,FINGER,FINGER,FINGER,FINGER,FINGER,
  0x05,0x0d,0x09,0x54,0x15,0,0x25,10,0x75,8,0x95,1,0x81,2,
  0x09,0x56,0x15,0,0x27,0xff,0xff,0,0,0x55,0x0c,0x66,1,0x10,0x75,16,0x95,1,0x81,2,
  0x55,0,0x65,0,0x85,YT_HID_CAPS_REPORT_ID,0x09,0x55,0x15,0,0x25,10,0x75,8,0x95,1,0xb1,2,
  0xc0
};
#undef FINGER
const size_t YtTouchReportDescriptorBytes = sizeof(YtTouchReportDescriptor);
int YtBuildTouchReport(const YtHidContact *c, size_t n, uint8_t *r, size_t bytes) {
    size_t i;
    unsigned seen = 0;
    if (!r || bytes < YT_HID_REPORT_BYTES || n > YT_HID_CONTACTS || (n && !c)) return -1;
    for (i = 0; i < n; ++i) {
        if (!c[i].Id || c[i].Id > YT_HID_CONTACTS || c[i].X > 32767 || c[i].Y > 32767 ||
            (seen & (1u << c[i].Id))) return -1;
        seen |= 1u << c[i].Id;
    }
    for (i = 0; i < YT_HID_REPORT_BYTES; ++i) r[i] = 0;
    r[0] = YT_HID_REPORT_ID;
    for (i = 0; i < n; ++i) {
        size_t o = 1 + i * 6;
        r[o] = c[i].Down ? 3 : 2; r[o+1] = c[i].Id;
        r[o+2] = (uint8_t)c[i].X; r[o+3] = (uint8_t)(c[i].X >> 8);
        r[o+4] = (uint8_t)c[i].Y; r[o+5] = (uint8_t)(c[i].Y >> 8);
    }
    r[61] = (uint8_t)n;
    return 0;
}
