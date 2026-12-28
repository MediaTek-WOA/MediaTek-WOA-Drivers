// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "yt_touch_session.h"
#include "../core/rt_core.h"

// The poll thread owns this state until it has been joined. Session contains
// only contacts delivered to HIDClass, not samples taken without a pending IRP.
typedef struct {
    YT_TOUCH_SESSION Session;
    YT_CONTACT Current[YT_HID_CONTACTS];
    unsigned Count, MustLift, Pending;
} RT_REPORTS;

static inline int ReportsInit(RT_REPORTS *r) {
    const YT_FW_INFO panel = { .MaxX = 1220, .MaxY = 2712 };
    return YtSessionInitialize(&r->Session, &panel, 0, 120);
}

static inline void ReportsRelease(RT_REPORTS *r) {
    r->Count = 0;
    for (unsigned i = 0; i < YT_HID_CONTACTS; ++i)
        if (r->Session.Previous[i].Down) r->MustLift |= 1u << i;
    r->Pending = r->MustLift != 0;
}

static inline int ReportsFrame(RT_REPORTS *r, const rt_frame *f) {
    unsigned seen = 0;
    if (f->count > YT_HID_CONTACTS) return 0;
    for (unsigned i = 0; i < f->count; ++i) {
        const rt_point *p = &f->points[i];
        if (p->id >= YT_HID_CONTACTS || p->x >= r->Session.MaxX ||
            p->y >= r->Session.MaxY || (seen & (1u << p->id))) return 0;
        seen |= 1u << p->id;
    }
    for (unsigned i = 0; i < f->count; ++i) {
        const rt_point *p = &f->points[i];
        r->Current[i] = (YT_CONTACT){(uint8_t)(p->id + 1), (uint16_t)p->x, (uint16_t)p->y};
    }
    for (unsigned i = 0; i < YT_HID_CONTACTS; ++i)
        if (r->Session.Previous[i].Down && !(seen & (1u << i))) r->MustLift |= 1u << i;
    r->Count = f->count;
    r->Pending = seen || r->MustLift;
    return 1;
}

// Call only after claiming a non-cancelled read with a full-size output buffer.
// An ID can be reused before a read arrives. Report its old UP before its new DOWN.
static inline int ReportsDeliver(RT_REPORTS *r, uint64_t nowNs, uint8_t *out) {
    YT_CONTACT active[YT_HID_CONTACTS];
    unsigned n = 0;
    for (unsigned i = 0; i < r->Count; ++i) {
        const YT_CONTACT *p = &r->Current[i];
        if (!(r->MustLift & (1u << (p->Id - 1)))) active[n++] = *p;
    }
    if (YtSessionFrame(&r->Session, active, n, YT_OK, nowNs, out) != 1) return 0;
    r->MustLift = 0;
    r->Pending = n != r->Count;
    return 1;
}
