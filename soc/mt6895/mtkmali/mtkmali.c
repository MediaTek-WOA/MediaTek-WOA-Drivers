/*
 * MediaTek MT6895 (Mali-G610 MC6) Phase 2A CSF bring-up driver (mtkmali.sys)
 * Matches ACPI\ARMG0610.
 *
 * Hardware path:
 *   1. Map MFG register window 0x13000000 (+0x480000) and hook GPU/MMU/JOB IRQs.
 *   2. Verify GPU_ID/SHADER_PRESENT/L2_PRESENT/MMU_FEATURES and power L2.
 *   3. Build an ARM64 LPAE S1 4-level 4 KiB page table for AS0 and enable it.
 *   4. Load \SystemRoot\System32\drivers\mali_csffw.bin into AS0.
 *   5. Start the CSF MCU (MCU_CONTROL = AUTO) and wait for JOB_INT_GLOBAL_IF.
 *   6. Configure the global interface, toggle GLB_REQ.PING, ring GLB doorbell,
 *      and wait for GLB_ACK.PING == GLB_REQ.PING.
 *
 * ACPI _CCA is 0 on this GPU.  All GPU-visible memory is allocated with
 * MmAllocateContiguousMemorySpecifyCache(): prefer MmWriteCombined (Normal
 * Non-Cacheable on Windows ARM64), fall back to MmNonCached, then MmCached
 * with explicit dc civac/dsb sy maintenance.  AS0 firmware sections with
 * cache_mode 0x08 use AS_MEMATTR index 1 (0x8f, WB) and SH_IS, matching
 * panthor; non-cached/shared sections use index 0 (0x4c, NC) and SH_OS.
 *
 * MT6895 GPU power belongs to the GPUEB coprocessor.  Before touching GPU
 * state or starting the MCU, this driver performs the same polling mailbox
 * handshake as mainline panthor: CMD_INIT_SHARED_MEM followed by
 * CMD_POWER_CONTROL(POWER_ON) on GPUEB's GPUFREQ channel.
 *
 * Phase 2A is deliberately defensive: every wait is bounded, every step and
 * failure snapshot is logged to X:\MT6895-Drivers\klog.txt via mtk_klog and
 * to C:\mtkmali.log, and failures simply return without bugchecking.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include "win_wdm.h"

typedef uint8_t   UINT8;
typedef uint16_t  UINT16;
typedef uint32_t  UINT32;
typedef uint64_t  UINT64;
typedef uintptr_t UINT_PTR;

/* ---- WDM interfaces declared locally, matching the WDK 26100 ABI ---- */

DECLSPEC_IMPORT PVOID MmAllocateContiguousMemorySpecifyCache(
    SIZE_T NumberOfBytes,
    PHYSICAL_ADDRESS LowestAcceptableAddress,
    PHYSICAL_ADDRESS HighestAcceptableAddress,
    PHYSICAL_ADDRESS BoundaryAddressMultiple,
    MEMORY_CACHING_TYPE CacheType);
DECLSPEC_IMPORT VOID MmFreeContiguousMemory(PVOID BaseAddress);
DECLSPEC_IMPORT PHYSICAL_ADDRESS MmGetPhysicalAddress(PVOID BaseAddress);
DECLSPEC_IMPORT NTSTATUS ZwReadFile(
    PVOID FileHandle, PVOID Event, PVOID ApcRoutine, PVOID ApcContext,
    PIO_STATUS_BLOCK IoStatusBlock, PVOID Buffer, ULONG Length,
    PLARGE_INTEGER ByteOffset, PULONG Key);

typedef struct _KINTERRUPT KINTERRUPT, *PKINTERRUPT;
typedef BOOLEAN (*PKSERVICE_ROUTINE)(PKINTERRUPT Interrupt, PVOID ServiceContext);

#define CONNECT_FULLY_SPECIFIED       0x1
#define CONNECT_FULLY_SPECIFIED_GROUP 0x4

typedef struct _IO_CONNECT_INTERRUPT_PARAMETERS {
    ULONG Version;
    struct {
        PDEVICE_OBJECT PhysicalDeviceObject;
        PKINTERRUPT   *InterruptObject;
        PKSERVICE_ROUTINE ServiceRoutine;
        PVOID         ServiceContext;
        PKSPIN_LOCK   SpinLock;
        KIRQL         SynchronizeIrql;
        BOOLEAN       FloatingSave;
        BOOLEAN       ShareVector;
        ULONG         Vector;
        KIRQL         Irql;
        KINTERRUPT_MODE InterruptMode;
        KAFFINITY     ProcessorEnableMask;
        USHORT        Group;
    } FullySpecified;
} IO_CONNECT_INTERRUPT_PARAMETERS, *PIO_CONNECT_INTERRUPT_PARAMETERS;

typedef struct _IO_DISCONNECT_INTERRUPT_PARAMETERS {
    ULONG Version;
    union {
        PVOID       Generic;
        PKINTERRUPT InterruptObject;
        PVOID       InterruptMessageTable;
    } ConnectionContext;
} IO_DISCONNECT_INTERRUPT_PARAMETERS, *PIO_DISCONNECT_INTERRUPT_PARAMETERS;

DECLSPEC_IMPORT NTSTATUS IoConnectInterruptEx(PIO_CONNECT_INTERRUPT_PARAMETERS Parameters);
DECLSPEC_IMPORT VOID IoDisconnectInterruptEx(PIO_DISCONNECT_INTERRUPT_PARAMETERS Parameters);

_Static_assert(sizeof(IO_CONNECT_INTERRUPT_PARAMETERS) == 80, "IO_CONNECT_INTERRUPT_PARAMETERS size mismatch");
_Static_assert(offsetof(IO_CONNECT_INTERRUPT_PARAMETERS, FullySpecified.PhysicalDeviceObject) == 8, "PhysicalDeviceObject offset mismatch");
_Static_assert(offsetof(IO_CONNECT_INTERRUPT_PARAMETERS, FullySpecified.InterruptObject) == 16, "InterruptObject offset mismatch");
_Static_assert(offsetof(IO_CONNECT_INTERRUPT_PARAMETERS, FullySpecified.ServiceRoutine) == 24, "ServiceRoutine offset mismatch");
_Static_assert(offsetof(IO_CONNECT_INTERRUPT_PARAMETERS, FullySpecified.ServiceContext) == 32, "ServiceContext offset mismatch");
_Static_assert(offsetof(IO_CONNECT_INTERRUPT_PARAMETERS, FullySpecified.SpinLock) == 40, "SpinLock offset mismatch");
_Static_assert(offsetof(IO_CONNECT_INTERRUPT_PARAMETERS, FullySpecified.SynchronizeIrql) == 48, "SynchronizeIrql offset mismatch");
_Static_assert(offsetof(IO_CONNECT_INTERRUPT_PARAMETERS, FullySpecified.FloatingSave) == 49, "FloatingSave offset mismatch");
_Static_assert(offsetof(IO_CONNECT_INTERRUPT_PARAMETERS, FullySpecified.ShareVector) == 50, "ShareVector offset mismatch");
_Static_assert(offsetof(IO_CONNECT_INTERRUPT_PARAMETERS, FullySpecified.Vector) == 52, "Vector offset mismatch");
_Static_assert(offsetof(IO_CONNECT_INTERRUPT_PARAMETERS, FullySpecified.Irql) == 56, "Irql offset mismatch");
_Static_assert(offsetof(IO_CONNECT_INTERRUPT_PARAMETERS, FullySpecified.InterruptMode) == 60, "InterruptMode offset mismatch");
_Static_assert(offsetof(IO_CONNECT_INTERRUPT_PARAMETERS, FullySpecified.ProcessorEnableMask) == 64, "ProcessorEnableMask offset mismatch");
_Static_assert(offsetof(IO_CONNECT_INTERRUPT_PARAMETERS, FullySpecified.Group) == 72, "Group offset mismatch");
_Static_assert(sizeof(IO_DISCONNECT_INTERRUPT_PARAMETERS) == 16, "IO_DISCONNECT_INTERRUPT_PARAMETERS size mismatch");

#define MALI_STATUS_END_OF_FILE ((NTSTATUS)0xC0000011L)
#define CM_RESOURCE_INTERRUPT_LATCHED 0x0001

/* ---- MT6895 GPU register map ---- */

#define MALI_GPU_BASE                 0x13000000U
#define MALI_GPU_SIZE                 0x00480000U
#define MALI_GPU_EXPECTED_ID          0xA8670004U

#define REG_GPU_ID                    0x000U
#define REG_L2_FEATURES               0x004U
#define REG_CORE_FEATURES             0x008U
#define REG_TILER_FEATURES            0x00CU
#define REG_MEM_FEATURES              0x010U
#define REG_MMU_FEATURES              0x014U
#define REG_AS_PRESENT                0x018U
#define REG_CSF_ID                    0x01CU
#define REG_GPU_INT_RAWSTAT           0x020U
#define REG_GPU_INT_CLEAR             0x024U
#define REG_GPU_INT_MASK              0x028U
#define REG_GPU_INT_STAT              0x02CU
#define REG_GPU_CMD                   0x030U
#define REG_GPU_STATUS                0x034U
#define REG_GPU_FAULT_STATUS          0x03CU
#define REG_GPU_FAULT_ADDR            0x040U
#define REG_GPU_COHERENCY_FEATURES    0x300U
#define REG_GPU_COHERENCY_PROTOCOL    0x304U
#define REG_MCU_CONTROL               0x700U
#define REG_MCU_STATUS                0x704U

#define REG_SHADER_PRESENT            0x100U
#define REG_TILER_PRESENT             0x110U
#define REG_L2_PRESENT                0x120U
#define REG_SHADER_READY              0x140U
#define REG_TILER_READY               0x150U
#define REG_L2_READY                  0x160U
#define REG_L2_PWRON                  0x1A0U /* L2_PWRON_LO */
#define REG_L2_PWRTRANS               0x220U
#define REG_L2_PWRACTIVE              0x260U

#define REG_JOB_INT_RAWSTAT           0x1000U
#define REG_JOB_INT_CLEAR             0x1004U
#define REG_JOB_INT_MASK              0x1008U
#define REG_JOB_INT_STAT              0x100CU
#define JOB_INT_GLOBAL_IF             0x80000000U

#define REG_MMU_INT_RAWSTAT           0x2000U
#define REG_MMU_INT_CLEAR             0x2004U
#define REG_MMU_INT_MASK              0x2008U
#define REG_MMU_INT_STAT              0x200CU

#define REG_AS0_TRANSTAB              0x2400U
#define REG_AS0_MEMATTR               0x2408U
#define REG_AS0_COMMAND               0x2418U
#define REG_AS0_FAULTSTATUS           0x241CU
#define REG_AS0_FAULTADDRESS          0x2420U
#define REG_AS0_STATUS                0x2428U
#define REG_AS0_TRANSCFG              0x2430U

#define AS_COMMAND_UPDATE             1U
#define AS_STATUS_ACTIVE              0x1U

#define MCU_CONTROL_DISABLE           0U
#define MCU_CONTROL_ENABLE            1U
#define MCU_CONTROL_AUTO              2U /* panthor/kbase AUTO; 1 is ENABLE, not AUTO */
#define MCU_STATUS_DISABLED           0U
#define MCU_STATUS_ENABLED            1U
#define MCU_STATUS_HALT               2U
#define MCU_STATUS_FATAL              3U

#define GPU_COHERENCY_NONE            31U
#define CSF_DOORBELL_GLB              0x80000U /* CSF_DOORBELL(CSF_GLB_DOORBELL_ID=0) */

/* ---- GPUEB mailbox / GPUFREQ IPI (yuechu DT) ---- */

#define MALI_GPUEB_SRAM_PAGE_PHYS     0x13C5F000ULL
#define MALI_GPUEB_SRAM_PAGE_SIZE     0x1000U
#define MALI_GPUEB_SRAM_BASE_OFF      0x00000D80U /* 0x13c5fd80 mbox0_base */
#define MALI_GPUEB_TX_OFF             (MALI_GPUEB_SRAM_BASE_OFF + 0x010U) /* slot 4 */
#define MALI_GPUEB_RX_OFF             (MALI_GPUEB_SRAM_BASE_OFF + 0x0BCU) /* slot 47 */

#define MALI_GPUEB_CTL_PAGE_PHYS      0x13C62000ULL
#define MALI_GPUEB_CTL_PAGE_SIZE      0x1000U
#define MALI_GPUEB_CTL_TX_STS         0x00U
#define MALI_GPUEB_CTL_IRQ_SET        0x04U
#define MALI_GPUEB_CTL_IRQ_CLR        0x74U
#define MALI_GPUEB_CTL_RX_STS         0x78U

#define MALI_GPUEB_CHAN_GPUFREQ       1U
#define MALI_GPUEB_CHAN_BIT           (1U << MALI_GPUEB_CHAN_GPUFREQ)
#define MALI_GPUEB_MSG_WORDS          8U

