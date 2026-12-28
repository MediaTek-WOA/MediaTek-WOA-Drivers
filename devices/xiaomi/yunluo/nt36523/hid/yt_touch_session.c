// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "yt_touch_session.h"
#include <string.h>

int YtSessionInitialize(YT_TOUCH_SESSION *s, const YT_FW_INFO *info,
                        unsigned rotation, uint32_t staleMs) {
    if (!s || !info || info->MaxX < 100 || info->MaxX > 4095 ||
        info->MaxY < 100 || info->MaxY > 4095 || (rotation != 0 && rotation != 180) ||
        staleMs < 20 || staleMs > 1000) return YT_INVALID;
    memset(s, 0, sizeof(*s));
    s->MaxX = info->MaxX; s->MaxY = info->MaxY;
    s->Rotation = (uint16_t)rotation; s->StaleMs = staleMs; s->Initialized = 1;
    return YT_OK;
}
static void ScanTime(uint8_t *report, uint64_t now) {
    uint16_t scan = (uint16_t)(now / 100000u); // 100-us scan clock, wrapping 16 bits.
    report[62] = (uint8_t)scan; report[63] = (uint8_t)(scan >> 8);
}
int YtSessionRelease(YT_TOUCH_SESSION *s, uint64_t now, uint8_t report[YT_HID_REPORT_BYTES]) {
    YtHidContact contacts[YT_HID_CONTACTS];
    unsigned i, count = 0;
    if (!s || !s->Initialized || !report) return YT_INVALID;
    for (i = 0; i < YT_HID_CONTACTS; ++i) {
        if (s->Previous[i].Down) {
            contacts[count] = s->Previous[i]; contacts[count++].Down = 0;
        }
    }
    if (!count) return 0;
    if (YtBuildTouchReport(contacts, count, report, YT_HID_REPORT_BYTES)) return YT_INVALID;
    ScanTime(report, now); memset(s->Previous, 0, sizeof(s->Previous));
    return 1;
}
int YtSessionFrame(YT_TOUCH_SESSION *s, const YT_CONTACT *input, size_t count,
                   int status, uint64_t now, uint8_t report[YT_HID_REPORT_BYTES]) {
    YtHidContact next[YT_HID_CONTACTS], output[YT_HID_CONTACTS];
    size_t i, used = 0;
    unsigned seen = 0;
    if (!s || !s->Initialized || !report || count > YT_HID_CONTACTS ||
        (status == YT_OK && count && !input)) return YT_INVALID;
    if (status != YT_OK) {
        if (now < s->LastGoodNs || now - s->LastGoodNs >= (uint64_t)s->StaleMs * 1000000u)
            return YtSessionRelease(s, now, report);
        return 0;
    }
    memset(next, 0, sizeof(next));
    for (i = 0; i < count; ++i) {
        const YT_CONTACT *p = &input[i];
        YtHidContact *n;
        if (!p->Id || p->Id > YT_HID_CONTACTS || p->X >= s->MaxX || p->Y >= s->MaxY ||
            (seen & (1u << p->Id)))
            return YtSessionFrame(s, 0, 0, YT_BAD_FRAME, now, report);
        seen |= 1u << p->Id;
        n = &next[p->Id - 1u]; n->Id = p->Id; n->Down = 1;
        n->X = (uint16_t)((uint32_t)p->X * 32767u / (s->MaxX - 1u));
        n->Y = (uint16_t)((uint32_t)p->Y * 32767u / (s->MaxY - 1u));
        if (s->Rotation == 180u) { n->X = (uint16_t)(32767u - n->X); n->Y = (uint16_t)(32767u - n->Y); }
    }
    // Emit explicit UP for missing prior IDs alongside active contacts. IDs stay
    // hardware-derived, not reassigned according to the current frame's order.
    for (i = 0; i < YT_HID_CONTACTS; ++i) {
        if (next[i].Down) output[used++] = next[i];
        else if (s->Previous[i].Down) {
            output[used] = s->Previous[i]; output[used++].Down = 0;
        }
    }
    if (YtBuildTouchReport(output, used, report, YT_HID_REPORT_BYTES)) return YT_INVALID;
    ScanTime(report, now); memcpy(s->Previous, next, sizeof(next)); s->LastGoodNs = now;
    return 1;
}
