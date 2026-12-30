// SPDX-License-Identifier: MIT
#pragma once
#include "mali_wddm_kmt.h"

// Synchronous offscreen BGRA8 operations, one thread per surface. The KMT
// device must outlive the surface. No external job or physical addresses.
typedef struct YUNLUO_SURFACE YUNLUO_SURFACE;
YUNLUO_SURFACE *YunluoSurfaceCreate(MALI_WDDM_KMT_DEVICE *device, UINT width, UINT height);
BOOL YunluoSurfaceClear(YUNLUO_SURFACE *s, UINT32 bgra);
BOOL YunluoSurfaceTriangle(YUNLUO_SURFACE *s, const int xy[6], UINT32 bgra);
BOOL YunluoSurfaceRead(YUNLUO_SURFACE *s, void *data, SIZE_T bytes);
void YunluoSurfaceDestroy(YUNLUO_SURFACE *s);