/* yuechu gpueb_mem_addr = 0x7c200000, size 0x200000; MEM_ID_GPUFREQ = 0x1000 */
#define MALI_GPUEB_SHARED_PHYS        0x7C200000ULL
#define MALI_GPUEB_STATUS_MAP_SIZE    0x400U
#define MALI_GPUEB_STATUS_SIZE        0x400U
#define MALI_GPUEB_DEBUG_SIZE         0xC00U
#define MALI_GPUEB_STAT_POWER_CONTROL 0x60U
#define MALI_GPUEB_STAT_DVFS_STATE    0x64U
#define MALI_GPUEB_STAT_SHADER_PRESENT 0x68U
#define MALI_GPUEB_STAT_POWER_COUNT   0x6CU
#define MALI_GPUEB_STAT_SB_VERSION    0x78U
#define MALI_GPUEB_STAT_PTP_VERSION   0x7CU

#define MALI_GPUEB_CMD_INIT_SHARED_MEM 0U
#define MALI_GPUEB_CMD_POWER_CONTROL  6U
#define MALI_GPUEB_POWER_ON           1U
#define MALI_GPUEB_POLL_ITERS         100000U /* 10 us each => ~1 s timeout */

/* ---- CSR firmware container and AS0 page-table constants ---- */

#define MALI_FW_MAGIC                 0xC3F13A6EU
#define MALI_FW_MAX_BYTES             (4U * 1024U * 1024U)
#define MALI_FW_PATH                  L"\\SystemRoot\\System32\\drivers\\mali_csffw.bin"
#define MALI_FW_FALLBACK_C            L"\\??\\C:\\Windows\\System32\\drivers\\mali_csffw.bin"
#define MALI_FW_FALLBACK_X            L"\\??\\X:\\Windows\\System32\\drivers\\mali_csffw.bin"

#define MALI_SEC_RD                   0x00000001U
#define MALI_SEC_WR                   0x00000002U
#define MALI_SEC_EX                   0x00000004U
#define MALI_SEC_CACHE_MASK           0x00000018U
#define MALI_SEC_CACHE_CACHED         0x00000008U
#define MALI_SEC_PROT                 0x00000020U
#define MALI_SEC_SHARED               0x40000000U
#define MALI_SEC_ZERO                 0x80000000U

#define MALI_SHARED_VA                0x04000000U
#define MALI_PAGE_SIZE                0x1000U
#define MALI_PAGE_MASK                0x0000FFFFFFFFF000ULL

#define MALI_PTE_TABLE                3ULL
#define MALI_PTE_PAGE                 3ULL
#define MALI_PTE_AF                   (1ULL << 10)
#define MALI_PTE_NG                   (1ULL << 11)
#define MALI_PTE_AP_UNPRIV            (1ULL << 6)
#define MALI_PTE_AP_RDONLY            (1ULL << 7)
#define MALI_PTE_SH_OS                (2ULL << 8)
#define MALI_PTE_SH_IS                (3ULL << 8)
#define MALI_PTE_XN                   (1ULL << 54)

/*
 * AS_MEMATTR table produced by panthor's mair_to_memattr() on the
 * non-coherent path, with MAIR: index 0 NC (0x44), index 1 WB (0xff),
 * index 2 Device (0x04), index 3 INC_OWBRWA (0xf4).
 * Index 0 = 0x4c is non-cacheable, index 1 = 0x8f is write-back.
 */
#define MALI_MEMATTR_NONCOHERENT      0x4C4C4C4C8C4C8F4CULL
#define MALI_AS_MEMATTR_NC_INDEX      0U
#define MALI_AS_MEMATTR_WB_INDEX      1U

/* ---- shared-interface layout (panthor_fw.h) ---- */

typedef struct _MALI_GLB_CONTROL {
    volatile UINT32 Version;
    volatile UINT32 Features;
    volatile UINT32 InputVa;
    volatile UINT32 OutputVa;
    volatile UINT32 GroupNum;
    volatile UINT32 GroupStride;
    volatile UINT32 PerfcntSize;
    volatile UINT32 InstrFeatures;
} MALI_GLB_CONTROL;

typedef struct _MALI_GLB_INPUT {
    volatile UINT32 Req;
    volatile UINT32 AckIrqMask;
    volatile UINT32 DoorbellReq;
    volatile UINT32 Reserved1;
    volatile UINT32 ProgressTimer;
    volatile UINT32 PoweroffTimer;
    volatile UINT64 CoreEnMask;
} MALI_GLB_INPUT;

typedef struct _MALI_GLB_OUTPUT {
    volatile UINT32 Ack;
    volatile UINT32 Reserved1;
    volatile UINT32 DoorbellAck;
    volatile UINT32 Reserved2;
    volatile UINT32 HaltStatus;
    volatile UINT32 PerfcntStatus;
    volatile UINT32 PerfcntInsert;
} MALI_GLB_OUTPUT;

typedef struct _MALI_CSG_CONTROL {
    volatile UINT32 Features;
    volatile UINT32 InputVa;
    volatile UINT32 OutputVa;
    volatile UINT32 SuspendSize;
    volatile UINT32 ProtmSuspendSize;
    volatile UINT32 StreamNum;
    volatile UINT32 StreamStride;
} MALI_CSG_CONTROL;

#define MALI_GLB_CFG_PROGRESS_TIMER    (1U << 1)
#define MALI_GLB_CFG_ALLOC_EN          (1U << 2)
#define MALI_GLB_CFG_POWEROFF_TIMER    (1U << 3)
#define MALI_GLB_PING                  (1U << 8)
#define MALI_GLB_IDLE_EN               (1U << 10)
#define MALI_GLB_IDLE                  (1U << 26)

#define MALI_GLB_CFG_TOGGLES (MALI_GLB_CFG_PROGRESS_TIMER | \
                              MALI_GLB_CFG_ALLOC_EN | \
                              MALI_GLB_CFG_POWEROFF_TIMER)
#define MALI_GLB_PING_ONLY MALI_GLB_PING

/* ---- allocation / state ---- */

#define MALI_MAX_ALLOCS   64U
#define MALI_MAX_PT       96U
#define MALI_MAX_SECTIONS 16U

typedef struct _MALI_MEM {
    PVOID              Va;
    UINT64             Pa;
    SIZE_T             Size;
    MEMORY_CACHING_TYPE Cache;
} MALI_MEM;

typedef struct _MALI_SECTION {
    UINT32   Flags;
    UINT32   VaStart;
    UINT32   VaEnd;
    MALI_MEM Mem;
} MALI_SECTION;

typedef struct _MTKMALI_DEV_EXT {
    PDEVICE_OBJECT  Pdo;
    PDEVICE_OBJECT  LowerDev;

    volatile void  *GpuBase;
    SIZE_T          GpuLen;

    PVOID           GpuebSram;
    PVOID           GpuebCtl;
    PVOID           GpuebStatus;
    BOOLEAN         GpuebPowerOn;

    PKINTERRUPT     IrqObj[3];
    KSPIN_LOCK      IrqLock[3];
    ULONG           IrqVector[3];
    ULONG           IrqLevel[3];
    BOOLEAN         IrqConnected[3];

    volatile LONG   GpuIrqCount;
    volatile LONG   MmuIrqCount;
    volatile LONG   JobIrqCount;
    volatile ULONG  GpuIrqLast;
    volatile ULONG  MmuIrqLast;
    volatile ULONG  JobIrqLast;
    volatile LONG   JobGlobalIfSeen;

    UINT32          GpuId;
    UINT32          ShaderPresent;
    UINT32          TilerPresent;
    UINT32          L2Present;
    UINT32          MmuFeatures;
    UINT32          VaBits;
    UINT32          PaBits;

    MALI_MEM        Allocs[MALI_MAX_ALLOCS];
    UINT32          AllocCount;

    UINT64         *PtVa[MALI_MAX_PT];
    UINT64          PtPa[MALI_MAX_PT];
    UINT32          PtCount;
    UINT64         *PtRootVa;
    UINT64          PtRootPa;

    MALI_SECTION    Sections[MALI_MAX_SECTIONS];
    UINT32          SectionCount;
    MALI_SECTION   *Shared;

    UINT32          GlbVersion;
    UINT32          GlbGroups;
    BOOLEAN         McuStarted;
    BOOLEAN         ProbeDone;
    BOOLEAN         ProbeOk;
} MTKMALI_DEV_EXT;

/* ---- tiny helpers (no libc in kernel driver) ---- */

static void mali_zero(void *dst, SIZE_T n)
{
    UINT8 *p = (UINT8 *)dst;
    while (n >= 8) {
        *(volatile UINT64 *)p = 0;
        p += 8;
        n -= 8;
    }
    while (n--) {
        *p++ = 0;
    }
}

static void mali_copy(void *dst, const void *src, SIZE_T n)
{
    UINT8 *d = (UINT8 *)dst;
    const UINT8 *s = (const UINT8 *)src;
    if ((((UINT_PTR)d | (UINT_PTR)s) & 3U) == 0) {
        while (n >= 4) {
            *(volatile UINT32 *)d = *(const volatile UINT32 *)s;
            d += 4;
            s += 4;
            n -= 4;
        }
    }
    while (n--) {
        *d++ = *s++;
    }
}

static char *mali_str(char *p, const char *s)
{
    while (*s) {
        *p++ = *s++;
    }
    *p = 0;
    return p;
}

static char *mali_hex32(char *p, UINT32 v)
{
    static const char hx[] = "0123456789ABCDEF";
    int i;
    *p++ = '0';
    *p++ = 'x';
    for (i = 7; i >= 0; i--) {
        *p++ = hx[(v >> (i * 4)) & 0xFU];
    }
    *p = 0;
    return p;
}

static char *mali_hex64(char *p, UINT64 v)
{
    static const char hx[] = "0123456789ABCDEF";
    int i;
    *p++ = '0';
    *p++ = 'x';
    for (i = 15; i >= 0; i--) {
        *p++ = hx[(v >> (i * 4)) & 0xFU];
    }
    *p = 0;
    return p;
}

static char *mali_dec(char *p, UINT32 v)
{
    char tmp[10];
    int n = 0;
    if (v == 0) {
        *p++ = '0';
        *p = 0;
        return p;
    }
    while (v != 0) {
        tmp[n++] = (char)('0' + (v % 10U));
        v /= 10U;
    }
    while (n > 0) {
        *p++ = tmp[--n];
    }
    *p = 0;
    return p;
}

static void mali_append_file(const WCHAR *path, const char *msg, ULONG len)
{
    UNICODE_STRING us;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    PVOID handle = NULL;
    LARGE_INTEGER off;
    NTSTATUS st;

    if (len == 0) {
        return;
    }
    mali_zero(&oa, sizeof(oa));
    RtlInitUnicodeString(&us, path);
    oa.Length = sizeof(oa);
    oa.RootDirectory = NULL;
    oa.ObjectName = &us;
    oa.Attributes = 0x00000240U; /* OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE */
    oa.SecurityDescriptor = NULL;
    oa.SecurityQualityOfService = NULL;
    iosb.Status = 0;
    iosb.Information = 0;

    /* FILE_APPEND_DATA | SYNCHRONIZE, FILE_OPEN_IF, FILE_SYNCHRONOUS_IO_NONALERT */
    st = ZwCreateFile(&handle, 0x00100004U, &oa, &iosb, NULL, 0x80U, 0x3U, 3U, 0x20U, NULL, 0);
    if (!NT_SUCCESS(st) || handle == NULL) {
        return;
    }
    off.QuadPart = -1; /* append */
    ZwWriteFile(handle, NULL, NULL, NULL, &iosb, (PVOID)msg, len, &off, NULL);
    ZwClose(handle);
}

static void mali_log_line(const char *line)
{
    ULONG len = 0;
    while (line[len] != '\0' && len < 511U) {
        len++;
    }
    mtk_klog(line);
    mali_append_file(L"\\??\\C:\\mtkmali.log", line, len);
}

/* ---- MMIO helpers ---- */

static inline UINT32 mali_rd32(MTKMALI_DEV_EXT *ext, UINT32 off)
{
    return mmio_read32(ext->GpuBase, off);
}

static inline void mali_wr32(MTKMALI_DEV_EXT *ext, UINT32 off, UINT32 val)
{
    mmio_write32(ext->GpuBase, off, val);
}

static UINT64 mali_rd64(MTKMALI_DEV_EXT *ext, UINT32 off)
{
    UINT64 lo = (UINT64)mali_rd32(ext, off);
    UINT64 hi = (UINT64)mali_rd32(ext, off + 4U);
    return lo | (hi << 32);
}

static void mali_wr64(MTKMALI_DEV_EXT *ext, UINT32 off, UINT64 val)
{
    mali_wr32(ext, off, (UINT32)val);
    mali_wr32(ext, off + 4U, (UINT32)(val >> 32));
}

