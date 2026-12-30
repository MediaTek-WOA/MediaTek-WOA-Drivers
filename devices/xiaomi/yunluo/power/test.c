// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-side v2 FIFO, clock and charger model. No hardware access.
#include <stdint.h>
#include <stdio.h>
#include <assert.h>
#include <string.h>

typedef uint32_t ULONG;
typedef uint16_t USHORT;
typedef struct { ULONG a; USHORT b,c; uint8_t d[8]; } GUID;
#include "../keys/yunluo_fg.h"
static unsigned rd8(uint8_t *),rd16(uint8_t *),rd32(uint8_t *);
static void wr8(uint8_t *,unsigned),wr16(uint8_t *,unsigned),wr32(uint8_t *,unsigned),delay_us(unsigned);
#include "bus.h"
#include "power.h"

static uint8_t ctl[4096],gate[4096],top[4],infra[20],regs[256],fifo[2];
static YP_BUS bq={ctl,gate,top,infra,2,0x6a,0},cc={ctl,gate,top,infra,1,0x60,0};
static unsigned count,done,waited,drop,writes[256],block;
static unsigned rd8(uint8_t *p) { assert(p==ctl); return regs[fifo[0]]; }
static unsigned rd16(uint8_t *p) { return p[0]+p[1]*256u; }
static unsigned rd32(uint8_t *p) { return rd16(p)+(rd16(p+2)<<16); }
static void store(uint8_t *p,unsigned v) { p[0]=v; p[1]=v>>8; }
static void wr8(uint8_t *p,unsigned v) { assert(p==ctl && count<2); fifo[count++]=v; }
static void wr16(uint8_t *p,unsigned v)
{
    if (p==ctl+IRQ) { store(p,rd16(p)&~v); return; }
    if (p==ctl+FIFO_CLR) count=0;
    if (p!=ctl+START) { store(p,v); return; }
    assert(!rd16(ctl+MASK));
    assert(rd16(ctl+LEN)==count);
    if (count==1) {
        assert(v==1 && rd16(ctl+CONTROL)==0x3a && rd16(ctl+AUX)==1 && rd16(ctl+NUM)==2);
    } else {
        assert(count==2 && v==0x4001 && rd16(ctl+CONTROL)==0x28 && rd16(ctl+NUM)==1);
        assert(rd16(ctl+SLAVE1)==0xd4);
        unsigned r=fifo[0];
        assert(r==2 || r==3 || r==4 || r==6);
        ++writes[r];
        if (done==1 && !drop) regs[r]=fifo[1] & ~(r==3 ? 0x40u : 0u);
    }
    store(ctl+IRQ,done);
}
static void wr32(uint8_t *p,unsigned v)
{
    if (p==infra+4) { assert(v==0x800); store(infra+16,rd16(infra+16)&~v); return; }
    assert(v==1 || v==2);
    if (p==gate+CG_SET) store(gate+CG_STA,rd16(gate+CG_STA)|v);
    else { assert(p==gate+CG_CLR); if (!block) store(gate+CG_STA,rd16(gate+CG_STA)&~v); }
}
static void delay_us(unsigned n) { waited+=n; }

static void transport(void)
{
    YP_TIMING t;
    for (unsigned i=0;i<3;i++) {
        unsigned rate[]={26000000,118750000,190000000};
        assert(yp_timing(i<<8,&t));
        unsigned samples=(t.high>>8)+1;
        assert(samples==(t.low>>6)+1);
        assert(rate[i]<=400000*samples*((t.high&63)+(t.low&63)+2));
        assert((uint64_t)(t.low&63)*samples*1000000000>=1450ull*rate[i]);
    }
    assert(!yp_timing(0x300,&t) && !yp_timing(0x8000,&t));
    store(gate+CG_STA,7); store(infra+16,0x1800);
    block=1; assert(!yp_begin(&bq)); block=0;
    assert(yp_begin(&bq)); assert(rd16(gate+CG_STA)==5 && rd16(infra+16)==0x1000);
    uint8_t v=42;
    for (done=0;done<=15;++done) {
        waited=0;
        assert(yp_read(&bq,0x14,&v)==(done==1));
        assert(waited==(done?0:2000));
    }
    yp_end(&bq); assert(rd16(gate+CG_STA)==7);
    done=1;
    assert(yp_begin(&cc));
    regs[1]=0x26; regs[4]=0xa9; assert(yp_source(&cc));
    regs[4]=0x85; assert(!yp_source(&cc));
    regs[1]=0x25; regs[4]=0x89; assert(!yp_source(&cc));
    assert(!yp_xfer(&cc,2,0,NULL));
    yp_end(&cc); assert(rd16(gate+CG_STA)==7);
    store(ctl+START,1); assert(!yp_begin(&cc)); store(ctl+START,0);
}

