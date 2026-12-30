// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef YUNLUO_BTIF_H
#define YUNLUO_BTIF_H

#include "transport.h"

/* MiCode mt6789.dts:3343..3362. Match a translated resource, never
 * manufacture a mapping from this constant. No AP-DMA resources used. */
#define YB_BTIF_BASE  0x1100c000u
#define YB_BTIF_SPAN  0x1000u
#define YB_RING       4096u

typedef struct {
    void *base;
    uint32_t (*read32)(void *base, unsigned offset);
    uint8_t (*pop)(void *base);
    void (*push)(void *base, uint8_t data); /* only permitted write: FIFO +0 */
} YB_PORT;

typedef struct {
    YB_PORT port;
    uint8_t ring[YB_RING];
    unsigned head, count;
    YB_RESULT error;
    int active;
} YB_PIO;

typedef enum { YbIrqNone, YbIrqRx, YbIrqFault } YB_IRQ;

/* All three calls serialized with the BTIF interrupt. No allocation, waits,
 * WDF requests or protocol callbacks under the interrupt lock. */
YB_RESULT YbPioAttach(YB_PIO *pio, const YB_PORT *port, const YB_LINK *link);
YB_IRQ YbPioCapture(YB_PIO *pio);
YB_RESULT YbPioExchange(void *context, YB_BURST *burst);

#endif
