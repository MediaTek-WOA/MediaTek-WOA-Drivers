// SPDX-License-Identifier: MIT
// Windows ARM64: validate actual GPU output, not merely a completed fence.
#include <stdio.h>
#include "renderer.h"

enum { W=257, H=193 };
static UINT32 readback[H][W];
static const UINT32 background=0xff163454, first=0xfff56948, second=0xff18bd9c;
static int check(YUNLUO_SURFACE *s, int pass)
{
    if (!YunluoSurfaceRead(s,readback,sizeof(readback))) {
        fprintf(stderr,"Readback or guard failure at pass %d\n",pass); return 0;
    }
    unsigned count[3]={0};
    for (int y=0;y<H;++y) for (int x=0;x<W;++x) {
        UINT32 expected=background;
        if (pass && x>=16 && y>=16 && x<176 && y<176) {
            if (x+y<191) expected=first;
            else if (pass==2) expected=second;
        }
        if (readback[y][x]!=expected) {
            fprintf(stderr,"Pass %d pixel (%d,%d): %08x, expected %08x\n",pass,x,y,readback[y][x],expected);
            return 0;
        }
        count[expected==first ? 1 : expected==second ? 2 : 0]++;
    }
    printf("Pass %d: background %u, triangle A %u, triangle B %u\n",pass,count[0],count[1],count[2]);
    return 1;
}
int main(void)
{
    MALI_WDDM_KMT_DEVICE *device=MaliWddmKmtOpen();
    if (!device) { fputs("Cannot open yunluo Mali-G57 MC2.\n",stderr); return 2; }
    YUNLUO_SURFACE *s=YunluoSurfaceCreate(device,W,H);
    const int a[]={16,16,176,16,16,176}, b[]={176,176,176,16,16,176};
    int ok=s && YunluoSurfaceClear(s,background) && check(s,0) &&
        YunluoSurfaceTriangle(s,a,first) && check(s,1) &&
        YunluoSurfaceTriangle(s,b,second) && check(s,2);
    YunluoSurfaceDestroy(s);
    MaliWddmKmtClose(device);
    puts(ok ? "PASS: Valhall compute clear and two triangles, fence and BGRA readback" :
              "FAIL: Valhall compute rasterization (no software fallback)");
    return ok ? 0 : 1;
}