static void mali_log_snapshots(MTKMALI_DEV_EXT *ext, const char *where)
{
    char b[384];
    char *p;

    if (ext->GpuBase == NULL) {
        return;
    }

    p = b;
    p = mali_str(p, "mtkmali: SNAP ");
    p = mali_str(p, where);
    p = mali_str(p, " GPU_INT_RAWSTAT=");
    p = mali_hex32(p, mali_rd32(ext, REG_GPU_INT_RAWSTAT));
    p = mali_str(p, " MMU_INT_RAWSTAT=");
    p = mali_hex32(p, mali_rd32(ext, REG_MMU_INT_RAWSTAT));
    p = mali_str(p, " JOB_INT_RAWSTAT=");
    p = mali_hex32(p, mali_rd32(ext, REG_JOB_INT_RAWSTAT));
    p = mali_str(p, " JOB_INT_STAT=");
    p = mali_hex32(p, mali_rd32(ext, REG_JOB_INT_STAT));
    p = mali_str(p, "\r\n");
    mali_log_line(b);

    p = b;
    p = mali_str(p, "mtkmali: SNAP ");
    p = mali_str(p, where);
    p = mali_str(p, " MCU_STATUS=");
    p = mali_hex32(p, mali_rd32(ext, REG_MCU_STATUS));
    p = mali_str(p, " AS0_STATUS=");
    p = mali_hex32(p, mali_rd32(ext, REG_AS0_STATUS));
    p = mali_str(p, " AS0_FAULTSTATUS=");
    p = mali_hex32(p, mali_rd32(ext, REG_AS0_FAULTSTATUS));
    p = mali_str(p, " AS0_FAULTADDR=");
    p = mali_hex64(p, mali_rd64(ext, REG_AS0_FAULTADDRESS));
    p = mali_str(p, "\r\n");
    mali_log_line(b);

    p = b;
    p = mali_str(p, "mtkmali: SNAP ");
    p = mali_str(p, where);
    p = mali_str(p, " GPU_FAULT_STATUS=");
    p = mali_hex32(p, mali_rd32(ext, REG_GPU_FAULT_STATUS));
    p = mali_str(p, " GPU_FAULT_ADDR=");
    p = mali_hex64(p, mali_rd64(ext, REG_GPU_FAULT_ADDR));
    p = mali_str(p, " GPU_STATUS=");
    p = mali_hex32(p, mali_rd32(ext, REG_GPU_STATUS));
    p = mali_str(p, " IRQ_CNT job=");
    p = mali_dec(p, (UINT32)__atomic_load_n(&ext->JobIrqCount, __ATOMIC_RELAXED));
    p = mali_str(p, " gpu=");
    p = mali_dec(p, (UINT32)__atomic_load_n(&ext->GpuIrqCount, __ATOMIC_RELAXED));
    p = mali_str(p, " mmu=");
    p = mali_dec(p, (UINT32)__atomic_load_n(&ext->MmuIrqCount, __ATOMIC_RELAXED));
    p = mali_str(p, "\r\n");
    mali_log_line(b);
}

/* ---- cache maintenance / shared-memory access helpers ---- */

static const char *mali_cache_name(MEMORY_CACHING_TYPE cache)
{
    switch (cache) {
    case MmWriteCombined:
        return "MmWriteCombined";
    case MmNonCached:
        return "MmNonCached";
    case MmCached:
        return "MmCached";
    default:
        return "Unknown";
    }
}

