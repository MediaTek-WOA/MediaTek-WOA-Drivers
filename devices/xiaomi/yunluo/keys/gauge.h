// SPDX-License-Identifier: BSD-2-Clause-Patent
// MT6366 FGADC. Keep the entire latch / read / clear sequence serialized
// with TOPSTATUS reads. No voltage, current, charge or gauge reset setters.
#pragma once
#define YFG_CTRL 0x0d0au
#define YFG_DATA 0x0884u

static int yfg_idle(void *base, unsigned char *pending)
{
    for (unsigned i = 0; i < 50; ++i) {
        unsigned state = yk_fsm(base);
        if (state == 0) { *pending = 0; return 1; }
        if (state == 6 && *pending) {
            yk_write(base, YK_VLDCLR, 1);
            *pending = 0;
        }
        yk_delay_us();
    }
    return 0;
}

static int yfg_latch(void *base, unsigned char *pending, unsigned value)
{
    if (!yfg_idle(base, pending)) return 0;
    yk_write(base, YFG_DATA, value);
    yk_write(base, YK_CMD, (1u << 29) | YFG_CTRL);
    return 1;
}

static int yfg_wait(void *base, unsigned char *pending, int set)
{
    unsigned short status;
    for (unsigned i = 0; i < 100; ++i) {
        if (yk_reg(base, pending, YFG_CTRL, &status)) {
            if (status & ~0x8009u) return 0;
            if (!!(status & 0x8000u) == set) return 1;
        }
        yk_delay_us();
    }
    return 0;
}

static int yfg_clear(void *base, unsigned char *pending)
{
    int ok = yfg_latch(base, pending, 8) && yfg_wait(base, pending, 0);
    // Always attempt to deassert SW_CLEAR, including on a polling timeout.
    if (!yfg_latch(base, pending, 0)) return 0;
    unsigned short status;
    return yfg_idle(base, pending) && yk_reg(base, pending, YFG_CTRL, &status) && status == 0 && ok;
}

static void yfg_snapshot(void *base, unsigned char *pending, unsigned char *cleanup,
                         YUNLUO_FG_SNAPSHOT *out)
{
    unsigned short control;
    *out = (YUNLUO_FG_SNAPSHOT){0};
    if (!yk_reg(base, pending, 0xe0a, &out->Baton) || out->Baton == 0xffff ||
        !yk_reg(base, pending, 0xd9a, &out->Info) || out->Info == 0xffff) return;
    out->Valid = YFG_INFO;
    if ((out->Baton & 2) || !yk_reg(base, pending, YFG_CTRL, &control)) return;
    if (*cleanup) {
        if (control == 0 || (!(control & ~0x8009u) && yfg_clear(base, pending))) *cleanup = 0;
        return;
    }
    if (control != 0 || !yfg_latch(base, pending, 1)) return;
    *cleanup = 1;
    int complete = yfg_wait(base, pending, 1) &&
        yk_reg(base, pending, 0xd8a, &out->CurrentRaw) &&
        yk_reg(base, pending, 0xd14, &out->CarLo) &&
        yk_reg(base, pending, 0xd16, &out->CarHi);
    if (yfg_clear(base, pending)) {
        *cleanup = 0;
        if (complete) out->Valid |= YFG_LATCH;
    }
}
