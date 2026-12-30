// SPDX-License-Identifier: MIT
// MT6789: gpufreq_mt6789.c and the stock yunluo mtk_gpufreq module.
// Called at PASSIVE_LEVEL with the engine detached and submissions excluded.
#pragma once
#include "yunluo_bars.h"
#include "mali_mt6789_clock.h"
#ifndef YM_DIAG
#define YM_DIAG(stage,ok,a,b,c) ((void)0)
#endif

static unsigned ym_read(YM_MFG *m, unsigned bar, unsigned offset);
static void ym_write(YM_MFG *m, unsigned bar, unsigned offset, unsigned v);
static void ym_delay(unsigned us);

#define YM_DOMAINS 0x3cu
#define YM_PWR 0xcu
#define YM_GATE (1u << 23)
#define YM_FIELDS (YM_GATE | (7u << 16))

static int ym_valid(unsigned v)
{
    return v != UINT32_MAX && (v >> 16) != 0xdeadu;
}
static int ym_wait(YM_MFG *m, unsigned bar, unsigned offset, unsigned mask, unsigned expected)
{
    unsigned v = 0;
    for (unsigned n = 0; n < 500; ++n) {
        v = ym_read(m, bar, offset);
        if (!ym_valid(v)) break;
        if ((v & mask) == expected) {
            YM_DIAG("MMIO.Ack",1,(bar<<16)|offset,v,n);
            return 1;
        }
        ym_delay(10);
    }
    YM_DIAG("MMIO.NoAck",0,(bar<<16)|offset,v,mask);
    YM_DIAG("MMIO.Expected",0,(bar<<16)|offset,expected,ym_valid(v));
    return 0;
}
static int ym_power(YM_MFG *m, unsigned mask, unsigned expected)
{
    unsigned a = ym_read(m, YM_STATUS, 0), b = ym_read(m, YM_STATUS, 4);
    return ym_valid(a) && ym_valid(b) && (a & mask) == expected && (b & mask) == expected;
}
static int ym_wait_power(YM_MFG *m, unsigned mask, unsigned expected)
{
    for (unsigned n = 0; n < 500; ++n) {
        if (ym_power(m, mask, expected)) {
            YM_DIAG("SPM.DualAck",1,mask,expected,n);
            return 1;
        }
        ym_delay(10);
    }
    YM_DIAG("SPM.NoDualAck",0,mask,ym_read(m,YM_STATUS,0),ym_read(m,YM_STATUS,4));
    return 0;
}
static int ym_off_confirmed(YM_MFG *m)
{
    for (unsigned i = 0; i < 4; ++i) {
        unsigned v = ym_read(m, YM_CON, 4*i);
        YM_DIAG("SPM.CheckOff",ym_valid(v) && !(v & YM_PWR),i,v,0);
        if (!ym_valid(v) || (v & YM_PWR)) return 0;
    }
    return ym_power(m, YM_DOMAINS, 0);
}
static int ym_axi(YM_MFG *m, int protect)
{
    // Shut down in four acknowledged stages. Release in reverse order.
    static const struct { unsigned bar, off, ack, mask; } steps[] = {
        {YM_AXI01,8,YM_ACK1,0x200000}, {YM_AXI2,0,YM_ACK2,0x60},
        {YM_AXI01,0,YM_ACK0,0x600000}, {YM_AXI2,0,YM_ACK2,0x80}
    };
    for (unsigned n = 0; n < 4; ++n) {
        unsigned i = protect ? n : 3-n;
        YM_DIAG("AXI.Step",1,protect,i,steps[i].mask);
        ym_write(m, steps[i].bar, steps[i].off + (protect ? 0 : 4), steps[i].mask);
        if (protect && !ym_wait(m, steps[i].ack, 0, steps[i].mask, steps[i].mask)) return 0;
    }
    if (!protect) {
        for (unsigned i = 0; i < 4; ++i)
            if (!ym_wait(m, steps[i].ack, 0, steps[i].mask, 0)) return 0;
    }
    return 1;
}
static int ym_mux(YM_MFG *m, unsigned value)
{
    // Write only the MFG field via CLR / SET aliases. The update bit belongs
    // to REF_SEL; PLL_SEL is a direct mux. Never program or retune a PLL.
    unsigned v = ym_read(m, YM_MUX, 0);
    if (!ym_valid(v)) return 0;
    unsigned clear = (v & ~value) & YM_FIELDS, set = (~v & value) & YM_FIELDS;
    if (clear) ym_write(m, YM_MUX, 8, clear);
    if (set) ym_write(m, YM_MUX, 4, set);
    ym_write(m, YM_UPDATE, 0, 1u << 18);
    return ym_wait(m, YM_MUX, 0, YM_FIELDS, value & YM_FIELDS);
}
static int ym_control(YM_MFG *m, unsigned i, unsigned set, unsigned clear)
{
    unsigned v = ym_read(m, YM_CON, 4*i);
    if (!ym_valid(v)) return 0;
    ym_write(m, YM_CON, 4*i, (v | set) & ~clear);
    return 1;
}
static int ym_domain_on(YM_MFG *m, unsigned i)
{
    unsigned bit = 4u << i;
    m->domains |= bit; // Includes a timed-out PWR_ON request, even before ACK.
    if (!ym_control(m,i,4,0) || !ym_control(m,i,8,0) || !ym_wait_power(m,bit,bit)) return 0;
    ym_delay(100);
    return ym_control(m,i,0,16) && ym_control(m,i,0,2) && ym_control(m,i,1,0) &&
           ym_control(m,i,0,0x100) && ym_wait(m,YM_CON,4*i,0x111f,0x0d);
}
static int ym_domain_off(YM_MFG *m, unsigned i)
{
    unsigned bit = 4u << i;
    if (!(m->domains & bit)) return 1;
    // An unanswered request may still be latched with both status bits low.
    // Cancel it only if the domain never left reset/isolation. An ambiguous
    // transition keeps the parent domains and supplies alive for a retry.
    unsigned v = ym_read(m,YM_CON,4*i);
    if (!ym_valid(v)) return 0;
    if (ym_power(m,bit,0)) {
        if ((v & YM_PWR) && (v & 0x13) != 0x12) return 0;
    } else {
        if (!ym_wait_power(m,bit,bit)) return 0;
        if (i == 1 && !ym_axi(m,1)) return 0;
        if (!ym_control(m,i,0x100,0) || !ym_wait(m,YM_CON,4*i,0x1000,0x1000) ||
            !ym_control(m,i,2,0) || !ym_control(m,i,16,0) || !ym_control(m,i,0,1)) return 0;
    }
    if (!ym_control(m,i,0,4) || !ym_control(m,i,0,8) || !ym_wait_power(m,bit,0) ||
        !ym_wait(m,YM_CON,4*i,YM_PWR,0)) return 0;
    m->domains &= ~bit;
    return 1;
}
static int ym_start(YM_MFG *m)
{
    if (m->domains || m->muxDirty || !ym_off_confirmed(m)) return 0;
    unsigned cfg = ym_read(m,YM_MUX,0);
    if (!ym_valid(cfg)) return 0;
    unsigned pll = MaliMt6789PllHz(ym_read(m,YM_PLL,0),ym_read(m,YM_PLL,4));
    // Use the always-on MAINPLL/12 parking parent, or XTAL if PLL readback
    // is unavailable. Both are below the 390 MHz OPP voltage ceiling.
    unsigned ref = (pll >= 1000000000u && pll <= 3800000000u) ? (1u << 16) : 0;
    m->muxSaved = cfg & YM_FIELDS;
    YM_DIAG("Clock.Source",1,cfg,pll,ref);
    m->muxDirty = 1;
    if (!ym_mux(m,ref | YM_GATE) || !ym_domain_on(m,0) || !ym_domain_on(m,1) ||
        !ym_axi(m,0) || !ym_mux(m,ref)) return 0;
    m->clockHz = MaliMt6789GpuClockHz(ym_read(m,YM_MUX,0),pll,0);
    YM_DIAG("Clock.Selected",m->clockHz && m->clockHz<=390000000u,m->clockHz,ref,0);
    if (!m->clockHz || m->clockHz > 390000000u || !ym_domain_on(m,2) ||
        !ym_domain_on(m,3) || !ym_power(m,YM_DOMAINS,YM_DOMAINS)) return 0;
    m->bgTouched = 1;
    ym_write(m,YM_TOP,8,1);
    if (!ym_wait(m,YM_TOP,0,1,0)) return 0;
    m->running = 1;
    YM_DIAG("MFG.Running",1,m->domains,m->clockHz,m->muxSaved);
    return 1;
}
static int ym_stop(YM_MFG *m)
{
    // GPU reset (if needed) must already have completed before this point.
    if (m->bgTouched) {
        if (!ym_power(m,YM_DOMAINS,YM_DOMAINS)) return 0;
        m->running = 0;
        ym_write(m,YM_TOP,4,1);
        if (!ym_wait(m,YM_TOP,0,1,1)) return 0;
        m->bgTouched = 0;
    }
    if (!ym_domain_off(m,3) || !ym_domain_off(m,2)) return 0;
    if (m->muxDirty) {
        unsigned cfg = ym_read(m,YM_MUX,0);
        if (!ym_valid(cfg) || !ym_mux(m,cfg | YM_GATE)) return 0;
    }
    if (!ym_domain_off(m,1) || !ym_domain_off(m,0) || !ym_off_confirmed(m)) return 0;
    if (m->muxDirty && !ym_mux(m,m->muxSaved)) return 0;
    m->muxDirty = m->clockHz = 0;
    YM_DIAG("MFG.Stopped",1,m->domains,m->muxSaved,0);
    return 1;
}
