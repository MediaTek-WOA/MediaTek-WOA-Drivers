// SPDX-License-Identifier: MIT
// Host only: check the exact emitted words and follow the instruction subset
// lane by lane. Not compiled into the Windows DLL or the hardware test.
#include <assert.h>
#include <stdio.h>
#include "valhall.h"
static uint32_t p[1024];
static uint64_t code[64];
static const uint64_t surface=UINT64_C(0x1fffff000), desc=UINT64_C(0x415000000), shader=UINT64_C(0x411000000);
static uint32_t src(uint32_t *r, unsigned arg)
{
    unsigned v=arg&255u;
    if (v==0xc0) return 0;
    if (v<128) return r[v&63];
    assert((v-128)<2*p[YV_JOB/4+17]);
    return p[v-128];
}
static int lane(unsigned x,unsigned y,unsigned len)
{
    uint32_t r[64]={0};
    r[60]=x; r[61]=y;
    unsigned stores=0;
    for (unsigned i=0; i<len; ++i) {
        uint64_t w=code[i];
        unsigned op=(w>>48)&511, d=(w>>40)&63;
        switch (op) {
        case 0xf0: r[d]=src(r,w)>=src(r,w>>8) ? UINT32_MAX : 0; break;
        case 0x1f: if (src(r,w)) i+=(w>>8)&0x7ffffff; break;
        case 0xa0:
            if ((w>>16)&15) r[d]=src(r,w)*src(r,w>>8);
            else r[d]=src(r,w)+src(r,w>>8);
            break;
        case 0xb4: assert(w==UINT64_C(0x00b4c40119c0c87c)); r[d]=src(r,w)<<2; break;
        case 0x91: r[d]=src(r,w); break;
        case 0x1ab: {
            assert(w==UINT64_C(0x01abc20000074442));
            uint64_t addr=(((uint64_t)r[3]<<32)|r[2])+(((uint64_t)r[5]<<32)|r[4]);
            r[2]=(uint32_t)addr; r[3]=(uint32_t)(addr>>32); break;
        }
        case 0x61:
            assert(w==UINT64_C(0x0061440218000042));
            assert((((uint64_t)r[3]<<32)|r[2])==surface+64+y*1280+x*4);
            assert(r[4]==0xff123456 && !stores++); break;
        case 0: assert(w==UINT64_C(0x7800c00000000000) && i+1==len); return stores;
        default: assert(0);
        }
    }
    assert(0); return 0;
}
int main(void)
{
    int a[]={16,16,176,16,16,176}, b[]={176,176,176,16,16,176};
    assert(!yv_pack(p,desc,shader,surface,1024,257,193,1280,a,0));
    assert(!yv_pack(p,desc,desc,surface,262144,257,193,1280,a,0));
    assert(!yv_pack(p,desc,shader,surface,262144,257,193,1024,a,0));
    assert(!yv_pack(p,desc,shader,surface,262144,257,193,1216,(int[]){1,1,1,1,2,2},0));
    for (int i=0; i<3; ++i) {
        unsigned n=yv_shader(code,i!=0);
        assert(n==(i ? 30u : 12u));
        assert(code[0]==UINT64_C(0x00f0c00280c08d3c));
        assert(code[n-10]==UINT64_C(0x00a0c200000a8c7d));
        assert(yv_pack(p,desc,shader,surface,262144,257,193,1280,i==0?NULL:i==1?a:b,0xff123456));
        assert(p[YV_JOB/4+10]==9 && p[YV_JOB/4+11]==193 && p[YV_JOB/4+4]==0x10008);
        for (unsigned y=0; y<193; ++y) for (unsigned x=0; x<288; ++x) {
            int square=x>=16 && y>=16 && x<176 && y<176;
            int hit=i==0 ? x<257 : square && (i==1 ? x+y<191 : x+y>=191);
            assert(lane(x,y,n)==hit);
        }
    }
    puts("PASS: host Valhall subset, 166752 lanes, edge coverage, odd width and 64-bit address carry");
}
