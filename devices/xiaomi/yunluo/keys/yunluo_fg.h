// SPDX-License-Identifier: BSD-2-Clause-Patent
// Kernel-only snapshot ABI. Include after wdm.h. No arbitrary register access.
#pragma once
static const GUID GUID_YUNLUO_FG = {0x4cc8bc01,0x90fc,0x48c2,{0x9f,0xa3,0xa3,0xf5,0xbc,0x2f,0xc2,0xf1}};
#define IOCTL_YUNLUO_FG_SNAPSHOT CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
// No variable payload or register selector. Kernel clients only.
#define IOCTL_YUNLUO_GPU_ON  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x802, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_YUNLUO_GPU_OFF CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define YFG_INFO  1u
#define YFG_LATCH 2u
typedef struct {
    ULONG Valid;
    USHORT Baton, Info, CurrentRaw, CarLo, CarHi;
} YUNLUO_FG_SNAPSHOT;
