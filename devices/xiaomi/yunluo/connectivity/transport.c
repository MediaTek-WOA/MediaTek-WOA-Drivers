// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "transport.h"
#include <string.h>

#define STP_BT  0u
#define STP_WMT 4u

static unsigned le16(const uint8_t *p)
{
    return p[0] | ((unsigned)p[1] << 8);
}

static YB_RESULT fail(YB_LINK *l, YB_RESULT reason)
{
    l->phase = YbFault;
    l->fault = reason;
    return reason;
}

/* wmt_drv.ko mtk_wcn_stp_send_data 1aaf8..1ab40. Only mandatory
 * mode: no sequence advancement, CRC calculation or alignment padding. */
static void frame(YB_LINK *l, unsigned channel)
{
    uint8_t *p = l->tx.wire;
    unsigned n = l->tx.size - l->tx.framed;
    if (n > l->grant.mtu)
        n = l->grant.mtu;
    p[0] = (uint8_t)(0x80u ^ (l->grant.txState << 3));
    p[1] = (uint8_t)((channel << 4) | (n >> 8));
    p[2] = (uint8_t)n;
    p[3] = 0;
    memcpy(p + 4, l->tx.data + l->tx.framed, n);
    p[n + 4] = p[n + 5] = 0;
    l->tx.framed += (uint16_t)n;
    l->tx.cursor = 0;
    l->tx.end = (uint16_t)(n + 6);
}

static void send(YB_LINK *l, unsigned channel, unsigned size, uint64_t now)
{
    l->started = now;
    l->tx.size = (uint16_t)size;
    l->tx.framed = 0;
    frame(l, channel);
}

/* wmt_core_func_ctrl_cmd 20968..209ac, wmt_func_bt_on 1efd4..1efdc.
 * The response carries neither function ID nor transaction ID. Never retry
 * an ambiguous operation or share the WMT stream with another client. */
static void control(YB_LINK *l, uint8_t on, uint64_t now)
{
    static const uint8_t cmd[] = { 1, 6, 2, 0, 0, 0 };
    l->phase = on ? YbOnTx : YbOffTx;
    memcpy(l->tx.data, cmd, sizeof(cmd));
    l->tx.data[5] = on;
    send(l, STP_WMT, sizeof(cmd), now);
}

YB_RESULT YbBegin(YB_LINK *l, const YB_GRANT *grant, uint64_t now)
{
    /* yunluo board constraint; consys_adie_chipid_detect 5254..5260
     * probes more than one candidate, so the SoC alone is insufficient. */
    if (l->phase != YbOff || !grant || grant->conditions != YB_REQUIRED || grant->adie != 0x6631)
        return YbNotReady;
    if (grant->txState > 7 || grant->mtu < 6 || grant->mtu > YB_STP_MAX)
        return YbInvalid;
    l->grant = *grant;
    control(l, 1, now);
    return YbOk;
}

YB_RESULT YbShutdown(YB_LINK *l, uint64_t now)
{
    if (l->phase != YbOnline)
        return YbNotReady;
    if (l->tx.size || l->rx.used || l->rx.h4Used)
        return YbBusy;
    control(l, 0, now);
    return YbOk;
}

/* BTHX DataLen is a little-endian ULONG. Type is not included in it.
 * Successful submission is NOT write completion (tx.size stays nonzero
 * until the last trailer has drained out of the actual BTIF). */
YB_RESULT YbWrite(YB_LINK *l, const uint8_t *in, size_t length, uint64_t now)
{
    if (l->phase != YbOnline)
        return YbNotReady;
    if (l->tx.size)
        return YbBusy;
    if (!in || length < YB_CONTEXT || in[2] || in[3])
        return YbInvalid;
    unsigned n = le16(in);
    const uint8_t *p = in + YB_CONTEXT;
    if (n > YB_ACL_MAX || length - YB_CONTEXT != n)
        return YbInvalid;
    switch (in[4]) {
    case YB_COMMAND:
        if (n < 3 || n != 3u + p[2])
            return YbInvalid;
        break;
    case YB_ACL:
        if (n < 4 || n != 4u + le16(p + 2))
            return YbInvalid;
        break;
    default:
        return YbInvalid;
    }
    /* H4 type once per packet, never once per fragment. */
    l->tx.data[0] = in[4];
    memcpy(l->tx.data + 1, p, n);
    send(l, STP_BT, n + 1, now);
    return YbOk;
}

