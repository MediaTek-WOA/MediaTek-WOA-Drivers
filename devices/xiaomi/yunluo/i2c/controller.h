// SPDX-License-Identifier: BSD-2-Clause-Patent
// MT6789 (mt6983-i2c, AP channel 0). The kernel and simulator provide the
// same byte/word/dword MMIO, time and cancellation primitives before inclusion.
#pragma once
#include <stdint.h>
#include <stddef.h>

enum { YI_FIFO = 16, YI_CTL_SIZE = 0x1000, YI_GATE_SIZE = 12, YI_TIMEOUT_US = 20000 };

// Allow-list, not a source of physical addresses for mapping. IMPC (including
// I2C3's bit 0), IMPW, TOP_I2C_SEL and IFRAO are already assigned to YBAT.
static int yi_layout(unsigned uid, uint64_t ctl, unsigned size,
                     uint64_t gate, unsigned gate_size)
{
    if (size != YI_CTL_SIZE) return 0;
    if (uid == 3) return ctl == 0x11015000 && !gate && !gate_size;
    return uid == 7 && ctl == 0x11f00000 && gate == 0x11f01e00 && gate_size == YI_GATE_SIZE;
}

typedef struct { unsigned address, speed; } YI_TARGET;

// Packed ACPI GenericSerialBus descriptor from Resource Hub, not an SPB
// client-supplied address. Consume only the fixed I2C data, not vendor bytes.
static int yi_valid_target(unsigned addr, unsigned hz)
{
    return addr >= 8 && addr <= 0x77 && (hz == 100000 || hz == 400000);
}

static unsigned yi_le16(const uint8_t *p)
{
    return p[0] | ((unsigned)p[1] << 8);
}

static int yi_target(const uint8_t *p, size_t n, YI_TARGET *target)
{
    if (!p || n < 18 || p[0] != 0x8e || (p[3] != 1 && p[3] != 2) ||
        p[5] != 1 || p[6] != 2 || yi_le16(p + 7) != 0 || p[9] != 1)
        return 0; // I2C, ControllerInitiated, consumer, exclusive, 7-bit
    unsigned length = yi_le16(p + 1), data = yi_le16(p + 10);
    if (data < 6 || length < 9 + data || length + 3 > n) return 0;
    unsigned hz = yi_le16(p + 12) | (yi_le16(p + 14) << 16);
    unsigned addr = yi_le16(p + 16);
    if (!yi_valid_target(addr, hz)) return 0;
    target->address = addr;
    target->speed = hz;
    return 1;
}

typedef struct {
    unsigned tx_count, rx_count;
    uint8_t tx[YI_FIFO];
    uint8_t *rx[YI_FIFO];
} YI_TRANSFER;

// Validate a whole SPB transfer before mapping its MDLs. Never split at the
// FIFO boundary: doing that would introduce an extra STOP and address phase.
static int yi_segment(unsigned count, unsigned index, int read, size_t length, unsigned delay)
{
    return index < count && length && length <= YI_FIFO && !delay &&
           (count == 1 || (count == 2 && read == (index == 1)));
}

// Accumulate one mapped MDL at a time. Retain the read destinations so a
// failed mapping or failed bus transaction cannot leave partial output.
static int yi_append(YI_TRANSFER *x, int read, uint8_t *p, size_t n)
{
    unsigned *used = read ? &x->rx_count : &x->tx_count;
    if (!p || !n || n > YI_FIFO - *used) return 0;
    for (size_t i = 0; i < n; ++i) {
        if (read) x->rx[*used] = p + i;
        else x->tx[*used] = p[i];
        ++*used;
    }
    return 1;
}

// Register offsets and FIFO size: Android i2c-mt65xx.ko, mt_i2c_regs_v2
// and mt6983_compat. The data port is 8-bit; all controller CSRs are 16-bit.
enum {
    Y_DATA = 0x00, Y_MASK = 0x08, Y_IRQ = 0x0c, Y_CTRL = 0x10,
    Y_LEN = 0x14, Y_NUM = 0x18, Y_DELAY = 0x1c, Y_HIGH = 0x20,
    Y_START = 0x24, Y_EXT = 0x28, Y_LOW = 0x2c, Y_HS = 0x30,
    Y_IO = 0x34, Y_FIFO_CLR = 0x38, Y_SDA = 0x3c, Y_AUX = 0x44,
    Y_DIV = 0x48, Y_RESET = 0x50, Y_COMP = 0x90, Y_ADDR1 = 0x94,
    Y_DMA_FSM = 0xec,
    Y_DONE = 1, Y_ACKERR = 2, Y_HS_NACK = 4, Y_ARB = 8, Y_EVENTS = 0x1f,
    Y_PIO = 0x28,              // ACKERR_DET_EN | CLK_EXT_EN
    Y_DIR_CHANGE_RS = 0x12, Y_RS_MUL_TRIG = 0x4000,
    Y_CG_STA = 0, Y_CG_CLR = 4, Y_CG_SET = 8, Y_IMPN7 = 1
};

typedef struct { unsigned div, high, low, ext, sda; } YI_TIMING;

