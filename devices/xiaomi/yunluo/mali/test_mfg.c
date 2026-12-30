// SPDX-License-Identifier: MIT
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "yunluo_mfg.h"
#include "trace_contract.h"

static YM_MFG gpu;
static struct {
    unsigned r[YM_COUNT][4];
    unsigned us, writes, denyOn, denySram, denyOff, failAxi, failBg, ignoreMux;
    unsigned onOrder, offOrder, axiOrder;
} hw;
#define R(b) hw.r[b][0]
#define CFG_BOOT 0xa5c6beefu

static void reset(void)
{
    memset(&gpu,0,sizeof(gpu));
    memset(&hw,0,sizeof(hw));
    R(YM_MUX) = CFG_BOOT;
    R(YM_TOP) = R(YM_PLL) = 1;
    hw.r[YM_PLL][1] = 84u << 14; // 2184 MHz main clock
    R(YM_ACK0) = 0x600000; R(YM_ACK1) = 0x200000; R(YM_ACK2) = 0xe0;
    for (unsigned i=0; i<4; ++i) hw.r[YM_CON][i] = 0x1112;
}
static void check(unsigned b, unsigned off)
{
    assert(b < YM_COUNT && !(off & 3) && off < ym_bars[b].size && off < 16);
    assert(b != YM_GPU); // No GPU register access in the MFG sequencer.
    if (b == YM_TOP) {
        assert((R(YM_STATUS) & hw.r[YM_STATUS][1] & 0x3c) == 0x3c);
        assert(!(R(YM_MUX) & (YM_GATE | (1u << 18))));
        assert(!R(YM_ACK0) && !R(YM_ACK1) && !R(YM_ACK2));
    }
}
static unsigned ym_read(YM_MFG *m, unsigned b, unsigned off)
{
    assert(m == &gpu); check(b,off);
    return hw.r[b][off/4];
}
static void ym_write(YM_MFG *m, unsigned b, unsigned off, unsigned v)
{
    assert(m == &gpu); check(b,off);
    assert(!ym_bars[b].readonly);
    ++hw.writes;
    if (b == YM_CON) {
        unsigned i=off/4, bit=4u<<i, old=hw.r[b][i];
        if ((v & YM_PWR) == YM_PWR && (old & YM_PWR) != YM_PWR && hw.denyOn != bit) {
            assert(R(YM_STATUS) == bit-4);
            if (i >= 2) assert(!(R(YM_MUX) & YM_GATE));
            R(YM_STATUS) |= bit; hw.r[YM_STATUS][1] |= bit;
            hw.onOrder = hw.onOrder * 10 + i + 1;
        }
        if (!(v & YM_PWR) && (R(YM_STATUS) & bit) && hw.denyOff != bit) {
            assert((v & 0x1113) == 0x1112);
            assert(R(YM_STATUS) == bit*2-4 && R(YM_TOP));
            if (i == 1) assert(R(YM_ACK0)==0x600000 && R(YM_ACK1)==0x200000 && R(YM_ACK2)==0xe0);
            R(YM_STATUS) &= ~bit; hw.r[YM_STATUS][1] &= ~bit;
            hw.offOrder = hw.offOrder * 10 + i + 1;
        }
        if (v & 0x100) v |= 0x1000;
        else if (hw.denySram != bit) v &= ~0x1000;
        hw.r[b][i]=v;
    } else if (b == YM_AXI01 || b == YM_AXI2) {
        unsigned ack = b==YM_AXI2 ? YM_ACK2 : (off >= 8 ? YM_ACK1 : YM_ACK0);
        unsigned stage = ack==YM_ACK1 ? 1 : ack==YM_ACK0 ? 3 : (v==0x60 ? 2 : 4);
        assert((R(YM_STATUS) & 0xc)==0xc);
        hw.axiOrder=hw.axiOrder*10+stage;
        if (hw.failAxi == stage) return;
        if (off & 4) R(ack) &= ~v;
        else R(ack) |= v;
    } else if (b == YM_MUX || b == YM_TOP) {
        assert(off == 4 || off == 8);
        assert(!(v & ~(b == YM_MUX ? YM_FIELDS : 1u)));
        if ((b == YM_TOP && hw.failBg) || (b == YM_MUX && hw.ignoreMux)) return;
        if (off == 4) R(b) |= v; else R(b) &= ~v;
    } else assert(b == YM_UPDATE && off == 0 && v == (1u<<18));
}
static void ym_delay(unsigned us) { hw.us += us; assert(hw.us <= 40000); }
static void stopped(void)
{
    assert(ym_stop(&gpu) && ym_off_confirmed(&gpu));
    assert(!gpu.running && !gpu.domains && !gpu.bgTouched && !gpu.muxDirty);
    assert(R(YM_MUX) == CFG_BOOT);
}
int main(void)
{
    assert(!ym_lease_valid(0,1000) && !ym_lease_valid(100000,1));
    assert(ym_lease_valid(100000,99984) && ym_lease_valid(100000,400000));
    assert(!ym_lease_valid(100000,400001) && !ym_lease_valid(UINT64_MAX,100));
    assert(ym_optional_missing(0xc0000034u,0) && ym_optional_missing(0xc000003au,0));
    assert(!ym_optional_missing(0xc0000034u,1) && !ym_optional_missing(0xc0000022u,0));
    assert(!ym_optional_missing(0xc000009au,0) && !ym_optional_missing(0,0));
    puts("PASS: trace lease boundaries and missing optional broker classification");
    unsigned mask = 0;
    for (unsigned i=YM_COUNT; i-->0;) {
        assert(!ym_match(&mask,ym_bars[i].address,ym_bars[i].size+4));
        assert(ym_match(&mask,ym_bars[i].address,ym_bars[i].size));
        assert(!ym_match(&mask,ym_bars[i].address,ym_bars[i].size));
    }
    assert(mask == ((1u<<YM_COUNT)-1) && !ym_match(&mask,0x10006000,0x1000));
    reset(); assert(ym_start(&gpu) && gpu.clockHz == 182000000 && gpu.running);
    assert(hw.onOrder==1234 && hw.axiOrder==4321 && !R(YM_TOP));
    stopped(); assert(hw.offOrder==4321 && hw.axiOrder==43211234);
    reset(); R(YM_PLL)=UINT32_MAX; assert(ym_start(&gpu) && gpu.clockHz==26000000); stopped();
    reset(); R(YM_STATUS)=4; assert(!ym_start(&gpu) && !hw.writes);
    reset(); hw.r[YM_STATUS][1]=UINT32_MAX; assert(!ym_start(&gpu) && !hw.writes);
    reset(); R(YM_CON)|=4; assert(!ym_start(&gpu) && !hw.writes);
    reset(); hw.ignoreMux=1; assert(!ym_start(&gpu) && !hw.onOrder); stopped();
    for (unsigned bit=4;bit<=32;bit*=2) {
        reset(); hw.denyOn=bit; assert(!ym_start(&gpu)); stopped();
        reset(); hw.denySram=bit; assert(!ym_start(&gpu)); stopped();
        reset(); assert(ym_start(&gpu)); hw.denyOff=bit;
        assert(!ym_stop(&gpu) && !ym_off_confirmed(&gpu)); hw.denyOff=0; stopped();
    }
    for (unsigned step=1;step<=4;step++) {
        reset(); hw.failAxi=step; assert(!ym_start(&gpu)); hw.failAxi=0; stopped();
        reset(); assert(ym_start(&gpu)); hw.failAxi=step;
        assert(!ym_stop(&gpu) && R(YM_STATUS)==0xc); hw.failAxi=0; stopped();
    }
    reset(); hw.failBg=1; assert(!ym_start(&gpu) && !gpu.running); stopped();
    reset(); assert(ym_start(&gpu)); hw.failBg=1;
    assert(!ym_stop(&gpu) && R(YM_STATUS)==0x3c && !gpu.running); hw.failBg=0; stopped();
    puts("PASS: GPU BARs, MFG0-3, dual ACK, AXI, clock mux, BG3D and failed-transition recovery");
}
