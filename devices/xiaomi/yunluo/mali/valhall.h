// SPDX-License-Identifier: MIT
// Fixed-function BGRA8 rasterizer on the G57 compute job slot. Instruction
// forms checked against MT6789 Windows GPU project's present-copy.vasm/.inc
// (31cf26cf), not a CPU rasterizer or a Direct3D runtime entry point.
#pragma once
#include <stdint.h>
#include <string.h>

#define YV_JOB 0x100u
#define YV_TLS 0x080u
#define YV_SPD 0x200u
#define YV_CODE 0x100u
#define YV_LIMIT 4096u
#define YV_GUARD 64u
#define YV_DISCARD(r) (0x40u | (r))
#define YV_UNIFORM(n) (0x80u | (n))

// Valhall instructions are little-endian 64-bit words. r60/r61 are preloaded
// global invocation coordinates. Only the two fixed kernels are emitted.
static inline uint64_t yv_alu(unsigned op, unsigned d, unsigned a, unsigned b)
{
    return ((uint64_t)op << 48) | ((uint64_t)(0xc0u | d) << 40) | (b << 8) | a;
}
static inline unsigned yv_shader(uint64_t code[64], int triangle)
{
    unsigned n=0, exit[4], branches=0;
    // Reject lanes beyond width in the last 32-wide workgroup.
    code[n++] = UINT64_C(0x00f0c00280c08d3c); // ICMP_OR.u32.ge.m1 r0, r60, u6.w1, 0
    exit[branches++] = n++;
    if (triangle) {
        for (unsigned i=0; i<3; ++i) {
            unsigned k = 14 + i*3;
            // Signed edge function Ax + By + C. Negative values have the
            // unsigned bit pattern >= 0x80000000. Preserve r60 and r61.
            code[n++] = yv_alu(0xa0,0,60,YV_UNIFORM(k)) | 0xa0000u; // IMUL.i32
            code[n++] = yv_alu(0xa0,1,61,YV_UNIFORM(k+1)) | 0xa0000u;
            code[n++] = yv_alu(0xa0,0,YV_DISCARD(0),YV_DISCARD(1)); // IADD.u32
            code[n++] = yv_alu(0xa0,0,YV_DISCARD(0),YV_UNIFORM(k+2));
            code[n++] = yv_alu(0xf0,0,YV_DISCARD(0),YV_UNIFORM(23)) | UINT64_C(0x280c00000);
            exit[branches++] = n++;
        }
    }
    code[n++] = yv_alu(0xa0,2,YV_DISCARD(61),YV_UNIFORM(12)) | 0xa0000u;
    code[n++] = UINT64_C(0x00b4c40119c0c87c); // r4 = x << 2
    code[n++] = yv_alu(0xa0,4,YV_DISCARD(4),YV_DISCARD(2));
    code[n++] = yv_alu(0x91,5,0xc0,0); // zero-extend byte offset
    code[n++] = yv_alu(0x91,2,YV_UNIFORM(6),0);
    code[n++] = yv_alu(0x91,3,YV_UNIFORM(7),0);
    code[n++] = UINT64_C(0x01abc20000074442); // SHADDX.s64 address + offset
    code[n++] = yv_alu(0x91,4,YV_UNIFORM(10),0); // BGRA8 color
    code[n++] = UINT64_C(0x0061440218000042); // STORE.i32.slot0 @r4, [r2:r3]
    for (unsigned i=0; i<branches; ++i)
        code[exit[i]] = UINT64_C(0x501fc00000000040) | ((uint64_t)(n-exit[i]-1) << 8);
    code[n++] = UINT64_C(0x7800c00000000000); // NOP.end
    return n;
}

static inline void yv_address(uint32_t *word, uint64_t va)
{
    word[0]=(uint32_t)va; word[1]=(uint32_t)(va>>32);
}
static inline int yv_range(uint64_t base, uint64_t bytes)
{
    return base && !(base & 4095) && bytes && bytes < (UINT64_C(1)<<48) &&
           base <= (UINT64_C(1)<<48) - bytes;
}
// xy = three integer vertex positions, or NULL for a clear. Limit coordinates
// so all products and sums (including padded lanes) fit signed 32 bits.
static inline int yv_pack(uint32_t *p, uint64_t desc, uint64_t code, uint64_t surface,
                          uint64_t bytes, unsigned width, unsigned height, unsigned pitch,
                          const int *xy, uint32_t bgra)
{
    if (!p || !width || !height || width > YV_LIMIT || height > YV_LIMIT ||
        pitch < width*4 || pitch > 4*YV_LIMIT+256 || (pitch & 63) ||
        bytes < (uint64_t)pitch*height + 2*YV_GUARD || !yv_range(surface,bytes) ||
        !yv_range(desc,4096) || !yv_range(code,4096) || desc == code ||
        (desc < surface+bytes && desc+4096 > surface) ||
        (code < surface+bytes && code+4096 > surface)) return 0;
    memset(p,0,4096);
    if (xy) {
        for (unsigned i=0; i<6; ++i) if (xy[i] < -4096 || xy[i] > 8192) return 0;
        int area=(xy[2]-xy[0])*(xy[5]-xy[1])-(xy[3]-xy[1])*(xy[4]-xy[0]);
        if (!area) return 0;
        for (int i=0; i<3; ++i) {
            int j=(i+(area>0 ? 1 : 2))%3;
            int x=xy[2*i], y=xy[2*i+1], dx=xy[2*j]-x, dy=xy[2*j+1]-y;
            // Twice the area at pixel center, with the top-left fill rule.
            p[14+i*3]=(uint32_t)(-2*dy);
            p[15+i*3]=(uint32_t)(2*dx);
            p[16+i*3]=(uint32_t)(dx*(1-2*y)-dy*(1-2*x)-(dy>0 || (!dy && dx<0)));
        }
        p[23]=0x80000000u;
    }
    p[0]=(width+31)/32; p[1]=height; p[2]=1;
    yv_address(p+4,desc+0x400); yv_address(p+6,surface+YV_GUARD);
    p[10]=bgra; p[12]=pitch; p[13]=width;
    p[YV_TLS/4+1]=31;
    uint32_t *spd=p+YV_SPD/4;
    spd[0]=0x80000018; spd[1]=0x3000;
    yv_address(spd+2,code+YV_CODE);
    uint32_t *job=p+YV_JOB/4;
    job[4]=(1u<<16)|(4u<<1); job[8]=31; job[9]=1;
    job[10]=p[0]; job[11]=height; job[12]=1; job[17]=xy ? 12 : 7;
    yv_address(job+26,desc+YV_SPD); yv_address(job+28,desc+YV_TLS); yv_address(job+30,desc);
    return 1;
}
