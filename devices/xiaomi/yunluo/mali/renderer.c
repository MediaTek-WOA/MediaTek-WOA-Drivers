// SPDX-License-Identifier: MIT
#include "renderer.h"
#include "valhall.h"

struct YUNLUO_SURFACE {
    MALI_WDDM_KMT_DEVICE *device;
    MALI_UMD_BO jobs, pixels, shader[2];
    unsigned w,h,pitch;
    BOOL failed, initialized;
};

static BOOL alloc_bo(YUNLUO_SURFACE *s, MALI_UMD_BO *bo, UINT64 size, BOOL execute)
{
    return MaliWddmKmtAlloc(s->device,size,execute,bo) && bo->CpuVa && bo->Size >= size &&
        yv_range(bo->GpuVa,bo->Size) && MaliWddmKmtMarkCpuMapped(s->device,bo->Handle);
}
void YunluoSurfaceDestroy(YUNLUO_SURFACE *s)
{
    if (!s) return;
    MALI_UMD_BO *all[] = {&s->jobs,&s->pixels,&s->shader[0],&s->shader[1]};
    for (unsigned i=0; i<4; ++i)
        if (all[i]->Handle) MaliWddmKmtFree(s->device,all[i]->Handle);
    HeapFree(GetProcessHeap(),0,s);
}
YUNLUO_SURFACE *YunluoSurfaceCreate(MALI_WDDM_KMT_DEVICE *d, UINT w, UINT h)
{
    if (!d || !w || !h || w>YV_LIMIT || h>YV_LIMIT || MaliWddmKmtFeature(d,0)!=0x90930010u ||
        MaliWddmKmtFeature(d,0x100)!=5) return NULL;
    YUNLUO_SURFACE *s=HeapAlloc(GetProcessHeap(),HEAP_ZERO_MEMORY,sizeof(*s));
    if (!s) return NULL;
    s->device=d; s->w=w; s->h=h;
    // Leave a full workgroup of padding even on the final row.
    s->pitch=((w*4+63u)&~63u)+128u;
    UINT64 size=((UINT64)s->pitch*h + 2*YV_GUARD + 4095) & ~4095ull;
    if (!alloc_bo(s,&s->jobs,4096,FALSE) || !alloc_bo(s,&s->pixels,size,FALSE)) goto fail;
    memset(s->pixels.CpuVa,0xa5,(SIZE_T)size);
    if (!MaliWddmKmtMarkCpuDirty(d,s->pixels.Handle,0,size)) goto fail;
    for (int i=0; i<2; ++i) {
        MALI_UMD_BO *bo=&s->shader[i];
        uint64_t code[64]={0};
        unsigned n=yv_shader(code,i);
        if (!alloc_bo(s,bo,4096,TRUE)) goto fail;
        memset(bo->CpuVa,0,4096);
        memcpy((UCHAR*)bo->CpuVa+YV_CODE,code,n*sizeof(*code));
        MemoryBarrier();
        if (!MaliWddmKmtMarkCpuDirty(d,bo->Handle,0,4096)) goto fail;
    }
    return s;
fail:
    YunluoSurfaceDestroy(s);
    return NULL;
}
static BOOL submit(YUNLUO_SURFACE *s, const int *xy, UINT32 bgra)
{
    if (!s || s->failed || (xy && !s->initialized)) return FALSE;
    MALI_UMD_BO *kernel=&s->shader[xy!=NULL];
    UINT32 handles[]={s->jobs.Handle,kernel->Handle,s->pixels.Handle};
    UINT64 fence[2]={0};
    if (!yv_pack(s->jobs.CpuVa,s->jobs.GpuVa,kernel->GpuVa,s->pixels.GpuVa,s->pixels.Size,
                 s->w,s->h,s->pitch,xy,bgra)) return FALSE;
    MemoryBarrier();
    // Do not recycle job memory after a failed or indeterminate submission.
    s->failed=TRUE;
    if (!MaliWddmKmtMarkCpuDirty(s->device,handles[0],0,4096) ||
        !MaliWddmKmtSubmitForAllocationsEx(s->device,1,s->jobs.GpuVa+YV_JOB,handles,3,fence) ||
        MaliWddmKmtWaitFences(s->device,fence,5000)!=MALI_WDDM_WAIT_OK ||
        !MaliWddmKmtSyncCpuRead(s->device,handles[0])) return FALSE;
    MemoryBarrier();
    if (((volatile UINT32*)s->jobs.CpuVa)[YV_JOB/4]!=1) return FALSE;
    s->initialized=TRUE;
    s->failed=FALSE;
    return TRUE;
}
BOOL YunluoSurfaceClear(YUNLUO_SURFACE *s, UINT32 bgra) { return submit(s,NULL,bgra); }
BOOL YunluoSurfaceTriangle(YUNLUO_SURFACE *s, const int xy[6], UINT32 bgra)
{
    return xy && submit(s,xy,bgra);
}
BOOL YunluoSurfaceRead(YUNLUO_SURFACE *s, void *data, SIZE_T bytes)
{
    if (!s || !data || !s->initialized || s->failed || bytes<(SIZE_T)s->w*s->h*4 ||
        !MaliWddmKmtSyncCpuRead(s->device,s->pixels.Handle)) return FALSE;
    MemoryBarrier();
    const UCHAR *p=s->pixels.CpuVa;
    for (unsigned i=0; i<YV_GUARD; ++i)
        if (p[i]!=0xa5 || p[YV_GUARD+s->pitch*s->h+i]!=0xa5) goto damaged;
    for (unsigned y=0; y<s->h; ++y) {
        const UCHAR *row=p+YV_GUARD+y*s->pitch;
        for (unsigned x=s->w*4; x<s->pitch; ++x) if (row[x]!=0xa5) goto damaged;
        memcpy((UCHAR*)data+y*s->w*4,row,s->w*4);
    }
    return TRUE;
damaged:
    s->failed=TRUE;
    return FALSE;
}
