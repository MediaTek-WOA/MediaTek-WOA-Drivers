// SPDX-License-Identifier: BSD-2-Clause-Patent
// Redmi Pad (MT6789). Shared by the KMDF driver and the register-model test.
#ifndef YUNLUO_BUTTONS_H
#define YUNLUO_BUTTONS_H

#define YK_PWRAP_BASE  0x10026000u
#define YK_KPD_BASE    0x10010000u
#define YK_PAGE        0x1000u
#define YK_MEM1        0x04u
#define YK_ENABLE      0x24u
#define YK_POLL_MS     15
#define YK_CONSUMER    1
#define YK_SYSTEM      2

// Same SWINF2 layout and ARB read command as MT6789Pkg/PmicWrapperImplLib
// and MediaTekPkg/PmicWrapperDxe. This is NOT the MT6895 SPMI command.
#define YK_CMD         0x880u
#define YK_DATA        0x894u
#define YK_VLDCLR      0x8a4u
#define YK_STATUS      0x8a8u
#define YK_TOPSTATUS   0x28u

// Implemented by the platform binding. All users serialize access via the device wait lock.
static unsigned yk_read(void *base, unsigned offset);
static void yk_write(void *base, unsigned offset, unsigned value);
static void yk_delay_us(void);

static unsigned yk_fsm(void *base)
{
    return (yk_read(base, YK_STATUS) >> 1) & 7u;
}

static int yk_reg(void *base, unsigned char *pending, unsigned reg, unsigned short *value)
{
    unsigned state = yk_fsm(base);
    if (*pending) {
        // Discard a late reply to our own timed-out request, never a foreign one.
        if (state == 6) {
            yk_write(base, YK_VLDCLR, 1);
            *pending = 0;
            return 0;
        }
        if (state != 0) return 0;
        *pending = 0;
    }
    if (state != 0) return 0;
    yk_write(base, YK_CMD, reg);
    *pending = 1;
    // Bound each PWRAP transaction. Never loop indefinitely on a stalled PMIC.
    for (unsigned i = 0; i < 40; ++i) {
        if (yk_fsm(base) == 6) {
            *value = yk_read(base, YK_DATA) & 0xffffu;
            yk_write(base, YK_VLDCLR, 1);
            *pending = 0;
            return 1;
        }
        yk_delay_us();
    }
    return 0;
}

typedef struct {
    unsigned char armed, down, count, errors;
} YK_KEY;

typedef struct {
    YK_KEY up, down, power;
    unsigned char pending;
} YK_SAMPLES;

// Arm each key separately after a clean release (including after resume).
// A short read failure isn't a release; a prolonged outage must not leave
// the volume control repeating or turn a recovering PMIC into a power press.
static void yk_filter(YK_KEY *k, int valid, int pressed)
{
    if (!valid) {
        k->count = 0;
        if (++k->errors >= 5) *k = (YK_KEY){0};
        return;
    }
    k->errors = 0;
    if (!k->armed) {
        if (pressed) k->count = 0;
        else if (++k->count == 2) {
            k->armed = 1;
            k->count = 0;
        }
    } else if (pressed == k->down) {
        k->count = 0;
    } else if (++k->count == 2) {
        k->down = (unsigned char)pressed;
        k->count = 0;
    }
}

static void yk_sample(YK_SAMPLES *s, void *pwrap, unsigned enable, unsigned mem1)
{
    unsigned short top = 0;
    int valid = yk_reg(pwrap, &s->pending, YK_TOPSTATUS, &top) && top != 0xffff && top != 0;
    yk_filter(&s->up, valid, !(top & 8u));
    yk_filter(&s->power, valid, !(top & 2u));
    // LK/UEFI owns scanner initialization. MEM1=ffff is a normal release.
    yk_filter(&s->down, (enable & 1u) && enable != 0xffff && mem1 != 0, !(mem1 & 1u));
}

typedef struct { unsigned char id, bits; } YK_REPORT;

// Keep consumer and system delivery state separate. Only commit a report
// after VHF accepts it; if the reader stalls, send the latest state.
static YK_REPORT yk_next(const YK_SAMPLES *s, const unsigned char sent[3])
{
    unsigned char vol = (unsigned char)(s->up.down | (s->down.down << 1));
    if (sent[YK_SYSTEM] != s->power.down)
        return (YK_REPORT){YK_SYSTEM, s->power.down};
    if (sent[YK_CONSUMER] != vol)
        return (YK_REPORT){YK_CONSUMER, vol};
    return (YK_REPORT){0, 0};
}
#endif
