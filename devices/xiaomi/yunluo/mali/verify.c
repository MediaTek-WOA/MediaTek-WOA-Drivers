// SPDX-License-Identifier: MIT
// Exercise the real G57 Job Manager without touching the display. One
// allocation contains both descriptors and their dedicated output slots.
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include "mali_wddm_kmt.h"

static int verify(MALI_WDDM_KMT_DEVICE *device)
{
    MALI_UMD_BO bo = {0};
    int result = 1;
    const UINT32 id = MaliWddmKmtFeature(device, 0);
    const UINT32 shaders = MaliWddmKmtFeature(device, 0x100);
    printf("Mali GPU_ID %08x, shader mask %08x\n", id, shaders);
    if (id != 0x90930010u || shaders != 5u) return 2;
    if (!MaliWddmKmtAlloc(device, 4096, FALSE, &bo)) return 3;
    if (!bo.CpuVa || !bo.GpuVa || bo.Size < 4096 || (bo.GpuVa & 4095)) goto done;
    if (!MaliWddmKmtMarkCpuMapped(device, bo.Handle)) goto done;
    volatile UINT32 *words = bo.CpuVa;
    for (unsigned i = 0; i < 1024; ++i) words[i] = 0;
    // Two 64-byte WRITE_VALUE jobs. Store zero at GPU VA +256 and +272.
    // Neither the target nor next pointer is supplied by the command line.
    for (unsigned n = 0; n < 2; n++) {
        volatile UINT32 *job = &words[16*n];
        const UINT64 next = n ? 0 : bo.GpuVa + 64;
        const UINT64 target = bo.GpuVa + 256 + n * 16;
        job[4] = ((n+1) << 16) | (2 << 1) | 1;
        job[6] = (UINT32)next; job[7] = (UINT32)(next >> 32);
        job[8] = (UINT32)target; job[9] = (UINT32)(target >> 32);
        job[10] = 3;  // MALI_WRITE_VALUE_ZERO
        words[64+n*4] = 0xdec0adde;
        words[66+n*4] = 0x13572468;
    }
    MemoryBarrier();
    if (!MaliWddmKmtMarkCpuDirty(device, bo.Handle, 0, 4096) ||
        !MaliWddmKmtSubmitForAllocations(device, 1, bo.GpuVa, &bo.Handle, 1) ||
        MaliWddmKmtDrain(device, 5000) != MALI_WDDM_WAIT_OK ||
        !MaliWddmKmtSyncCpuRead(device, bo.Handle)) goto done;
    MemoryBarrier();
    printf("JM status %08x/%08x; outputs %08x/%08x\n",words[0],words[16],words[64],words[68]);
    result = !(words[0] == 1 && words[16] == 1 && words[64] == 0 && words[68] == 0 &&
               words[66] == 0x13572468 && words[70] == 0x13572468);
done:
    MaliWddmKmtFree(device, bo.Handle);
    return result;
}

int main(void)
{
    MALI_WDDM_KMT_DEVICE *device = MaliWddmKmtOpen();
    if (!device) {
        fputs("No active yunluo render adapter. Check ARMG0057 and YUNB0001 in Device Manager.\n", stderr);
        return 4;
    }
    int result = verify(device);
    MaliWddmKmtClose(device);
    puts(result ? "FAIL: Mali Job Manager" : "PASS: Mali Job Manager WRITE_VALUE, GPU VA and fences");
    return result;
}