static void mali_dcache_civac_range(PVOID va, SIZE_T size)
{
    UINT_PTR start;
    UINT_PTR end;
    UINT_PTR p;

    if (va == NULL || size == 0) {
        return;
    }
    /* Cortex-A55/A76 D-cache line size is 64 bytes. */
    start = (UINT_PTR)va & ~(UINT_PTR)63U;
    end = (UINT_PTR)va + size;
    for (p = start; p < end; p += 64U) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static void mali_flush_cached_allocs(MTKMALI_DEV_EXT *ext)
{
    UINT32 i;
    for (i = 0; i < ext->AllocCount; i++) {
        if (ext->Allocs[i].Va != NULL && ext->Allocs[i].Cache == MmCached) {
            mali_dcache_civac_range(ext->Allocs[i].Va, ext->Allocs[i].Size);
        }
    }
}

static UINT32 mali_sh_rd32(MTKMALI_DEV_EXT *ext, volatile UINT32 *ptr)
{
    if (ext->Shared != NULL && ext->Shared->Mem.Cache == MmCached) {
        mali_dcache_civac_range((PVOID)((UINT_PTR)ptr & ~(UINT_PTR)63U), 64U);
    } else {
        dmb_sy();
    }
    return *ptr;
}

static void mali_sh_wr32(MTKMALI_DEV_EXT *ext, volatile UINT32 *ptr, UINT32 val)
{
    *ptr = val;
    if (ext->Shared != NULL && ext->Shared->Mem.Cache == MmCached) {
        mali_dcache_civac_range((PVOID)((UINT_PTR)ptr & ~(UINT_PTR)63U), 64U);
    } else {
        dsb_sy();
    }
}

static void mali_sh_wr64(MTKMALI_DEV_EXT *ext, volatile UINT64 *ptr, UINT64 val)
{
    *ptr = val;
    if (ext->Shared != NULL && ext->Shared->Mem.Cache == MmCached) {
        mali_dcache_civac_range((PVOID)((UINT_PTR)ptr & ~(UINT_PTR)63U), 64U);
    } else {
        dsb_sy();
    }
}

/* ---- GPUEB mailbox / power handshake ---- */

static void mali_gpueb_unmap(MTKMALI_DEV_EXT *ext)
{
    if (ext->GpuebSram != NULL) {
        MmUnmapIoSpace(ext->GpuebSram, MALI_GPUEB_SRAM_PAGE_SIZE);
        ext->GpuebSram = NULL;
    }
    if (ext->GpuebStatus != NULL) {
        MmUnmapIoSpace(ext->GpuebStatus, MALI_GPUEB_STATUS_MAP_SIZE);
        ext->GpuebStatus = NULL;
    }
    if (ext->GpuebCtl != NULL) {
        MmUnmapIoSpace(ext->GpuebCtl, MALI_GPUEB_CTL_PAGE_SIZE);
        ext->GpuebCtl = NULL;
    }
}

static BOOLEAN mali_gpueb_map(MTKMALI_DEV_EXT *ext)
{
    PHYSICAL_ADDRESS pa;
    char b[384];
    char *p;

    if (ext->GpuebSram != NULL && ext->GpuebCtl != NULL) {
        return TRUE;
    }
    if (ext->GpuebSram == NULL) {
        pa.QuadPart = MALI_GPUEB_SRAM_PAGE_PHYS;
        ext->GpuebSram = MmMapIoSpace(pa, MALI_GPUEB_SRAM_PAGE_SIZE, MmNonCached);
    }
    if (ext->GpuebCtl == NULL) {
        pa.QuadPart = MALI_GPUEB_CTL_PAGE_PHYS;
        ext->GpuebCtl = MmMapIoSpace(pa, MALI_GPUEB_CTL_PAGE_SIZE, MmNonCached);
    }
    if (ext->GpuebStatus == NULL) {
        pa.QuadPart = MALI_GPUEB_SHARED_PHYS;
        ext->GpuebStatus = MmMapIoSpace(pa, MALI_GPUEB_STATUS_MAP_SIZE, MmNonCached);
    }

    p = b;
    p = mali_str(p, "mtkmali: GPUEB map sram=");
    p = mali_hex64(p, (UINT64)(UINT_PTR)ext->GpuebSram);
    p = mali_str(p, " ctl=");
    p = mali_hex64(p, (UINT64)(UINT_PTR)ext->GpuebCtl);
    p = mali_str(p, " status=");
    p = mali_hex64(p, (UINT64)(UINT_PTR)ext->GpuebStatus);
    p = mali_str(p, "\r\n");
    mali_log_line(b);

    if (ext->GpuebSram == NULL || ext->GpuebCtl == NULL) {
        mali_log_line("mtkmali: GPUEB map FAIL mailbox window unavailable\r\n");
        mali_gpueb_unmap(ext);
        return FALSE;
    }
    return TRUE;
}

static void mali_gpueb_log_status(MTKMALI_DEV_EXT *ext, const char *when)
{
    char b[512];
    char *p;

    if (ext->GpuebStatus == NULL) {
        return;
    }
    p = b;
    p = mali_str(p, "mtkmali: GPUEB status ");
    p = mali_str(p, when);
    p = mali_str(p, " power_control=");
    p = mali_hex32(p, mmio_read32(ext->GpuebStatus, MALI_GPUEB_STAT_POWER_CONTROL));
    p = mali_str(p, " dvfs_state=");
    p = mali_hex32(p, mmio_read32(ext->GpuebStatus, MALI_GPUEB_STAT_DVFS_STATE));
    p = mali_str(p, " shader_present=");
    p = mali_hex32(p, mmio_read32(ext->GpuebStatus, MALI_GPUEB_STAT_SHADER_PRESENT));
    p = mali_str(p, " power_count=");
    p = mali_hex32(p, mmio_read32(ext->GpuebStatus, MALI_GPUEB_STAT_POWER_COUNT));
    p = mali_str(p, " sb_version=");
    p = mali_hex32(p, mmio_read32(ext->GpuebStatus, MALI_GPUEB_STAT_SB_VERSION));
    p = mali_str(p, " ptp_version=");
    p = mali_hex32(p, mmio_read32(ext->GpuebStatus, MALI_GPUEB_STAT_PTP_VERSION));
    p = mali_str(p, "\r\n");
    mali_log_line(b);
}

static BOOLEAN mali_gpueb_xfer(MTKMALI_DEV_EXT *ext,
                               const UINT32 msg[MALI_GPUEB_MSG_WORDS],
                               int *ack_out, const char *what)
{
    UINT32 i;
    UINT32 tx = 0;
    UINT32 rx;
    UINT32 reply[MALI_GPUEB_MSG_WORDS];
    char b[512];
    char *p;

    if (ext->GpuebSram == NULL || ext->GpuebCtl == NULL) {
        return FALSE;
    }

    rx = mmio_read32(ext->GpuebCtl, MALI_GPUEB_CTL_RX_STS);
    if ((rx & MALI_GPUEB_CHAN_BIT) != 0) {
        p = b;
        p = mali_str(p, "mtkmali: GPUEB stale RX before ");
        p = mali_str(p, what);
        p = mali_str(p, " rx=");
        p = mali_hex32(p, rx);
        p = mali_str(p, " -> clear\r\n");
        mali_log_line(b);
        mmio_write32(ext->GpuebCtl, MALI_GPUEB_CTL_IRQ_CLR, MALI_GPUEB_CHAN_BIT);
        dsb_sy();
    }

    for (i = 0; i < MALI_GPUEB_POLL_ITERS; i++) {
        tx = mmio_read32(ext->GpuebCtl, MALI_GPUEB_CTL_TX_STS);
        if ((tx & MALI_GPUEB_CHAN_BIT) == 0) {
            break;
        }
        KeStallExecutionProcessor(10);
    }
    if ((tx & MALI_GPUEB_CHAN_BIT) != 0) {
        p = b;
        p = mali_str(p, "mtkmali: GPUEB ");
        p = mali_str(p, what);
        p = mali_str(p, " FAIL TX busy tx=");
        p = mali_hex32(p, tx);
        p = mali_str(p, "\r\n");
        mali_log_line(b);
        return FALSE;
    }

    for (i = 0; i < MALI_GPUEB_MSG_WORDS; i++) {
        mmio_write32(ext->GpuebSram, MALI_GPUEB_TX_OFF + i * 4U, msg[i]);
    }
    dsb_sy();
    mmio_write32(ext->GpuebCtl, MALI_GPUEB_CTL_IRQ_SET, MALI_GPUEB_CHAN_BIT);
    dsb_sy();

    rx = 0;
    for (i = 0; i < MALI_GPUEB_POLL_ITERS; i++) {
        rx = mmio_read32(ext->GpuebCtl, MALI_GPUEB_CTL_RX_STS);
        if ((rx & MALI_GPUEB_CHAN_BIT) != 0) {
            break;
        }
        KeStallExecutionProcessor(10);
    }
    if ((rx & MALI_GPUEB_CHAN_BIT) == 0) {
        p = b;
        p = mali_str(p, "mtkmali: GPUEB ");
        p = mali_str(p, what);
        p = mali_str(p, " FAIL no reply tx=");
        p = mali_hex32(p, mmio_read32(ext->GpuebCtl, MALI_GPUEB_CTL_TX_STS));
        p = mali_str(p, " rx=");
        p = mali_hex32(p, rx);
        p = mali_str(p, "\r\n");
        mali_log_line(b);
        mmio_write32(ext->GpuebCtl, MALI_GPUEB_CTL_IRQ_CLR, MALI_GPUEB_CHAN_BIT);
        dsb_sy();
        return FALSE;
    }

    for (i = 0; i < MALI_GPUEB_MSG_WORDS; i++) {
        reply[i] = mmio_read32(ext->GpuebSram, MALI_GPUEB_RX_OFF + i * 4U);
    }
    mmio_write32(ext->GpuebCtl, MALI_GPUEB_CTL_IRQ_CLR, MALI_GPUEB_CHAN_BIT);
    dsb_sy();

    if (ack_out != NULL) {
        *ack_out = (int)reply[2];
    }
    p = b;
    p = mali_str(p, "mtkmali: GPUEB ");
    p = mali_str(p, what);
    p = mali_str(p, " reply w0=");
    p = mali_hex32(p, reply[0]);
    p = mali_str(p, " w1=");
    p = mali_hex32(p, reply[1]);
    p = mali_str(p, " w2=");
    p = mali_hex32(p, reply[2]);
    p = mali_str(p, " w3=");
    p = mali_hex32(p, reply[3]);
    p = mali_str(p, "\r\n");
    mali_log_line(b);
    return TRUE;
}

static BOOLEAN mali_gpueb_power_on(MTKMALI_DEV_EXT *ext)
{
    UINT32 msg[MALI_GPUEB_MSG_WORDS];
    UINT32 tx;
    UINT32 rx;
    UINT64 debug_pa;
    int ack = -1;
    char b[512];
    char *p;

    if (!mali_gpueb_map(ext)) {
        return FALSE;
    }

    tx = mmio_read32(ext->GpuebCtl, MALI_GPUEB_CTL_TX_STS);
    rx = mmio_read32(ext->GpuebCtl, MALI_GPUEB_CTL_RX_STS);
    p = b;
    p = mali_str(p, "mtkmali: GPUEB pre tx=");
    p = mali_hex32(p, tx);
    p = mali_str(p, " rx=");
    p = mali_hex32(p, rx);
    p = mali_str(p, " shared_pa=");
    p = mali_hex64(p, MALI_GPUEB_SHARED_PHYS);
    p = mali_str(p, "\r\n");
    mali_log_line(b);
    mali_gpueb_log_status(ext, "before");

    mali_zero(msg, sizeof(msg));
    debug_pa = MALI_GPUEB_SHARED_PHYS + MALI_GPUEB_STATUS_SIZE;
    msg[0] = MALI_GPUEB_CMD_INIT_SHARED_MEM;
    msg[2] = (UINT32)(MALI_GPUEB_SHARED_PHYS & 0xFFFFFFFFU);
    msg[3] = (UINT32)(MALI_GPUEB_SHARED_PHYS >> 32);
    msg[4] = (UINT32)(debug_pa & 0xFFFFFFFFU);
    msg[5] = (UINT32)(debug_pa >> 32);
    msg[6] = MALI_GPUEB_STATUS_SIZE;
    msg[7] = MALI_GPUEB_DEBUG_SIZE;

    if (!mali_gpueb_xfer(ext, msg, &ack, "INIT_SHARED_MEM")) {
        mali_log_line("mtkmali: GPUEB INIT_SHARED_MEM failed transport\r\n");
        return FALSE;
    }
    if (ack < 0) {
        p = b;
        p = mali_str(p, "mtkmali: GPUEB INIT_SHARED_MEM refused ack=");
        p = mali_hex32(p, (UINT32)ack);
        p = mali_str(p, "\r\n");
        mali_log_line(b);
        return FALSE;
    }
    p = b;
    p = mali_str(p, "mtkmali: GPUEB INIT_SHARED_MEM ok ack=");
    p = mali_hex32(p, (UINT32)ack);
    p = mali_str(p, "\r\n");
    mali_log_line(b);

    mali_zero(msg, sizeof(msg));
    msg[0] = MALI_GPUEB_CMD_POWER_CONTROL;
    msg[1] = 0U; /* target: TARGET_DEFAULT */
    msg[2] = MALI_GPUEB_POWER_ON;

    if (!mali_gpueb_xfer(ext, msg, &ack, "POWER_CONTROL(ON)")) {
        mali_log_line("mtkmali: GPUEB POWER_CONTROL(ON) failed transport\r\n");
        return FALSE;
    }
    if (ack < 0) {
        p = b;
        p = mali_str(p, "mtkmali: GPUEB POWER_CONTROL(ON) refused ack=");
        p = mali_hex32(p, (UINT32)ack);
        p = mali_str(p, "\r\n");
        mali_log_line(b);
        return FALSE;
    }
    ext->GpuebPowerOn = TRUE;
    p = b;
    p = mali_str(p, "mtkmali: GPUEB POWER_CONTROL(ON) ok ack=");
    p = mali_hex32(p, (UINT32)ack);
    p = mali_str(p, "\r\n");
    mali_log_line(b);
    mali_gpueb_log_status(ext, "after");
    return TRUE;
}

/* ---- memory allocation / AS0 page table ---- */

static BOOLEAN mali_alloc_mem(MTKMALI_DEV_EXT *ext, SIZE_T size, MALI_MEM *out)
{
    static const MEMORY_CACHING_TYPE cache_order[3] = {
        MmWriteCombined,
        MmNonCached,
        MmCached
    };
    SIZE_T alloc_size;
    PHYSICAL_ADDRESS low;
    PHYSICAL_ADDRESS high;
    PHYSICAL_ADDRESS boundary;
    UINT32 ci;
    char b[320];
    char *p;

    alloc_size = (size + MALI_PAGE_SIZE - 1U) & ~(SIZE_T)(MALI_PAGE_SIZE - 1U);
    if (alloc_size == 0) {
        alloc_size = MALI_PAGE_SIZE;
    }
    if (ext->AllocCount >= MALI_MAX_ALLOCS) {
        p = b;
        p = mali_str(p, "mtkmali: alloc FAIL size=");
        p = mali_dec(p, (UINT32)alloc_size);
        p = mali_str(p, " reason=out of allocation slots\r\n");
        mali_log_line(b);
        return FALSE;
    }

    low.QuadPart = 0;
    high.QuadPart = 0x000000FFFFFFFFFFULL; /* stay inside the GPU's 40-bit PA window */
    boundary.QuadPart = 0;

    for (ci = 0; ci < 3U; ci++) {
        MEMORY_CACHING_TYPE cache = cache_order[ci];
        PVOID va;
        PHYSICAL_ADDRESS pa;

        va = MmAllocateContiguousMemorySpecifyCache(
                 alloc_size, low, high, boundary, cache);
        if (va == NULL) {
            p = b;
            p = mali_str(p, "mtkmali: alloc try size=");
            p = mali_dec(p, (UINT32)alloc_size);
            p = mali_str(p, " cache=");
            p = mali_str(p, mali_cache_name(cache));
            p = mali_str(p, " -> va=NULL\r\n");
            mali_log_line(b);
            continue;
        }

        pa = MmGetPhysicalAddress(va);
        if (pa.QuadPart == 0 ||
            (pa.QuadPart & (MALI_PAGE_SIZE - 1U)) != 0 ||
            (ext->PaBits != 0 && ((UINT64)pa.QuadPart >> ext->PaBits) != 0)) {
            p = b;
            p = mali_str(p, "mtkmali: alloc reject size=");
            p = mali_dec(p, (UINT32)alloc_size);
            p = mali_str(p, " cache=");
            p = mali_str(p, mali_cache_name(cache));
            p = mali_str(p, " va=");
            p = mali_hex64(p, (UINT64)(UINT_PTR)va);
            p = mali_str(p, " pa=");
            p = mali_hex64(p, (UINT64)pa.QuadPart);
            p = mali_str(p, " reason=bad PA/PA_BITS\r\n");
            mali_log_line(b);
            MmFreeContiguousMemory(va);
            continue;
        }

        mali_zero(va, alloc_size);
        dsb_sy();

        out->Va = va;
        out->Pa = (UINT64)pa.QuadPart;
        out->Size = alloc_size;
        out->Cache = cache;
        ext->Allocs[ext->AllocCount++] = *out;

        p = b;
        p = mali_str(p, "mtkmali: alloc ok size=");
        p = mali_dec(p, (UINT32)alloc_size);
        p = mali_str(p, " cache=");
        p = mali_str(p, mali_cache_name(cache));
        p = mali_str(p, " va=");
        p = mali_hex64(p, (UINT64)(UINT_PTR)va);
        p = mali_str(p, " pa=");
        p = mali_hex64(p, (UINT64)pa.QuadPart);
        p = mali_str(p, "\r\n");
        mali_log_line(b);
        return TRUE;
    }

    p = b;
    p = mali_str(p, "mtkmali: alloc FAIL size=");
    p = mali_dec(p, (UINT32)alloc_size);
    p = mali_str(p, " reason=all cache types exhausted\r\n");
    mali_log_line(b);
    return FALSE;
}

static void mali_free_all(MTKMALI_DEV_EXT *ext)
{
    UINT32 i;
    for (i = 0; i < ext->AllocCount; i++) {
        if (ext->Allocs[i].Va != NULL) {
            MmFreeContiguousMemory(ext->Allocs[i].Va);
            ext->Allocs[i].Va = NULL;
        }
    }
    ext->AllocCount = 0;
    ext->PtCount = 0;
    ext->PtRootVa = NULL;
    ext->PtRootPa = 0;
    ext->SectionCount = 0;
    ext->Shared = NULL;
}

static UINT64 *mali_pt_new(MTKMALI_DEV_EXT *ext, UINT64 *out_pa)
{
    MALI_MEM mem;
    if (ext->PtCount >= MALI_MAX_PT) {
        return NULL;
    }
    if (!mali_alloc_mem(ext, MALI_PAGE_SIZE, &mem)) {
        return NULL;
    }
    ext->PtVa[ext->PtCount] = (UINT64 *)mem.Va;
    ext->PtPa[ext->PtCount] = mem.Pa;
    ext->PtCount++;
    *out_pa = mem.Pa;
    return (UINT64 *)mem.Va;
}

static UINT64 *mali_pt_lookup(MTKMALI_DEV_EXT *ext, UINT64 pa)
{
    UINT32 i;
    for (i = 0; i < ext->PtCount; i++) {
        if (ext->PtPa[i] == pa) {
            return ext->PtVa[i];
        }
    }
    return NULL;
}

static BOOLEAN mali_pt_map(MTKMALI_DEV_EXT *ext, UINT64 va, UINT64 pa, UINT64 leaf)
{
    UINT64 *table = ext->PtRootVa;
    UINT32 level;

    if (table == NULL || (va & (MALI_PAGE_SIZE - 1U)) != 0 ||
        (pa & (MALI_PAGE_SIZE - 1U)) != 0) {
        return FALSE;
    }
    if (ext->PaBits != 0 && (pa >> ext->PaBits) != 0) {
        return FALSE;
    }

    for (level = 0; level < 3U; level++) {
        UINT32 index = (UINT32)((va >> (39U - 9U * level)) & 0x1FFU);
        UINT64 entry = table[index];

        if ((entry & 3ULL) == 1ULL) {
            return FALSE; /* existing 2 MiB/1 GiB block */
        }
        if ((entry & 1ULL) == 0) {
            UINT64 child_pa = 0;
            UINT64 *child = mali_pt_new(ext, &child_pa);
            if (child == NULL) {
                return FALSE;
            }
            table[index] = (child_pa & MALI_PAGE_MASK) | MALI_PTE_TABLE;
            entry = table[index];
        } else if ((entry & 3ULL) != MALI_PTE_TABLE) {
            return FALSE;
        }
        table = mali_pt_lookup(ext, entry & MALI_PAGE_MASK);
        if (table == NULL) {
            return FALSE;
        }
    }

    {
        UINT32 leaf_index = (UINT32)((va >> 12) & 0x1FFU);
        if (table[leaf_index] != 0) {
            return FALSE;
        }
        table[leaf_index] = (pa & MALI_PAGE_MASK) | leaf;
    }
    return TRUE;
}

/* ---- firmware file and container ---- */

static UINT32 mali_le32(const UINT8 *p)
{
    return (UINT32)p[0] | ((UINT32)p[1] << 8) |
           ((UINT32)p[2] << 16) | ((UINT32)p[3] << 24);
}

static BOOLEAN mali_read_firmware(MTKMALI_DEV_EXT *ext, PVOID *out_buf, ULONG *out_size)
{
    static const WCHAR *const paths[3] = {
        MALI_FW_PATH,
        MALI_FW_FALLBACK_C,
        MALI_FW_FALLBACK_X
    };
    PVOID handle = NULL;
    PVOID buf = NULL;
    NTSTATUS last_status = STATUS_UNSUCCESSFUL;
    UINT32 i;
    ULONG total = 0;
    LARGE_INTEGER offset;

    for (i = 0; i < 3U; i++) {
        UNICODE_STRING us;
        OBJECT_ATTRIBUTES oa;
        IO_STATUS_BLOCK iosb;
        NTSTATUS st;

        mali_zero(&oa, sizeof(oa));
        RtlInitUnicodeString(&us, paths[i]);
        oa.Length = sizeof(oa);
        oa.RootDirectory = NULL;
        oa.ObjectName = &us;
        oa.Attributes = 0x00000240U;
        oa.SecurityDescriptor = NULL;
        oa.SecurityQualityOfService = NULL;
        iosb.Status = 0;
        iosb.Information = 0;

        /* FILE_READ_DATA | SYNCHRONIZE, FILE_SHARE_READ, FILE_OPEN,
         * FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE */
        st = ZwCreateFile(&handle, 0x00100001U, &oa, &iosb, NULL, 0x80U, 1U, 1U, 0x60U, NULL, 0);
        last_status = st;
        if (NT_SUCCESS(st) && handle != NULL) {
            break;
        }
        handle = NULL;
    }

    if (handle == NULL) {
        char b[256];
        char *p = b;
        p = mali_str(p, "mtkmali: firmware open failed status=");
        p = mali_hex32(p, (UINT32)last_status);
        p = mali_str(p, "\r\n");
        mali_log_line(b);
        return FALSE;
    }

    buf = ExAllocatePoolWithTag(NonPagedPoolNx, MALI_FW_MAX_BYTES, 'ILMK');
    if (buf == NULL) {
        ZwClose(handle);
        mali_log_line("mtkmali: firmware pool allocation failed\r\n");
        return FALSE;
    }
    offset.QuadPart = 0;

    for (;;) {
        IO_STATUS_BLOCK iosb;
        UINT32 remain = MALI_FW_MAX_BYTES - total;
        ULONG chunk = (remain > 0x10000U) ? 0x10000U : remain;
        NTSTATUS st;

        if (chunk == 0) {
            mali_log_line("mtkmali: firmware file too large\r\n");
            ExFreePoolWithTag(buf, 'ILMK');
            ZwClose(handle);
            return FALSE;
        }
        iosb.Status = 0;
        iosb.Information = 0;
        st = ZwReadFile(handle, NULL, NULL, NULL, &iosb, (UINT8 *)buf + total, chunk, &offset, NULL);
        if (st == MALI_STATUS_END_OF_FILE) {
            break;
        }
        if (st == STATUS_SUCCESS) {
            if (iosb.Information == 0) {
                break;
            }
            total += (ULONG)iosb.Information;
            offset.QuadPart += (LONGLONG)iosb.Information;
            continue;
        }
        {
            char b[256];
            char *p = b;
            p = mali_str(p, "mtkmali: firmware read failed status=");
            p = mali_hex32(p, (UINT32)st);
            p = mali_str(p, " bytes=");
            p = mali_dec(p, total);
            p = mali_str(p, "\r\n");
            mali_log_line(b);
        }
        ExFreePoolWithTag(buf, 'ILMK');
        ZwClose(handle);
        return FALSE;
    }

    ZwClose(handle);
    if (total < 20U) {
        ExFreePoolWithTag(buf, 'ILMK');
        mali_log_line("mtkmali: firmware file too small\r\n");
        return FALSE;
    }
    *out_buf = buf;
    *out_size = total;
    return TRUE;
}

static BOOLEAN mali_load_firmware(MTKMALI_DEV_EXT *ext)
{
    PVOID fw_buf = NULL;
    ULONG fw_size = 0;
    const UINT8 *fw;
    UINT32 table_end;
    UINT32 offset;
    UINT64 root_pa = 0;

    if (!mali_read_firmware(ext, &fw_buf, &fw_size)) {
        return FALSE;
    }
    fw = (const UINT8 *)fw_buf;

    mali_log_line("mtkmali: firmware container parse begin\r\n");
    if (mali_le32(fw) != MALI_FW_MAGIC || fw[5] != 0) {
        ExFreePoolWithTag(fw_buf, 'ILMK');
        mali_log_line("mtkmali: firmware bad magic/header\r\n");
        return FALSE;
    }
    table_end = mali_le32(fw + 16U);

    {
        char b[320];
        char *p = b;
        p = mali_str(p, "mtkmali: firmware bytes=");
        p = mali_dec(p, fw_size);
        p = mali_str(p, " header=");
        p = mali_dec(p, (UINT32)fw[5]);
        p = mali_str(p, ".");
        p = mali_dec(p, (UINT32)fw[4]);
        p = mali_str(p, " entries_end=");
        p = mali_hex32(p, table_end);
        p = mali_str(p, " magic=");
        p = mali_hex32(p, MALI_FW_MAGIC);
        p = mali_str(p, "\r\n");
        mali_log_line(b);
    }

    if (table_end < 20U || table_end > fw_size) {
        ExFreePoolWithTag(fw_buf, 'ILMK');
        mali_log_line("mtkmali: firmware invalid entry table size\r\n");
        return FALSE;
    }

    ext->PtRootVa = mali_pt_new(ext, &root_pa);
    if (ext->PtRootVa == NULL) {
        ExFreePoolWithTag(fw_buf, 'ILMK');
        mali_log_line("mtkmali: AS0 root table allocation failed\r\n");
        return FALSE;
    }
    ext->PtRootPa = root_pa;

    offset = 20U;
    while (offset + 4U <= table_end) {
        UINT32 ehdr = mali_le32(fw + offset);
        UINT32 type = ehdr & 0xFFU;
        UINT32 esize = (ehdr >> 8) & 0xFFU;

        if (esize < 4U || (esize & 3U) != 0 || offset + esize > table_end) {
            ExFreePoolWithTag(fw_buf, 'ILMK');
            mali_log_line("mtkmali: firmware corrupt entry header\r\n");
            return FALSE;
        }

        if (type == 0U) { /* CSF_FW_BINARY_ENTRY_TYPE_IFACE */
            const UINT8 *e = fw + offset + 4U;
            UINT32 flags;
            UINT32 va_start;
            UINT32 va_end;
            UINT32 data_start;
            UINT32 data_end;

            if (esize < 24U) {
                ExFreePoolWithTag(fw_buf, 'ILMK');
                mali_log_line("mtkmali: firmware short iface entry\r\n");
                return FALSE;
            }
            flags = mali_le32(e);
            va_start = mali_le32(e + 4U);
            va_end = mali_le32(e + 8U);
            data_start = mali_le32(e + 12U);
            data_end = mali_le32(e + 16U);

            if (va_end < va_start || data_end < data_start ||
                data_end > fw_size || (va_start & (MALI_PAGE_SIZE - 1U)) != 0 ||
                (va_end & (MALI_PAGE_SIZE - 1U)) != 0 ||
                (data_end - data_start) > (va_end - va_start)) {
                ExFreePoolWithTag(fw_buf, 'ILMK');
                mali_log_line("mtkmali: firmware corrupt iface section\r\n");
                return FALSE;
            }

            if (va_end > va_start) {
                MALI_SECTION *s;
                UINT64 leaf;
                UINT32 va;
                UINT32 idx;
                BOOLEAN cached;

                if (ext->SectionCount >= MALI_MAX_SECTIONS) {
                    ExFreePoolWithTag(fw_buf, 'ILMK');
                    mali_log_line("mtkmali: too many firmware sections\r\n");
                    return FALSE;
                }
                idx = ext->SectionCount;
                s = &ext->Sections[idx];
                mali_zero(s, sizeof(*s));
                s->Flags = flags;
                s->VaStart = va_start;
                s->VaEnd = va_end;

                if (!mali_alloc_mem(ext, (SIZE_T)(va_end - va_start), &s->Mem)) {
                    ExFreePoolWithTag(fw_buf, 'ILMK');
                    mali_log_line("mtkmali: firmware section allocation failed\r\n");
                    return FALSE;
                }
                if (data_end > data_start) {
                    mali_copy(s->Mem.Va, fw + data_start, (SIZE_T)(data_end - data_start));
                }
                dsb_sy();

                /*
                 * Match panthor_fw.c: cache_mode 0x08 sections are mapped WB
                 * (AS_MEMATTR index 1, SH_IS); shared/uncached sections use
                 * NC (index 0, SH_OS).  _CCA = 0 still selects non-coherent
                 * GPU coherency, and the CPU allocation is WriteCombined/NC.
                 */
                cached = ((flags & MALI_SEC_CACHE_MASK) == MALI_SEC_CACHE_CACHED) ? TRUE : FALSE;
                leaf = MALI_PTE_PAGE | MALI_PTE_AF | MALI_PTE_NG |
                       (cached ? MALI_PTE_SH_IS : MALI_PTE_SH_OS) |
                       ((UINT64)(cached ? MALI_AS_MEMATTR_WB_INDEX
                                        : MALI_AS_MEMATTR_NC_INDEX) << 2);
                if ((flags & MALI_SEC_WR) != 0) {
                    leaf |= MALI_PTE_AP_UNPRIV;
                } else {
                    leaf |= MALI_PTE_AP_UNPRIV | MALI_PTE_AP_RDONLY;
                }
                if ((flags & MALI_SEC_EX) == 0) {
                    leaf |= MALI_PTE_XN;
                }

                for (va = va_start; va < va_end; va += MALI_PAGE_SIZE) {
                    UINT64 pa = s->Mem.Pa + (UINT64)(va - va_start);
                    if (!mali_pt_map(ext, (UINT64)va, pa, leaf)) {
                        ExFreePoolWithTag(fw_buf, 'ILMK');
                        mali_log_line("mtkmali: AS0 page table map failed\r\n");
                        return FALSE;
                    }
                }

                if (va_start == MALI_SHARED_VA) {
                    if ((flags & MALI_SEC_SHARED) == 0) {
                        ExFreePoolWithTag(fw_buf, 'ILMK');
                        mali_log_line("mtkmali: shared section missing SHARED flag\r\n");
                        return FALSE;
                    }
                    ext->Shared = s;
                }
                ext->SectionCount++;

                {
                    char b[384];
                    char *p = b;
                    p = mali_str(p, "mtkmali: FW[");
                    p = mali_dec(p, idx);
                    p = mali_str(p, "] VA=");
                    p = mali_hex32(p, va_start);
                    p = mali_str(p, "-");
                    p = mali_hex32(p, va_end);
                    p = mali_str(p, " flags=");
                    p = mali_hex32(p, flags);
                    p = mali_str(p, " data=");
                    p = mali_dec(p, data_end - data_start);
                    p = mali_str(p, " PA=");
                    p = mali_hex64(p, s->Mem.Pa);
                    p = mali_str(p, cached ? " attr=WB" : " attr=NC");
                    if ((flags & MALI_SEC_PROT) != 0) {
                        p = mali_str(p, " (PROT mapped ordinary)");
                    }
                    p = mali_str(p, "\r\n");
                    mali_log_line(b);
                }
            }
        }
        offset += esize;
    }

    ExFreePoolWithTag(fw_buf, 'ILMK');

    if (ext->Shared == NULL) {
        mali_log_line("mtkmali: no shared interface section\r\n");
        return FALSE;
    }

    mali_flush_cached_allocs(ext);
    dsb_sy();
    {
        char b[320];
        char *p = b;
        p = mali_str(p, "mtkmali: FW loaded sections=");
        p = mali_dec(p, ext->SectionCount);
        p = mali_str(p, " pt_pages=");
        p = mali_dec(p, ext->PtCount);
        p = mali_str(p, " root=");
        p = mali_hex64(p, ext->PtRootPa);
        p = mali_str(p, " shared_va=");
        p = mali_hex32(p, ext->Shared->VaStart);
        p = mali_str(p, " shared_size=");
        p = mali_hex32(p, ext->Shared->VaEnd - ext->Shared->VaStart);
        p = mali_str(p, "\r\n");
        mali_log_line(b);
    }
    return TRUE;
}

/* ---- hardware probe steps ---- */

static BOOLEAN mali_identify(MTKMALI_DEV_EXT *ext)
{
    UINT32 id = mali_rd32(ext, REG_GPU_ID);
    UINT32 shader = mali_rd32(ext, REG_SHADER_PRESENT);
    UINT32 tiler = mali_rd32(ext, REG_TILER_PRESENT);
    UINT32 l2 = mali_rd32(ext, REG_L2_PRESENT);
    UINT32 mmu = mali_rd32(ext, REG_MMU_FEATURES);
    UINT32 as_present = mali_rd32(ext, REG_AS_PRESENT);
    UINT32 csf_id = mali_rd32(ext, REG_CSF_ID);
    char b[384];
    char *p;

    ext->GpuId = id;
    ext->ShaderPresent = shader;
    ext->TilerPresent = tiler;
    ext->L2Present = l2;
    ext->MmuFeatures = mmu;
    ext->VaBits = mmu & 0xFFU;
    ext->PaBits = (mmu >> 8) & 0xFFU;

    p = b;
    p = mali_str(p, "mtkmali: GPU_ID=");
    p = mali_hex32(p, id);
    p = mali_str(p, " SHADER_PRESENT=");
    p = mali_hex32(p, shader);
    p = mali_str(p, " TILER_PRESENT=");
    p = mali_hex32(p, tiler);
    p = mali_str(p, " L2_PRESENT=");
    p = mali_hex32(p, l2);
    p = mali_str(p, "\r\n");
    mali_log_line(b);

    p = b;
    p = mali_str(p, "mtkmali: MMU_FEATURES=");
    p = mali_hex32(p, mmu);
    p = mali_str(p, " VA_BITS=");
    p = mali_dec(p, ext->VaBits);
    p = mali_str(p, " PA_BITS=");
    p = mali_dec(p, ext->PaBits);
    p = mali_str(p, " AS_PRESENT=");
    p = mali_hex32(p, as_present);
    p = mali_str(p, " CSF_ID=");
    p = mali_hex32(p, csf_id);
    p = mali_str(p, "\r\n");
    mali_log_line(b);

    if (id != MALI_GPU_EXPECTED_ID) {
        mali_log_line("mtkmali: FAIL GPU_ID mismatch (expected 0xA8670004)\r\n");
        return FALSE;
    }
    if (shader == 0 || l2 == 0 || ext->VaBits != 48U || ext->PaBits == 0U) {
        mali_log_line("mtkmali: FAIL GPU feature geometry invalid\r\n");
        return FALSE;
    }
    return TRUE;
}

static BOOLEAN mali_power_l2(MTKMALI_DEV_EXT *ext)
{
    UINT32 coh_feat = mali_rd32(ext, REG_GPU_COHERENCY_FEATURES);
    UINT32 coh_before = mali_rd32(ext, REG_GPU_COHERENCY_PROTOCOL);
    UINT32 i;
    UINT32 trans;
    UINT32 ready;
    char b[384];
    char *p;

    /* ACPI _CCA = 0: select GPU_COHERENCY_NONE before L2 power-up. */
    mali_wr32(ext, REG_GPU_COHERENCY_PROTOCOL, GPU_COHERENCY_NONE);
    dsb_sy();

    p = b;
    p = mali_str(p, "mtkmali: COHERENCY features=");
    p = mali_hex32(p, coh_feat);
    p = mali_str(p, " protocol=");
    p = mali_hex32(p, coh_before);
    p = mali_str(p, "->");
    p = mali_hex32(p, GPU_COHERENCY_NONE);
    p = mali_str(p, " (_CCA=0 non-coherent)\r\n");
    mali_log_line(b);

    mali_wr32(ext, REG_GPU_INT_CLEAR, 0xFFFFFFFFU);
    dsb_sy();

    trans = mali_rd32(ext, REG_L2_PWRTRANS);
    for (i = 0; i < 200U; i++) {
        trans = mali_rd32(ext, REG_L2_PWRTRANS);
        if ((trans & 1U) == 0) {
            break;
        }
        KeStallExecutionProcessor(100);
    }

    /* L2_PWRON_LO: only the first L2 core group (bit 0), as panthor does. */
    mali_wr32(ext, REG_L2_PWRON, 1U);
    dsb_sy();

    ready = 0;
    for (i = 0; i < 400U; i++) {
        ready = mali_rd32(ext, REG_L2_READY);
        if ((ready & 1U) == 1U) {
            break;
        }
        if (i == 150U) {
            mali_wr32(ext, REG_L2_PWRON, 1U);
            dsb_sy();
        }
        KeStallExecutionProcessor(100);
    }

    p = b;
    p = mali_str(p, "mtkmali: L2_PWRON_LO=0x00000001 L2_READY=");
    p = mali_hex32(p, ready);
    p = mali_str(p, " L2_PWRTRANS=");
    p = mali_hex32(p, mali_rd32(ext, REG_L2_PWRTRANS));
    p = mali_str(p, " L2_PWRACTIVE=");
    p = mali_hex32(p, mali_rd32(ext, REG_L2_PWRACTIVE));
    p = mali_str(p, " GPU_INT_RAWSTAT=");
    p = mali_hex32(p, mali_rd32(ext, REG_GPU_INT_RAWSTAT));
    p = mali_str(p, "\r\n");
    mali_log_line(b);

    if ((ready & 1U) != 1U) {
        mali_log_line("mtkmali: FAIL L2_READY timeout\r\n");
        return FALSE;
    }
    return TRUE;
}

static BOOLEAN mali_configure_as0(MTKMALI_DEV_EXT *ext)
{
    UINT64 transcfg;
    UINT64 transtab = ext->PtRootPa;
    UINT64 memattr = MALI_MEMATTR_NONCOHERENT;
    UINT32 i;
    UINT32 status = 0;
    UINT32 mmu_raw;
    UINT32 fault_status;
    UINT64 fault_addr;
    BOOLEAN done = FALSE;
    char b[512];
    char *p;

    transcfg = (2ULL << 24) | /* AS_TRANSCFG_PTW_MEMATTR_WB */
               (1ULL << 30) | /* AS_TRANSCFG_PTW_RA */
               6ULL |         /* AS_TRANSCFG_ADRMODE_AARCH64_4K */
               (((UINT64)(55U - ext->VaBits) & 0x3FULL) << 6);

    mali_wr32(ext, REG_MMU_INT_CLEAR, 0xFFFFFFFFU);
    mali_flush_cached_allocs(ext);
    dsb_sy();

    mali_wr64(ext, REG_AS0_TRANSTAB, transtab);
    mali_wr64(ext, REG_AS0_MEMATTR, memattr);
    mali_wr64(ext, REG_AS0_TRANSCFG, transcfg);
    dsb_sy();

    p = b;
    p = mali_str(p, "mtkmali: AS0 TRANSTAB=");
    p = mali_hex64(p, transtab);
    p = mali_str(p, " MEMATTR=");
    p = mali_hex64(p, mali_rd64(ext, REG_AS0_MEMATTR));
    p = mali_str(p, " TRANSCFG=");
    p = mali_hex64(p, mali_rd64(ext, REG_AS0_TRANSCFG));
    p = mali_str(p, "\r\n");
    mali_log_line(b);

    mali_wr32(ext, REG_AS0_COMMAND, AS_COMMAND_UPDATE);
    dsb_sy();

    for (i = 0; i < 2000U; i++) {
        status = mali_rd32(ext, REG_AS0_STATUS);
        if ((status & AS_STATUS_ACTIVE) == 0) {
            done = TRUE;
            break;
        }
        KeStallExecutionProcessor(50);
    }

    mmu_raw = mali_rd32(ext, REG_MMU_INT_RAWSTAT);
    fault_status = mali_rd32(ext, REG_AS0_FAULTSTATUS);
    fault_addr = mali_rd64(ext, REG_AS0_FAULTADDRESS);

    p = b;
    p = mali_str(p, "mtkmali: AS0 UPDATE status=");
    p = mali_hex32(p, status);
    p = mali_str(p, " active=");
    p = mali_dec(p, (status & AS_STATUS_ACTIVE) != 0 ? 1U : 0U);
    p = mali_str(p, " MMU_INT_RAWSTAT=");
    p = mali_hex32(p, mmu_raw);
    p = mali_str(p, " FAULTSTATUS=");
    p = mali_hex32(p, fault_status);
    p = mali_str(p, " FAULTADDR=");
    p = mali_hex64(p, fault_addr);
    p = mali_str(p, "\r\n");
    mali_log_line(b);

    if (!done) {
        mali_log_line("mtkmali: FAIL AS0_STATUS.ACTIVE timeout\r\n");
        return FALSE;
    }
    if (fault_status != 0 || (mmu_raw & 0x0000FFFFU) != 0) {
        mali_log_line("mtkmali: FAIL AS0 walk fault\r\n");
        return FALSE;
    }
    return TRUE;
}

static BOOLEAN mali_start_mcu_and_ping(MTKMALI_DEV_EXT *ext)
{
    MALI_SECTION *shared = ext->Shared;
    volatile MALI_GLB_CONTROL *ctl;
    volatile MALI_GLB_INPUT *in;
    volatile MALI_GLB_OUTPUT *out;
    UINT32 i;
    UINT32 version = 0;
    UINT32 input_va;
    UINT32 output_va;
    UINT32 mcu_status;
    BOOLEAN global_if = FALSE;
    UINT32 cfg_mask = MALI_GLB_CFG_TOGGLES;
    UINT32 ping_mask = MALI_GLB_PING;
    UINT32 req;
    UINT32 ack;
    UINT32 new_req;
    UINT32 job_irq_count;
    BOOLEAN cfg_acked = FALSE;
    BOOLEAN ping_acked = FALSE;
    char b[512];
    char *p;

    if (shared == NULL || shared->Mem.Va == NULL) {
        mali_log_line("mtkmali: FAIL no shared section for MCU handshake\r\n");
        return FALSE;
    }
    ctl = (volatile MALI_GLB_CONTROL *)shared->Mem.Va;

    __atomic_store_n(&ext->JobIrqCount, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&ext->JobIrqLast, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&ext->JobGlobalIfSeen, 0, __ATOMIC_RELEASE);

    mali_wr32(ext, REG_GPU_INT_CLEAR, 0xFFFFFFFFU);
    mali_wr32(ext, REG_GPU_INT_MASK, 0U);
    mali_wr32(ext, REG_MMU_INT_CLEAR, 0xFFFFFFFFU);
    mali_wr32(ext, REG_MMU_INT_MASK, 0U);
    mali_wr32(ext, REG_JOB_INT_CLEAR, 0xFFFFFFFFU);
    mali_wr32(ext, REG_JOB_INT_MASK, 0xFFFFFFFFU); /* 1 = enabled */
    dsb_sy();

    p = b;
    p = mali_str(p, "mtkmali: MCU pre control=");
    p = mali_hex32(p, mali_rd32(ext, REG_MCU_CONTROL));
    p = mali_str(p, " status=");
    p = mali_hex32(p, mali_rd32(ext, REG_MCU_STATUS));
    p = mali_str(p, " -> MCU_CONTROL=AUTO(2)\r\n");
    mali_log_line(b);

    mali_wr32(ext, REG_MCU_CONTROL, MCU_CONTROL_AUTO);
    ext->McuStarted = TRUE;
    dsb_sy();

    for (i = 0; i < 10000U; i++) {
        UINT32 raw = mali_rd32(ext, REG_JOB_INT_RAWSTAT);
        UINT32 stat = mali_rd32(ext, REG_JOB_INT_STAT);
        if (__atomic_load_n(&ext->JobGlobalIfSeen, __ATOMIC_ACQUIRE) != 0 ||
            (raw & JOB_INT_GLOBAL_IF) != 0 || (stat & JOB_INT_GLOBAL_IF) != 0) {
            global_if = TRUE;
            break;
        }
        KeStallExecutionProcessor(100);
    }

    /*
     * If the loop observed GLOBAL_IF by polling just before the ISR ran, leave
     * the latch alone for a short window so the common ISR can clear/count it.
     */
    if (global_if) {
        for (i = 0; i < 100U &&
                    __atomic_load_n(&ext->JobIrqCount, __ATOMIC_RELAXED) == 0; i++) {
            KeStallExecutionProcessor(100);
        }
    }

    mcu_status = mali_rd32(ext, REG_MCU_STATUS);
    p = b;
    p = mali_str(p, "mtkmali: MCU start global_if=");
    p = mali_dec(p, global_if ? 1U : 0U);
    p = mali_str(p, " status=");
    p = mali_hex32(p, mcu_status);
    p = mali_str(p, " JOB_INT_RAWSTAT=");
    p = mali_hex32(p, mali_rd32(ext, REG_JOB_INT_RAWSTAT));
    p = mali_str(p, " JOB_INT_STAT=");
    p = mali_hex32(p, mali_rd32(ext, REG_JOB_INT_STAT));
    p = mali_str(p, " JOB_IRQ_COUNT=");
    p = mali_dec(p, (UINT32)__atomic_load_n(&ext->JobIrqCount, __ATOMIC_RELAXED));
    p = mali_str(p, "\r\n");
    mali_log_line(b);

    mali_wr32(ext, REG_JOB_INT_CLEAR, JOB_INT_GLOBAL_IF);

    version = mali_sh_rd32(ext, &ctl->Version);
    for (i = 0; i < 1000U && version == 0; i++) {
        KeStallExecutionProcessor(100);
        version = mali_sh_rd32(ext, &ctl->Version);
    }
    ext->GlbVersion = version;
    ext->GlbGroups = mali_sh_rd32(ext, &ctl->GroupNum);

    p = b;
    p = mali_str(p, "mtkmali: GLB control version=");
    p = mali_hex32(p, version);
    p = mali_str(p, " features=");
    p = mali_hex32(p, mali_sh_rd32(ext, &ctl->Features));
    p = mali_str(p, " group_count=");
    p = mali_dec(p, mali_sh_rd32(ext, &ctl->GroupNum));
    p = mali_str(p, " group_stride=");
    p = mali_hex32(p, mali_sh_rd32(ext, &ctl->GroupStride));
    p = mali_str(p, " instr=");
    p = mali_hex32(p, mali_sh_rd32(ext, &ctl->InstrFeatures));
    p = mali_str(p, "\r\n");
    mali_log_line(b);

    if (version == 0) {
        mali_log_line("mtkmali: FAIL GLB_VERSION remained zero\r\n");
        mali_log_snapshots(ext, "version_zero");
        return FALSE;
    }
    if (!global_if) {
        mali_log_line("mtkmali: WARN JOB_INT_GLOBAL_IF not observed; continuing on GLB_VERSION\r\n");
    }

    input_va = mali_sh_rd32(ext, &ctl->InputVa);
    output_va = mali_sh_rd32(ext, &ctl->OutputVa);
    if (input_va < shared->VaStart || output_va < shared->VaStart ||
        input_va >= shared->VaEnd || output_va >= shared->VaEnd ||
        ((UINT64)input_va + sizeof(MALI_GLB_INPUT)) > (UINT64)shared->VaEnd ||
        ((UINT64)output_va + sizeof(MALI_GLB_OUTPUT)) > (UINT64)shared->VaEnd) {
        mali_log_line("mtkmali: FAIL GLB input/output VA outside shared section\r\n");
        mali_log_snapshots(ext, "glb_va_range");
        return FALSE;
    }

    in = (volatile MALI_GLB_INPUT *)((UINT8 *)shared->Mem.Va + (input_va - shared->VaStart));
    out = (volatile MALI_GLB_OUTPUT *)((UINT8 *)shared->Mem.Va + (output_va - shared->VaStart));

    p = b;
    p = mali_str(p, "mtkmali: GLB iface input_va=");
    p = mali_hex32(p, input_va);
    p = mali_str(p, " output_va=");
    p = mali_hex32(p, output_va);
    p = mali_str(p, " init_req=");
    p = mali_hex32(p, mali_sh_rd32(ext, &in->Req));
    p = mali_str(p, " init_ack=");
    p = mali_hex32(p, mali_sh_rd32(ext, &out->Ack));
    p = mali_str(p, "\r\n");
    mali_log_line(b);

    if (mali_sh_rd32(ext, &ctl->GroupNum) > 0U &&
        mali_sh_rd32(ext, &ctl->GroupStride) >= 0x1CU &&
        (UINT64)MALI_SHARED_VA + 0x1000ULL +
        (UINT64)mali_sh_rd32(ext, &ctl->GroupStride) <= (UINT64)shared->VaEnd) {
        volatile MALI_CSG_CONTROL *csg =
            (volatile MALI_CSG_CONTROL *)((UINT8 *)shared->Mem.Va + 0x1000U);
        p = b;
        p = mali_str(p, "mtkmali: CSG0 streams=");
        p = mali_dec(p, mali_sh_rd32(ext, &csg->StreamNum));
        p = mali_str(p, " stream_stride=");
        p = mali_hex32(p, mali_sh_rd32(ext, &csg->StreamStride));
        p = mali_str(p, " features=");
        p = mali_hex32(p, mali_sh_rd32(ext, &csg->Features));
        p = mali_str(p, "\r\n");
        mali_log_line(b);
    }

    mali_sh_wr64(ext, &in->CoreEnMask, (UINT64)ext->ShaderPresent);
    mali_sh_wr32(ext, &in->PoweroffTimer, 235U);
    mali_sh_wr32(ext, &in->ProgressTimer, (5U * 500U * 1024U * 1024U) >> 10);
    mali_sh_wr32(ext, &in->AckIrqMask,
                 MALI_GLB_CFG_ALLOC_EN | MALI_GLB_PING |
                 MALI_GLB_CFG_PROGRESS_TIMER | MALI_GLB_CFG_POWEROFF_TIMER |
                 MALI_GLB_IDLE_EN | MALI_GLB_IDLE);
    dsb_sy();

    /* Configure alloc/poweroff/progress by toggling against FW ack. */
    req = mali_sh_rd32(ext, &in->Req);
    ack = mali_sh_rd32(ext, &out->Ack);
    new_req = (req & ~cfg_mask) | ((ack ^ cfg_mask) & cfg_mask);
    mali_sh_wr32(ext, &in->Req, new_req);
    dsb_sy();
    mali_wr32(ext, CSF_DOORBELL_GLB, 1U);
    dsb_sy();

    for (i = 0; i < 2000U; i++) {
        ack = mali_sh_rd32(ext, &out->Ack);
        if ((ack & cfg_mask) == (new_req & cfg_mask)) {
            cfg_acked = TRUE;
            break;
        }
        KeStallExecutionProcessor(100);
    }

    p = b;
    p = mali_str(p, "mtkmali: GLB cfg req=");
    p = mali_hex32(p, mali_sh_rd32(ext, &in->Req));
    p = mali_str(p, " ack=");
    p = mali_hex32(p, mali_sh_rd32(ext, &out->Ack));
    p = mali_str(p, " acked=");
    p = mali_dec(p, cfg_acked ? 1U : 0U);
    p = mali_str(p, "\r\n");
    mali_log_line(b);

    /* Flip GLB_REQ.PING, ring GLB doorbell, wait GLB_ACK.PING == REQ.PING. */
    req = mali_sh_rd32(ext, &in->Req);
    ack = mali_sh_rd32(ext, &out->Ack);
    if (((req ^ ack) & ping_mask) != 0) {
        for (i = 0; i < 500U; i++) {
            ack = mali_sh_rd32(ext, &out->Ack);
            if (((mali_sh_rd32(ext, &in->Req) ^ ack) & ping_mask) == 0) {
                break;
            }
            KeStallExecutionProcessor(100);
        }
        req = mali_sh_rd32(ext, &in->Req);
        ack = mali_sh_rd32(ext, &out->Ack);
    }
    new_req = (req & ~ping_mask) | ((ack ^ ping_mask) & ping_mask);
    mali_sh_wr32(ext, &in->Req, new_req);
    dsb_sy();
    mali_wr32(ext, CSF_DOORBELL_GLB, 1U);
    dsb_sy();

    for (i = 0; i < 5000U; i++) {
        ack = mali_sh_rd32(ext, &out->Ack);
        if ((ack & ping_mask) == (new_req & ping_mask)) {
            ping_acked = TRUE;
            break;
        }
        KeStallExecutionProcessor(100);
    }

    p = b;
    p = mali_str(p, "mtkmali: GLB ping req=");
    p = mali_hex32(p, mali_sh_rd32(ext, &in->Req));
    p = mali_str(p, " ack=");
    p = mali_hex32(p, mali_sh_rd32(ext, &out->Ack));
    p = mali_str(p, " ping_acked=");
    p = mali_dec(p, ping_acked ? 1U : 0U);
    p = mali_str(p, " GLB_VERSION=");
    p = mali_hex32(p, mali_sh_rd32(ext, &ctl->Version));
    p = mali_str(p, " CSG_COUNT=");
    p = mali_dec(p, mali_sh_rd32(ext, &ctl->GroupNum));
    p = mali_str(p, " JOB_IRQ_COUNT=");
    p = mali_dec(p, (UINT32)__atomic_load_n(&ext->JobIrqCount, __ATOMIC_RELAXED));
    p = mali_str(p, "\r\n");
    mali_log_line(b);

    if (!ping_acked) {
        mali_log_line("mtkmali: FAIL GLB_PING was not acknowledged\r\n");
        mali_log_snapshots(ext, "glb_ping_timeout");
        return FALSE;
    }

    job_irq_count = (UINT32)__atomic_load_n(&ext->JobIrqCount, __ATOMIC_RELAXED);
    if (job_irq_count == 0U) {
        mali_log_line("mtkmali: FAIL JOB_IRQ_COUNT=0 (no JOB interrupt observed)\r\n");
        mali_log_snapshots(ext, "job_irq_zero");
        return FALSE;
    }

    p = b;
    p = mali_str(p, "mtkmali: PHASE 2A PASS GLB_VERSION=");
    p = mali_hex32(p, mali_sh_rd32(ext, &ctl->Version));
    p = mali_str(p, " CSG_COUNT=");
    p = mali_dec(p, mali_sh_rd32(ext, &ctl->GroupNum));
    p = mali_str(p, " JOB_IRQ_COUNT=");
    p = mali_dec(p, job_irq_count);
    p = mali_str(p, " MCU_STATUS=");
    p = mali_hex32(p, mali_rd32(ext, REG_MCU_STATUS));
    p = mali_str(p, "\r\n");
    mali_log_line(b);
    return TRUE;
}

static BOOLEAN mali_probe(MTKMALI_DEV_EXT *ext)
{
    mali_log_line("mtkmali: Phase 2A probe begin (ACPI ARMG0610, _CCA=0)\r\n");

    if (!mali_gpueb_power_on(ext)) {
        mali_log_line("mtkmali: WARN GPUEB power_on failed; continuing Phase 2A probe\r\n");
    }
    if (!mali_identify(ext)) {
        mali_log_snapshots(ext, "identify");
        return FALSE;
    }
    if (!mali_power_l2(ext)) {
        mali_log_snapshots(ext, "l2_power");
        return FALSE;
    }
    if (!mali_load_firmware(ext)) {
        mali_log_snapshots(ext, "firmware");
        return FALSE;
    }
    if (!mali_configure_as0(ext)) {
        mali_log_snapshots(ext, "as0");
        return FALSE;
    }
    if (!mali_start_mcu_and_ping(ext)) {
        mali_log_snapshots(ext, "mcu_ping");
        return FALSE;
    }
    return TRUE;
}

/* ---- interrupt service routine ---- */

/*
 * The three PnP interrupt resources (GPU/MMU/JOB) can be presented in any
 * order after translation.  Use one ISR for all three lines and inspect all
 * three RAWSTAT blocks: the asserted block is the one whose RAWSTAT is non-zero.
 * This avoids binding a routine to the wrong translated vector and makes
 * JOB_IRQ_COUNT reliable regardless of resource ordering.
 */
static BOOLEAN mali_common_isr(PKINTERRUPT Interrupt, PVOID Context)
{
    MTKMALI_DEV_EXT *ext = (MTKMALI_DEV_EXT *)Context;
    BOOLEAN handled = FALSE;
    UINT32 raw;

    (void)Interrupt;
    if (ext == NULL || ext->GpuBase == NULL) {
        return FALSE;
    }

    raw = mali_rd32(ext, REG_JOB_INT_RAWSTAT);
    if (raw != 0) {
        mali_wr32(ext, REG_JOB_INT_CLEAR, raw);
        __atomic_store_n(&ext->JobIrqLast, raw, __ATOMIC_RELAXED);
        if ((raw & JOB_INT_GLOBAL_IF) != 0) {
            __atomic_store_n(&ext->JobGlobalIfSeen, 1, __ATOMIC_RELEASE);
        }
        __atomic_fetch_add(&ext->JobIrqCount, 1, __ATOMIC_RELAXED);
        return TRUE;
    }

    raw = mali_rd32(ext, REG_GPU_INT_RAWSTAT);
    if (raw != 0) {
        mali_wr32(ext, REG_GPU_INT_CLEAR, raw);
        __atomic_store_n(&ext->GpuIrqLast, raw, __ATOMIC_RELAXED);
        __atomic_fetch_add(&ext->GpuIrqCount, 1, __ATOMIC_RELAXED);
        handled = TRUE;
    }

    raw = mali_rd32(ext, REG_MMU_INT_RAWSTAT);
    if (raw != 0) {
        mali_wr32(ext, REG_MMU_INT_CLEAR, raw);
        __atomic_store_n(&ext->MmuIrqLast, raw, __ATOMIC_RELAXED);
        __atomic_fetch_add(&ext->MmuIrqCount, 1, __ATOMIC_RELAXED);
        handled = TRUE;
    }

    return handled;
}

/* ---- resource / interrupt setup ---- */

static void mali_disconnect_interrupts(MTKMALI_DEV_EXT *ext)
{
    UINT32 i;
    for (i = 0; i < 3U; i++) {
        if (ext->IrqConnected[i] && ext->IrqObj[i] != NULL) {
            IO_DISCONNECT_INTERRUPT_PARAMETERS dp;
            mali_zero(&dp, sizeof(dp));
            dp.Version = CONNECT_FULLY_SPECIFIED;
            dp.ConnectionContext.InterruptObject = ext->IrqObj[i];
            IoDisconnectInterruptEx(&dp);
        }
        ext->IrqObj[i] = NULL;
        ext->IrqConnected[i] = FALSE;
    }
}

static void mali_stop_hardware(MTKMALI_DEV_EXT *ext)
{
    if (ext->GpuBase != NULL) {
        UINT32 i;
        mali_wr32(ext, REG_GPU_INT_MASK, 0U);
        mali_wr32(ext, REG_MMU_INT_MASK, 0U);
        mali_wr32(ext, REG_JOB_INT_MASK, 0U);
        mali_wr32(ext, REG_GPU_INT_CLEAR, 0xFFFFFFFFU);
        mali_wr32(ext, REG_MMU_INT_CLEAR, 0xFFFFFFFFU);
        mali_wr32(ext, REG_JOB_INT_CLEAR, 0xFFFFFFFFU);
        dsb_sy();
        mali_disconnect_interrupts(ext);

        if (ext->McuStarted) {
            mali_wr32(ext, REG_MCU_CONTROL, MCU_CONTROL_DISABLE);
            dsb_sy();
            for (i = 0; i < 1000U; i++) {
                if (mali_rd32(ext, REG_MCU_STATUS) == MCU_STATUS_DISABLED) {
                    break;
                }
                KeStallExecutionProcessor(100);
            }
            ext->McuStarted = FALSE;
        }
    } else {
        mali_disconnect_interrupts(ext);
    }

    mali_free_all(ext);
    mali_gpueb_unmap(ext);
    ext->GpuebPowerOn = FALSE;

    if (ext->GpuBase != NULL) {
        MmUnmapIoSpace((PVOID)ext->GpuBase, ext->GpuLen);
        ext->GpuBase = NULL;
        ext->GpuLen = 0;
    }
}

static NTSTATUS mali_connect_one_irq(MTKMALI_DEV_EXT *ext, UINT32 index, PCM_PARTIAL_RESOURCE_DESCRIPTOR d)
{
    IO_CONNECT_INTERRUPT_PARAMETERS p;
    KIRQL irql;
    NTSTATUS st;

    irql = (KIRQL)d->u.Interrupt.Level;
    mali_zero(&p, sizeof(p));
    p.Version = CONNECT_FULLY_SPECIFIED;
    p.FullySpecified.PhysicalDeviceObject = ext->Pdo;
    p.FullySpecified.InterruptObject = &ext->IrqObj[index];
    p.FullySpecified.ServiceRoutine = mali_common_isr;
    p.FullySpecified.ServiceContext = ext;
    p.FullySpecified.SpinLock = (irql == 0) ? NULL : &ext->IrqLock[index];
    p.FullySpecified.SynchronizeIrql = irql;
    p.FullySpecified.FloatingSave = FALSE;
    p.FullySpecified.ShareVector = (d->ShareDisposition == 3U) ? TRUE : FALSE;
    p.FullySpecified.Vector = d->u.Interrupt.Vector;
    p.FullySpecified.Irql = irql;
    p.FullySpecified.InterruptMode =
        (d->Flags & CM_RESOURCE_INTERRUPT_LATCHED) ? Latched : LevelSensitive;
    p.FullySpecified.ProcessorEnableMask =
        (d->u.Interrupt.Affinity != 0) ? d->u.Interrupt.Affinity : (KAFFINITY)~0ULL;
    p.FullySpecified.Group = d->u.Interrupt.Group;

    st = IoConnectInterruptEx(&p);
    ext->IrqVector[index] = d->u.Interrupt.Vector;
    ext->IrqLevel[index] = d->u.Interrupt.Level;
    ext->IrqConnected[index] = NT_SUCCESS(st) ? TRUE : FALSE;
    return st;
}

static VOID mali_parse_resources(MTKMALI_DEV_EXT *ext, PCM_RESOURCE_LIST res)
{
    PCM_PARTIAL_RESOURCE_LIST list;
    ULONG i;
    UINT32 irq_idx = 0;
    char b[384];
    char *p;

    if (res == NULL || res->Count == 0) {
        mali_log_line("mtkmali: WARN no translated resources\r\n");
        return;
    }
    list = &res->List[0].PartialResourceList;

    /* Pass 1: map MMIO first. */
    for (i = 0; i < list->Count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &list->PartialDescriptors[i];
        if (d->Type == CmResourceTypeMemory && ext->GpuBase == NULL) {
            PVOID va = MmMapIoSpace(d->u.Memory.Start, d->u.Memory.Length, MmNonCached);
            if (va != NULL) {
                ext->GpuBase = va;
                ext->GpuLen = d->u.Memory.Length;
            }
            p = b;
            p = mali_str(p, "mtkmali: MMIO phys=");
            p = mali_hex64(p, (UINT64)d->u.Memory.Start.QuadPart);
            p = mali_str(p, " len=");
            p = mali_hex32(p, d->u.Memory.Length);
            p = mali_str(p, " mapped=");
            p = mali_hex64(p, (UINT64)(UINT_PTR)va);
            p = mali_str(p, "\r\n");
            mali_log_line(b);
        }
    }

    if (ext->GpuBase != NULL) {
        /* Quiesce the three IRQ blocks before connecting any ISR. */
        mali_wr32(ext, REG_GPU_INT_MASK, 0U);
        mali_wr32(ext, REG_MMU_INT_MASK, 0U);
        mali_wr32(ext, REG_JOB_INT_MASK, 0U);
        mali_wr32(ext, REG_GPU_INT_CLEAR, 0xFFFFFFFFU);
        mali_wr32(ext, REG_MMU_INT_CLEAR, 0xFFFFFFFFU);
        mali_wr32(ext, REG_JOB_INT_CLEAR, 0xFFFFFFFFU);
        dsb_sy();
    }

    /* Pass 2: parse and connect the three interrupt lines. */
    for (i = 0; i < list->Count; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &list->PartialDescriptors[i];
        if (d->Type == CmResourceTypeInterrupt && irq_idx < 3U) {
            p = b;
            p = mali_str(p, "mtkmali: IRQ[");
            p = mali_dec(p, irq_idx);
            p = mali_str(p, "] vector=");
            p = mali_dec(p, d->u.Interrupt.Vector);
            p = mali_str(p, " level=");
            p = mali_dec(p, d->u.Interrupt.Level);
            p = mali_str(p, " group=");
            p = mali_dec(p, d->u.Interrupt.Group);
            p = mali_str(p, " flags=");
            p = mali_hex32(p, d->Flags);
            p = mali_str(p, " affinity=");
            p = mali_hex64(p, (UINT64)d->u.Interrupt.Affinity);
            p = mali_str(p, "\r\n");
            mali_log_line(b);

            if (ext->GpuBase != NULL) {
                NTSTATUS cst = mali_connect_one_irq(ext, irq_idx, d);
                p = b;
                p = mali_str(p, "mtkmali: IRQ[");
                p = mali_dec(p, irq_idx);
                p = mali_str(p, "] connect=");
                p = mali_dec(p, NT_SUCCESS(cst) ? 1U : 0U);
                p = mali_str(p, " status=");
                p = mali_hex32(p, (UINT32)cst);
                p = mali_str(p, "\r\n");
                mali_log_line(b);
            }
            irq_idx++;
        }
    }
}

/* ---- WDM PnP / dispatch ---- */

static NTSTATUS SyncCompletion(PDEVICE_OBJECT DevObj, PIRP Irp, PVOID Ctx)
{
    (void)DevObj;
    (void)Irp;
    KeSetEvent((PKEVENT)Ctx, IO_NO_INCREMENT, FALSE);
    return (NTSTATUS)0xC0000016L; /* STATUS_MORE_PROCESSING_REQUIRED */
}

static NTSTATUS ForwardSync(PDEVICE_OBJECT LowerDev, PIRP Irp)
{
    KEVENT ev;
    NTSTATUS st;
    KeInitializeEvent(&ev, NotificationEvent, FALSE);
    IoCopyCurrentIrpStackLocationToNext(Irp);
    IoSetCompletionRoutine(Irp, SyncCompletion, &ev, TRUE, TRUE, TRUE);
    st = IoCallDriver(LowerDev, Irp);
    if (st == STATUS_PENDING) {
        KeWaitForSingleObject(&ev, Executive, KernelMode, FALSE, NULL);
        st = Irp->IoStatus.Status;
    }
    return st;
}

static VOID mali_cancel_pending_init(MTKMALI_DEV_EXT *ext)
{
    mali_stop_hardware(ext);
    ext->ProbeDone = FALSE;
    ext->ProbeOk = FALSE;
}

static NTSTATUS MtkMaliPnp(PDEVICE_OBJECT Fdo, PIRP Irp)
{
    MTKMALI_DEV_EXT *ext = (MTKMALI_DEV_EXT *)Fdo->DeviceExtension;
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);

    switch (sp->MinorFunction) {
    case IRP_MN_START_DEVICE: {
        NTSTATUS st = ForwardSync(ext->LowerDev, Irp);
        if (NT_SUCCESS(st)) {
            PCM_RESOURCE_LIST res = sp->Parameters.StartDevice.AllocatedResourcesTranslated;
            mali_zero(&ext->IrqObj, sizeof(ext->IrqObj));
            mali_zero(&ext->IrqConnected, sizeof(ext->IrqConnected));
            ext->AllocCount = 0;
            ext->PtCount = 0;
            ext->SectionCount = 0;
            ext->Shared = NULL;
            ext->GpuBase = NULL;
            ext->GpuLen = 0;
            ext->GpuebSram = NULL;
            ext->GpuebCtl = NULL;
            ext->GpuebStatus = NULL;
            ext->GpuebPowerOn = FALSE;
            ext->McuStarted = FALSE;
            ext->ProbeDone = FALSE;
            ext->ProbeOk = FALSE;

            mali_parse_resources(ext, res);

            if (ext->GpuBase == NULL) {
                mali_log_line("mtkmali: FAIL no MMIO resource mapped\r\n");
                st = STATUS_INSUFFICIENT_RESOURCES;
            } else {
                ext->ProbeOk = mali_probe(ext);
                ext->ProbeDone = TRUE;

                if (ext->ProbeOk) {
                    mali_log_line("mtkmali: probe complete OK\r\n");
                } else {
                    mali_log_line("mtkmali: probe complete FAILED (non-fatal to boot)\r\n");
                }
                /* Keep the device started even on probe failure so logs stay visible. */
                st = STATUS_SUCCESS;
            }
        }
        Irp->IoStatus.Status = st;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return st;
    }

    case IRP_MN_REMOVE_DEVICE:
    case IRP_MN_SURPRISE_REMOVAL:
    case IRP_MN_STOP_DEVICE:
        mali_cancel_pending_init(ext);
        if (sp->MinorFunction == IRP_MN_REMOVE_DEVICE) {
            NTSTATUS st;
            IoSkipCurrentIrpStackLocation(Irp);
            st = IoCallDriver(ext->LowerDev, Irp);
            IoDetachDevice(ext->LowerDev);
            IoDeleteDevice(Fdo);
            return st;
        }
        break;

    default:
        break;
    }

    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(ext->LowerDev, Irp);
}