static unsigned yi_ceil(unsigned n, unsigned d)
{
    return n / d + (n % d != 0);
}

// Firmware supplies the stable input clock in Hz, before the programmable
// divider. SoC DTS clock-div is 1. Use buffered AC bounds from MTK's standard
// and fast modes; count fields except START setup are encoded minus one for
// the SCL high/low periods. Fit both the 8-bit START and 6-bit step fields.
static int yi_timing(unsigned hz, unsigned speed, YI_TIMING *t)
{
    if (hz < 26000000 || hz > 190000000 || (speed != 100000 && speed != 400000))
        return 0;
    unsigned fast = speed == 400000;
    unsigned start_ns = fast ? 750 : 5200, low_ns = fast ? 1450 : 5200;
    unsigned hold_ns = fast ? 750 : 2950, setup_ns = fast ? 250 : 750;
    for (unsigned div = 1; div <= 256; ++div) {
        unsigned src = yi_ceil(hz, div);
        unsigned start = yi_ceil(start_ns, 1000000000 / src);
        if (start > 255) continue;
        unsigned best = 513;
        for (unsigned sample = 1; sample <= 8; ++sample) {
            unsigned step = yi_ceil(src, 2 * speed * sample);
            if (step > 64 || sample * step >= best) continue;
            unsigned ns = (unsigned)(1000000000ull * sample / src);
            unsigned low = yi_ceil(low_ns, ns);
            if (low < step - 1) low = step - 1;
            if (low > 63 || low >= 2 * (step - 1)) continue;
            unsigned high = 2 * (step - 1) - low;
            unsigned hold = hold_ns / ns / 2;
            if ((high + 1) * ns < (fast ? 600u : 4000u) ||
                hold + yi_ceil(setup_ns, ns) > low) continue;
            best = sample * step;
            t->div = (div - 1) * 0x101;
            t->high = ((sample - 1) << 8) | high;
            t->low = ((sample - 1) << 6) | low;
            t->ext = (start << 8) | 1;
            t->sda = 0x1000 | hold;
        }
        if (best <= 512) return 1;
    }
    return 0;
}

typedef struct {
    uint8_t *ctl, *gate;       // gate == NULL for I2C3
    YI_TIMING standard, fast;
    int restore_gate, online;
} YI_BUS;

typedef enum {
    YiOk, YiInvalid, YiOffline, YiBusy, YiHardware, YiNack, YiArbitration, YiTimeout, YiCancelled
} YI_RESULT;

static int yi_idle(uint8_t *c)
{
    return !(yi_rd16(c + Y_START) & 1) && !(yi_rd16(c + Y_DMA_FSM) & 0x8000);
}

static int yi_program(uint8_t *c, const YI_TIMING *t)
{
    yi_wr16(c + Y_MASK, 0);            // poll raw W1C status; no interrupt resource
    yi_wr16(c + Y_CTRL, Y_PIO);
    yi_wr16(c + Y_IO, 3);              // open drain, never change pad mux
    yi_wr16(c + Y_DIV, t->div);
    yi_wr16(c + Y_HS, 0);
    yi_wr16(c + Y_COMP, 0);
    yi_wr16(c + Y_SDA, t->sda);
    yi_wr16(c + Y_HIGH, t->high);
    yi_wr16(c + Y_LOW, t->low);
    yi_wr16(c + Y_EXT, t->ext);
    yi_wr16(c + Y_DELAY, 2);
    return !yi_rd16(c + Y_MASK) && yi_rd16(c + Y_CTRL) == Y_PIO &&
           yi_rd16(c + Y_IO) == 3 && yi_rd16(c + Y_DIV) == t->div &&
           !yi_rd16(c + Y_HS) && yi_rd16(c + Y_HIGH) == t->high &&
           yi_rd16(c + Y_LOW) == t->low && yi_rd16(c + Y_EXT) == t->ext &&
           yi_rd16(c + Y_SDA) == t->sda;
}

static int yi_gate_on(const YI_BUS *b)
{
    return !b->gate || !(yi_rd32(b->gate + Y_CG_STA) & Y_IMPN7);
}

static void yi_power_down(YI_BUS *b)
{
    b->online = 0;
    // Do not shut off a pre-existing clock, a foreign channel or a stuck bus.
    if (b->restore_gate && yi_gate_on(b) && yi_idle(b->ctl)) {
        yi_wr32(b->gate + Y_CG_SET, Y_IMPN7);
        (void)yi_rd32(b->gate + Y_CG_STA);
    }
    b->restore_gate = 0;
}

static YI_RESULT yi_power_up(YI_BUS *b, unsigned hz)
{
    if (!b->ctl || !yi_timing(hz, 100000, &b->standard) ||
        !yi_timing(hz, 400000, &b->fast)) return YiOffline;
    if (b->gate) {
        unsigned state = yi_rd32(b->gate + Y_CG_STA);
        if (state == 0xffffffffu) return YiHardware;
        if (state & Y_IMPN7) {
            yi_wr32(b->gate + Y_CG_CLR, Y_IMPN7);
            for (unsigned i = 0; i < 50 && !yi_gate_on(b); ++i) yi_stall(1);
            if (!yi_gate_on(b)) return YiHardware;
            b->restore_gate = 1;
        }
    }
    YI_RESULT result = YiOk;
    if (!yi_idle(b->ctl)) result = YiBusy;
    else if (!yi_program(b->ctl, &b->standard)) result = YiHardware;
    if (result != YiOk) yi_power_down(b);
    else b->online = 1;
    return result;
}