static void setup(void)
{
    memset(writes,0,sizeof(writes)); memset(regs,0,sizeof(regs));
    regs[20]=0x19; regs[2]=0x40; regs[3]=0x1a; regs[4]=32; regs[5]=6;
    regs[6]=0x99; regs[7]=0x98; regs[11]=0x54; regs[14]=80; regs[17]=0x99;
}
static void charger(void)
{
    YUNLUO_FG_SNAPSHOT fg={.Valid=YFG_INFO};
    YP_SAMPLE a={0}; YP_STATE s={0};
    assert(yp_begin(&bq));
    setup(); regs[20]=0; assert(!yp_charger(&bq,&s,&a,1,&fg));
    setup(); regs[2]=0x11;
    assert(yp_charger(&bq,&s,&a,1,&fg) && !a.mv && regs[2]==0x91 && writes[2]==1 && !writes[4]);
    assert(yp_charger(&bq,&s,&a,1,&fg) && writes[2]==1);
    regs[2]=0x11;
    assert(yp_charger(&bq,&s,&a,1,&fg) && a.mv==3904 && a.charging && a.online);
    assert(regs[4]==8 && regs[6]==0x91 && writes[3]==1 && regs[3]==0x1a && regs[7]==0x98);
    setup(); regs[4]=6; regs[6]=0x80; regs[7]=0x88;
    assert(yp_charger(&bq,&s,&a,1,&fg) && !writes[3] && !writes[4] && !writes[6]);
    for (unsigned i=0;i<12;++i) {
        setup(); fg.Valid=YFG_INFO; fg.Baton=0;
        switch (i) {
        case 0: regs[12]=6; break; case 1: regs[12]=0x80; break;
        case 2: regs[14]|=128; break; case 3: regs[7]&=~8; break;
        case 4: regs[3]=0x20; break; case 5: regs[3]=0; break;
        case 6: regs[0]=0x80; break; case 7: fg.Valid=0; break;
        case 8: fg.Baton=2; break; case 9: regs[17]=0; break;
        case 10: regs[11]=0; break; default: break;
        }
        assert(yp_charger(&bq,&s,&a,i!=11,&fg));
        assert(!writes[3] && !writes[4] && !writes[6]);
    }
    setup(); drop=1; assert(!yp_charger(&bq,&s,&a,1,&fg) && s.write_failed);
    drop=0; assert(yp_charger(&bq,&s,&a,1,&fg) && writes[6]==1 && !writes[4]);
    assert(!yp_update(&bq,3,0,0x10) && !yp_update(&bq,7,0x98,0));
    assert(!yp_update(&bq,4,4,8) && !yp_update(&bq,6,0x80,0x90));
    yp_end(&bq);
}

static void gauge(void)
{
    assert(yp_current(1000)==762 && yp_current(64535)==-762 && !yp_current(65535));
    assert(yp_coulomb(0,1)==69 && yp_coulomb(65535,65534)==-69);
    for (int mv=3000;mv<4500;++mv) assert(yp_ocv(mv)<=yp_ocv(mv+1));
    YUNLUO_FG_SNAPSHOT fg={.Valid=YFG_INFO|YFG_LATCH,.Info=50<<9};
    YP_SAMPLE a={.mv=3880}; YP_STATE s={0};
    assert(yp_estimate(&s,&a,&fg) && a.capacity==YP_MWH/2);
    fg.CarHi=1; fg.Info=99<<9;
    assert(yp_estimate(&s,&a,&fg) && s.remaining==40069);
    fg.CarHi=1234; assert(yp_estimate(&s,&a,&fg) && s.remaining==yp_ocv(a.mv));
    fg.Valid=0; a.mv=4404; a.done=1;
    assert(yp_estimate(&s,&a,&fg) && a.capacity==YP_MWH && !a.has_current);
    a.done=0; a.mv=3344;
    assert(yp_estimate(&s,&a,&fg) && !a.capacity);
}

int main(void)
{
    (void)GUID_YUNLUO_FG;
    transport(); charger(); gauge();
    puts("yunluo power: PASS (clock gates, FIFO, WUSB, BQ guards/readback, FG/OCV)");
}
