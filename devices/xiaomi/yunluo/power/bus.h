// SPDX-License-Identifier: BSD-2-Clause-Patent
// MT6789, mt6983-i2c v2. Only called by the single passive sampling worker.
#pragma once
#include <stdint.h>

typedef struct {
    uint8_t *ctl, *gate, *top, *infra;
    unsigned gate_bit, address;
    int restore;
} YP_BUS;

// Offsets verified against i2c-mt65xx.ko mt_i2c_regs_v2 and mt6983_compat.
enum {
    DATA=0x00, MASK=0x08, IRQ=0x0c, CONTROL=0x10, LEN=0x14, NUM=0x18,
    DELAY=0x1c, TIMING=0x20, START=0x24, EXT_CFG=0x28, LTIMING=0x2c,
    HS=0x30, IO_CFG=0x34, FIFO_CLR=0x38, SDA_TIMING=0x3c, AUX=0x44,
    CLK_DIV=0x48, SCL_COMP=0x90, SLAVE1=0x94, DMA_FSM=0xec,
    CG_STA=0xe00, CG_CLR=0xe04, CG_SET=0xe08
};

typedef struct { unsigned high, low, ext, sda; } YP_TIMING;

static unsigned ceil_div(unsigned n, unsigned d) { return (n+d-1)/d; }

// MiCode fast mode AC bounds (ns), clock-div=1. The TOP mux does not tell
// us the live PLL frequency. Use Mu MT6789 ClockImplLib's PLL *upper bound*
// and mux divisors, never claim 400 kHz is the measured bus frequency.
static int yp_timing(unsigned top, YP_TIMING *t)
{
    static const unsigned rate[] = {26000000, 3800000000u/32, 3800000000u/20, 0};
    unsigned hz = rate[(top >> 8) & 3], best = 513;
    if (!hz || (top & 0x8000)) return 0;
    for (unsigned s=1; s<=8; ++s) {
        unsigned step = ceil_div(hz, 800000*s);
        unsigned ns = (unsigned)(1000000000ull*s/hz);
        unsigned lo = ceil_div(1450,ns), hi;
        if (step>64 || step*s>=best || lo>63 || lo>=2*(step-1)) continue;
        if (lo<step-1) lo=step-1;
        hi=2*(step-1)-lo;
        best=step*s;
        t->high=((s-1)<<8)|hi;
        t->low=((s-1)<<6)|lo;
        t->ext=(ceil_div(750,1000000000/hz)<<8)|1;
        t->sda=0x1000|(750/ns/2);
    }
    return best<=512;
}

static int ungate(uint8_t *sta, uint8_t *clr, unsigned bit)
{
    wr32(clr,bit); // write-one, never read-modify-write a shared clock bank
    for (int i=0;i<50;++i) {
        if (!(rd32(sta)&bit)) return 1;
        delay_us(1);
    }
    return 0;
}

static void yp_end(YP_BUS *b)
{
    // Do not stop a clock under a transfer which timed out in hardware.
    if (b->restore && !(rd16(b->ctl+START)&1))
        wr32(b->gate+CG_SET,b->gate_bit);
    b->restore=0;
}

static int yp_begin(YP_BUS *b)
{
    YP_TIMING t={0};
    uint8_t *c=b->ctl;
    unsigned top=rd32(b->top);
    if (!yp_timing(top,&t)) return 0;
    // Infra BAR starts at +0x80. The upstream gate is shared: only clear bit 11.
    if ((rd32(b->infra+0x10)&0x800) && !ungate(b->infra+0x10,b->infra+4,0x800)) return 0;
    b->restore=(rd32(b->gate+CG_STA)&b->gate_bit)!=0;
    if (b->restore && !ungate(b->gate+CG_STA,b->gate+CG_CLR,b->gate_bit)) return 0;
    if ((rd16(c+START)&1) || (rd16(c+DMA_FSM)&0x8000)) {
        yp_end(b);
        return 0;
    }
    // PIO only; preserve pinmux, AP_DMA and other channels. IRQs remain masked.
    wr16(c+MASK,0);
    wr16(c+IO_CFG,3); // open drain
    wr16(c+CLK_DIV,0);
    wr16(c+HS,0);
    wr16(c+SCL_COMP,0);
    wr16(c+SDA_TIMING,t.sda);
    wr16(c+TIMING,t.high);
    wr16(c+LTIMING,t.low);
    wr16(c+EXT_CFG,t.ext);
    wr16(c+DELAY,2);
    if (rd16(c+TIMING)!=t.high || rd16(c+LTIMING)!=t.low ||
        rd16(c+CLK_DIV) || rd16(c+HS) || rd16(c+MASK) ||
        ((rd32(b->top)^top)&0x8300)) {
        yp_end(b);
        return 0;
    }
    return 1;
}

// A single register-index byte + repeated START read, or a two-byte write.
// No DMA, bus scan, user requests, retries of possibly committed writes or reset.
static int yp_xfer(YP_BUS *b, unsigned index, unsigned value, uint8_t *out)
{
    uint8_t *c=b->ctl;
    if ((!out && b->address!=0x6a) || (rd16(c+START)&1)) return 0;
    wr16(c+CONTROL,out ? 0x3a : 0x28); // ACKERR, CLK_EXT, optional DIR_CHANGE|RS
    wr16(c+SLAVE1,b->address<<1);
    wr16(c+IRQ,0x1f);
    wr16(c+FIFO_CLR,1);
    wr16(c+LEN,out ? 1 : 2);
    wr16(c+AUX,out ? 1 : 0);
    wr16(c+NUM,out ? 2 : 1);
    if ((rd16(c+IRQ)&0x0f) || rd16(c+SLAVE1)!=(b->address<<1) ||
        rd16(c+CONTROL)!=(out ? 0x3a : 0x28) || rd16(c+LEN)!=(out ? 1 : 2) ||
        rd16(c+NUM)!=(out ? 2 : 1) || (out && rd16(c+AUX)!=1)) return 0;
    wr8(c+DATA,index);
    if (!out) wr8(c+DATA,value);
    // MiCode combines WRRD with auto_restart off; single write has RS_MUL_TRIG.
    wr16(c+START,out ? 1 : 0x4001);
    for (int n=0;n<1000;++n) {
        unsigned stat=rd16(c+IRQ);
        if (stat&0x0f) {
            wr16(c+IRQ,stat&0x1f);
            if (stat&0x0e) return 0; // NACK, HS_NACK or arbitration loss
            if (out) *out=rd8(c+DATA);
            return 1;
        }
        delay_us(2);
    }
    return 0;
}
