// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef YUNLUO_BT_TRANSPORT_H
#define YUNLUO_BT_TRANSPORT_H

#include <stddef.h>
#include <stdint.h>

/* Limits in yunluo wmt_drv.ko .text:17d28 (mandatory, not full-set)
 * and bt_drv_connac1x.ko .text:108c (2048 bytes including H4 type). */
#define YB_STP_MAX       1999u
#define YB_H4_MAX        2048u
#define YB_ACL_MAX       (YB_H4_MAX - 1u) /* including ACL header */
#define YB_EVENT_MAX     257u
#define YB_CONTEXT       5u             /* packed BTHX Data offset */
#define YB_EVENTS        16u
#define YB_ACLS          8u
#define YB_TIMEOUT_MS    2000u          /* host policy, not a hardware constant */
#define YB_COMMAND       1u
#define YB_ACL           2u
#define YB_EVENT         4u

/* The D0 owner must pin these conditions until IRQ rundown and detach.
 * No ACPI property, chip ID or MMIO read substitutes for this handoff. */
#define YB_POWER_PINNED  0x01u /* domain, rails incl. BT, bus, clocks, awake */
#define YB_FW_READY      0x02u /* owner verified yunluo firmware + calibration */
#define YB_STP_EXCLUSIVE 0x04u /* mandatory, quiescent, no other WMT clients */
#define YB_PIO_READY     0x08u /* initialized PIO, RX IRQ, no DMA or loopback */
#define YB_BT_OFF        0x10u /* fresh BT function epoch, no stale traffic */
#define YB_REQUIRED (YB_POWER_PINNED | YB_FW_READY | YB_STP_EXCLUSIVE | YB_PIO_READY | YB_BT_OFF)

typedef struct {
    uint32_t conditions;
    uint16_t adie;       /* observed by owner, NOT an inferred default */
    uint16_t mtu;        /* owner-approved STP payload bound, not FIFO depth */
    uint8_t txState;     /* mandatory mode does not advance a full-set seq */
} YB_GRANT;

typedef enum {
    YbOk, YbNotReady, YbBusy, YbInvalid, YbSmall, YbEmpty,
    YbProtocol, YbRejected, YbOverflow, YbTimeout, YbHardware
} YB_RESULT;

typedef enum {
    YbOff, YbOnTx, YbOnReply, YbProbeTx, YbProbeReply, YbOnline,
    YbOffTx, YbOffReply, YbClosed, YbFault
} YB_PHASE;

/* One bounded exchange. Control writes may not pass pending RX bytes. */
typedef struct {
    const uint8_t *tx;
    uint16_t offered, sent, received;
    uint8_t control, drained;
    uint8_t rx[128];
} YB_BURST;
typedef YB_RESULT (*YB_EXCHANGE)(void *context, YB_BURST *burst);

typedef struct {
    uint8_t head, count;
} YB_QUEUE;

typedef struct {
    YB_PHASE phase;
    YB_RESULT fault;
    YB_GRANT grant;
    uint64_t started, partialSince;
    uint16_t manufacturer, revision, subversion;
    uint8_t version;
    struct {
        uint16_t size, framed, cursor, end;
        uint8_t data[YB_H4_MAX], wire[YB_STP_MAX + 6];
    } tx;
    struct {
        uint16_t used, size, h4Used, h4Size;
        uint8_t wire[YB_STP_MAX + 6], h4[YB_H4_MAX];
    } rx;
    YB_QUEUE events, acls;
    uint8_t event[YB_EVENTS][YB_EVENT_MAX];
    uint8_t acl[YB_ACLS][YB_ACL_MAX];
} YB_LINK;

/* One serialized owner, monotonic milliseconds. Keep this in nonpaged
 * device storage, not on the kernel stack. Zero only after full rundown. */
YB_RESULT YbBegin(YB_LINK *link, const YB_GRANT *grant, uint64_t now);
YB_RESULT YbShutdown(YB_LINK *link, uint64_t now);
YB_RESULT YbService(YB_LINK *link, uint64_t now, YB_EXCHANGE exchange, void *context);
YB_RESULT YbWrite(YB_LINK *link, const uint8_t *input, size_t length, uint64_t now);
YB_RESULT YbDiscardUnsent(YB_LINK *link);
YB_RESULT YbRead(YB_LINK *link, unsigned type, uint8_t *output, size_t capacity, size_t *bytes);

#endif
