// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "btif.h"

/* Offsets and access widths are from the yunluo btif_drv.ko PIO path,
 * not inferred from a generic UART. Never configure clocks, modes, reset,
 * wake, thresholds or IRQ enables here, even on failure. */
enum { IER = 0x04, IIR = 0x08, LSR = 0x14, DMA = 0x4c, FIFO_CTL = 0x60 };

static uint32_t reg(const YB_PIO *p, unsigned offset)
{
    return p->port.read32(p->port.base, offset);
}

static int configured(const YB_PIO *p)
{
    /* hal_btif_{tx,rx}_mode_ctrl d850/d9cc, loopback_ctrl d6d4,
     * hw_init cf80..cfe0. Host supplies pre-enabled RX, polled TX. */
    return !(reg(p, DMA) & 3) && !(reg(p, FIFO_CTL) & 0x80) && (reg(p, IER) & 3) == 1;
}

static int idle(uint32_t lsr)
{
    /* hal_btif_is_tx_complete e83c..e880, IER bit 1 checked above. */
    return (lsr & 0x41) == 0x40;
}

YB_RESULT YbPioAttach(YB_PIO *p, const YB_PORT *port, const YB_LINK *l)
{
    if (p->active || p->error || !port || !port->base || !port->read32 ||
        !port->pop || !port->push || l->phase != YbOnTx || l->tx.cursor ||
        l->grant.conditions != YB_REQUIRED)
        return YbNotReady;
    p->port = *port;
    if (!configured(p) || !idle(reg(p, LSR)) || (reg(p, IIR) & 0x44))
        return p->error = YbHardware; /* do not flush a previous client's bytes */
    p->active = 1;
    return YbOk;
}

YB_IRQ YbPioCapture(YB_PIO *p)
{
    if (!p->active)
        return YbIrqNone;
    if (p->error)
        return YbIrqFault;
    if (!configured(p)) {
        p->error = YbHardware;
        return YbIrqFault;
    }
    /* btif_rx_irq_handler dcf0..dd70: read IIR as 32 bits before EACH
     * byte, read the FIFO as 8 bits. Bound work even on a stuck level. */
    for (unsigned i = 0; i < 64; ++i) {
        uint32_t iir = reg(p, IIR);
        if (iir == UINT32_MAX) {
            p->error = YbHardware;
            return YbIrqFault;
        }
        if (!(iir & 0x44))
            return i ? YbIrqRx : YbIrqNone;
        if (p->count == YB_RING) {
            p->error = YbOverflow;
            return YbIrqFault;
        }
        p->ring[(p->head + p->count) % YB_RING] = p->port.pop(p->port.base);
        ++p->count;
    }
    return YbIrqRx;
}

YB_RESULT YbPioExchange(void *context, YB_BURST *b)
{
    YB_PIO *p = context;
    if (!p->active)
        return YbNotReady;
    if (YbPioCapture(p) == YbIrqFault)
        return p->error;
    while (p->count && b->received < sizeof(b->rx)) {
        b->rx[b->received++] = p->ring[p->head];
        p->head = (p->head + 1) % YB_RING;
        --p->count;
    }
    if (b->control && b->received)
        return YbOk;

    /* btif_tx_irq_handler defc..df48 and dfdc: 16 bytes when empty,
     * 8 when only bit 5 is set, otherwise defer. Never pad short writes. */
    uint32_t lsr = reg(p, LSR);
    if (lsr == UINT32_MAX)
        return p->error = YbHardware;
    if (b->control && (lsr & 1))
        return YbOk; /* RX present below the IRQ threshold: do not pass it */
    if (!b->offered) {
        b->drained = !p->count && idle(lsr);
        return YbOk;
    }
    unsigned room = (lsr & 0x40) ? 16u : (lsr & 0x20) ? 8u : 0u;
    while (b->sent < b->offered && b->sent < room) {
        p->port.push(p->port.base, b->tx[b->sent]);
        ++b->sent;
    }
    return YbOk;
}
