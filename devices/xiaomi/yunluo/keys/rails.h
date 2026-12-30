// SPDX-License-Identifier: BSD-2-Clause-Patent
// Dedicated yunluo VGPU + VSRAM_GPU pair, not VCORE or VSRAM_OTHERS.
// MT6358_BUCK/MT6358_LDO1 in MiCode's mt6358-regulator.c. MT6366 on
// yunluo uses these selectors in 6250 uV steps above 500000 uV. Only the
// lowest signed-off 390 MHz OPP (625/750 mV) is used; no live DVFS.
#pragma once

typedef struct { unsigned short saved[2]; unsigned modified, enabled; } YK_RAILS;
static const unsigned short yk_sel[] = {0x1526, 0x1bf4};
static const unsigned short yk_en[] = {0x1508, 0x1bc8};
static const unsigned short yk_qi[] = {0x1520, 0x1be4};
static const unsigned short yk_opp[] = {20, 40};

static int rail_read(void *p, unsigned char *pending, unsigned addr, unsigned short *v)
{
    return yfg_idle(p, pending) && yk_reg(p, pending, addr, v) && *v != 0xffff;
}

static int rail_update(void *p, unsigned char *pending, unsigned addr, unsigned mask, unsigned bits)
{
    unsigned short v;
    if (!rail_read(p, pending, addr, &v) || !yfg_idle(p, pending)) return 0;
    yk_write(p, YFG_DATA, (v & ~mask) | (bits & mask));
    yk_write(p, YK_CMD, (1u << 29) | addr);
    for (unsigned t = 0; t < 40; ++t) {
        if (rail_read(p, pending, addr, &v) && (v & mask) == (bits & mask)) return 1;
        yk_delay_us();
    }
    return 0;
}

static int rail_set(void *p, unsigned char *pending, unsigned i, unsigned on)
{
    if (!rail_update(p, pending, yk_en[i], 1, on)) return 0;
    for (unsigned t = 0; t < 100; ++t) {
        unsigned short v;
        if (rail_read(p, pending, yk_qi[i], &v) && (v & 1u) == on) return 1;
        yk_delay_us();
    }
    return 0;
}

// Called only after both SPM power status registers say all MFG domains
// are off, or on a failed acquisition before the caller can start MTCMOS.
static int rails_off(void *p, unsigned char *pending, YK_RAILS *r)
{
    for (unsigned i = 2; i-- > 0;) {
        if (!(r->enabled & (1u << i))) continue;
        if (!rail_set(p, pending, i, 0)) return 0;
        r->enabled &= ~(1u << i);
    }
    for (unsigned i = 2; i-- > 0;) {
        if (!(r->modified & (1u << i))) continue;
        if (!rail_update(p, pending, yk_sel[i], 127, r->saved[i])) return 0;
        r->modified &= ~(1u << i);
    }
    return 1;
}

static int rails_on(void *p, unsigned char *pending, YK_RAILS *r)
{
    unsigned short sel[2], en, qi;
    unsigned owned = 0;
    for (unsigned i = 0; i < 2; ++i) {
        if (!rail_read(p, pending, yk_sel[i], &sel[i]) ||
            !rail_read(p, pending, yk_en[i], &en) || !rail_read(p, pending, yk_qi[i], &qi) ||
            ((en ^ qi) & 1)) return 0;
        sel[i] &= 127;
        owned |= (en & 1u) << i;
    }
    // Do not interpret a partial rollback as a firmware-owned pair.
    if (r->enabled || r->modified) return 0;
    // Firmware might have supplied both rails. Do not take ownership or
    // change a live selector; verify the actual SRAM voltage as well.
    if (owned) return owned == 3 && sel[0] >= 20 && sel[0] <= 56 &&
        sel[1] >= 40 && sel[1] <= 56 && sel[1] >= sel[0] && sel[1] - sel[0] <= 32 &&
        rail_read(p, pending, 0x1be2, &qi) && ((qi >> 8) & 127) == sel[1];
    for (unsigned i = 0; i < 2; ++i) {
        if (sel[i] == yk_opp[i]) continue;
        r->saved[i] = sel[i];
        r->modified |= 1u << i;
        if (!rail_update(p, pending, yk_sel[i], 127, yk_opp[i])) goto fail;
    }
    for (unsigned i = 0; i < 2; ++i) {
        r->enabled |= 1u << i;
        if (!rail_set(p, pending, i, 1)) goto fail;
    }
    for (unsigned i = 0; i < 100; ++i) yk_delay_us();
    if (!rail_read(p, pending, 0x1be2, &qi) || ((qi >> 8) & 127) != yk_opp[1]) goto fail;
    return 1;
fail:
    (void)rails_off(p, pending, r);
    return 0;
}