// Only invoked for our own PIO START. No AP_DMA, no handshake reset, no
// toggling shared clocks or driving GPIOs. If the local soft reset does not
// restore an idle, programmable controller, fence it until a fresh D0 entry.
static void yi_recover(YI_BUS *b)
{
    uint8_t *c = b->ctl;
    b->online = 0;
    if (!yi_gate_on(b) || (yi_rd16(c + Y_DMA_FSM) & 0x8000)) return;
    yi_wr16(c + Y_MASK, 0);
    yi_wr16(c + Y_START, 0);
    yi_wr16(c + Y_FIFO_CLR, 1);
    yi_wr16(c + Y_RESET, 1);
    yi_stall(10);
    yi_wr16(c + Y_RESET, 0);
    yi_stall(10);
    if (!yi_idle(c)) return;
    yi_wr16(c + Y_IRQ, Y_EVENTS);
    yi_wr16(c + Y_FIFO_CLR, 1);
    if (!(yi_rd16(c + Y_IRQ) & Y_EVENTS) && yi_program(c, &b->standard))
        b->online = 1;
}

static YI_RESULT yi_transfer(YI_BUS *b, const YI_TARGET *target, YI_TRANSFER *x, void *request)
{
    uint8_t *c = b->ctl;
    unsigned tx = x->tx_count, rx = x->rx_count;
    if (!yi_valid_target(target->address, target->speed) || (!tx && !rx) ||
        tx > YI_FIFO || rx > YI_FIFO) return YiInvalid;
    unsigned combined = tx && rx;
    unsigned ctrl = Y_PIO | (combined ? Y_DIR_CHANGE_RS : 0);
    unsigned addr = (target->address << 1) | !tx;
    unsigned len = tx ? tx : rx, aux = combined ? rx : 0, num = combined ? 2 : 1;
    if (!b->online || !yi_gate_on(b)) return YiOffline;
    if (yi_cancelled(request)) return YiCancelled;
    if (!yi_idle(c)) return YiBusy;
    if (!yi_program(c, target->speed == 100000 ? &b->standard : &b->fast)) {
        b->online = 0;
        return YiHardware;
    }
    yi_wr16(c + Y_CTRL, ctrl);
    yi_wr16(c + Y_ADDR1, addr);
    yi_wr16(c + Y_IRQ, Y_EVENTS);
    yi_wr16(c + Y_FIFO_CLR, 1);
    yi_wr16(c + Y_LEN, len);
    yi_wr16(c + Y_AUX, aux);
    yi_wr16(c + Y_NUM, num);
    if ((yi_rd16(c + Y_IRQ) & Y_EVENTS) || yi_rd16(c + Y_CTRL) != ctrl ||
        yi_rd16(c + Y_ADDR1) != addr || yi_rd16(c + Y_LEN) != len ||
        yi_rd16(c + Y_AUX) != aux || yi_rd16(c + Y_NUM) != num) {
        b->online = 0;
        return YiHardware;
    }
    for (unsigned i = 0; i < tx; ++i) yi_wr8(c + Y_DATA, x->tx[i]);
    if (yi_cancelled(request)) {
        yi_wr16(c + Y_FIFO_CLR, 1);
        return YiCancelled;
    }
    // WRRD is a single hardware transaction with direction change, NOT two
    // software commands. Auto-restart trigger is only for standalone commands.
    uint64_t start = yi_now_us();
    yi_wr16(c + Y_START, combined ? 1 : (Y_RS_MUL_TRIG | 1));
    unsigned seen = 0;
    YI_RESULT result;
    for (;;) {
        unsigned irq = yi_rd16(c + Y_IRQ) & Y_EVENTS;
        if (irq) {
            seen |= irq; // ACKERR may precede a separate completion event
            yi_wr16(c + Y_IRQ, irq);
        }
        if ((seen & Y_DONE) && !(yi_rd16(c + Y_START) & 1)) {
            result = YiOk;
            break;
        }
        if (yi_cancelled(request)) { result = YiCancelled; break; }
        uint64_t elapsed = yi_now_us() - start;
        if (elapsed >= YI_TIMEOUT_US) { result = YiTimeout; break; }
        if (elapsed < 100) yi_stall(4);
        else yi_sleep();
    }
    if (seen & Y_ARB) result = YiArbitration;
    else if (seen & (Y_ACKERR | Y_HS_NACK)) result = YiNack;
    if (result != YiOk) yi_recover(b); // never replay a possibly committed write
    else for (unsigned i = 0; i < rx; ++i) *x->rx[i] = yi_rd8(c + Y_DATA);
    return result;
}