/* A queued Windows write may still be cancelled while the FIFO is busy.
 * Cursor zero alone is insufficient: it also occurs between STP frames. */
YB_RESULT YbDiscardUnsent(YB_LINK *l)
{
    if (l->phase != YbOnline || !l->tx.size)
        return YbNotReady;
    if (l->tx.cursor || l->tx.framed > l->grant.mtu)
        return YbBusy;
    l->tx.size = l->tx.end = l->tx.framed = 0;
    return YbOk;
}

static YB_RESULT packet(YB_LINK *l)
{
    const uint8_t *p = l->rx.h4;
    if (l->phase == YbProbeReply) {
        /* Read Local Version Information: require the actual Command
         * Complete, not just status, a local write, or a Reset substitute. */
        if (l->rx.h4Size != 15 || p[0] != YB_EVENT || p[1] != 0x0e ||
            p[2] != 12 || !p[3] || le16(p + 4) != 0x1001)
            return YbProtocol;
        if (p[6])
            return YbRejected;
        l->version = p[7];
        l->revision = (uint16_t)le16(p + 8);
        l->manufacturer = (uint16_t)le16(p + 11);
        l->subversion = (uint16_t)le16(p + 13);
        l->phase = YbOnline;
        return YbOk;
    }
    if (l->phase != YbOnline)
        return YbProtocol;
    int event = p[0] == YB_EVENT;
    YB_QUEUE *q = event ? &l->events : &l->acls;
    unsigned slots = event ? YB_EVENTS : YB_ACLS;
    if (q->count == slots)
        return YbOverflow; /* dropping a completion can deadlock HCI credits */
    unsigned i = (q->head + q->count) % slots;
    memcpy(event ? l->event[i] : l->acl[i], p + 1, l->rx.h4Size - 1u);
    ++q->count;
    return YbOk;
}

/* STP carries a byte stream. Even a single H4 header can cross frames;
 * multiple complete packets and a prefix may share a frame. */
static YB_RESULT bluetooth(YB_LINK *l, const uint8_t *p, unsigned n)
{
    if (l->phase != YbOnline && l->phase != YbProbeReply)
        return YbProtocol;
    while (n--) {
        uint8_t *h = l->rx.h4;
        h[l->rx.h4Used++] = *p++;
        if (h[0] != YB_EVENT && h[0] != YB_ACL)
            return YbProtocol;
        if (h[0] == YB_EVENT && l->rx.h4Used == 3)
            l->rx.h4Size = (uint16_t)(3u + h[2]);
        if (h[0] == YB_ACL && l->rx.h4Used == 5) {
            unsigned size = 5u + le16(h + 3);
            if (size > YB_H4_MAX)
                return YbProtocol;
            l->rx.h4Size = (uint16_t)size;
        }
        if (l->rx.h4Used == l->rx.h4Size) {
            YB_RESULT r = packet(l);
            if (r != YbOk)
                return r;
            l->rx.h4Used = l->rx.h4Size = 0;
        }
    }
    return YbOk;
}

static YB_RESULT payload(YB_LINK *l, unsigned channel, const uint8_t *p,
                         unsigned n, uint64_t now)
{
    static const uint8_t probe[] = { YB_COMMAND, 0x01, 0x10, 0 };
    if (channel == STP_BT)
        return bluetooth(l, p, n);
    /* wmt_core_func_ctrl_cmd 20af8..20b24. Unknown channels violate the
     * exclusive handoff. Never reinterpret FW assert/log data as HCI. */
    if (channel != STP_WMT || (l->phase != YbOnReply && l->phase != YbOffReply) ||
        n != 5 || p[0] != 2 || p[1] != 6 || le16(p + 2) != 1)
        return YbProtocol;
    if (p[4])
        return YbRejected;
    if (l->phase == YbOffReply) {
        l->phase = YbClosed;
    } else {
        l->phase = YbProbeTx;
        memcpy(l->tx.data, probe, sizeof(probe));
        send(l, STP_BT, sizeof(probe), now);
    }
    return YbOk;
}

