// SPDX-License-Identifier: MIT
// Local ABI for the ARM64 KMT runtime. No CPU addresses cross into the kernel.
#pragma once
#include <windows.h>
typedef struct _MALI_UMD_BO {
    UINT32 Handle;
    UINT32 Flags;
    UINT64 Size;
    UINT64 GpuVa;
    void *CpuVa;
} MALI_UMD_BO;
