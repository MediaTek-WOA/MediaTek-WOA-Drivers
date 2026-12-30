// SPDX-License-Identifier: MIT
#pragma once
// Translated memory descriptors of ACPI\ARMG0057. Do not claim entire
// TOPCKGEN, INFRACFG, APMIXED or SPM pages; YBAT and CPRF use other words.
enum {
    YM_GPU, YM_TOP, YM_STATUS, YM_CON, YM_UPDATE, YM_MUX, YM_PLL,
    YM_ACK0, YM_ACK1, YM_ACK2, YM_AXI01, YM_AXI2, YM_COUNT
};
static const struct { unsigned address, size, readonly; } ym_bars[YM_COUNT] = {
    {0x13000000,0x4000,0}, {0x13fbf000,0x1000,0},
    {0x1000616c,8,1}, {0x10006308,16,0}, {0x10000004,4,0},
    {0x10000050,12,0}, {0x1000c340,8,1}, {0x10001228,4,1},
    {0x10001258,4,1}, {0x10001724,4,1}, {0x100012a0,16,0}, {0x10001714,8,0}
};
static inline int ym_match(unsigned *mask, unsigned long long base, unsigned size)
{
    for (unsigned i = 0; i < YM_COUNT; ++i) {
        if (base != ym_bars[i].address) continue;
        if (size != ym_bars[i].size || (*mask & (1u << i))) return 0;
        *mask |= 1u << i;
        return 1;
    }
    return 0;
}
typedef struct {
    void *base[YM_COUNT];
    unsigned domains, muxSaved, muxDirty, bgTouched, running, clockHz;
} YM_MFG;