static YB_RESULT receive(YB_LINK *l, const uint8_t *p, unsigned n, uint64_t now)
{
    while (n--) {
        uint8_t *w = l->rx.wire;
        if (!l->rx.used && !l->rx.h4Used)
            l->partialSince = now;
        w[l->rx.used++] = *p++;
        /* Mandatory RX explicitly compares 0x80 (17930), not the full-set
         * sync mask at 1875c. A corrupt frame loses stream boundaries:
         * fail the epoch rather than hunt for a header inside ACL data. */
        if (l->rx.used == 1 && (w[0] != 0x80 || l->phase == YbClosed ||
            l->phase == YbOnTx || l->phase == YbOffTx || l->phase == YbProbeTx))
            return YbProtocol;
        if (l->rx.used == 4) {
            unsigned size = ((w[1] & 15u) << 8) | w[2];
            if (!size || size > YB_STP_MAX || w[3] || (w[1] & 0x80))
                return YbProtocol;
            l->rx.size = (uint16_t)(size + 6);
        }
        if (l->rx.used == l->rx.size) {
            unsigned size = l->rx.size - 6u;
            if (w[size + 4] || w[size + 5])
                return YbProtocol;
            YB_RESULT r = payload(l, w[1] >> 4, w + 4, size, now);
            if (r != YbOk)
                return r;
            /* Refresh only after a complete valid frame. Back-to-back H4
             * packets need not ever end at an STP boundary. */
            l->partialSince = now;
            l->rx.size = l->rx.used = 0;
        }
    }
    return YbOk;
}

static void advance(YB_LINK *l, const YB_BURST *b)
{
    l->tx.cursor += b->sent;
    if (!l->tx.size || l->tx.cursor != l->tx.end)
        return;
    if (l->tx.framed < l->tx.size) {
        frame(l, STP_BT);
        return;
    }
    switch (l->phase) {
    case YbOnTx:    l->phase = YbOnReply; break;
    case YbProbeTx: l->phase = YbProbeReply; break;
    case YbOffTx:   l->phase = YbOffReply; break;
    default:
        /* Only a later, empty exchange can observe the final drain. */
        if (b->offered || !b->drained)
            return;
        break;
    }
    l->tx.size = l->tx.cursor = l->tx.end = 0;
}

YB_RESULT YbService(YB_LINK *l, uint64_t now, YB_EXCHANGE exchange, void *context)
{
    if (l->phase == YbFault)
        return l->fault;
    if (!exchange || l->phase == YbOff || l->phase == YbClosed)
        return YbNotReady;
    if (((l->phase != YbOnline || l->tx.size) && now - l->started >= YB_TIMEOUT_MS) ||
        ((l->rx.used || l->rx.h4Used) && now - l->partialSince >= YB_TIMEOUT_MS))
        return fail(l, YbTimeout);

    /* Finite per-call budget. Never poll a busy FIFO in a wait loop. */
    for (unsigned i = 0; i < 16; ++i) {
        YB_BURST b = {0};
        b.control = l->phase != YbOnline;
        b.tx = l->tx.wire + l->tx.cursor;
        b.offered = l->tx.end - l->tx.cursor;
        YB_RESULT r = exchange(context, &b);
        if (r != YbOk)
            return fail(l, r);
        if (b.sent > b.offered || b.received > sizeof(b.rx) ||
            (b.control && b.sent && b.received))
            return fail(l, YbHardware);
        advance(l, &b);
        r = receive(l, b.rx, b.received, now);
        if (r != YbOk)
            return fail(l, r);
        if (l->phase == YbClosed || (!b.received && !b.sent))
            break;
    }
    return YbOk;
}

YB_RESULT YbRead(YB_LINK *l, unsigned type, uint8_t *out, size_t capacity, size_t *bytes)
{
    *bytes = 0;
    if (l->phase != YbOnline)
        return YbNotReady;
    if (type != YB_EVENT && type != YB_ACL)
        return YbInvalid;
    int event = type == YB_EVENT;
    YB_QUEUE *q = event ? &l->events : &l->acls;
    if (!q->count)
        return YbEmpty;
    const uint8_t *p = event ? l->event[q->head] : l->acl[q->head];
    unsigned n = event ? 2u + p[1] : 4u + le16(p + 2);
    if (!out || capacity < YB_CONTEXT + n)
        return YbSmall; /* non-destructive: keep packet for the next read */
    out[0] = (uint8_t)n;
    out[1] = (uint8_t)(n >> 8);
    out[2] = out[3] = 0;
    out[4] = (uint8_t)type;
    memcpy(out + YB_CONTEXT, p, n);
    *bytes = YB_CONTEXT + n;
    q->head = (uint8_t)((q->head + 1u) % (event ? YB_EVENTS : YB_ACLS));
    --q->count;
    return YbOk;
}