static NTSTATUS MtkMaliPower(PDEVICE_OBJECT Fdo, PIRP Irp)
{
    MTKMALI_DEV_EXT *ext = (MTKMALI_DEV_EXT *)Fdo->DeviceExtension;
    PoStartNextPowerIrp(Irp);
    IoSkipCurrentIrpStackLocation(Irp);
    return PoCallDriver(ext->LowerDev, Irp);
}

static NTSTATUS MtkMaliCreateClose(PDEVICE_OBJECT Fdo, PIRP Irp)
{
    (void)Fdo;
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS MtkMaliIoctl(PDEVICE_OBJECT Fdo, PIRP Irp)
{
    (void)Fdo;
    Irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS MtkMaliPassThrough(PDEVICE_OBJECT Fdo, PIRP Irp)
{
    MTKMALI_DEV_EXT *ext = (MTKMALI_DEV_EXT *)Fdo->DeviceExtension;
    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(ext->LowerDev, Irp);
}

static NTSTATUS MtkMaliAddDevice(PDRIVER_OBJECT DriverObject, PDEVICE_OBJECT Pdo)
{
    PDEVICE_OBJECT fdo = NULL;
    MTKMALI_DEV_EXT *ext;
    NTSTATUS st;

    st = IoCreateDevice(
        DriverObject, sizeof(MTKMALI_DEV_EXT), NULL,
        FILE_DEVICE_UNKNOWN, FILE_DEVICE_SECURE_OPEN, FALSE, &fdo);
    if (!NT_SUCCESS(st)) {
        return st;
    }

    ext = (MTKMALI_DEV_EXT *)fdo->DeviceExtension;
    mali_zero(ext, sizeof(*ext));
    ext->Pdo = Pdo;
    KeInitializeSpinLock(&ext->IrqLock[0]);
    KeInitializeSpinLock(&ext->IrqLock[1]);
    KeInitializeSpinLock(&ext->IrqLock[2]);

    ext->LowerDev = IoAttachDeviceToDeviceStack(fdo, Pdo);
    if (ext->LowerDev == NULL) {
        IoDeleteDevice(fdo);
        return STATUS_NO_SUCH_DEVICE;
    }

    fdo->Flags |= DO_POWER_PAGABLE;
    fdo->Flags &= ~DO_DEVICE_INITIALIZING;
    return STATUS_SUCCESS;
}

static VOID MtkMaliUnload(PDRIVER_OBJECT DriverObject)
{
    (void)DriverObject;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    (void)RegistryPath;

    DriverObject->MajorFunction[IRP_MJ_CREATE]         = MtkMaliCreateClose;
    DriverObject->MajorFunction[IRP_MJ_CLOSE]          = MtkMaliCreateClose;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = MtkMaliIoctl;
    DriverObject->MajorFunction[IRP_MJ_PNP]            = MtkMaliPnp;
    DriverObject->MajorFunction[IRP_MJ_POWER]          = MtkMaliPower;
    DriverObject->MajorFunction[IRP_MJ_SYSTEM_CONTROL] = MtkMaliPassThrough;
    DriverObject->DriverExtension->AddDevice           = MtkMaliAddDevice;
    DriverObject->DriverUnload                         = MtkMaliUnload;

    DbgPrint("mtkmali: DriverEntry (MT6895 Phase 2A CSF probe)\n");
    return STATUS_SUCCESS;
}

__declspec(dllexport) const void * const g_MtkRelocAnchor = (const void *)&DriverEntry;
