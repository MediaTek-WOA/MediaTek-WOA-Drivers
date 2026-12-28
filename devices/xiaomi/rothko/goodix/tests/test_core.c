// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-side FIFO loopback for the same code built into the DXE and KMDF driver.
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../core/rt_core.h"

#define INFO 0x10070
#define CMD 0x10180
#define TOUCH 0x10200
static rt_u8 ram[0x10400], tx[32], rx[32];
static unsigned nt, nr, n, address, pos, ready, commands, corrupt, stall;

static void put16(unsigned a, unsigned x) { ram[a]=(rt_u8)x; ram[a+1]=(rt_u8)(x>>8); }
static void put32(unsigned a, unsigned x) { put16(a,x); put16(a+2,x>>16); }
static void seal(unsigned a, unsigned len) {
    unsigned sum = 0;
    for (unsigned i=0; i<len-2; i++) sum += ram[a+i];
    put16(a+len-2,sum);
}
static void write32(void *ctx, unsigned bank, unsigned off, unsigned value) {
    (void)ctx;
    assert(bank == 0);
    if (off == 4) { n=(value>>16)+1; nt=nr=0; assert(n<=32); }
    if (off == 0x10) {
        assert(nt<=28);
        for (unsigned i=0;i<4;i++) tx[nt++]=(rt_u8)(value>>(8*i));
    }
    if (off != 0x18) return;
    if (!(value & RT_CS_ASSERT)) { pos=ready=0; return; }
    if (!(value&1)) return;
    assert(nt>=n && (value&RT_CS_SW));
    memset(rx,0,sizeof(rx));
    unsigned prefix=0;
    if (!pos) {
        assert(n>=6 && (tx[0]==0xf0 || tx[0]==0xf1));
        address=((unsigned)tx[1]<<24)|((unsigned)tx[2]<<16)|((unsigned)tx[3]<<8)|tx[4];
        prefix=tx[0]==0xf0 ? 5 : 8;
    }
    assert(address+n-prefix<=sizeof(ram));
    if (prefix==5) {
        memcpy(ram+address,tx+prefix,n-prefix);
        if (address==CMD) {
            assert(n==21 && rt_checksum(ram+CMD+2,ram[CMD+2]));
            assert(ram[CMD+3]==(commands ? 0x91 : 0x90));
            assert(ram[CMD+4]==(commands ? 0x81 : 0));
            commands++; ram[CMD+1]=0x80;
        } else assert(address==TOUCH && n==6 && !ram[TOUCH]);
    } else {
        if (prefix) assert(tx[5]==255 && tx[6]==255 && tx[7]==255);
        memcpy(rx+prefix,ram+address,n-prefix);
        if (address==TOUCH && corrupt) { rx[prefix+6]^=1; corrupt--; }
    }
    pos+=n; address+=n-prefix; ready=1;
}
static unsigned read32(void *ctx, unsigned bank, unsigned off) {
    (void)ctx; assert(!bank);
    if (off==0x20) return stall ? 0 : ready;
    if (off==0x1c) { ready=0; return 1; }
    assert(off==0x14 && nr<32);
    nr+=4; return rt_le32(rx+nr-4);
}
static void delay(void *ctx, unsigned us) { (void)ctx; assert(us); }

int main(void) {
    rt_device d={.bus={NULL,read32,write32,delay}};
    rt_frame f;
    assert(rt_init(&d)==RT_ID);
    memcpy(ram+0x10014+10,"9916",4); seal(0x10014,28);
    put16(INFO,180); put32(INFO+6,0x12345678);
    // Two nonempty frequency tables shift misc beyond its minimum offset.
    ram[INFO+32]=2; ram[INFO+37]=1;
    put32(INFO+43,CMD); put32(INFO+43+44,TOUCH); seal(INFO,180);
    assert(rt_init(&d)==0 && commands==2 && d.config==0x12345678 && d.ready);
    assert(rt_poll(&d,&f)==0);
    ram[TOUCH]=0x80; ram[TOUCH+2]=10; seal(TOUCH,8);
    for (unsigned i=0;i<10;i++) {
        unsigned p=TOUCH+8+i*8;
        ram[p]=(rt_u8)(i<<4); put16(p+2,1210+i); put16(p+4,2702+i);
    }
    seal(TOUCH+8,82); corrupt=1;
    assert(rt_poll(&d,&f)==1 && f.count==10 && !ram[TOUCH]);
    assert(f.points[9].id==9 && f.points[9].x==1219 && f.points[9].y==2711);
    ram[TOUCH]=0x80; ram[TOUCH+8+8]=0; seal(TOUCH+8,82);
    assert(rt_poll(&d,&f)==RT_FRAME && !ram[TOUCH]);
    ram[TOUCH]=0x80; ram[TOUCH+2]=0; seal(TOUCH,8);
    assert(rt_poll(&d,&f)==1 && !f.count && !ram[TOUCH]);
    ram[TOUCH]=0x40; ram[TOUCH+2]=3; seal(TOUCH,8);
    assert(rt_poll(&d,&f)==RT_RESET && !ram[TOUCH]);
    stall=1; assert(rt_poll(&d,&f)==RT_TIMEOUT && d.io_errors==1 && !pos);
    ram[INFO+32]=255; seal(INFO,180);
    assert(rt_parse_info(&d,ram+INFO,180)==RT_INFO);
    puts("PASS GT9916: probe, IC info, direct ACK, FIFO, retries, 10 contacts, duplicate, up, reset, timeout");
}
