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
#include "mtkmali_uapi.h"

#ifndef IRP_MJ_CLEANUP
#define IRP_MJ_CLEANUP 0x12
#endif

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

/* ---- WDM memory / MDL / control-device interfaces (WDK 26100 ABI) ---- */

typedef ULONG_PTR PFN_NUMBER, *PPFN_NUMBER;

typedef struct _MDL {
    struct _MDL *Next;
    CSHORT       Size;
    CSHORT       MdlFlags;
    PVOID        Process;
    PVOID        MappedSystemVa;
    PVOID        StartVa;
    ULONG        ByteCount;
    ULONG        ByteOffset;
} MDL, *PMDL;

_Static_assert(sizeof(MDL) == 48, "MDL size mismatch");

#define MALI_MDL_MAPPED_TO_SYSTEM_VA 0x0001
#define MALI_MDL_PAGES_LOCKED        0x0002
#define MALI_MDL_PFN_ARRAY(Mdl)      ((PPFN_NUMBER)((Mdl) + 1))
#define MALI_NORMAL_PAGE_PRIORITY    16U

DECLSPEC_IMPORT PMDL MmAllocatePagesForMdlEx(
    PHYSICAL_ADDRESS LowAddress, PHYSICAL_ADDRESS HighAddress,
    PHYSICAL_ADDRESS SkipBytes, SIZE_T TotalBytes,
    MEMORY_CACHING_TYPE CacheType, ULONG Flags);
DECLSPEC_IMPORT VOID MmFreePagesFromMdl(PMDL Mdl);
DECLSPEC_IMPORT VOID IoFreeMdl(PMDL Mdl);
DECLSPEC_IMPORT PVOID MmMapLockedPagesSpecifyCache(
    PMDL Mdl, KPROCESSOR_MODE AccessMode, MEMORY_CACHING_TYPE CacheType,
    PVOID RequestedAddress, ULONG BugCheckOnFailure, ULONG Priority);
DECLSPEC_IMPORT VOID MmUnmapLockedPages(PVOID BaseAddress, PMDL Mdl);
DECLSPEC_IMPORT NTSTATUS IoCreateSymbolicLink(
    PUNICODE_STRING SymbolicLinkName, PUNICODE_STRING DeviceName);
DECLSPEC_IMPORT NTSTATUS IoDeleteSymbolicLink(PUNICODE_STRING SymbolicLinkName);

#define MALI_STATUS_DEVICE_NOT_READY      ((NTSTATUS)0xC00000A3L)
#define MALI_STATUS_INVALID_DEVICE_STATE  ((NTSTATUS)0xC0000184L)
#define MALI_STATUS_ACCESS_DENIED         ((NTSTATUS)0xC0000022L)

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

#define REG_GPU_REV_ID                0x280U
#define REG_THREAD_MAX                0x0A0U
#define REG_THREAD_MAX_WORKGROUP      0x0A4U
#define REG_THREAD_MAX_BARRIER        0x0A8U
#define REG_THREAD_FEATURES           0x0ACU
#define REG_TEXTURE_FEATURES0         0x0B0U
#define REG_GPU_TIMESTAMP_OFFSET      0x088U
#define REG_GPU_CYCLE_COUNT           0x090U
#define REG_GPU_TIMESTAMP             0x098U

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

#define REG_AS_BASE                   0x2400U
#define REG_AS_STRIDE                 0x40U
#define REG_AS_OFF_TRANSTAB           0x00U
#define REG_AS_OFF_MEMATTR            0x08U
#define REG_AS_OFF_LOCKADDR           0x10U
#define REG_AS_OFF_COMMAND            0x18U
#define REG_AS_OFF_FAULTSTATUS        0x1CU
#define REG_AS_OFF_FAULTADDRESS       0x20U
#define REG_AS_OFF_STATUS             0x28U
#define REG_AS_OFF_TRANSCFG           0x30U

#define REG_AS0_TRANSTAB              0x2400U
#define REG_AS0_MEMATTR               0x2408U
#define REG_AS0_COMMAND               0x2418U
#define REG_AS0_FAULTSTATUS           0x241CU
#define REG_AS0_FAULTADDRESS          0x2420U
#define REG_AS0_STATUS                0x2428U
#define REG_AS0_TRANSCFG              0x2430U

#define REG_CSF_DOORBELL_BASE         0x80000U
#define REG_CSF_DOORBELL_STRIDE       0x10000U

#define AS_COMMAND_UPDATE             1U
#define AS_COMMAND_LOCK               2U
#define AS_COMMAND_FLUSH_MEM          5U
#define AS_STATUS_ACTIVE              0x1U
#define AS_TRANSCFG_UNMAPPED          0x42000001ULL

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

typedef struct _MALI_CSG_INPUT {
    volatile UINT32 Req;
    volatile UINT32 AckIrqMask;
    volatile UINT32 DoorbellReq;
    volatile UINT32 CsIrqAck;
    volatile UINT32 Reserved1[4];
    volatile UINT64 AllowCompute;
    volatile UINT64 AllowFragment;
    volatile UINT32 AllowOther;
    volatile UINT32 EndpointReq;
    volatile UINT64 EndpointReq2;
    volatile UINT64 SuspendBuf;
    volatile UINT64 ProtmSuspendBuf;
    volatile UINT32 Config;
    volatile UINT32 IterTraceConfig;
} MALI_CSG_INPUT;

typedef struct _MALI_CSG_OUTPUT {
    volatile UINT32 Ack;
    volatile UINT32 Reserved1;
    volatile UINT32 DoorbellAck;
    volatile UINT32 CsIrqReq;
    volatile UINT32 StatusEndpointCurrent;
    volatile UINT32 StatusEndpointReq;
    volatile UINT32 StatusState;
    volatile UINT32 ResourceDep;
} MALI_CSG_OUTPUT;

typedef struct _MALI_CS_CONTROL {
    volatile UINT32 Features;
    volatile UINT32 InputVa;
    volatile UINT32 OutputVa;
} MALI_CS_CONTROL;

typedef struct _MALI_CS_INPUT {
    volatile UINT32 Req;
    volatile UINT32 Config;
    volatile UINT32 Reserved1;
    volatile UINT32 AckIrqMask;
    volatile UINT64 RingbufBase;
    volatile UINT32 RingbufSize;
    volatile UINT32 Reserved2;
    volatile UINT64 HeapStart;
    volatile UINT64 HeapEnd;
    volatile UINT64 RingbufInput;
    volatile UINT64 RingbufOutput;
    volatile UINT32 InstrConfig;
    volatile UINT32 InstrbufSize;
    volatile UINT64 InstrbufBase;
    volatile UINT64 InstrbufOffsetPtr;
} MALI_CS_INPUT;

typedef struct _MALI_CS_OUTPUT {
    volatile UINT32 Ack;
    volatile UINT32 Reserved0[15];
    volatile UINT64 StatusCmdPtr;
    volatile UINT32 StatusWait;
    volatile UINT32 StatusReqRes;
    volatile UINT64 StatusWaitPtr;
    volatile UINT32 StatusWaitVal;
    volatile UINT32 StatusScoreboards;
    volatile UINT32 StatusBlocked;
    volatile UINT32 Reserved1[7];
    volatile UINT32 Fault;
    volatile UINT32 Fatal;
    volatile UINT64 FaultInfo;
    volatile UINT64 FatalInfo;
    volatile UINT32 Reserved2[10];
    volatile UINT32 HeapVtStart;
    volatile UINT32 HeapVtEnd;
    volatile UINT32 Reserved3;
    volatile UINT32 HeapFragEnd;
    volatile UINT64 HeapAddress;
} MALI_CS_OUTPUT;

typedef struct _MALI_CS_USER_INPUT {
    volatile UINT64 Insert;
    volatile UINT64 ExtractInit;
} MALI_CS_USER_INPUT;

typedef struct _MALI_CS_USER_OUTPUT {
    volatile UINT64 Extract;
    volatile UINT32 Active;
    volatile UINT32 Pad;
} MALI_CS_USER_OUTPUT;

_Static_assert(sizeof(MALI_CSG_INPUT) == 0x58, "CSG input layout mismatch");
_Static_assert(sizeof(MALI_CSG_OUTPUT) == 0x20, "CSG output layout mismatch");
_Static_assert(sizeof(MALI_CS_INPUT) == 0x58, "CS input layout mismatch");
_Static_assert(sizeof(MALI_CS_OUTPUT) == 0xD8, "CS output layout mismatch");

#define MALI_CSF_GROUP_CONTROL_OFFSET 0x1000U
#define MALI_CSF_STREAM_CONTROL_OFFSET 0x40U

#define MALI_CSG_STATE_MASK       0x7U
#define MALI_CSG_STATE_START      1U
#define MALI_CSG_ENDPOINT_CONFIG  (1U << 4)
#define MALI_CS_STATE_MASK        0x7U
#define MALI_CS_STATE_START       1U
#define MALI_CS_CONFIG_PRIORITY(x) ((UINT32)(x) & 0xFU)
#define MALI_CS_CONFIG_DOORBELL(x) (((UINT32)(x) << 8) & 0xFF00U)
#define MALI_CS_IDLE_SYNC_WAIT    (1U << 8)
#define MALI_CS_IDLE_EMPTY        (1U << 10)
#define MALI_CS_FATAL_BIT         (1U << 30)
#define MALI_CS_FAULT_BIT         (1U << 31)
#define MALI_CS_TILER_OOM_BIT     (1U << 26)
#define MALI_CS_PROTM_PENDING_BIT (1U << 27)
#define MALI_CS_EVT_MASK          (MALI_CS_TILER_OOM_BIT | MALI_CS_PROTM_PENDING_BIT | \
                                   MALI_CS_FATAL_BIT | MALI_CS_FAULT_BIT)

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

#define MALI_MAX_ALLOCS   256U
#define MALI_MAX_PT       512U
#define MALI_MAX_SECTIONS 16U

#define MALI_MAX_BOS          512U
#define MALI_MAX_VMS          7U
#define MALI_MAX_GROUPS       8U
#define MALI_MAX_HEAPS        8U
#define MALI_MAX_HEAP_CHUNKS  64U
#define MALI_UAPI_MAX_QUEUES  4U
#define MALI_MAX_VM_MAPPINGS  1024U
#define MALI_MAX_SHARED_PAGES 256U
#define MALI_SHARED_MASK_WORDS ((MALI_MAX_SHARED_PAGES + 63U) / 64U)
#define MALI_VM_DEFAULT_USER_RANGE (1ULL << 47)
#define MALI_VM_FULL_VA            (1ULL << 48)
#define MALI_UAPI_JOB_WORDS        16U
#define MALI_UAPI_JOB_BYTES        (MALI_UAPI_JOB_WORDS * sizeof(UINT64))
#define MALI_UAPI_FALLBACK_CS_REGS 96U

/* AS0 kernel BO VA ranges for group suspend buffers (outside 0x04000000 shared). */
#define MALI_AS0_SUSPEND_VA_BASE   0x05000000ULL
#define MALI_AS0_PROTM_VA_BASE     0x06000000ULL
#define MALI_AS0_BUFFER_SLOT_STRIDE 0x00100000ULL
#define MALI_AS0_BUFFER_MAX_BYTES  0x00100000U
#define MALI_AS0_BUFFER_MAX_PAGES  (MALI_AS0_BUFFER_MAX_BYTES / MALI_PAGE_SIZE)

typedef struct _MALI_MEM {
    PVOID              Va;
    UINT64             Pa;
    SIZE_T             Size;
    MEMORY_CACHING_TYPE Cache;
    PMDL               Mdl; /* non-NULL for scatter-gather MDL allocations */
} MALI_MEM;

typedef struct _MALI_SECTION {
    UINT32   Flags;
    UINT32   VaStart;
    UINT32   VaEnd;
    MALI_MEM Mem;
} MALI_SECTION;

typedef struct _MALI_VM_PT {
    MALI_MEM Page;
    struct _MALI_VM_PT *Next;
} MALI_VM_PT;

typedef struct _MALI_VM_MAPPING {
    BOOLEAN  Active;
    UINT32   BoHandle;
    UINT64   Va;
    UINT64   Size;
    UINT64   BoOffset;
} MALI_VM_MAPPING;

typedef struct _MALI_BO {
    BOOLEAN  Active;
    UINT32   Handle;
    UINT64   Size;
    UINT32   Flags;
    UINT32   PageCount;
    PMDL     Mdl;
    PVOID    UserVa;
    UINT32   PinCount;
    UINT32   Pad;
} MALI_BO;

typedef struct _MALI_VM {
    BOOLEAN  Active;
    BOOLEAN  Usable;
    BOOLEAN  Enabled;
    UINT8    Pad8;
    UINT32   Id;
    UINT32   Pad;
    MALI_VM_PT *Root;
    MALI_VM_PT *Tables;
    UINT64   UserVaRange;
    UINT64   KvaNext;
    UINT64   KvaEnd;
    MALI_VM_MAPPING *Mappings;
} MALI_VM;

typedef struct _MALI_GROUP_QUEUE {
    BOOLEAN  Active;
    UINT8    Priority;
    UINT8    DoorbellId;
    UINT32   RingSize;
    MALI_MEM RingMem;
    UINT64   RingGpuVa;
    UINT32   SharedOff;
    UINT32   SharedPages;
    UINT64   UserInVa;
    UINT64   UserOutVa;
    volatile MALI_CS_USER_INPUT  *UserIn;
    volatile MALI_CS_USER_OUTPUT *UserOut;
    volatile MALI_CS_INPUT       *CsIn;
    volatile MALI_CS_OUTPUT      *CsOut;
    UINT64   InsertPos;
    UINT64   SubmittedSeq;
    UINT64   CompletedSeq;
} MALI_GROUP_QUEUE;

typedef struct _MALI_GROUP {
    BOOLEAN  Active;
    BOOLEAN  Terminated;
    BOOLEAN  Timedout;
    UINT8    DoorbellId;
    UINT32   Slot;
    UINT32   VmId;
    UINT32   QueueCount;
    UINT32   FatalQueues;
    volatile MALI_CSG_INPUT  *CsgIn;
    volatile MALI_CSG_OUTPUT *CsgOut;
    volatile MALI_GLB_INPUT  *GlbIn;
    volatile MALI_GLB_OUTPUT *GlbOut;
    MALI_MEM SuspendMem;
    UINT64   SuspendGpuVa;
    UINT32   SuspendPages;
    MALI_MEM ProtmMem;
    UINT64   ProtmGpuVa;
    UINT32   ProtmPages;
    MALI_MEM SyncMem;
    UINT64   SyncGpuVa;
    MALI_GROUP_QUEUE Queues[MALI_UAPI_MAX_QUEUES];
} MALI_GROUP;

typedef struct _MALI_TILER_CHUNK {
    struct _MALI_TILER_CHUNK *Next;
    MALI_MEM Mem;
    UINT64 GpuVa;
} MALI_TILER_CHUNK;

typedef struct _MALI_TILER_HEAP {
    BOOLEAN Active;
    UINT32  Handle;
    UINT32  VmId;
    UINT32  ChunkSize;
    UINT32  MaxChunks;
    UINT32  TargetInFlight;
    UINT32  ChunkCount;
    MALI_MEM CtxMem;
    UINT64  CtxGpuVa;
    MALI_TILER_CHUNK *Head; /* newest chunk; chunks link newest -> oldest */
} MALI_TILER_HEAP;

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

    /* Phase 2B user API state */
    UINT64          SharedUsed[MALI_SHARED_MASK_WORDS];
    UINT32          SharedPageCount;
    BOOLEAN         SharedLayoutDone;
    UINT32          DoorbellMask; /* bit 0 reserved for CSF_GLB_DOORBELL_ID */
    MALI_BO         Bos[MALI_MAX_BOS];
    MALI_VM         Vms[MALI_MAX_VMS];
    MALI_GROUP      Groups[MALI_MAX_GROUPS];
    MALI_TILER_HEAP TilerHeaps[MALI_MAX_HEAPS];
} MTKMALI_DEV_EXT;

typedef struct _MTKMALI_CTRL_EXT {
    ULONG            Magic;
    MTKMALI_DEV_EXT *Ext;
} MTKMALI_CTRL_EXT;

#define MALI_CTRL_MAGIC 0x4D414C49U

static PDEVICE_OBJECT    gMaliCtlDevice = NULL;
static MTKMALI_CTRL_EXT *gMaliCtlExt = NULL;
#ifdef MTKMALI_WDDM
static PDRIVER_OBJECT    gMaliCtlDriver = NULL;
static PDRIVER_DISPATCH  gMaliPrevCreate = NULL;
static PDRIVER_DISPATCH  gMaliPrevClose = NULL;
static PDRIVER_DISPATCH  gMaliPrevCleanup = NULL;
static PDRIVER_DISPATCH  gMaliPrevIoctl = NULL;
#endif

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

static void mali_dcache_ivac_range(PVOID va, SIZE_T size)
{
    UINT_PTR start;
    UINT_PTR end;
    UINT_PTR p;

    if (va == NULL || size == 0) {
        return;
    }
    start = (UINT_PTR)va & ~(UINT_PTR)63U;
    end = (UINT_PTR)va + size;
    for (p = start; p < end; p += 64U) {
        __asm__ volatile("dc ivac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static void mali_dcache_cvac_range(PVOID va, SIZE_T size)
{
    UINT_PTR start;
    UINT_PTR end;
    UINT_PTR p;

    if (va == NULL || size == 0) {
        return;
    }
    start = (UINT_PTR)va & ~(UINT_PTR)63U;
    end = (UINT_PTR)va + size;
    for (p = start; p < end; p += 64U) {
        __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static void mali_mem_invalidate(MALI_MEM *mem)
{
    if (mem == NULL || mem->Va == NULL) {
        return;
    }
    if (mem->Cache == MmCached) {
        mali_dcache_ivac_range(mem->Va, mem->Size);
    }
    dsb_sy();
}

static void mali_mem_clean(MALI_MEM *mem)
{
    if (mem == NULL || mem->Va == NULL) {
        return;
    }
    dsb_sy();
    if (mem->Cache == MmCached) {
        mali_dcache_cvac_range(mem->Va, mem->Size);
    }
    dsb_sy();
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
        mali_dcache_ivac_range((PVOID)((UINT_PTR)ptr & ~(UINT_PTR)63U), 64U);
    } else {
        dmb_sy();
    }
    return *ptr;
}

static void mali_sh_wr32(MTKMALI_DEV_EXT *ext, volatile UINT32 *ptr, UINT32 val)
{
    *ptr = val;
    if (ext->Shared != NULL && ext->Shared->Mem.Cache == MmCached) {
        mali_dcache_cvac_range((PVOID)((UINT_PTR)ptr & ~(UINT_PTR)63U), 64U);
    } else {
        dsb_sy();
    }
}

static void mali_sh_wr64(MTKMALI_DEV_EXT *ext, volatile UINT64 *ptr, UINT64 val)
{
    *ptr = val;
    if (ext->Shared != NULL && ext->Shared->Mem.Cache == MmCached) {
        mali_dcache_cvac_range((PVOID)((UINT_PTR)ptr & ~(UINT_PTR)63U), 64U);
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

static BOOLEAN mali_pt_unmap(MTKMALI_DEV_EXT *ext, UINT64 va)
{
    UINT64 *table = ext->PtRootVa;
    UINT32 level;

    if (table == NULL || (va & (MALI_PAGE_SIZE - 1U)) != 0) {
        return FALSE;
    }
    for (level = 0; level < 3U; level++) {
        UINT32 index = (UINT32)((va >> (39U - 9U * level)) & 0x1FFU);
        UINT64 entry = table[index];
        if ((entry & 1ULL) == 0ULL) {
            return TRUE; /* already unmapped */
        }
        if ((entry & 3ULL) != MALI_PTE_TABLE) {
            return FALSE;
        }
        table = mali_pt_lookup(ext, entry & MALI_PAGE_MASK);
        if (table == NULL) {
            return FALSE;
        }
    }
    table[(va >> 12) & 0x1FFU] = 0ULL;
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

/* ---- Phase 2B UAPI helpers ---- */

#define MALI_UAPI_TAG 'ILMU'

static void mali_sleep_ms(UINT32 ms)
{
    LARGE_INTEGER interval;
    interval.QuadPart = -(LONGLONG)((UINT64)ms * 10000ULL);
    KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

static UINT32 mali_popcount64(UINT64 v)
{
    UINT32 n = 0;
    while (v != 0) {
        v &= (v - 1ULL);
        n++;
    }
    return n;
}

static UINT32 mali_as_off(UINT32 as, UINT32 off)
{
    return REG_AS_BASE + as * REG_AS_STRIDE + off;
}

static UINT64 mali_as_transcfg(MTKMALI_DEV_EXT *ext)
{
    return (2ULL << 24) | /* PTW_MEMATTR WB */
           (1ULL << 30) | /* PTW_RA */
           6ULL |         /* AARCH64 4K */
           (((UINT64)(55U - ext->VaBits) & 0x3FULL) << 6);
}

static BOOLEAN mali_as_wait_idle(MTKMALI_DEV_EXT *ext, UINT32 as, UINT32 iters)
{
    UINT32 i;
    for (i = 0; i < iters; i++) {
        if ((mali_rd32(ext, mali_as_off(as, REG_AS_OFF_STATUS)) & AS_STATUS_ACTIVE) == 0) {
            return TRUE;
        }
        KeStallExecutionProcessor(10);
    }
    return FALSE;
}

static BOOLEAN mali_as_send_cmd(MTKMALI_DEV_EXT *ext, UINT32 as, UINT32 cmd)
{
    if (!mali_as_wait_idle(ext, as, 10000U)) {
        return FALSE;
    }
    mali_wr32(ext, mali_as_off(as, REG_AS_OFF_COMMAND), cmd);
    dsb_sy();
    return mali_as_wait_idle(ext, as, 10000U);
}

static BOOLEAN mali_as_send_update(MTKMALI_DEV_EXT *ext, UINT32 as)
{
    return mali_as_send_cmd(ext, as, AS_COMMAND_UPDATE);
}

static BOOLEAN mali_as0_update_safe(MTKMALI_DEV_EXT *ext, const char *what)
{
    UINT32 fault;
    char b[384];
    char *p;

    if (ext == NULL || ext->GpuBase == NULL) {
        return FALSE;
    }
    mali_flush_cached_allocs(ext);
    dsb_sy();
    mali_wr32(ext, REG_MMU_INT_CLEAR, (1U << 0) | (1U << 16));
    if (!mali_as_send_update(ext, 0U)) {
        p = b;
        p = mali_str(p, "mtkmali: UAPI AS0 ");
        p = mali_str(p, what);
        p = mali_str(p, " UPDATE timeout status=");
        p = mali_hex32(p, mali_rd32(ext, REG_AS0_STATUS));
        p = mali_str(p, "\r\n");
        mali_log_line(b);
        return FALSE;
    }
    fault = mali_rd32(ext, REG_AS0_FAULTSTATUS);
    if (fault != 0U) {
        p = b;
        p = mali_str(p, "mtkmali: UAPI AS0 ");
        p = mali_str(p, what);
        p = mali_str(p, " FAULT status=");
        p = mali_hex32(p, fault);
        p = mali_str(p, " addr=");
        p = mali_hex64(p, mali_rd64(ext, REG_AS0_FAULTADDRESS));
        p = mali_str(p, "\r\n");
        mali_log_line(b);
        return FALSE;
    }
    return TRUE;
}

static BOOLEAN mali_as0_map_buffer(MTKMALI_DEV_EXT *ext, UINT64 va, MALI_MEM *mem,
                                   UINT32 pages, const char *what)
{
    UINT64 leaf;
    UINT32 i;
    char b[320];
    char *p;

    if (ext == NULL || mem == NULL || mem->Va == NULL || pages == 0U ||
        (mem->Size < (SIZE_T)pages * MALI_PAGE_SIZE)) {
        return FALSE;
    }
    leaf = MALI_PTE_PAGE | MALI_PTE_AF | MALI_PTE_NG | MALI_PTE_SH_OS |
           MALI_PTE_AP_UNPRIV | MALI_PTE_XN;
    for (i = 0; i < pages; i++) {
        UINT64 pa = mem->Pa + (UINT64)i * MALI_PAGE_SIZE;
        if (!mali_pt_map(ext, va + (UINT64)i * MALI_PAGE_SIZE, pa, leaf)) {
            UINT32 j;
            for (j = 0; j < i; j++) {
                (void)mali_pt_unmap(ext, va + (UINT64)j * MALI_PAGE_SIZE);
            }
            p = b;
            p = mali_str(p, "mtkmali: UAPI AS0 ");
            p = mali_str(p, what);
            p = mali_str(p, " map FAIL va=");
            p = mali_hex64(p, va);
            p = mali_str(p, " page=");
            p = mali_dec(p, i);
            p = mali_str(p, "\r\n");
            mali_log_line(b);
            return FALSE;
        }
    }
    if (!mali_as0_update_safe(ext, what)) {
        UINT32 j;
        for (j = 0; j < pages; j++) {
            (void)mali_pt_unmap(ext, va + (UINT64)j * MALI_PAGE_SIZE);
        }
        return FALSE;
    }
    p = b;
    p = mali_str(p, "mtkmali: UAPI AS0 ");
    p = mali_str(p, what);
    p = mali_str(p, " mapped va=");
    p = mali_hex64(p, va);
    p = mali_str(p, " pages=");
    p = mali_dec(p, pages);
    p = mali_str(p, " pa=");
    p = mali_hex64(p, mem->Pa);
    p = mali_str(p, "\r\n");
    mali_log_line(b);
    return TRUE;
}

static BOOLEAN mali_as0_unmap_buffer(MTKMALI_DEV_EXT *ext, UINT64 va, UINT32 pages)
{
    UINT32 i;
    if (pages == 0U || va == 0ULL) {
        return TRUE;
    }
    for (i = 0; i < pages; i++) {
        if (!mali_pt_unmap(ext, va + (UINT64)i * MALI_PAGE_SIZE)) {
            return FALSE;
        }
    }
    return mali_as0_update_safe(ext, "unmap");
}

/* ---- shared section page allocator ---- */

static PVOID mali_shared_ptr(MTKMALI_DEV_EXT *ext, UINT64 va, SIZE_T size)
{
    UINT64 start;
    UINT64 end;
    UINT64 off;

    if (ext->Shared == NULL || ext->Shared->Mem.Va == NULL) {
        return NULL;
    }
    start = ext->Shared->VaStart;
    end = ext->Shared->VaEnd;
    if (va < start || va >= end || size == 0 || size > end - va) {
        return NULL;
    }
    off = va - start;
    if (off > ext->Shared->Mem.Size || size > ext->Shared->Mem.Size - off) {
        return NULL;
    }
    return (PVOID)((UINT8 *)ext->Shared->Mem.Va + off);
}

static void mali_shared_mark_range(MTKMALI_DEV_EXT *ext, UINT64 va, SIZE_T size)
{
    UINT64 start;
    UINT64 end;
    UINT64 off;
    UINT32 first;
    UINT32 last;
    UINT32 p;

    if (ext->Shared == NULL || size == 0 || ext->SharedPageCount == 0) {
        return;
    }
    start = ext->Shared->VaStart;
    end = ext->Shared->VaEnd;
    if (va < start || va >= end) {
        return;
    }
    if (size > end - va) {
        size = (SIZE_T)(end - va);
    }
    off = va - start;
    first = (UINT32)(off >> 12);
    last = (UINT32)((off + (UINT64)size - 1ULL) >> 12);
    if (last >= ext->SharedPageCount) {
        last = ext->SharedPageCount - 1U;
    }
    for (p = first; p <= last && p < MALI_MAX_SHARED_PAGES; p++) {
        ext->SharedUsed[p >> 6] |= (1ULL << (p & 63U));
    }
}

static UINT32 mali_shared_free_count(MTKMALI_DEV_EXT *ext)
{
    UINT32 p;
    UINT32 free_count = 0;
    for (p = 0; p < ext->SharedPageCount && p < MALI_MAX_SHARED_PAGES; p++) {
        if ((ext->SharedUsed[p >> 6] & (1ULL << (p & 63U))) == 0) {
            free_count++;
        }
    }
    return free_count;
}

static BOOLEAN mali_shared_layout_init(MTKMALI_DEV_EXT *ext)
{
    MALI_GLB_CONTROL *glb;
    UINT32 group_num;
    UINT32 group_stride;
    UINT32 g;
    char b[384];
    char *p;

    if (ext->SharedLayoutDone) {
        return TRUE;
    }
    if (ext->Shared == NULL || ext->Shared->Mem.Va == NULL) {
        return FALSE;
    }
    {
        UINT64 span = (UINT64)ext->Shared->VaEnd - ext->Shared->VaStart;
        UINT32 pages = (UINT32)(span >> 12);
        if (pages == 0 || pages > MALI_MAX_SHARED_PAGES) {
            mali_log_line("mtkmali: UAPI shared layout invalid page count\r\n");
            return FALSE;
        }
        ext->SharedPageCount = pages;
        mali_zero(ext->SharedUsed, sizeof(ext->SharedUsed));
    }

    mali_shared_mark_range(ext, ext->Shared->VaStart, 0x1000U); /* GLB control */
    mali_shared_mark_range(ext, (UINT64)ext->Shared->VaStart + MALI_CSF_GROUP_CONTROL_OFFSET, 0x1000U);
    mali_mem_invalidate(&ext->Shared->Mem);

    glb = (MALI_GLB_CONTROL *)ext->Shared->Mem.Va;
    group_num = glb->GroupNum;
    group_stride = glb->GroupStride;
    if (group_num == 0U || group_num > 32U || group_stride < sizeof(MALI_CSG_CONTROL)) {
        mali_log_line("mtkmali: UAPI shared layout invalid GLB group geometry\r\n");
        return FALSE;
    }
    mali_shared_mark_range(ext, (UINT64)glb->InputVa, sizeof(MALI_GLB_INPUT));
    mali_shared_mark_range(ext, (UINT64)glb->OutputVa, sizeof(MALI_GLB_OUTPUT));

    for (g = 0; g < group_num; g++) {
        UINT64 csg_ctl_va = (UINT64)ext->Shared->VaStart + MALI_CSF_GROUP_CONTROL_OFFSET +
                            (UINT64)g * group_stride;
        volatile MALI_CSG_CONTROL *csg_ctl =
            (volatile MALI_CSG_CONTROL *)mali_shared_ptr(ext, csg_ctl_va, sizeof(MALI_CSG_CONTROL));
        UINT32 stream_num;
        UINT32 stream_stride;
        UINT32 s;

        if (csg_ctl == NULL) {
            mali_log_line("mtkmali: UAPI shared layout CSG control outside section\r\n");
            return FALSE;
        }
        mali_shared_mark_range(ext, csg_ctl_va, sizeof(MALI_CSG_CONTROL));
        mali_shared_mark_range(ext, (UINT64)csg_ctl->InputVa, sizeof(MALI_CSG_INPUT));
        mali_shared_mark_range(ext, (UINT64)csg_ctl->OutputVa, sizeof(MALI_CSG_OUTPUT));
        stream_num = csg_ctl->StreamNum;
        stream_stride = csg_ctl->StreamStride;
        if (stream_num == 0U || stream_num > 64U || stream_stride < sizeof(MALI_CS_CONTROL)) {
            mali_log_line("mtkmali: UAPI shared layout invalid CS geometry\r\n");
            return FALSE;
        }
        for (s = 0; s < stream_num; s++) {
            UINT64 cs_ctl_va = csg_ctl_va + MALI_CSF_STREAM_CONTROL_OFFSET +
                               (UINT64)s * stream_stride;
            volatile MALI_CS_CONTROL *cs_ctl =
                (volatile MALI_CS_CONTROL *)mali_shared_ptr(ext, cs_ctl_va, sizeof(MALI_CS_CONTROL));
            if (cs_ctl == NULL) {
                mali_log_line("mtkmali: UAPI shared layout CS control outside section\r\n");
                return FALSE;
            }
            mali_shared_mark_range(ext, cs_ctl_va, sizeof(MALI_CS_CONTROL));
            mali_shared_mark_range(ext, (UINT64)cs_ctl->InputVa, sizeof(MALI_CS_INPUT));
            mali_shared_mark_range(ext, (UINT64)cs_ctl->OutputVa, sizeof(MALI_CS_OUTPUT));
        }
    }

    ext->SharedLayoutDone = TRUE;
    p = b;
    p = mali_str(p, "mtkmali: UAPI shared layout pages=");
    p = mali_dec(p, ext->SharedPageCount);
    p = mali_str(p, " free=");
    p = mali_dec(p, mali_shared_free_count(ext));
    p = mali_str(p, " groups=");
    p = mali_dec(p, group_num);
    p = mali_str(p, " stride=");
    p = mali_hex32(p, group_stride);
    p = mali_str(p, "\r\n");
    mali_log_line(b);
    return TRUE;
}

static BOOLEAN mali_shared_alloc_pages(MTKMALI_DEV_EXT *ext, UINT32 count, UINT32 *out_off)
{
    UINT32 start;
    UINT32 k;
    UINT32 chosen = 0xFFFFFFFFU;
    char b[256];
    char *p;

    if (count == 0U || out_off == NULL || !mali_shared_layout_init(ext)) {
        return FALSE;
    }
    for (start = 0; start + count <= ext->SharedPageCount && start + count <= MALI_MAX_SHARED_PAGES; start++) {
        BOOLEAN ok = TRUE;
        for (k = 0; k < count; k++) {
            UINT32 page = start + k;
            if ((ext->SharedUsed[page >> 6] & (1ULL << (page & 63U))) != 0) {
                ok = FALSE;
                break;
            }
        }
        if (ok) {
            chosen = start;
            break;
        }
    }
    if (chosen == 0xFFFFFFFFU) {
        p = b;
        p = mali_str(p, "mtkmali: UAPI shared alloc FAIL pages=");
        p = mali_dec(p, count);
        p = mali_str(p, " free=");
        p = mali_dec(p, mali_shared_free_count(ext));
        p = mali_str(p, "\r\n");
        mali_log_line(b);
        return FALSE;
    }
    for (k = 0; k < count; k++) {
        UINT32 page = chosen + k;
        ext->SharedUsed[page >> 6] |= (1ULL << (page & 63U));
    }
    *out_off = chosen * MALI_PAGE_SIZE;
    if ((UINT64)*out_off + (UINT64)count * MALI_PAGE_SIZE <= ext->Shared->Mem.Size) {
        mali_zero((UINT8 *)ext->Shared->Mem.Va + *out_off, (SIZE_T)count * MALI_PAGE_SIZE);
        mali_mem_clean(&ext->Shared->Mem);
    }
    return TRUE;
}

static void mali_shared_free_pages(MTKMALI_DEV_EXT *ext, UINT32 off, UINT32 count)
{
    UINT32 first;
    UINT32 k;
    if (ext == NULL || count == 0U || ext->SharedPageCount == 0) {
        return;
    }
    first = off >> 12;
    for (k = 0; k < count; k++) {
        UINT32 page = first + k;
        if (page < ext->SharedPageCount && page < MALI_MAX_SHARED_PAGES) {
            ext->SharedUsed[page >> 6] &= ~(1ULL << (page & 63U));
        }
    }
}

/* ---- kernel contiguous helpers for user objects ---- */

static BOOLEAN mali_kmem_alloc(SIZE_T size, MALI_MEM *out)
{
    static const MEMORY_CACHING_TYPE cache_order[3] = {
        MmWriteCombined, MmNonCached, MmCached
    };
    SIZE_T alloc_size;
    PHYSICAL_ADDRESS low;
    PHYSICAL_ADDRESS high;
    PHYSICAL_ADDRESS boundary;
    UINT32 ci;

    if (out == NULL) {
        return FALSE;
    }
    mali_zero(out, sizeof(*out));
    alloc_size = (size + MALI_PAGE_SIZE - 1U) & ~(SIZE_T)(MALI_PAGE_SIZE - 1U);
    if (alloc_size == 0) {
        alloc_size = MALI_PAGE_SIZE;
    }
    low.QuadPart = 0;
    high.QuadPart = 0x000000FFFFFFFFFFULL;
    boundary.QuadPart = 0;
    for (ci = 0; ci < 3U; ci++) {
        PVOID va = MmAllocateContiguousMemorySpecifyCache(
                       alloc_size, low, high, boundary, cache_order[ci]);
        PHYSICAL_ADDRESS pa;
        if (va == NULL) {
            continue;
        }
        pa = MmGetPhysicalAddress(va);
        if (pa.QuadPart == 0 || (pa.QuadPart & (MALI_PAGE_SIZE - 1U)) != 0 ||
            ((UINT64)pa.QuadPart >> 40) != 0) {
            MmFreeContiguousMemory(va);
            continue;
        }
        mali_zero(va, alloc_size);
        out->Va = va;
        out->Pa = (UINT64)pa.QuadPart;
        out->Size = alloc_size;
        out->Cache = cache_order[ci];
        dsb_sy();
        if (out->Cache == MmCached) {
            mali_dcache_cvac_range(va, alloc_size);
        }
        return TRUE;
    }
    return FALSE;
}

static void mali_kmem_free(MALI_MEM *mem)
{
    if (mem != NULL && mem->Va != NULL) {
        MmFreeContiguousMemory(mem->Va);
        mem->Va = NULL;
        mem->Pa = 0;
        mem->Size = 0;
        mem->Cache = MmNonCached;
        mem->Mdl = NULL;
    }
}

/* Scatter-gather page allocation for tiler heap chunks (2 MiB chunks need
 * not be physically contiguous; each 4 KiB page is mapped into the VM). */
static BOOLEAN mali_pages_alloc(SIZE_T size, MALI_MEM *out)
{
    SIZE_T alloc_size;
    PHYSICAL_ADDRESS low;
    PHYSICAL_ADDRESS high;
    PHYSICAL_ADDRESS skip;
    PMDL mdl;
    PVOID va;

    if (out == NULL) {
        return FALSE;
    }
    mali_zero(out, sizeof(*out));
    alloc_size = (size + MALI_PAGE_SIZE - 1U) & ~(SIZE_T)(MALI_PAGE_SIZE - 1U);
    if (alloc_size == 0) {
        alloc_size = MALI_PAGE_SIZE;
    }
    low.QuadPart = 0;
    high.QuadPart = 0x000000FFFFFFFFFFULL;
    skip.QuadPart = 0;
    mdl = MmAllocatePagesForMdlEx(low, high, skip, alloc_size, MmCached, 0);
    if (mdl == NULL || mdl->ByteCount < (ULONG)alloc_size) {
        if (mdl != NULL) {
            MmFreePagesFromMdl(mdl);
            IoFreeMdl(mdl);
        }
        return FALSE;
    }
    va = MmMapLockedPagesSpecifyCache(mdl, KernelMode, MmCached, NULL, FALSE,
                                      MALI_NORMAL_PAGE_PRIORITY);
    if (va == NULL) {
        MmFreePagesFromMdl(mdl);
        IoFreeMdl(mdl);
        return FALSE;
    }
    mali_zero(va, alloc_size);
    out->Va = va;
    out->Pa = 0;
    out->Size = alloc_size;
    out->Cache = MmCached;
    out->Mdl = mdl;
    mali_mem_clean(out);
    return TRUE;
}

static void mali_pages_free(MALI_MEM *mem)
{
    if (mem == NULL) {
        return;
    }
    if (mem->Mdl != NULL) {
        if (mem->Va != NULL) {
            MmUnmapLockedPages(mem->Va, mem->Mdl);
        }
        MmFreePagesFromMdl(mem->Mdl);
        IoFreeMdl(mem->Mdl);
    }
    mali_zero(mem, sizeof(*mem));
}

/* ---- BO / MDL management ---- */

static MALI_BO *mali_bo_get(MTKMALI_DEV_EXT *ext, UINT32 handle)
{
    MALI_BO *bo;
    if (handle < 1U || handle > MALI_MAX_BOS) {
        return NULL;
    }
    bo = &ext->Bos[handle - 1U];
    return bo->Active ? bo : NULL;
}

static BOOLEAN mali_bo_page_pa(MALI_BO *bo, UINT32 page_index, UINT64 *out_pa)
{
    PPFN_NUMBER pfns;
    UINT64 pa;

    if (bo == NULL || bo->Mdl == NULL || page_index >= bo->PageCount || out_pa == NULL) {
        return FALSE;
    }
    pfns = MALI_MDL_PFN_ARRAY(bo->Mdl);
    pa = ((UINT64)pfns[page_index]) << 12;
    if (pa == 0 || (pa & (MALI_PAGE_SIZE - 1U)) != 0 || (pa >> 40) != 0) {
        return FALSE;
    }
    *out_pa = pa;
    return TRUE;
}

static NTSTATUS mali_uapi_bo_create(MTKMALI_DEV_EXT *ext, MTKMALI_BO_CREATE *req)
{
    UINT32 idx;
    UINT32 i;
    UINT64 alloc_size;
    MALI_BO *bo;
    PMDL mdl;
    PHYSICAL_ADDRESS low;
    PHYSICAL_ADDRESS high;
    PHYSICAL_ADDRESS skip;
    char b[320];
    char *p;

    if (req == NULL || req->size == 0 || req->size > (256ULL << 20) ||
        (req->flags & ~(MTKMALI_BO_NO_MMAP | MTKMALI_BO_WB_MMAP)) != 0) {
        return STATUS_INVALID_PARAMETER;
    }
    alloc_size = (req->size + MALI_PAGE_SIZE - 1ULL) & ~(UINT64)(MALI_PAGE_SIZE - 1U);
    if (alloc_size == 0 || alloc_size > (256ULL << 20)) {
        return STATUS_INVALID_PARAMETER;
    }
    for (idx = 0; idx < MALI_MAX_BOS; idx++) {
        if (!ext->Bos[idx].Active) {
            break;
        }
    }
    if (idx == MALI_MAX_BOS) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    low.QuadPart = 0;
    high.QuadPart = 0x000000FFFFFFFFFFULL;
    skip.QuadPart = 0;
    mdl = MmAllocatePagesForMdlEx(low, high, skip, (SIZE_T)alloc_size, MmNonCached, 0);
    if (mdl == NULL || mdl->ByteCount < (ULONG)alloc_size) {
        if (mdl != NULL) {
            MmFreePagesFromMdl(mdl);
            IoFreeMdl(mdl);
        }
        mali_log_line("mtkmali: UAPI BO_CREATE FAIL MDL allocation\r\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    bo = &ext->Bos[idx];
    mali_zero(bo, sizeof(*bo));
    bo->Active = TRUE;
    bo->Handle = idx + 1U;
    bo->Size = alloc_size;
    bo->Flags = req->flags;
    bo->Mdl = mdl;
    bo->PageCount = (UINT32)(alloc_size >> 12);
    for (i = 0; i < bo->PageCount; i++) {
        UINT64 pa = 0;
        if (!mali_bo_page_pa(bo, i, &pa)) {
            MmFreePagesFromMdl(mdl);
            IoFreeMdl(mdl);
            mali_zero(bo, sizeof(*bo));
            mali_log_line("mtkmali: UAPI BO_CREATE FAIL invalid PFN\r\n");
            return STATUS_DEVICE_DATA_ERROR;
        }
    }

    req->size = alloc_size;
    req->handle = bo->Handle;
    p = b;
    p = mali_str(p, "mtkmali: UAPI BO_CREATE handle=");
    p = mali_dec(p, bo->Handle);
    p = mali_str(p, " size=");
    p = mali_dec(p, (UINT32)alloc_size);
    p = mali_str(p, " pages=");
    p = mali_dec(p, bo->PageCount);
    p = mali_str(p, " flags=");
    p = mali_hex32(p, req->flags);
    p = mali_str(p, "\r\n");
    mali_log_line(b);
    return STATUS_SUCCESS;
}

static NTSTATUS mali_uapi_bo_mmap_offset(MTKMALI_DEV_EXT *ext, MTKMALI_BO_MMAP_OFFSET *req)
{
    MALI_BO *bo;
    char b[320];
    char *p;

    if (req == NULL || req->flags != 0) {
        return STATUS_INVALID_PARAMETER;
    }
    bo = mali_bo_get(ext, req->handle);
    if (bo == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if ((bo->Flags & MTKMALI_BO_NO_MMAP) != 0) {
        return MALI_STATUS_INVALID_DEVICE_STATE;
    }
    if (bo->UserVa == NULL) {
        PVOID uva = MmMapLockedPagesSpecifyCache(
                        bo->Mdl, UserMode, MmNonCached, NULL, FALSE,
                        MALI_NORMAL_PAGE_PRIORITY);
        if (uva == NULL) {
            mali_log_line("mtkmali: UAPI BO_MMAP FAIL MmMapLockedPagesSpecifyCache\r\n");
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        bo->UserVa = uva;
    }
    req->offset = (UINT64)(UINT_PTR)bo->UserVa;
    req->user_va = req->offset;
    req->size = bo->Size;
    p = b;
    p = mali_str(p, "mtkmali: UAPI BO_MMAP handle=");
    p = mali_dec(p, bo->Handle);
    p = mali_str(p, " user_va=");
    p = mali_hex64(p, req->user_va);
    p = mali_str(p, " size=");
    p = mali_dec(p, (UINT32)bo->Size);
    p = mali_str(p, "\r\n");
    mali_log_line(b);
    return STATUS_SUCCESS;
}

static BOOLEAN mali_vm_pt_unmap_page(MALI_VM *vm, UINT64 va);
static BOOLEAN mali_vm_program_as(MTKMALI_DEV_EXT *ext, MALI_VM *vm);

static NTSTATUS mali_uapi_bo_destroy(MTKMALI_DEV_EXT *ext, MTKMALI_BO_DESTROY *req)
{
    MALI_BO *bo;
    UINT32 vm_i;

    if (req == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    bo = mali_bo_get(ext, req->handle);
    if (bo == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    /* PanVK may destroy a BO while a duplicated ring mapping still exists
     * (for example after tearing down a queue). Revoke any residual VM
     * mappings and page-table entries for this BO instead of leaking the
     * handle or failing BO_DESTROY. */
    for (vm_i = 0; vm_i < MALI_MAX_VMS; vm_i++) {
        MALI_VM *vm = &ext->Vms[vm_i];
        BOOLEAN dirty = FALSE;
        UINT32 m;
        if (!vm->Active || vm->Mappings == NULL) {
            continue;
        }
        for (m = 0; m < MALI_MAX_VM_MAPPINGS; m++) {
            MALI_VM_MAPPING *map = &vm->Mappings[m];
            UINT64 off;
            if (!map->Active || map->BoHandle != bo->Handle) {
                continue;
            }
            for (off = 0; off < map->Size; off += MALI_PAGE_SIZE) {
                (void)mali_vm_pt_unmap_page(vm, map->Va + off);
            }
            map->Active = FALSE;
            dirty = TRUE;
        }
        if (dirty && vm->Usable) {
            if (!mali_vm_program_as(ext, vm)) {
                vm->Usable = FALSE;
            }
        }
    }
    bo->PinCount = 0U;
    if (bo->Mdl != NULL) {
        if (bo->UserVa != NULL) {
            MmUnmapLockedPages(bo->UserVa, bo->Mdl);
            bo->UserVa = NULL;
        }
        MmFreePagesFromMdl(bo->Mdl);
        IoFreeMdl(bo->Mdl);
        bo->Mdl = NULL;
    }
    mali_zero(bo, sizeof(*bo));
    return STATUS_SUCCESS;
}

static NTSTATUS mali_uapi_bo_sync(MTKMALI_DEV_EXT *ext, MTKMALI_BO_SYNC *req)
{
    MALI_BO *bo;
    if (req == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    bo = mali_bo_get(ext, req->handle);
    if (bo == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    /* User mappings are MmNonCached, so no CPU cache maintenance is required. */
    dsb_sy();
    return STATUS_SUCCESS;
}

/* ---- user VM / 4K LPAE page tables ---- */

static MALI_VM *mali_vm_get(MTKMALI_DEV_EXT *ext, UINT32 id)
{
    MALI_VM *vm;
    if (id < 1U || id > MALI_MAX_VMS) {
        return NULL;
    }
    vm = &ext->Vms[id - 1U];
    return vm->Active ? vm : NULL;
}

static void mali_vm_pt_clean(MALI_VM_PT *pt)
{
    if (pt == NULL || pt->Page.Va == NULL) {
        return;
    }
    if (pt->Page.Cache == MmCached) {
        mali_dcache_cvac_range(pt->Page.Va, MALI_PAGE_SIZE);
    } else {
        dsb_sy();
    }
}

static MALI_VM_PT *mali_vm_pt_new(MALI_VM *vm)
{
    MALI_VM_PT *pt;
    if (vm == NULL) {
        return NULL;
    }
    pt = (MALI_VM_PT *)ExAllocatePoolWithTag(NonPagedPoolNx, sizeof(*pt), MALI_UAPI_TAG);
    if (pt == NULL) {
        return NULL;
    }
    mali_zero(pt, sizeof(*pt));
    if (!mali_kmem_alloc(MALI_PAGE_SIZE, &pt->Page)) {
        ExFreePoolWithTag(pt, MALI_UAPI_TAG);
        return NULL;
    }
    pt->Next = vm->Tables;
    vm->Tables = pt;
    return pt;
}

static MALI_VM_PT *mali_vm_pt_find(MALI_VM *vm, UINT64 pa)
{
    MALI_VM_PT *pt;
    for (pt = vm->Tables; pt != NULL; pt = pt->Next) {
        if (pt->Page.Pa == pa) {
            return pt;
        }
    }
    return NULL;
}

static BOOLEAN mali_vm_pt_map_page(MALI_VM *vm, UINT64 va, UINT64 pa, UINT64 attrs)
{
    MALI_VM_PT *pt;
    UINT32 level;

    if (vm == NULL || vm->Root == NULL || (va & (MALI_PAGE_SIZE - 1U)) != 0 ||
        (pa & (MALI_PAGE_SIZE - 1U)) != 0 || va >= MALI_VM_FULL_VA || (pa >> 40) != 0) {
        return FALSE;
    }
    pt = vm->Root;
    for (level = 0; level < 3U; level++) {
        UINT32 shift = 39U - 9U * level;
        UINT32 idx = (UINT32)((va >> shift) & 0x1FFU);
        UINT64 *entry = ((UINT64 *)pt->Page.Va) + idx;
        UINT64 cur = *entry;

        if ((cur & 3ULL) == 0ULL) {
            MALI_VM_PT *child = mali_vm_pt_new(vm);
            if (child == NULL) {
                return FALSE;
            }
            *entry = (child->Page.Pa & MALI_PAGE_MASK) | MALI_PTE_TABLE | MALI_PTE_AF;
            mali_vm_pt_clean(pt);
            pt = child;
        } else if ((cur & 3ULL) == MALI_PTE_TABLE) {
            MALI_VM_PT *child = mali_vm_pt_find(vm, cur & MALI_PAGE_MASK);
            if (child == NULL) {
                return FALSE;
            }
            pt = child;
        } else {
            return FALSE;
        }
    }
    {
        UINT32 idx = (UINT32)((va >> 12) & 0x1FFU);
        UINT64 *leaf = ((UINT64 *)pt->Page.Va) + idx;
        if (*leaf != 0ULL) {
            return FALSE;
        }
        *leaf = (pa & MALI_PAGE_MASK) | attrs;
        mali_vm_pt_clean(pt);
    }
    return TRUE;
}

static BOOLEAN mali_vm_pt_unmap_page(MALI_VM *vm, UINT64 va)
{
    MALI_VM_PT *pt;
    UINT32 level;

    if (vm == NULL || vm->Root == NULL || (va & (MALI_PAGE_SIZE - 1U)) != 0 ||
        va >= MALI_VM_FULL_VA) {
        return FALSE;
    }
    pt = vm->Root;
    for (level = 0; level < 3U; level++) {
        UINT32 shift = 39U - 9U * level;
        UINT32 idx = (UINT32)((va >> shift) & 0x1FFU);
        UINT64 cur = ((UINT64 *)pt->Page.Va)[idx];
        if ((cur & 3ULL) != MALI_PTE_TABLE) {
            return TRUE; /* already unmapped */
        }
        pt = mali_vm_pt_find(vm, cur & MALI_PAGE_MASK);
        if (pt == NULL) {
            return FALSE;
        }
    }
    {
        UINT32 idx = (UINT32)((va >> 12) & 0x1FFU);
        UINT64 *leaf = ((UINT64 *)pt->Page.Va) + idx;
        if (*leaf != 0ULL) {
            *leaf = 0ULL;
            mali_vm_pt_clean(pt);
        }
    }
    return TRUE;
}

static UINT64 mali_vm_leaf_attrs(UINT32 op_flags)
{
    BOOLEAN cached = ((op_flags & MTKMALI_VM_BIND_MAP_UNCACHED) == 0) ? TRUE : FALSE;
    UINT64 idx = cached ? MALI_AS_MEMATTR_WB_INDEX : MALI_AS_MEMATTR_NC_INDEX;
    UINT64 attrs = MALI_PTE_PAGE | MALI_PTE_AF | MALI_PTE_NG |
                   (cached ? MALI_PTE_SH_IS : MALI_PTE_SH_OS) |
                   ((UINT64)idx << 2);
    if ((op_flags & MTKMALI_VM_BIND_MAP_READONLY) != 0) {
        attrs |= MALI_PTE_AP_UNPRIV | MALI_PTE_AP_RDONLY;
    } else {
        attrs |= MALI_PTE_AP_UNPRIV;
    }
    if ((op_flags & MTKMALI_VM_BIND_MAP_NOEXEC) != 0) {
        attrs |= MALI_PTE_XN;
    }
    return attrs;
}

static BOOLEAN mali_vm_program_as(MTKMALI_DEV_EXT *ext, MALI_VM *vm)
{
    UINT32 as;
    UINT64 transcfg;
    UINT32 fault;
    BOOLEAN enable;
    char b[384];
    char *p;

    if (ext == NULL || vm == NULL || vm->Root == NULL) {
        return FALSE;
    }
    as = vm->Id;
    transcfg = mali_as_transcfg(ext);
    enable = vm->Enabled ? FALSE : TRUE;
    mali_wr32(ext, REG_MMU_INT_CLEAR, (1U << as) | (1U << (as + 16U)));
    /*
     * Mirror the proven Pearl/Mali sequence: after PTE edits, lock the whole
     * VA space and issue FLUSH_MEM so the live MMU drops cached translations.
     * Only initial enable reprograms the AS configuration and sends UPDATE.
     */
    mali_wr64(ext, mali_as_off(as, REG_AS_OFF_LOCKADDR), 63ULL);
    dsb_sy();
    if (!mali_as_send_cmd(ext, as, AS_COMMAND_LOCK) ||
        !mali_as_send_cmd(ext, as, AS_COMMAND_FLUSH_MEM)) {
        p = b;
        p = mali_str(p, "mtkmali: UAPI AS");
        p = mali_dec(p, as);
        p = mali_str(p, enable ? " enable FLUSH timeout status=" : " FLUSH timeout status=");
        p = mali_hex32(p, mali_rd32(ext, mali_as_off(as, REG_AS_OFF_STATUS)));
        p = mali_str(p, "\r\n");
        mali_log_line(b);
        return FALSE;
    }
    if (enable) {
        mali_wr64(ext, mali_as_off(as, REG_AS_OFF_TRANSTAB), vm->Root->Page.Pa);
        mali_wr64(ext, mali_as_off(as, REG_AS_OFF_MEMATTR), MALI_MEMATTR_NONCOHERENT);
        mali_wr64(ext, mali_as_off(as, REG_AS_OFF_TRANSCFG), transcfg);
        dsb_sy();
        if (!mali_as_send_update(ext, as)) {
            p = b;
            p = mali_str(p, "mtkmali: UAPI AS");
            p = mali_dec(p, as);
            p = mali_str(p, " UPDATE timeout status=");
            p = mali_hex32(p, mali_rd32(ext, mali_as_off(as, REG_AS_OFF_STATUS)));
            p = mali_str(p, "\r\n");
            mali_log_line(b);
            return FALSE;
        }
        vm->Enabled = TRUE;
    }
    fault = mali_rd32(ext, mali_as_off(as, REG_AS_OFF_FAULTSTATUS));
    if (fault != 0U) {
        p = b;
        p = mali_str(p, "mtkmali: UAPI AS");
        p = mali_dec(p, as);
        p = mali_str(p, " FAULT status=");
        p = mali_hex32(p, fault);
        p = mali_str(p, " addr=");
        p = mali_hex64(p, mali_rd64(ext, mali_as_off(as, REG_AS_OFF_FAULTADDRESS)));
        p = mali_str(p, "\r\n");
        mali_log_line(b);
        return FALSE;
    }
    return TRUE;
}

static BOOLEAN mali_vm_alloc_kva(MALI_VM *vm, UINT64 size, UINT64 align, UINT64 *out_va)
{
    UINT64 aligned;
    if (vm == NULL || out_va == NULL || size == 0ULL) {
        return FALSE;
    }
    size = (size + MALI_PAGE_SIZE - 1ULL) & ~(UINT64)(MALI_PAGE_SIZE - 1U);
    if (align < MALI_PAGE_SIZE || (align & (align - 1ULL)) != 0ULL) {
        align = MALI_PAGE_SIZE;
    }
    aligned = (vm->KvaNext + align - 1ULL) & ~(align - 1ULL);
    if (aligned < vm->KvaNext || aligned > vm->KvaEnd || size > vm->KvaEnd - aligned) {
        return FALSE;
    }
    *out_va = aligned;
    vm->KvaNext = aligned + size;
    return TRUE;
}

static NTSTATUS mali_vm_map_kernel_mem(MTKMALI_DEV_EXT *ext, MALI_VM *vm,
                                       MALI_MEM *mem, SIZE_T size, UINT32 op_flags,
                                       UINT64 *out_gpu_va)
{
    SIZE_T map_size;
    UINT64 gpu_va = 0;
    UINT64 attrs;
    SIZE_T off;
    NTSTATUS st = STATUS_SUCCESS;

    if (vm == NULL || mem == NULL || mem->Va == NULL || out_gpu_va == NULL || size == 0) {
        return STATUS_INVALID_PARAMETER;
    }
    map_size = (size + MALI_PAGE_SIZE - 1U) & ~(SIZE_T)(MALI_PAGE_SIZE - 1U);
    if (map_size > mem->Size) {
        return STATUS_INVALID_PARAMETER;
    }
    if (!mali_vm_alloc_kva(vm, map_size,
                           (map_size >= (2ULL << 20)) ? (2ULL << 20) : MALI_PAGE_SIZE,
                           &gpu_va)) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    attrs = mali_vm_leaf_attrs(op_flags);
    for (off = 0; off < map_size; off += MALI_PAGE_SIZE) {
        UINT64 pa;
        if (mem->Mdl != NULL) {
            PPFN_NUMBER pfns = MALI_MDL_PFN_ARRAY(mem->Mdl);
            UINT32 page = (UINT32)(off >> 12);
            pa = ((UINT64)pfns[page]) << 12;
            if (pa == 0 || (pa & (MALI_PAGE_SIZE - 1U)) != 0 || (pa >> 40) != 0) {
                st = STATUS_DEVICE_DATA_ERROR;
                break;
            }
        } else {
            pa = mem->Pa + (UINT64)off;
        }
        if (!mali_vm_pt_map_page(vm, gpu_va + (UINT64)off, pa, attrs)) {
            st = STATUS_DEVICE_DATA_ERROR;
            break;
        }
    }
    if (NT_SUCCESS(st)) {
        if (!mali_vm_program_as(ext, vm)) {
            st = STATUS_DEVICE_DATA_ERROR;
        }
    }
    if (!NT_SUCCESS(st)) {
        UINT64 done;
        for (done = 0; done < off; done += MALI_PAGE_SIZE) {
            (void)mali_vm_pt_unmap_page(vm, gpu_va + done);
        }
        return st;
    }
    *out_gpu_va = gpu_va;
    return STATUS_SUCCESS;
}

static NTSTATUS mali_vm_unmap_kernel_range(MTKMALI_DEV_EXT *ext, MALI_VM *vm,
                                           UINT64 va, UINT64 size)
{
    UINT64 off;
    if (vm == NULL || size == 0ULL || (va & (MALI_PAGE_SIZE - 1U)) != 0 ||
        (size & (MALI_PAGE_SIZE - 1U)) != 0) {
        return STATUS_INVALID_PARAMETER;
    }
    for (off = 0; off < size; off += MALI_PAGE_SIZE) {
        if (!mali_vm_pt_unmap_page(vm, va + off)) {
            return STATUS_DEVICE_DATA_ERROR;
        }
    }
    if (!mali_vm_program_as(ext, vm)) {
        return STATUS_DEVICE_DATA_ERROR;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS mali_uapi_vm_create(MTKMALI_DEV_EXT *ext, MTKMALI_VM_CREATE *req)
{
    UINT32 as_present;
    UINT32 i;
    UINT32 slot = 0;
    UINT64 uva_range;
    MALI_VM *vm;
    char b[320];
    char *p;

    if (req == NULL || req->flags != 0) {
        return STATUS_INVALID_PARAMETER;
    }
    uva_range = req->user_va_range;
    if (uva_range == 0ULL) {
        uva_range = MALI_VM_DEFAULT_USER_RANGE;
    }
    if ((uva_range & (MALI_PAGE_SIZE - 1U)) != 0 ||
        uva_range < (1ULL << 32) || uva_range > MALI_VM_DEFAULT_USER_RANGE) {
        return STATUS_INVALID_PARAMETER;
    }
    as_present = mali_rd32(ext, REG_AS_PRESENT);
    for (i = 1U; i <= MALI_MAX_VMS; i++) {
        if ((as_present & (1U << i)) != 0 && !ext->Vms[i - 1U].Active) {
            slot = i;
            break;
        }
    }
    if (slot == 0U) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    vm = &ext->Vms[slot - 1U];
    mali_zero(vm, sizeof(*vm));
    vm->Id = slot;
    vm->Mappings = (MALI_VM_MAPPING *)ExAllocatePoolWithTag(
        NonPagedPoolNx, sizeof(MALI_VM_MAPPING) * MALI_MAX_VM_MAPPINGS, MALI_UAPI_TAG);
    if (vm->Mappings == NULL) {
        mali_zero(vm, sizeof(*vm));
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    mali_zero(vm->Mappings, sizeof(MALI_VM_MAPPING) * MALI_MAX_VM_MAPPINGS);
    vm->Root = mali_vm_pt_new(vm);
    if (vm->Root == NULL) {
        ExFreePoolWithTag(vm->Mappings, MALI_UAPI_TAG);
        mali_zero(vm, sizeof(*vm));
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    vm->Active = TRUE;
    vm->Usable = TRUE;
    vm->UserVaRange = uva_range;
    vm->KvaNext = uva_range;
    vm->KvaEnd = MALI_VM_FULL_VA;
    if (!mali_vm_program_as(ext, vm)) {
        MALI_VM_PT *pt;
        for (pt = vm->Tables; pt != NULL; ) {
            MALI_VM_PT *next = pt->Next;
            mali_kmem_free(&pt->Page);
            ExFreePoolWithTag(pt, MALI_UAPI_TAG);
            pt = next;
        }
        ExFreePoolWithTag(vm->Mappings, MALI_UAPI_TAG);
        mali_zero(vm, sizeof(*vm));
        return STATUS_DEVICE_DATA_ERROR;
    }
    req->id = slot;
    req->user_va_range = uva_range;
    p = b;
    p = mali_str(p, "mtkmali: UAPI VM_CREATE id=AS");
    p = mali_dec(p, slot);
    p = mali_str(p, " root=");
    p = mali_hex64(p, vm->Root->Page.Pa);
    p = mali_str(p, " user_range=");
    p = mali_hex64(p, uva_range);
    p = mali_str(p, "\r\n");
    mali_log_line(b);
    return STATUS_SUCCESS;
}

static BOOLEAN mali_vm_park(MTKMALI_DEV_EXT *ext, MALI_VM *vm)
{
    UINT32 as;
    if (ext == NULL || vm == NULL || vm->Root == NULL) {
        return FALSE;
    }
    as = vm->Id;
    mali_wr32(ext, REG_MMU_INT_CLEAR, (1U << as) | (1U << (as + 16U)));
    mali_wr64(ext, mali_as_off(as, REG_AS_OFF_TRANSTAB), 0ULL);
    mali_wr64(ext, mali_as_off(as, REG_AS_OFF_MEMATTR), 0ULL);
    mali_wr64(ext, mali_as_off(as, REG_AS_OFF_TRANSCFG), AS_TRANSCFG_UNMAPPED);
    dsb_sy();
    if (!mali_as_send_update(ext, as)) {
        return FALSE;
    }
    if ((mali_rd32(ext, mali_as_off(as, REG_AS_OFF_TRANSTAB)) == 0U)) {
        vm->Enabled = FALSE;
        return TRUE;
    }
    return FALSE;
}

static NTSTATUS mali_uapi_group_destroy_internal(MTKMALI_DEV_EXT *ext, MALI_GROUP *grp);
static void mali_tiler_heaps_release_vm(MTKMALI_DEV_EXT *ext, UINT32 vm_id, BOOLEAN vm_retired);

static NTSTATUS mali_uapi_vm_destroy(MTKMALI_DEV_EXT *ext, MTKMALI_VM_DESTROY *req)
{
    MALI_VM *vm;
    UINT32 g;
    UINT32 i;
    NTSTATUS result = STATUS_SUCCESS;
    char b[256];
    char *p;

    if (req == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    vm = mali_vm_get(ext, req->id);
    if (vm == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    for (g = 0; g < MALI_MAX_GROUPS; g++) {
        MALI_GROUP *grp = &ext->Groups[g];
        if (grp->Active && grp->VmId == req->id) {
            if (!NT_SUCCESS(mali_uapi_group_destroy_internal(ext, grp))) {
                result = STATUS_DEVICE_DATA_ERROR;
            }
        }
    }
    if (!NT_SUCCESS(result)) {
        return result;
    }
    mali_tiler_heaps_release_vm(ext, req->id, FALSE);
    if (!mali_vm_park(ext, vm)) {
        vm->Usable = FALSE;
        return STATUS_DEVICE_DATA_ERROR;
    }
    if (vm->Mappings != NULL) {
        for (i = 0; i < MALI_MAX_VM_MAPPINGS; i++) {
            if (vm->Mappings[i].Active) {
                MALI_BO *bo = mali_bo_get(ext, vm->Mappings[i].BoHandle);
                if (bo != NULL && bo->PinCount > 0U) {
                    bo->PinCount--;
                }
                vm->Mappings[i].Active = FALSE;
            }
        }
        ExFreePoolWithTag(vm->Mappings, MALI_UAPI_TAG);
        vm->Mappings = NULL;
    }
    while (vm->Tables != NULL) {
        MALI_VM_PT *pt = vm->Tables;
        vm->Tables = pt->Next;
        mali_kmem_free(&pt->Page);
        ExFreePoolWithTag(pt, MALI_UAPI_TAG);
    }
    p = b;
    p = mali_str(p, "mtkmali: UAPI VM_DESTROY id=AS");
    p = mali_dec(p, req->id);
    p = mali_str(p, "\r\n");
    mali_log_line(b);
    mali_zero(vm, sizeof(*vm));
    return STATUS_SUCCESS;
}

static NTSTATUS mali_uapi_vm_get_state(MTKMALI_DEV_EXT *ext, MTKMALI_VM_GET_STATE *req)
{
    MALI_VM *vm;
    if (req == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    vm = mali_vm_get(ext, req->vm_id);
    if (vm == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    req->state = vm->Usable ? 0U : 1U;
    return STATUS_SUCCESS;
}

static BOOLEAN mali_vm_mapping_overlaps(MALI_VM *vm, UINT64 va, UINT64 size)
{
    UINT64 end = va + size;
    UINT32 i;
    if (vm == NULL || vm->Mappings == NULL) {
        return FALSE;
    }
    for (i = 0; i < MALI_MAX_VM_MAPPINGS; i++) {
        MALI_VM_MAPPING *m = &vm->Mappings[i];
        UINT64 m_end;
        if (!m->Active) {
            continue;
        }
        m_end = m->Va + m->Size;
        if (va < m_end && m->Va < end) {
            return TRUE;
        }
    }
    return FALSE;
}

static MALI_VM_MAPPING *mali_vm_mapping_find_free(MALI_VM *vm)
{
    UINT32 i;
    if (vm == NULL || vm->Mappings == NULL) {
        return NULL;
    }
    for (i = 0; i < MALI_MAX_VM_MAPPINGS; i++) {
        if (!vm->Mappings[i].Active) {
            return &vm->Mappings[i];
        }
    }
    return NULL;
}

static NTSTATUS mali_uapi_vm_bind(MTKMALI_DEV_EXT *ext, MTKMALI_VM_BIND *req)
{
    MALI_VM *vm;
    UINT32 op_type;
    UINT64 attrs;
    char b[384];
    char *p;

    if (req == NULL || req->flags != 0ULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (req->vm_id < 1U || req->vm_id > MALI_MAX_VMS ||
        (req->size & (MALI_PAGE_SIZE - 1U)) != 0 ||
        (req->va & (MALI_PAGE_SIZE - 1U)) != 0 || req->size == 0ULL) {
        return STATUS_INVALID_PARAMETER;
    }
    vm = mali_vm_get(ext, req->vm_id);
    if (vm == NULL || !vm->Usable) {
        return STATUS_INVALID_PARAMETER;
    }
    if (req->va >= MALI_VM_FULL_VA || req->size > MALI_VM_FULL_VA - req->va) {
        return STATUS_INVALID_PARAMETER;
    }
    op_type = req->op_flags & MTKMALI_VM_BIND_OP_TYPE_MASK;

    if (op_type == MTKMALI_VM_BIND_OP_TYPE_MAP) {
        MALI_BO *bo;
        MALI_VM_MAPPING *mapping;
        UINT32 known_flags = MTKMALI_VM_BIND_MAP_READONLY |
                             MTKMALI_VM_BIND_MAP_NOEXEC |
                             MTKMALI_VM_BIND_MAP_UNCACHED;
        UINT64 off;

        if ((req->op_flags & ~(MTKMALI_VM_BIND_OP_TYPE_MASK | known_flags)) != 0 ||
            (req->bo_offset & (MALI_PAGE_SIZE - 1U)) != 0 ||
            req->bo_offset > (1ULL << 40) || req->size > (1ULL << 40) - req->bo_offset) {
            return STATUS_INVALID_PARAMETER;
        }
        bo = mali_bo_get(ext, req->bo_handle);
        if (bo == NULL) {
            return STATUS_INVALID_PARAMETER;
        }
        if (req->bo_offset + req->size > bo->Size) {
            return STATUS_INVALID_PARAMETER;
        }
        if (mali_vm_mapping_overlaps(vm, req->va, req->size)) {
            return MALI_STATUS_INVALID_DEVICE_STATE;
        }
        mapping = mali_vm_mapping_find_free(vm);
        if (mapping == NULL) {
            return STATUS_INSUFFICIENT_RESOURCES;
        }
        attrs = mali_vm_leaf_attrs(req->op_flags);
        for (off = 0; off < req->size; off += MALI_PAGE_SIZE) {
            UINT64 pa = 0;
            UINT32 bo_page = (UINT32)((req->bo_offset + off) >> 12);
            if (!mali_bo_page_pa(bo, bo_page, &pa) ||
                !mali_vm_pt_map_page(vm, req->va + off, pa, attrs)) {
                UINT64 rollback;
                for (rollback = 0; rollback < off; rollback += MALI_PAGE_SIZE) {
                    (void)mali_vm_pt_unmap_page(vm, req->va + rollback);
                }
                (void)mali_vm_program_as(ext, vm);
                return STATUS_DEVICE_DATA_ERROR;
            }
        }
        mapping->Active = TRUE;
        mapping->BoHandle = bo->Handle;
        mapping->Va = req->va;
        mapping->Size = req->size;
        mapping->BoOffset = req->bo_offset;
        bo->PinCount++;
        if (!mali_vm_program_as(ext, vm)) {
            vm->Usable = FALSE;
            return STATUS_DEVICE_DATA_ERROR;
        }
        p = b;
        p = mali_str(p, "mtkmali: UAPI VM_BIND map vm=AS");
        p = mali_dec(p, vm->Id);
        p = mali_str(p, " bo=");
        p = mali_dec(p, bo->Handle);
        p = mali_str(p, " va=");
        p = mali_hex64(p, req->va);
        p = mali_str(p, " size=");
        p = mali_dec(p, (UINT32)req->size);
        p = mali_str(p, " flags=");
        p = mali_hex32(p, req->op_flags & ~MTKMALI_VM_BIND_OP_TYPE_MASK);
        p = mali_str(p, "\r\n");
        mali_log_line(b);
        return STATUS_SUCCESS;
    }
    if (op_type == MTKMALI_VM_BIND_OP_TYPE_UNMAP) {
        UINT64 off;
        UINT64 unmap_end = req->va + req->size;
        UINT32 i;
        if (req->bo_handle != 0U || req->bo_offset != 0ULL) {
            return STATUS_INVALID_PARAMETER;
        }
        for (off = 0; off < req->size; off += MALI_PAGE_SIZE) {
            if (!mali_vm_pt_unmap_page(vm, req->va + off)) {
                return STATUS_DEVICE_DATA_ERROR;
            }
        }
        for (i = 0; i < MALI_MAX_VM_MAPPINGS; i++) {
            MALI_VM_MAPPING *m = &vm->Mappings[i];
            UINT64 m_end;
            UINT64 ov_start;
            UINT64 ov_end;
            if (!m->Active) {
                continue;
            }
            m_end = m->Va + m->Size;
            if (!(req->va < m_end && m->Va < unmap_end)) {
                continue;
            }
            ov_start = (m->Va > req->va) ? m->Va : req->va;
            ov_end = (m_end < unmap_end) ? m_end : unmap_end;
            if (ov_start == m->Va && ov_end == m_end) {
                MALI_BO *bo = mali_bo_get(ext, m->BoHandle);
                if (bo != NULL && bo->PinCount > 0U) {
                    bo->PinCount--;
                }
                m->Active = FALSE;
            } else if (ov_start == m->Va) {
                /* Trim the front of the mapping. */
                UINT64 delta = ov_end - m->Va;
                m->Va = ov_end;
                m->BoOffset += delta;
                m->Size = m_end - ov_end;
            } else if (ov_end == m_end) {
                /* Trim the back of the mapping. */
                m->Size = ov_start - m->Va;
            } else {
                /* Split a mapping around the unmapped hole. */
                MALI_VM_MAPPING *right = mali_vm_mapping_find_free(vm);
                if (right == NULL) {
                    return STATUS_INSUFFICIENT_RESOURCES;
                }
                right->Active = TRUE;
                right->BoHandle = m->BoHandle;
                right->Va = ov_end;
                right->Size = m_end - ov_end;
                right->BoOffset = m->BoOffset + (ov_end - m->Va);
                m->Size = ov_start - m->Va;
                {
                    MALI_BO *bo = mali_bo_get(ext, m->BoHandle);
                    if (bo != NULL) {
                        bo->PinCount++;
                    }
                }
            }
        }
        if (!mali_vm_program_as(ext, vm)) {
            vm->Usable = FALSE;
            return STATUS_DEVICE_DATA_ERROR;
        }
        return STATUS_SUCCESS;
    }
    return STATUS_INVALID_PARAMETER;
}

/* ---- tiler heap UAPI ---- */

static MALI_TILER_HEAP *mali_tiler_heap_get(MTKMALI_DEV_EXT *ext, UINT32 handle)
{
    MALI_TILER_HEAP *h;
    if (ext == NULL || handle < 1U || handle > MALI_MAX_HEAPS) {
        return NULL;
    }
    h = &ext->TilerHeaps[handle - 1U];
    return h->Active ? h : NULL;
}

static NTSTATUS mali_tiler_heap_destroy_internal(MTKMALI_DEV_EXT *ext,
                                                 MALI_TILER_HEAP *h,
                                                 BOOLEAN vm_retired)
{
    MALI_TILER_CHUNK *chunk;
    MALI_VM *vm;

    if (ext == NULL || h == NULL || !h->Active) {
        return STATUS_SUCCESS;
    }
    vm = mali_vm_get(ext, h->VmId);
    if (!vm_retired && vm != NULL && vm->Usable) {
        for (chunk = h->Head; chunk != NULL; chunk = chunk->Next) {
            if (chunk->GpuVa != 0ULL) {
                (void)mali_vm_unmap_kernel_range(ext, vm, chunk->GpuVa, h->ChunkSize);
            }
        }
        if (h->CtxGpuVa != 0ULL) {
            (void)mali_vm_unmap_kernel_range(ext, vm, h->CtxGpuVa, MALI_PAGE_SIZE);
        }
    }
    chunk = h->Head;
    while (chunk != NULL) {
        MALI_TILER_CHUNK *next = chunk->Next;
        mali_pages_free(&chunk->Mem);
        ExFreePoolWithTag(chunk, MALI_UAPI_TAG);
        chunk = next;
    }
    mali_pages_free(&h->CtxMem);
    mali_zero(h, sizeof(*h));
    return STATUS_SUCCESS;
}

static void mali_tiler_heaps_release_vm(MTKMALI_DEV_EXT *ext, UINT32 vm_id,
                                        BOOLEAN vm_retired)
{
    UINT32 i;
    if (ext == NULL) {
        return;
    }
    for (i = 0; i < MALI_MAX_HEAPS; i++) {
        MALI_TILER_HEAP *h = &ext->TilerHeaps[i];
        if (h->Active && (vm_id == 0U || h->VmId == vm_id)) {
            (void)mali_tiler_heap_destroy_internal(ext, h, vm_retired);
        }
    }
}

/*
 * Allocate, map and prepend a tiler heap chunk.  Panthor chains chunks newest
 * first: each newly created chunk's 64-byte header stores the previous head as
 * (gpu_va & ~0xfff) | (chunk_size >> 12).  Chunks allocated to satisfy a tiler
 * OOM exception start with a zero header; firmware links those itself.
 */
static MALI_TILER_CHUNK *mali_tiler_chunk_add(MTKMALI_DEV_EXT *ext, MALI_VM *vm,
                                              MALI_TILER_HEAP *h,
                                              BOOLEAN link_previous)
{
    MALI_TILER_CHUNK *chunk;
    UINT64 header = 0ULL;
    NTSTATUS st;

    if (ext == NULL || vm == NULL || h == NULL || !h->Active ||
        h->ChunkCount >= h->MaxChunks) {
        return NULL;
    }
    chunk = (MALI_TILER_CHUNK *)ExAllocatePoolWithTag(
        NonPagedPoolNx, sizeof(*chunk), MALI_UAPI_TAG);
    if (chunk == NULL) {
        return NULL;
    }
    mali_zero(chunk, sizeof(*chunk));
    if (!mali_pages_alloc(h->ChunkSize, &chunk->Mem)) {
        ExFreePoolWithTag(chunk, MALI_UAPI_TAG);
        return NULL;
    }
    st = mali_vm_map_kernel_mem(ext, vm, &chunk->Mem, h->ChunkSize,
                                MTKMALI_VM_BIND_MAP_NOEXEC, &chunk->GpuVa);
    if (!NT_SUCCESS(st)) {
        mali_pages_free(&chunk->Mem);
        ExFreePoolWithTag(chunk, MALI_UAPI_TAG);
        return NULL;
    }
    if (link_previous && h->Head != NULL) {
        header = (h->Head->GpuVa & ~0xFFFULL) |
                 ((UINT64)h->ChunkSize >> 12);
    }
    *(volatile UINT64 *)chunk->Mem.Va = header;
    mali_dcache_cvac_range(chunk->Mem.Va, 64U);
    dsb_sy();
    chunk->Next = h->Head;
    h->Head = chunk;
    h->ChunkCount++;
    return chunk;
}

static NTSTATUS mali_uapi_tiler_heap_create(MTKMALI_DEV_EXT *ext,
                                            MTKMALI_TILER_HEAP_CREATE *req)
{
    MALI_VM *vm;
    MALI_TILER_HEAP *h = NULL;
    UINT32 i;
    UINT32 handle = 0;
    NTSTATUS st = STATUS_SUCCESS;
    char b[384];
    char *p;

    if (req == NULL || req->initial_chunk_count == 0U ||
        req->initial_chunk_count > req->max_chunks ||
        req->max_chunks > MALI_MAX_HEAP_CHUNKS ||
        (req->chunk_size & (MALI_PAGE_SIZE - 1U)) != 0U ||
        req->chunk_size < (128U << 10) || req->chunk_size > (8U << 20) ||
        (UINT64)req->initial_chunk_count * (UINT64)req->chunk_size > (256ULL << 20)) {
        return STATUS_INVALID_PARAMETER;
    }
    vm = mali_vm_get(ext, req->vm_id);
    if (vm == NULL || !vm->Usable) {
        return STATUS_INVALID_PARAMETER;
    }
    for (i = 0; i < MALI_MAX_HEAPS; i++) {
        if (!ext->TilerHeaps[i].Active) {
            h = &ext->TilerHeaps[i];
            handle = i + 1U;
            break;
        }
    }
    if (h == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    mali_zero(h, sizeof(*h));
    h->Active = TRUE;
    h->Handle = handle;
    h->VmId = req->vm_id;
    h->ChunkSize = req->chunk_size;
    h->MaxChunks = req->max_chunks;
    h->TargetInFlight = req->target_in_flight;
    h->ChunkCount = 0U;

    if (!mali_pages_alloc(MALI_PAGE_SIZE, &h->CtxMem)) {
        st = STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
    }
    st = mali_vm_map_kernel_mem(ext, vm, &h->CtxMem, MALI_PAGE_SIZE,
                                MTKMALI_VM_BIND_MAP_NOEXEC, &h->CtxGpuVa);
    if (!NT_SUCCESS(st)) {
        goto fail;
    }

    for (i = 0; i < req->initial_chunk_count; i++) {
        if (mali_tiler_chunk_add(ext, vm, h, TRUE) == NULL) {
            st = STATUS_INSUFFICIENT_RESOURCES;
            goto fail;
        }
    }

    req->handle = h->Handle;
    req->tiler_heap_ctx_gpu_va = h->CtxGpuVa;
    req->first_heap_chunk_gpu_va = h->Head->GpuVa;
    p = b;
    p = mali_str(p, "mtkmali: UAPI TILER_HEAP_CREATE handle=");
    p = mali_dec(p, h->Handle);
    p = mali_str(p, " vm=AS");
    p = mali_dec(p, h->VmId);
    p = mali_str(p, " chunks=");
    p = mali_dec(p, h->ChunkCount);
    p = mali_str(p, " size=");
    p = mali_dec(p, h->ChunkSize);
    p = mali_str(p, " ctx=");
    p = mali_hex64(p, h->CtxGpuVa);
    p = mali_str(p, " first=");
    p = mali_hex64(p, req->first_heap_chunk_gpu_va);
    p = mali_str(p, "\r\n");
    mali_log_line(b);
    return STATUS_SUCCESS;

fail:
    (void)mali_tiler_heap_destroy_internal(ext, h, FALSE);
    return st;
}

static NTSTATUS mali_uapi_tiler_heap_destroy(MTKMALI_DEV_EXT *ext,
                                             MTKMALI_TILER_HEAP_DESTROY *req)
{
    MALI_TILER_HEAP *h;
    if (req == NULL || req->handle == 0U || req->pad != 0U) {
        return STATUS_INVALID_PARAMETER;
    }
    h = mali_tiler_heap_get(ext, req->handle);
    if (h == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    mali_log_line("mtkmali: UAPI TILER_HEAP_DESTROY\r\n");
    return mali_tiler_heap_destroy_internal(ext, h, FALSE);
}

/* ---- CSF group / queue / sync UAPI ---- */

static BOOLEAN mali_csf_get_info(MTKMALI_DEV_EXT *ext, MTKMALI_CSIF_INFO *out)
{
    volatile MALI_GLB_CONTROL *glb;
    volatile MALI_CSG_CONTROL *csg0;
    volatile MALI_CS_CONTROL *cs0;
    UINT32 regs;
    UINT32 sbs;

    if (ext == NULL || ext->Shared == NULL || ext->Shared->Mem.Va == NULL || out == NULL) {
        return FALSE;
    }
    mali_mem_invalidate(&ext->Shared->Mem);
    glb = (volatile MALI_GLB_CONTROL *)ext->Shared->Mem.Va;
    if (glb->GroupNum == 0U || glb->GroupNum > 32U || glb->GroupStride < sizeof(MALI_CSG_CONTROL)) {
        return FALSE;
    }
    csg0 = (volatile MALI_CSG_CONTROL *)mali_shared_ptr(
               ext, (UINT64)ext->Shared->VaStart + MALI_CSF_GROUP_CONTROL_OFFSET,
               sizeof(MALI_CSG_CONTROL));
    if (csg0 == NULL || csg0->StreamNum == 0U || csg0->StreamStride < sizeof(MALI_CS_CONTROL)) {
        return FALSE;
    }
    cs0 = (volatile MALI_CS_CONTROL *)mali_shared_ptr(
              ext, (UINT64)ext->Shared->VaStart + MALI_CSF_GROUP_CONTROL_OFFSET +
                   MALI_CSF_STREAM_CONTROL_OFFSET, sizeof(MALI_CS_CONTROL));
    if (cs0 == NULL) {
        return FALSE;
    }
    regs = (cs0->Features & 0xFFU) + 1U;
    sbs = (cs0->Features >> 8) & 0xFFU;
    if (regs < 8U || (regs & 1U) != 0U) {
        regs = MALI_UAPI_FALLBACK_CS_REGS;
    }
    if (sbs == 0U) {
        sbs = 8U;
    }
    mali_zero(out, sizeof(*out));
    out->csg_slot_count = glb->GroupNum;
    out->cs_slot_count = csg0->StreamNum;
    out->cs_reg_count = regs;
    out->scoreboard_slot_count = sbs;
    out->unpreserved_cs_reg_count = 4U;
    return TRUE;
}

static NTSTATUS mali_uapi_dev_query(MTKMALI_DEV_EXT *ext, MTKMALI_DEV_QUERY *req)
{
    if (req == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    mali_zero(&req->data, sizeof(req->data));
    switch (req->type) {
    case MTKMALI_DEV_QUERY_GPU_INFO: {
        MTKMALI_GPU_INFO *g = &req->data.gpu_info;
        UINT32 i;
        g->gpu_id = ext->GpuId;
        g->gpu_rev = mali_rd32(ext, REG_GPU_REV_ID);
        g->csf_id = mali_rd32(ext, REG_CSF_ID);
        g->l2_features = mali_rd32(ext, REG_L2_FEATURES);
        g->tiler_features = mali_rd32(ext, REG_TILER_FEATURES);
        g->mem_features = mali_rd32(ext, REG_MEM_FEATURES);
        g->mmu_features = mali_rd32(ext, REG_MMU_FEATURES);
        g->thread_features = mali_rd32(ext, REG_THREAD_FEATURES);
        g->max_threads = mali_rd32(ext, REG_THREAD_MAX);
        g->thread_max_workgroup_size = mali_rd32(ext, REG_THREAD_MAX_WORKGROUP);
        g->thread_max_barrier_size = mali_rd32(ext, REG_THREAD_MAX_BARRIER);
        g->coherency_features = mali_rd32(ext, REG_GPU_COHERENCY_FEATURES);
        for (i = 0; i < 4U; i++) {
            g->texture_features[i] = mali_rd32(ext, REG_TEXTURE_FEATURES0 + i * 4U);
        }
        g->as_present = mali_rd32(ext, REG_AS_PRESENT);
        g->selected_coherency = GPU_COHERENCY_NONE;
        g->shader_present = mali_rd64(ext, REG_SHADER_PRESENT);
        g->l2_present = mali_rd64(ext, REG_L2_PRESENT);
        g->tiler_present = mali_rd64(ext, REG_TILER_PRESENT);
        g->core_features = mali_rd32(ext, REG_CORE_FEATURES);
        g->pad = 0U;
        g->gpu_features = 0ULL;
        req->size = sizeof(*g);
        return STATUS_SUCCESS;
    }
    case MTKMALI_DEV_QUERY_CSIF_INFO: {
        MTKMALI_CSIF_INFO *c = &req->data.csif_info;
        if (!mali_csf_get_info(ext, c)) {
            return STATUS_DEVICE_DATA_ERROR;
        }
        req->size = sizeof(*c);
        return STATUS_SUCCESS;
    }
    case MTKMALI_DEV_QUERY_MMU_INFO: {
        MTKMALI_MMU_INFO *m = &req->data.mmu_info;
        m->page_size_bitmap = 0x1000ULL | 0x200000ULL; /* 4K + 2M */
        req->size = sizeof(*m);
        return STATUS_SUCCESS;
    }
    case MTKMALI_DEV_QUERY_TIMESTAMP_INFO: {
        MTKMALI_TIMESTAMP_INFO *t = &req->data.timestamp_info;
        t->timestamp_frequency = 0ULL;
        t->current_timestamp = mali_rd64(ext, REG_GPU_TIMESTAMP);
        t->timestamp_offset = mali_rd64(ext, REG_GPU_TIMESTAMP_OFFSET);
        t->flags = 0U;
        t->duration_nsec = 0U;
        t->cycle_count = mali_rd64(ext, REG_GPU_CYCLE_COUNT);
        t->cpu_timestamp_sec = 0ULL;
        t->cpu_timestamp_nsec = 0ULL;
        req->size = sizeof(*t);
        return STATUS_SUCCESS;
    }
    case MTKMALI_DEV_QUERY_GROUP_PRIORITIES_INFO: {
        MTKMALI_GROUP_PRIORITIES_INFO *gp = &req->data.group_priorities_info;
        gp->allowed_mask = (UINT8)((1U << MTKMALI_GROUP_PRIORITY_LOW) |
                                   (1U << MTKMALI_GROUP_PRIORITY_MEDIUM) |
                                   (1U << MTKMALI_GROUP_PRIORITY_HIGH) |
                                   (1U << MTKMALI_GROUP_PRIORITY_REALTIME));
        gp->pad[0] = 0;
        gp->pad[1] = 0;
        gp->pad[2] = 0;
        req->size = sizeof(*gp);
        return STATUS_SUCCESS;
    }
    default:
        return STATUS_INVALID_PARAMETER;
    }
}

static MALI_GROUP *mali_group_get(MTKMALI_DEV_EXT *ext, UINT32 handle)
{
    MALI_GROUP *grp;
    if (handle < 1U || handle > MALI_MAX_GROUPS) {
        return NULL;
    }
    grp = &ext->Groups[handle - 1U];
    return grp->Active ? grp : NULL;
}

static BOOLEAN mali_group_terminate(MTKMALI_DEV_EXT *ext, MALI_GROUP *grp)
{
    UINT32 q;
    UINT32 i;
    UINT32 qmask;
    UINT32 slot_bit;
    char b[384];
    char *p;

    if (grp == NULL || !grp->Active || grp->Terminated) {
        return TRUE;
    }
    if (ext->Shared == NULL || grp->CsgIn == NULL || grp->CsgOut == NULL ||
        grp->GlbIn == NULL || grp->GlbOut == NULL) {
        return FALSE;
    }
    mali_mem_invalidate(&ext->Shared->Mem);
    for (q = 0; q < grp->QueueCount; q++) {
        if (grp->Queues[q].Active && grp->Queues[q].CsIn != NULL) {
            grp->Queues[q].CsIn->Req &= ~MALI_CS_STATE_MASK;
        }
    }
    grp->CsgIn->Req &= ~MALI_CSG_STATE_MASK;
    qmask = (1U << grp->QueueCount) - 1U;
    grp->CsgIn->DoorbellReq = (grp->CsgIn->DoorbellReq & ~qmask) |
                              ((grp->CsgOut->DoorbellAck ^ qmask) & qmask);
    slot_bit = 1U << grp->Slot;
    grp->GlbIn->DoorbellReq = (grp->GlbIn->DoorbellReq & ~slot_bit) |
                              ((grp->GlbOut->DoorbellAck ^ slot_bit) & slot_bit);
    mali_mem_clean(&ext->Shared->Mem);
    mali_wr32(ext, REG_CSF_DOORBELL_BASE, 1U);
    dsb_sy();

    for (i = 0; i < 200U; i++) {
        mali_mem_invalidate(&ext->Shared->Mem);
        if ((grp->CsgOut->Ack & MALI_CSG_STATE_MASK) == 0U &&
            ((grp->GlbOut->DoorbellAck ^ grp->GlbIn->DoorbellReq) & slot_bit) == 0U) {
            grp->Terminated = TRUE;
            return TRUE;
        }
        mali_sleep_ms(1);
    }
    p = b;
    p = mali_str(p, "mtkmali: UAPI CSG");
    p = mali_dec(p, grp->Slot);
    p = mali_str(p, " terminate timeout ack=");
    p = mali_hex32(p, grp->CsgOut->Ack);
    p = mali_str(p, " glb_db=");
    p = mali_hex32(p, grp->GlbIn->DoorbellReq);
    p = mali_str(p, "/");
    p = mali_hex32(p, grp->GlbOut->DoorbellAck);
    p = mali_str(p, "\r\n");
    mali_log_line(b);
    return FALSE;
}

static void mali_group_free_storage(MTKMALI_DEV_EXT *ext, MALI_GROUP *grp)
{
    UINT32 q;
    if (grp == NULL) {
        return;
    }
    if (grp->DoorbellId > 0U && grp->DoorbellId < 32U) {
        ext->DoorbellMask &= ~(1U << grp->DoorbellId);
    }
    for (q = 0; q < MALI_UAPI_MAX_QUEUES; q++) {
        MALI_GROUP_QUEUE *qu = &grp->Queues[q];
        if (!qu->Active) {
            continue;
        }
        if (qu->SharedPages != 0U) {
            mali_shared_free_pages(ext, qu->SharedOff, qu->SharedPages);
        }
        mali_kmem_free(&qu->RingMem);
    }
    if (grp->SyncMem.Va != NULL) {
        mali_kmem_free(&grp->SyncMem);
    }
    mali_kmem_free(&grp->SuspendMem);
    mali_kmem_free(&grp->ProtmMem);
    mali_zero(grp, sizeof(*grp));
}

static NTSTATUS mali_uapi_group_create(MTKMALI_DEV_EXT *ext, MTKMALI_GROUP_CREATE *req)
{
    MALI_VM *vm;
    MALI_GROUP *grp = NULL;
    UINT32 shader_pop;
    UINT32 tiler_pop;
    UINT64 shader_present;
    UINT64 tiler_present;
    UINT64 glb_version;
    UINT32 group_stride;
    UINT32 group_num;
    UINT32 slot;
    volatile MALI_GLB_CONTROL *glb_ctl;
    volatile MALI_CSG_CONTROL *csg_ctl;
    UINT64 csg_ctl_va;
    UINT32 q;
    UINT32 qmask;
    UINT32 slot_bit;
    UINT32 want_ep;
    UINT32 ep_req;
    UINT8 group_db = 0U;
    UINT8 cand;
    BOOLEAN started = FALSE;
    NTSTATUS st = STATUS_SUCCESS;
    char b[512];
    char *p;

    if (req == NULL || req->queue_count == 0U || req->queue_count > MALI_UAPI_MAX_QUEUES ||
        req->priority > MTKMALI_GROUP_PRIORITY_REALTIME) {
        return STATUS_INVALID_PARAMETER;
    }
    for (q = 0; q < req->queue_count; q++) {
        UINT32 rsz = req->queues[q].ringbuf_size;
        if (req->queues[q].priority > 15U || rsz < 4096U || rsz > 65536U ||
            (rsz & (rsz - 1U)) != 0U) {
            return STATUS_INVALID_PARAMETER;
        }
    }
    vm = mali_vm_get(ext, req->vm_id);
    if (vm == NULL || !vm->Usable) {
        return STATUS_INVALID_PARAMETER;
    }
    shader_present = mali_rd64(ext, REG_SHADER_PRESENT);
    tiler_present = mali_rd64(ext, REG_TILER_PRESENT);
    shader_pop = mali_popcount64(shader_present);
    tiler_pop = mali_popcount64(tiler_present);
    if ((req->compute_core_mask & ~shader_present) != 0ULL ||
        (req->fragment_core_mask & ~shader_present) != 0ULL ||
        (req->tiler_core_mask & ~tiler_present) != 0ULL ||
        mali_popcount64(req->compute_core_mask) < req->max_compute_cores ||
        mali_popcount64(req->fragment_core_mask) < req->max_fragment_cores ||
        mali_popcount64(req->tiler_core_mask) < req->max_tiler_cores ||
        req->max_compute_cores > shader_pop || req->max_fragment_cores > shader_pop ||
        req->max_tiler_cores > tiler_pop) {
        return STATUS_INVALID_PARAMETER;
    }
    if (ext->Shared == NULL || ext->Shared->Mem.Va == NULL ||
        !mali_shared_layout_init(ext)) {
        return STATUS_DEVICE_DATA_ERROR;
    }
    mali_mem_invalidate(&ext->Shared->Mem);
    glb_ctl = (volatile MALI_GLB_CONTROL *)ext->Shared->Mem.Va;
    glb_version = (UINT64)glb_ctl->Version;
    group_num = glb_ctl->GroupNum;
    group_stride = glb_ctl->GroupStride;
    if (group_num == 0U || group_num > MALI_MAX_GROUPS || group_stride < sizeof(MALI_CSG_CONTROL)) {
        return STATUS_DEVICE_DATA_ERROR;
    }
    for (slot = 0; slot < group_num; slot++) {
        if (!ext->Groups[slot].Active) {
            grp = &ext->Groups[slot];
            break;
        }
    }
    if (grp == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    csg_ctl_va = (UINT64)ext->Shared->VaStart + MALI_CSF_GROUP_CONTROL_OFFSET +
                 (UINT64)slot * group_stride;
    csg_ctl = (volatile MALI_CSG_CONTROL *)mali_shared_ptr(ext, csg_ctl_va, sizeof(MALI_CSG_CONTROL));
    if (csg_ctl == NULL || req->queue_count > csg_ctl->StreamNum ||
        csg_ctl->StreamStride < sizeof(MALI_CS_CONTROL)) {
        return STATUS_INVALID_PARAMETER;
    }

    mali_zero(grp, sizeof(*grp));
    grp->Slot = slot;
    grp->VmId = vm->Id;
    grp->QueueCount = req->queue_count;
    grp->CsgIn = (volatile MALI_CSG_INPUT *)mali_shared_ptr(ext, csg_ctl->InputVa, sizeof(MALI_CSG_INPUT));
    grp->CsgOut = (volatile MALI_CSG_OUTPUT *)mali_shared_ptr(ext, csg_ctl->OutputVa, sizeof(MALI_CSG_OUTPUT));
    grp->GlbIn = (volatile MALI_GLB_INPUT *)mali_shared_ptr(ext, glb_ctl->InputVa, sizeof(MALI_GLB_INPUT));
    grp->GlbOut = (volatile MALI_GLB_OUTPUT *)mali_shared_ptr(ext, glb_ctl->OutputVa, sizeof(MALI_GLB_OUTPUT));
    if (grp->CsgIn == NULL || grp->CsgOut == NULL || grp->GlbIn == NULL || grp->GlbOut == NULL) {
        st = STATUS_DEVICE_DATA_ERROR;
        goto fail;
    }
    if ((grp->CsgOut->Ack & MALI_CSG_STATE_MASK) != 0U ||
        (grp->CsgIn->Req & MALI_CSG_STATE_MASK) != 0U) {
        st = MALI_STATUS_INVALID_DEVICE_STATE;
        goto fail;
    }
    if (csg_ctl->SuspendSize > 0U) {
        grp->SuspendPages = (csg_ctl->SuspendSize + MALI_PAGE_SIZE - 1U) >> 12;
        if (grp->SuspendPages == 0U || grp->SuspendPages > MALI_AS0_BUFFER_MAX_PAGES) {
            st = STATUS_INVALID_PARAMETER;
            goto fail;
        }
        if (!mali_kmem_alloc((SIZE_T)grp->SuspendPages * MALI_PAGE_SIZE, &grp->SuspendMem)) {
            st = STATUS_INSUFFICIENT_RESOURCES;
            goto fail;
        }
        grp->SuspendGpuVa = MALI_AS0_SUSPEND_VA_BASE +
                            (UINT64)slot * MALI_AS0_BUFFER_SLOT_STRIDE;
        if (!mali_as0_map_buffer(ext, grp->SuspendGpuVa, &grp->SuspendMem,
                                 grp->SuspendPages, "suspend")) {
            st = STATUS_DEVICE_DATA_ERROR;
            goto fail;
        }
    }
    if (csg_ctl->ProtmSuspendSize > 0U) {
        grp->ProtmPages = (csg_ctl->ProtmSuspendSize + MALI_PAGE_SIZE - 1U) >> 12;
        if (grp->ProtmPages == 0U || grp->ProtmPages > MALI_AS0_BUFFER_MAX_PAGES) {
            st = STATUS_INVALID_PARAMETER;
            goto fail;
        }
        if (!mali_kmem_alloc((SIZE_T)grp->ProtmPages * MALI_PAGE_SIZE, &grp->ProtmMem)) {
            st = STATUS_INSUFFICIENT_RESOURCES;
            goto fail;
        }
        grp->ProtmGpuVa = MALI_AS0_PROTM_VA_BASE +
                          (UINT64)slot * MALI_AS0_BUFFER_SLOT_STRIDE;
        if (!mali_as0_map_buffer(ext, grp->ProtmGpuVa, &grp->ProtmMem,
                                 grp->ProtmPages, "protm")) {
            st = STATUS_DEVICE_DATA_ERROR;
            goto fail;
        }
    }
    if (!mali_kmem_alloc(MALI_PAGE_SIZE, &grp->SyncMem)) {
        st = STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
    }
    st = mali_vm_map_kernel_mem(ext, vm, &grp->SyncMem, MALI_PAGE_SIZE,
                                MTKMALI_VM_BIND_MAP_NOEXEC | MTKMALI_VM_BIND_MAP_UNCACHED,
                                &grp->SyncGpuVa);
    if (!NT_SUCCESS(st)) {
        goto fail;
    }

    /*
     * Panthor/Kbase/MaliMetal/Pearl assign one doorbell per CSG slot
     * (slot + 1) and every queue in the group shares that doorbell.
     */
    for (cand = 1U; cand < 16U; cand++) {
        if ((ext->DoorbellMask & (1U << cand)) == 0U) {
            ext->DoorbellMask |= (1U << cand);
            group_db = cand;
            break;
        }
    }
    if (group_db == 0U) {
        st = STATUS_INSUFFICIENT_RESOURCES;
        goto fail;
    }
    grp->DoorbellId = group_db;

    for (q = 0; q < req->queue_count; q++) {
        MALI_GROUP_QUEUE *qu = &grp->Queues[q];
        UINT64 cs_ctl_va = csg_ctl_va + MALI_CSF_STREAM_CONTROL_OFFSET +
                           (UINT64)q * csg_ctl->StreamStride;
        volatile MALI_CS_CONTROL *cs_ctl =
            (volatile MALI_CS_CONTROL *)mali_shared_ptr(ext, cs_ctl_va, sizeof(MALI_CS_CONTROL));

        qu->Active = TRUE;
        if (cs_ctl == NULL) {
            st = STATUS_DEVICE_DATA_ERROR;
            goto fail;
        }
        qu->CsIn = (volatile MALI_CS_INPUT *)mali_shared_ptr(ext, cs_ctl->InputVa, sizeof(MALI_CS_INPUT));
        qu->CsOut = (volatile MALI_CS_OUTPUT *)mali_shared_ptr(ext, cs_ctl->OutputVa, sizeof(MALI_CS_OUTPUT));
        if (qu->CsIn == NULL || qu->CsOut == NULL) {
            st = STATUS_DEVICE_DATA_ERROR;
            goto fail;
        }
        qu->Priority = req->queues[q].priority;
        qu->DoorbellId = group_db;
        qu->RingSize = req->queues[q].ringbuf_size;
        if (!mali_shared_alloc_pages(ext, 1U, &qu->SharedOff)) {
            st = STATUS_INSUFFICIENT_RESOURCES;
            goto fail;
        }
        qu->SharedPages = 1U;
        qu->UserInVa = (UINT64)ext->Shared->VaStart + qu->SharedOff;
        qu->UserOutVa = qu->UserInVa + 0x800U;
        qu->UserIn = (volatile MALI_CS_USER_INPUT *)((UINT8 *)ext->Shared->Mem.Va + qu->SharedOff);
        qu->UserOut = (volatile MALI_CS_USER_OUTPUT *)((UINT8 *)ext->Shared->Mem.Va + qu->SharedOff + 0x800U);
        if (!mali_kmem_alloc(qu->RingSize, &qu->RingMem)) {
            st = STATUS_INSUFFICIENT_RESOURCES;
            goto fail;
        }
        st = mali_vm_map_kernel_mem(ext, vm, &qu->RingMem, qu->RingSize,
                                    MTKMALI_VM_BIND_MAP_NOEXEC | MTKMALI_VM_BIND_MAP_UNCACHED,
                                    &qu->RingGpuVa);
        if (!NT_SUCCESS(st)) {
            goto fail;
        }
        qu->InsertPos = 0ULL;
        qu->SubmittedSeq = 0ULL;
        qu->CompletedSeq = 0ULL;
        qu->UserIn->Insert = 0ULL;
        qu->UserIn->ExtractInit = 0ULL;
        qu->UserOut->Extract = 0ULL;
        qu->UserOut->Active = 0U;
        qu->UserOut->Pad = 0U;
        qu->CsIn->Config = MALI_CS_CONFIG_PRIORITY(qu->Priority) |
                           MALI_CS_CONFIG_DOORBELL(qu->DoorbellId);
        qu->CsIn->AckIrqMask = 0xFFFFFFFFU;
        qu->CsIn->RingbufBase = qu->RingGpuVa;
        qu->CsIn->RingbufSize = qu->RingSize;
        qu->CsIn->HeapStart = 0ULL;
        qu->CsIn->HeapEnd = 0ULL;
        qu->CsIn->RingbufInput = qu->UserInVa;
        qu->CsIn->RingbufOutput = qu->UserOutVa;
        qu->CsIn->InstrConfig = 0U;
        qu->CsIn->InstrbufSize = 0U;
        qu->CsIn->InstrbufBase = 0ULL;
        qu->CsIn->InstrbufOffsetPtr = 0ULL;
        qu->CsIn->Req = (qu->CsOut->Ack & MALI_CS_EVT_MASK) |
                        MALI_CS_STATE_START | MALI_CS_IDLE_SYNC_WAIT | MALI_CS_IDLE_EMPTY;
    }
    mali_mem_clean(&ext->Shared->Mem);

    grp->CsgIn->AllowCompute = req->compute_core_mask;
    grp->CsgIn->AllowFragment = req->fragment_core_mask;
    grp->CsgIn->AllowOther = (UINT32)req->tiler_core_mask;
    ep_req = ((UINT32)req->max_compute_cores & 0xFFU) |
             (((UINT32)req->max_fragment_cores & 0xFFU) << 8) |
             (((UINT32)req->max_tiler_cores & 0xFU) << 16) |
             (((UINT32)req->priority & 0xFU) << 28);
    if (glb_version >= 0x04000000ULL) {
        grp->CsgIn->EndpointReq2 = (UINT64)ep_req;
        grp->CsgIn->EndpointReq = 0U;
    } else {
        grp->CsgIn->EndpointReq = ep_req;
        grp->CsgIn->EndpointReq2 = 0ULL;
    }
    grp->CsgIn->SuspendBuf = grp->SuspendPages ? grp->SuspendGpuVa : 0ULL;
    grp->CsgIn->ProtmSuspendBuf = grp->ProtmPages ? grp->ProtmGpuVa : 0ULL;
    grp->CsgIn->Config = vm->Id;
    grp->CsgIn->AckIrqMask = 0xFFFFFFFFU;
    grp->CsgIn->CsIrqAck = grp->CsgOut->CsIrqReq;
    mali_mem_clean(&ext->Shared->Mem);
    mali_mem_invalidate(&ext->Shared->Mem);
    want_ep = (grp->CsgOut->Ack ^ MALI_CSG_ENDPOINT_CONFIG) & MALI_CSG_ENDPOINT_CONFIG;
    grp->CsgIn->Req = (grp->CsgOut->Ack & ~(MALI_CSG_STATE_MASK | MALI_CSG_ENDPOINT_CONFIG)) |
                      MALI_CSG_STATE_START | want_ep;
    qmask = (1U << req->queue_count) - 1U;
    grp->CsgIn->DoorbellReq = (grp->CsgIn->DoorbellReq & ~qmask) |
                              ((grp->CsgOut->DoorbellAck ^ qmask) & qmask);
    slot_bit = 1U << slot;
    grp->GlbIn->DoorbellReq = (grp->GlbIn->DoorbellReq & ~slot_bit) |
                              ((grp->GlbOut->DoorbellAck ^ slot_bit) & slot_bit);
    mali_mem_clean(&ext->Shared->Mem);
    mali_wr32(ext, REG_CSF_DOORBELL_BASE, 1U);
    dsb_sy();

    for (q = 0; q < 200U; q++) {
        UINT32 qi;
        BOOLEAN all_cs = TRUE;
        mali_mem_invalidate(&ext->Shared->Mem);
        if ((grp->CsgOut->Ack & MALI_CSG_STATE_MASK) != MALI_CSG_STATE_START ||
            (grp->CsgOut->Ack & MALI_CSG_ENDPOINT_CONFIG) != want_ep) {
            mali_sleep_ms(1);
            continue;
        }
        for (qi = 0; qi < req->queue_count; qi++) {
            if ((grp->Queues[qi].CsOut->Ack & MALI_CS_STATE_MASK) != MALI_CS_STATE_START) {
                all_cs = FALSE;
                break;
            }
        }
        if (all_cs) {
            started = TRUE;
            break;
        }
        mali_sleep_ms(1);
    }
    if (!started) {
        p = b;
        p = mali_str(p, "mtkmali: UAPI GROUP_CREATE timeout slot=");
        p = mali_dec(p, slot);
        p = mali_str(p, " csg_ack=");
        p = mali_hex32(p, grp->CsgOut->Ack);
        p = mali_str(p, " want_ep=");
        p = mali_hex32(p, want_ep);
        p = mali_str(p, " cs0_ack=");
        p = mali_hex32(p, grp->Queues[0].CsOut ? grp->Queues[0].CsOut->Ack : 0U);
        p = mali_str(p, " cs0_fault=");
        p = mali_hex32(p, grp->Queues[0].CsOut ? grp->Queues[0].CsOut->Fault : 0U);
        p = mali_str(p, " cs0_fatal=");
        p = mali_hex32(p, grp->Queues[0].CsOut ? grp->Queues[0].CsOut->Fatal : 0U);
        p = mali_str(p, "\r\n");
        mali_log_line(b);
        st = STATUS_IO_TIMEOUT;
        goto fail;
    }
    grp->Active = TRUE;
    req->hw_group = slot;
    req->group_handle = slot + 1U;

    {
        MTKMALI_CSIF_INFO csif;
        mali_csf_get_info(ext, &csif);
        p = b;
        p = mali_str(p, "mtkmali: UAPI GROUP_CREATE handle=");
        p = mali_dec(p, req->group_handle);
        p = mali_str(p, " csg=");
        p = mali_dec(p, slot);
        p = mali_str(p, " vm=AS");
        p = mali_dec(p, vm->Id);
        p = mali_str(p, " queues=");
        p = mali_dec(p, req->queue_count);
        p = mali_str(p, " ring0=");
        p = mali_hex32(p, grp->Queues[0].RingSize);
        p = mali_str(p, " doorbell0=");
        p = mali_dec(p, grp->Queues[0].DoorbellId);
        p = mali_str(p, " cs_regs=");
        p = mali_dec(p, csif.cs_reg_count);
        p = mali_str(p, " sbs=");
        p = mali_dec(p, csif.scoreboard_slot_count);
        p = mali_str(p, " ep_req=");
        p = mali_hex32(p, grp->CsgIn->EndpointReq);
        p = mali_str(p, " csg_ack=");
        p = mali_hex32(p, grp->CsgOut->Ack);
        p = mali_str(p, " cs0_ack=");
        p = mali_hex32(p, grp->Queues[0].CsOut->Ack);
        p = mali_str(p, "\r\n");
        mali_log_line(b);
    }
    return STATUS_SUCCESS;

fail:
    for (q = 0; q < grp->QueueCount; q++) {
        if (grp->Queues[q].Active && grp->Queues[q].CsIn != NULL) {
            grp->Queues[q].CsIn->Req &= ~MALI_CS_STATE_MASK;
        }
    }
    if (grp->CsgIn != NULL) {
        grp->CsgIn->Req &= ~MALI_CSG_STATE_MASK;
    }
    if (ext->Shared != NULL && ext->Shared->Mem.Va != NULL) {
        mali_mem_clean(&ext->Shared->Mem);
    }
    /*
     * If the firmware already started the group, keep the storage alive and
     * let VM_DESTROY / driver cleanup terminate it instead of freeing memory
     * the firmware may still reference.
     */
    if (ext->Shared != NULL &&
        (grp->CsgOut != NULL && (grp->CsgOut->Ack & MALI_CSG_STATE_MASK) != 0U)) {
        grp->Active = TRUE;
        mali_log_line("mtkmali: UAPI GROUP_CREATE quarantined after partial start\r\n");
        return st;
    }
    if (grp->SuspendPages != 0U && grp->SuspendGpuVa != 0ULL) {
        (void)mali_as0_unmap_buffer(ext, grp->SuspendGpuVa, grp->SuspendPages);
    }
    if (grp->ProtmPages != 0U && grp->ProtmGpuVa != 0ULL) {
        (void)mali_as0_unmap_buffer(ext, grp->ProtmGpuVa, grp->ProtmPages);
    }
    if (vm != NULL && vm->Active && vm->Usable &&
        (grp->CsgOut == NULL || (grp->CsgOut->Ack & MALI_CSG_STATE_MASK) == 0U)) {
        for (q = 0; q < grp->QueueCount; q++) {
            MALI_GROUP_QUEUE *qu = &grp->Queues[q];
            if (qu->Active && qu->RingGpuVa != 0ULL) {
                (void)mali_vm_unmap_kernel_range(ext, vm, qu->RingGpuVa, qu->RingSize);
            }
        }
        if (grp->SyncGpuVa != 0ULL) {
            (void)mali_vm_unmap_kernel_range(ext, vm, grp->SyncGpuVa, MALI_PAGE_SIZE);
        }
    }
    mali_group_free_storage(ext, grp);
    return st;
}

static NTSTATUS mali_uapi_group_destroy_internal(MTKMALI_DEV_EXT *ext, MALI_GROUP *grp)
{
    MALI_VM *vm;
    UINT32 q;
    BOOLEAN safe;
    char b[256];
    char *p;

    if (grp == NULL || !grp->Active) {
        return STATUS_SUCCESS;
    }
    if (!mali_group_terminate(ext, grp)) {
        return STATUS_DEVICE_DATA_ERROR;
    }
    vm = mali_vm_get(ext, grp->VmId);
    safe = TRUE;
    if (grp->SuspendPages != 0U && grp->SuspendGpuVa != 0ULL) {
        if (!mali_as0_unmap_buffer(ext, grp->SuspendGpuVa, grp->SuspendPages)) {
            safe = FALSE;
        }
    }
    if (grp->ProtmPages != 0U && grp->ProtmGpuVa != 0ULL) {
        if (!mali_as0_unmap_buffer(ext, grp->ProtmGpuVa, grp->ProtmPages)) {
            safe = FALSE;
        }
    }
    if (vm != NULL) {
        if (grp->SyncMem.Va != NULL) {
            mali_mem_invalidate(&grp->SyncMem);
            for (q = 0; q < grp->QueueCount; q++) {
                volatile UINT64 *seqp =
                    (volatile UINT64 *)((UINT8 *)grp->SyncMem.Va + (UINT64)q * 64U);
                UINT64 seq = *seqp;
                if (seq > grp->Queues[q].CompletedSeq) {
                    grp->Queues[q].CompletedSeq = seq;
                }
            }
        }
        for (q = 0; q < grp->QueueCount; q++) {
            MALI_GROUP_QUEUE *qu = &grp->Queues[q];
            if (qu->Active && qu->RingGpuVa != 0ULL) {
                if (!NT_SUCCESS(mali_vm_unmap_kernel_range(ext, vm, qu->RingGpuVa, qu->RingSize))) {
                    safe = FALSE;
                }
            }
        }
        if (grp->SyncGpuVa != 0ULL) {
            if (!NT_SUCCESS(mali_vm_unmap_kernel_range(ext, vm, grp->SyncGpuVa, MALI_PAGE_SIZE))) {
                safe = FALSE;
            }
        }
    }
    if (!safe) {
        grp->Timedout = TRUE;
        return STATUS_DEVICE_DATA_ERROR;
    }
    p = b;
    p = mali_str(p, "mtkmali: UAPI GROUP_DESTROY handle=");
    p = mali_dec(p, grp->Slot + 1U);
    p = mali_str(p, "\r\n");
    mali_log_line(b);
    mali_group_free_storage(ext, grp);
    return STATUS_SUCCESS;
}

static NTSTATUS mali_uapi_group_submit(MTKMALI_DEV_EXT *ext, MTKMALI_GROUP_SUBMIT *req)
{
    MALI_GROUP *grp;
    MALI_GROUP_QUEUE *qu;
    MALI_VM *vm;
    MTKMALI_CSIF_INFO csif;
    UINT64 addr_reg;
    UINT64 val_reg;
    UINT64 waitall_mask;
    UINT64 sync_va;
    UINT64 cmds[MALI_UAPI_JOB_WORDS];
    UINT32 n = 0;
    UINT32 w;
    UINT64 extract;
    UINT32 ring_off;
    UINT32 first;
    char b[384];
    char *p;

    if (req == NULL || req->group_handle < 1U || req->stream_size == 0U) {
        return STATUS_INVALID_PARAMETER;
    }
    dsb_sy(); /* drain user NC stores before GPU consumes the stream */
    grp = mali_group_get(ext, req->group_handle);
    if (grp == NULL || grp->Terminated || grp->Timedout || grp->FatalQueues != 0U ||
        req->queue_index >= grp->QueueCount) {
        return STATUS_INVALID_PARAMETER;
    }
    qu = &grp->Queues[req->queue_index];
    if (!qu->Active || req->stream_addr == 0ULL || req->stream_addr >= MALI_VM_FULL_VA ||
        (req->stream_addr & 63ULL) != 0ULL || (req->stream_size & 7U) != 0U ||
        (req->latest_flush & 0x7F000000U) != 0U) {
        return STATUS_INVALID_PARAMETER;
    }
    vm = mali_vm_get(ext, grp->VmId);
    if (vm == NULL || !vm->Usable) {
        return STATUS_DEVICE_DATA_ERROR;
    }
    if (!mali_csf_get_info(ext, &csif) || csif.cs_reg_count < 8U ||
        (csif.cs_reg_count & 1U) != 0U) {
        return STATUS_DEVICE_DATA_ERROR;
    }
    addr_reg = (UINT64)((csif.cs_reg_count - 4U) & ~1U);
    val_reg = addr_reg + 2ULL;
    waitall_mask = (csif.scoreboard_slot_count >= 16U)
                       ? 0xFFFFULL
                       : ((1ULL << csif.scoreboard_slot_count) - 1ULL);

    for (w = 0; w < 200U; w++) {
        mali_mem_invalidate(&ext->Shared->Mem);
        extract = qu->UserOut->Extract;
        if ((qu->InsertPos + MALI_UAPI_JOB_BYTES) - extract <= qu->RingSize) {
            break;
        }
        mali_sleep_ms(1);
    }
    if (w == 200U) {
        return STATUS_IO_TIMEOUT;
    }

    sync_va = grp->SyncGpuVa + (UINT64)req->queue_index * 64ULL;
    mali_zero(cmds, sizeof(cmds));
    cmds[n++] = (2ULL << 56) | (val_reg << 48) | (UINT64)req->latest_flush;
    cmds[n++] = (36ULL << 56) | (0ULL << 48) | (val_reg << 40) | 0x233ULL;
    cmds[n++] = (1ULL << 56) | (addr_reg << 48) | (req->stream_addr & 0x0000FFFFFFFFFFFFULL);
    cmds[n++] = (2ULL << 56) | (val_reg << 48) | (UINT64)req->stream_size;
    cmds[n++] = (3ULL << 56) | (1ULL << 16);
    cmds[n++] = (32ULL << 56) | (addr_reg << 40) | (val_reg << 32);
    cmds[n++] = (3ULL << 56) | (waitall_mask << 16);
    cmds[n++] = (2ULL << 56) | (val_reg << 48) | 0ULL;
    cmds[n++] = (36ULL << 56) | (0ULL << 48) | (val_reg << 40) | 0x233ULL;
    cmds[n++] = (3ULL << 56) | (1ULL << 16);
    cmds[n++] = (1ULL << 56) | (addr_reg << 48) | (sync_va & 0x0000FFFFFFFFFFFFULL);
    cmds[n++] = (1ULL << 56) | (val_reg << 48) | 1ULL;
    cmds[n++] = (51ULL << 56) | (0ULL << 48) | (addr_reg << 40) | (val_reg << 32) | 1ULL;
    cmds[n++] = (47ULL << 56);
    while (n < MALI_UAPI_JOB_WORDS) {
        cmds[n++] = 0ULL;
    }

    ring_off = (UINT32)(qu->InsertPos & (UINT64)(qu->RingSize - 1U));
    first = qu->RingSize - ring_off;
    if (first >= MALI_UAPI_JOB_BYTES) {
        mali_copy((UINT8 *)qu->RingMem.Va + ring_off, cmds, MALI_UAPI_JOB_BYTES);
    } else {
        mali_copy((UINT8 *)qu->RingMem.Va + ring_off, cmds, first);
        mali_copy(qu->RingMem.Va, (const UINT8 *)cmds + first, MALI_UAPI_JOB_BYTES - first);
    }
    mali_mem_clean(&qu->RingMem);

    qu->InsertPos += MALI_UAPI_JOB_BYTES;
    qu->SubmittedSeq++;
    mali_mem_invalidate(&ext->Shared->Mem);
    qu->UserIn->ExtractInit = qu->UserOut->Extract;
    qu->UserIn->Insert = qu->InsertPos;
    mali_mem_clean(&ext->Shared->Mem);
    mali_wr32(ext, REG_CSF_DOORBELL_BASE + (UINT32)qu->DoorbellId * REG_CSF_DOORBELL_STRIDE, 1U);
    dsb_sy();

    req->sequence = qu->SubmittedSeq;
    p = b;
    p = mali_str(p, "mtkmali: UAPI GROUP_SUBMIT group=");
    p = mali_dec(p, req->group_handle);
    p = mali_str(p, " q=");
    p = mali_dec(p, req->queue_index);
    p = mali_str(p, " seq=");
    p = mali_dec(p, (UINT32)qu->SubmittedSeq);
    p = mali_str(p, " stream=");
    p = mali_hex64(p, req->stream_addr);
    p = mali_str(p, " size=");
    p = mali_dec(p, req->stream_size);
    p = mali_str(p, " cs_regs=");
    p = mali_dec(p, csif.cs_reg_count);
    p = mali_str(p, "\r\n");
    mali_log_line(b);
    return STATUS_SUCCESS;
}

/*
 * Service pending CS_TILER_OOM events for a resident group.  The firmware
 * stalls the queue until the host either supplies a fresh tiler heap chunk
 * (heap_start = heap_end = va | (chunk_size >> 12)), or replies 0 so it can
 * fall back to its incremental-rendering exception handler.
 */
static void mali_group_service_tiler_oom(MTKMALI_DEV_EXT *ext, MALI_GROUP *grp)
{
    UINT32 irq;
    UINT32 pending;
    UINT32 handled = 0U;
    UINT32 q;
    static UINT32 reports = 0U;

    if (ext == NULL || grp == NULL || !grp->Active ||
        ext->Shared == NULL || ext->Shared->Mem.Va == NULL ||
        grp->CsgIn == NULL || grp->CsgOut == NULL ||
        grp->GlbIn == NULL || grp->GlbOut == NULL) {
        return;
    }
    mali_mem_invalidate(&ext->Shared->Mem);
    irq = grp->CsgOut->CsIrqReq;
    pending = irq ^ grp->CsgIn->CsIrqAck;
    if (pending == 0U) {
        return;
    }

    for (q = 0; q < grp->QueueCount; q++) {
        UINT32 bit = 1U << q;
        MALI_GROUP_QUEUE *qu;
        MALI_TILER_HEAP *h = NULL;
        UINT64 heap_address;
        UINT64 chunk = 0ULL;
        UINT32 req;
        UINT32 ack;
        UINT32 i;

        if ((pending & bit) == 0U) {
            continue;
        }
        qu = &grp->Queues[q];
        if (!qu->Active || qu->CsIn == NULL || qu->CsOut == NULL) {
            continue;
        }
        req = qu->CsIn->Req;
        ack = qu->CsOut->Ack;
        if (((req ^ ack) & MALI_CS_TILER_OOM_BIT) == 0U) {
            continue;
        }
        heap_address = qu->CsOut->HeapAddress;
        for (i = 0U; i < MALI_MAX_HEAPS; i++) {
            MALI_TILER_HEAP *cand_heap = &ext->TilerHeaps[i];
            if (cand_heap->Active && cand_heap->VmId == grp->VmId &&
                cand_heap->CtxGpuVa == heap_address) {
                h = cand_heap;
                break;
            }
        }
        if (h != NULL) {
            MALI_VM *vm = mali_vm_get(ext, grp->VmId);
            MALI_TILER_CHUNK *new_chunk = mali_tiler_chunk_add(ext, vm, h, FALSE);
            if (new_chunk != NULL) {
                chunk = (new_chunk->GpuVa & ~0xFFFULL) |
                        ((UINT64)h->ChunkSize >> 12);
            }
        }
        qu->CsIn->HeapStart = chunk;
        qu->CsIn->HeapEnd = chunk;
        qu->CsIn->Req = (req & ~MALI_CS_TILER_OOM_BIT) |
                        (ack & MALI_CS_TILER_OOM_BIT);
        handled |= bit;
        if (reports < 32U) {
            char b[384];
            char *p = b;
            reports++;
            p = mali_str(p, "mtkmali: UAPI CS_TILER_OOM group=");
            p = mali_dec(p, grp->Slot + 1U);
            p = mali_str(p, " q=");
            p = mali_dec(p, q);
            p = mali_str(p, " heap=");
            p = mali_hex64(p, heap_address);
            p = mali_str(p, " chunk=");
            p = mali_hex64(p, chunk);
            p = mali_str(p, " count=");
            p = mali_dec(p, h != NULL ? h->ChunkCount : 0U);
            p = mali_str(p, "\r\n");
            mali_log_line(b);
        }
    }

    if (handled != 0U) {
        UINT32 slot_bit = 1U << grp->Slot;
        grp->CsgIn->CsIrqAck = (grp->CsgIn->CsIrqAck & ~handled) |
                                (irq & handled);
        grp->CsgIn->DoorbellReq = (grp->CsgIn->DoorbellReq & ~handled) |
                                  ((~grp->CsgOut->DoorbellAck) & handled);
        grp->GlbIn->DoorbellReq = (grp->GlbIn->DoorbellReq & ~slot_bit) |
                                  ((~grp->GlbOut->DoorbellAck) & slot_bit);
        mali_mem_clean(&ext->Shared->Mem);
        mali_wr32(ext, REG_CSF_DOORBELL_BASE, 1U);
        dsb_sy();
    }
}

static NTSTATUS mali_uapi_syncobj_wait(MTKMALI_DEV_EXT *ext, MTKMALI_SYNCOBJ_WAIT *req)
{
    MALI_GROUP *grp;
    MALI_GROUP_QUEUE *qu;
    volatile UINT64 *seqp;
    UINT64 cur;
    UINT64 timeout_ms;
    UINT32 attempts;
    UINT32 i;
    char b[384];
    char *p;

    if (req == NULL || req->group_handle < 1U || req->sequence == 0ULL) {
        return STATUS_INVALID_PARAMETER;
    }
    grp = mali_group_get(ext, req->group_handle);
    if (grp == NULL || req->queue_index >= grp->QueueCount) {
        return STATUS_INVALID_PARAMETER;
    }
    qu = &grp->Queues[req->queue_index];
    if (!qu->Active || grp->SyncMem.Va == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    seqp = (volatile UINT64 *)((UINT8 *)grp->SyncMem.Va + (UINT64)req->queue_index * 64ULL);
    timeout_ms = req->timeout_ms;
    if (timeout_ms > 600000ULL) {
        timeout_ms = 600000ULL;
    }
    attempts = (timeout_ms == 0ULL) ? 1U : (UINT32)((timeout_ms + 9ULL) / 10ULL);
    for (i = 0; i < attempts; i++) {
        mali_group_service_tiler_oom(ext, grp);
        mali_mem_invalidate(&grp->SyncMem);
        cur = *seqp;
        if (cur > qu->CompletedSeq) {
            qu->CompletedSeq = cur;
        }
        if (cur >= req->sequence) {
            req->completed_sequence = cur;
            req->timed_out = 0U;
            return STATUS_SUCCESS;
        }
        mali_mem_invalidate(&ext->Shared->Mem);
        if (qu->CsOut != NULL &&
            (qu->CsOut->Fatal != 0U || qu->CsOut->Fault != 0U ||
             ((qu->CsOut->Ack ^ qu->CsIn->Req) & MALI_CS_FATAL_BIT) != 0U)) {
            p = b;
            p = mali_str(p, "mtkmali: UAPI wait CS fault group=");
            p = mali_dec(p, req->group_handle);
            p = mali_str(p, " q=");
            p = mali_dec(p, req->queue_index);
            p = mali_str(p, " ack=");
            p = mali_hex32(p, qu->CsOut->Ack);
            p = mali_str(p, " fault=");
            p = mali_hex32(p, qu->CsOut->Fault);
            p = mali_str(p, " fatal=");
            p = mali_hex32(p, qu->CsOut->Fatal);
            p = mali_str(p, " cmd_ptr=");
            p = mali_hex64(p, qu->CsOut->StatusCmdPtr);
            p = mali_str(p, "\r\n");
            mali_log_line(b);
            grp->FatalQueues |= (1U << req->queue_index);
            req->completed_sequence = cur;
            req->timed_out = 0U;
            return STATUS_DEVICE_DATA_ERROR;
        }
        if (i + 1U < attempts) {
            mali_sleep_ms(10);
        }
    }
    mali_mem_invalidate(&grp->SyncMem);
    cur = *seqp;
    if (cur > qu->CompletedSeq) {
        qu->CompletedSeq = cur;
    }
    req->completed_sequence = cur;
    req->timed_out = 1U;
    if (cur >= req->sequence) {
        req->timed_out = 0U;
        return STATUS_SUCCESS;
    }
    p = b;
    p = mali_str(p, "mtkmali: UAPI wait TIMEOUT group=");
    p = mali_dec(p, req->group_handle);
    p = mali_str(p, " q=");
    p = mali_dec(p, req->queue_index);
    p = mali_str(p, " want=");
    p = mali_dec(p, (UINT32)req->sequence);
    p = mali_str(p, " got=");
    p = mali_dec(p, (UINT32)cur);
    p = mali_str(p, " csg_ack=");
    p = mali_hex32(p, grp->CsgOut ? grp->CsgOut->Ack : 0U);
    p = mali_str(p, " cs_ack=");
    p = mali_hex32(p, qu->CsOut ? qu->CsOut->Ack : 0U);
    p = mali_str(p, " cs_fault=");
    p = mali_hex32(p, qu->CsOut ? qu->CsOut->Fault : 0U);
    p = mali_str(p, " cs_fatal=");
    p = mali_hex32(p, qu->CsOut ? qu->CsOut->Fatal : 0U);
    p = mali_str(p, " cmd_ptr=");
    p = mali_hex64(p, qu->CsOut ? qu->CsOut->StatusCmdPtr : 0ULL);
    p = mali_str(p, "\r\n");
    mali_log_line(b);
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS mali_uapi_group_get_state(MTKMALI_DEV_EXT *ext, MTKMALI_GROUP_GET_STATE *req)
{
    MALI_GROUP *grp;
    UINT32 q;
    if (req == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    grp = mali_group_get(ext, req->group_handle);
    if (grp == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    mali_group_service_tiler_oom(ext, grp);
    mali_mem_invalidate(&ext->Shared->Mem);
    for (q = 0; q < grp->QueueCount; q++) {
        MALI_GROUP_QUEUE *qu = &grp->Queues[q];
        if (qu->Active && qu->CsOut != NULL &&
            (qu->CsOut->Fatal != 0U || qu->CsOut->Fault != 0U ||
             ((qu->CsOut->Ack ^ qu->CsIn->Req) & MALI_CS_FATAL_BIT) != 0U)) {
            grp->FatalQueues |= (1U << q);
        }
    }
    req->state = (grp->Timedout ? MTKMALI_GROUP_STATE_TIMEDOUT : 0U) |
                 (grp->FatalQueues ? MTKMALI_GROUP_STATE_FATAL_FAULT : 0U);
    req->fatal_queues = grp->FatalQueues;
    req->pad = 0U;
    return STATUS_SUCCESS;
}

static NTSTATUS mali_uapi_group_destroy(MTKMALI_DEV_EXT *ext, MTKMALI_GROUP_DESTROY *req)
{
    MALI_GROUP *grp;
    if (req == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    grp = mali_group_get(ext, req->group_handle);
    if (grp == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    return mali_uapi_group_destroy_internal(ext, grp);
}

static void mali_uapi_cleanup(MTKMALI_DEV_EXT *ext)
{
    UINT32 i;
    if (ext == NULL) {
        return;
    }
    for (i = 0; i < MALI_MAX_GROUPS; i++) {
        if (ext->Groups[i].Active) {
            if (ext->GpuBase != NULL && ext->McuStarted) {
                if (NT_SUCCESS(mali_uapi_group_destroy_internal(ext, &ext->Groups[i]))) {
                    continue;
                }
            }
            mali_group_free_storage(ext, &ext->Groups[i]);
        }
    }
    for (i = 0; i < MALI_MAX_VMS; i++) {
        MALI_VM *vm = &ext->Vms[i];
        if (vm->Active) {
            UINT32 m;
            mali_tiler_heaps_release_vm(ext, vm->Id, TRUE);
            if (ext->GpuBase != NULL && ext->McuStarted) {
                (void)mali_vm_park(ext, vm);
            }
            if (vm->Mappings != NULL) {
                for (m = 0; m < MALI_MAX_VM_MAPPINGS; m++) {
                    if (vm->Mappings[m].Active) {
                        MALI_BO *bo = mali_bo_get(ext, vm->Mappings[m].BoHandle);
                        if (bo != NULL && bo->PinCount > 0U) {
                            bo->PinCount--;
                        }
                        vm->Mappings[m].Active = FALSE;
                    }
                }
                ExFreePoolWithTag(vm->Mappings, MALI_UAPI_TAG);
                vm->Mappings = NULL;
            }
            while (vm->Tables != NULL) {
                MALI_VM_PT *pt = vm->Tables;
                vm->Tables = pt->Next;
                mali_kmem_free(&pt->Page);
                ExFreePoolWithTag(pt, MALI_UAPI_TAG);
            }
            mali_zero(vm, sizeof(*vm));
        }
    }
    mali_tiler_heaps_release_vm(ext, 0, TRUE);
    for (i = 0; i < MALI_MAX_BOS; i++) {
        MALI_BO *bo = &ext->Bos[i];
        if (bo->Active) {
            if (bo->Mdl != NULL) {
                if (bo->UserVa != NULL) {
                    MmUnmapLockedPages(bo->UserVa, bo->Mdl);
                    bo->UserVa = NULL;
                }
                MmFreePagesFromMdl(bo->Mdl);
                IoFreeMdl(bo->Mdl);
                bo->Mdl = NULL;
            }
            mali_zero(bo, sizeof(*bo));
        }
    }
    ext->DoorbellMask = 0U;
    ext->SharedLayoutDone = FALSE;
    ext->SharedPageCount = 0U;
    mali_zero(ext->SharedUsed, sizeof(ext->SharedUsed));
}

static NTSTATUS mali_uapi_dispatch(MTKMALI_DEV_EXT *ext, ULONG code, PVOID buffer,
                                   ULONG input_len, ULONG output_len, PULONG out_info)
{
    ULONG need = 0;
    ULONG ret_len = 0;
    NTSTATUS st = STATUS_INVALID_DEVICE_REQUEST;

    *out_info = 0;
    if (buffer == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    switch (code) {
    case MTKMALI_IOCTL_DEV_QUERY:
        need = sizeof(MTKMALI_DEV_QUERY);
        if (input_len < need || output_len < need) return STATUS_BUFFER_TOO_SMALL;
        st = mali_uapi_dev_query(ext, (MTKMALI_DEV_QUERY *)buffer);
        ret_len = need;
        break;
    case MTKMALI_IOCTL_VM_CREATE:
        need = sizeof(MTKMALI_VM_CREATE);
        if (input_len < need || output_len < need) return STATUS_BUFFER_TOO_SMALL;
        st = mali_uapi_vm_create(ext, (MTKMALI_VM_CREATE *)buffer);
        ret_len = need;
        break;
    case MTKMALI_IOCTL_VM_DESTROY:
        need = sizeof(MTKMALI_VM_DESTROY);
        if (input_len < need || output_len < need) return STATUS_BUFFER_TOO_SMALL;
        st = mali_uapi_vm_destroy(ext, (MTKMALI_VM_DESTROY *)buffer);
        ret_len = need;
        break;
    case MTKMALI_IOCTL_VM_BIND:
        need = sizeof(MTKMALI_VM_BIND);
        if (input_len < need || output_len < need) return STATUS_BUFFER_TOO_SMALL;
        st = mali_uapi_vm_bind(ext, (MTKMALI_VM_BIND *)buffer);
        ret_len = need;
        break;
    case MTKMALI_IOCTL_VM_GET_STATE:
        need = sizeof(MTKMALI_VM_GET_STATE);
        if (input_len < need || output_len < need) return STATUS_BUFFER_TOO_SMALL;
        st = mali_uapi_vm_get_state(ext, (MTKMALI_VM_GET_STATE *)buffer);
        ret_len = need;
        break;
    case MTKMALI_IOCTL_BO_CREATE:
        need = sizeof(MTKMALI_BO_CREATE);
        if (input_len < need || output_len < need) return STATUS_BUFFER_TOO_SMALL;
        st = mali_uapi_bo_create(ext, (MTKMALI_BO_CREATE *)buffer);
        ret_len = need;
        break;
    case MTKMALI_IOCTL_BO_MMAP_OFFSET:
        need = sizeof(MTKMALI_BO_MMAP_OFFSET);
        if (input_len < need || output_len < need) return STATUS_BUFFER_TOO_SMALL;
        st = mali_uapi_bo_mmap_offset(ext, (MTKMALI_BO_MMAP_OFFSET *)buffer);
        ret_len = need;
        break;
    case MTKMALI_IOCTL_BO_DESTROY:
        need = sizeof(MTKMALI_BO_DESTROY);
        if (input_len < need || output_len < need) return STATUS_BUFFER_TOO_SMALL;
        st = mali_uapi_bo_destroy(ext, (MTKMALI_BO_DESTROY *)buffer);
        ret_len = need;
        break;
    case MTKMALI_IOCTL_BO_SYNC:
        need = sizeof(MTKMALI_BO_SYNC);
        if (input_len < need || output_len < need) return STATUS_BUFFER_TOO_SMALL;
        st = mali_uapi_bo_sync(ext, (MTKMALI_BO_SYNC *)buffer);
        ret_len = need;
        break;
    case MTKMALI_IOCTL_GROUP_CREATE:
        need = sizeof(MTKMALI_GROUP_CREATE);
        if (input_len < need || output_len < need) return STATUS_BUFFER_TOO_SMALL;
        st = mali_uapi_group_create(ext, (MTKMALI_GROUP_CREATE *)buffer);
        ret_len = need;
        break;
    case MTKMALI_IOCTL_GROUP_DESTROY:
        need = sizeof(MTKMALI_GROUP_DESTROY);
        if (input_len < need || output_len < need) return STATUS_BUFFER_TOO_SMALL;
        st = mali_uapi_group_destroy(ext, (MTKMALI_GROUP_DESTROY *)buffer);
        ret_len = need;
        break;
    case MTKMALI_IOCTL_GROUP_SUBMIT:
        need = sizeof(MTKMALI_GROUP_SUBMIT);
        if (input_len < need || output_len < need) return STATUS_BUFFER_TOO_SMALL;
        st = mali_uapi_group_submit(ext, (MTKMALI_GROUP_SUBMIT *)buffer);
        ret_len = need;
        break;
    case MTKMALI_IOCTL_GROUP_GET_STATE:
        need = sizeof(MTKMALI_GROUP_GET_STATE);
        if (input_len < need || output_len < need) return STATUS_BUFFER_TOO_SMALL;
        st = mali_uapi_group_get_state(ext, (MTKMALI_GROUP_GET_STATE *)buffer);
        ret_len = need;
        break;
    case MTKMALI_IOCTL_SYNCOBJ_WAIT:
        need = sizeof(MTKMALI_SYNCOBJ_WAIT);
        if (input_len < need || output_len < need) return STATUS_BUFFER_TOO_SMALL;
        st = mali_uapi_syncobj_wait(ext, (MTKMALI_SYNCOBJ_WAIT *)buffer);
        ret_len = need;
        break;
    case MTKMALI_IOCTL_TILER_HEAP_CREATE:
        need = sizeof(MTKMALI_TILER_HEAP_CREATE);
        if (input_len < need || output_len < need) return STATUS_BUFFER_TOO_SMALL;
        st = mali_uapi_tiler_heap_create(ext, (MTKMALI_TILER_HEAP_CREATE *)buffer);
        ret_len = need;
        break;
    case MTKMALI_IOCTL_TILER_HEAP_DESTROY:
        need = sizeof(MTKMALI_TILER_HEAP_DESTROY);
        if (input_len < need || output_len < need) return STATUS_BUFFER_TOO_SMALL;
        st = mali_uapi_tiler_heap_destroy(ext, (MTKMALI_TILER_HEAP_DESTROY *)buffer);
        ret_len = need;
        break;
    default:
        return STATUS_INVALID_DEVICE_REQUEST;
    }
    *out_info = ret_len;
    return st;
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
    if (ext == NULL) {
        return;
    }
    mali_uapi_cleanup(ext);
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
            ext->SharedLayoutDone = FALSE;
            ext->SharedPageCount = 0;
            ext->DoorbellMask = 0;
            mali_zero(ext->SharedUsed, sizeof(ext->SharedUsed));
            mali_zero(ext->TilerHeaps, sizeof(ext->TilerHeaps));
            if (gMaliCtlExt != NULL) {
                gMaliCtlExt->Ext = ext;
            }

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
        if (gMaliCtlExt != NULL && gMaliCtlExt->Ext == ext) {
            gMaliCtlExt->Ext = NULL;
        }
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
#ifdef MTKMALI_WDDM
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    PDRIVER_DISPATCH prev;

    if (sp->MajorFunction == IRP_MJ_CREATE) {
        prev = gMaliPrevCreate;
    } else if (sp->MajorFunction == IRP_MJ_CLEANUP) {
        prev = gMaliPrevCleanup;
    } else {
        prev = gMaliPrevClose;
    }
    if (Fdo != gMaliCtlDevice && prev != NULL && prev != MtkMaliCreateClose) {
        return prev(Fdo, Irp);
    }
#else
    (void)Fdo;
#endif
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS MtkMaliCtlIoctl(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    MTKMALI_DEV_EXT *ext = NULL;
    NTSTATUS st = STATUS_INVALID_DEVICE_REQUEST;
    ULONG info = 0;

    (void)DeviceObject;
    if (gMaliCtlExt == NULL || gMaliCtlExt->Magic != MALI_CTRL_MAGIC) {
        st = STATUS_NO_SUCH_DEVICE;
    } else if (gMaliCtlExt->Ext == NULL || !gMaliCtlExt->Ext->ProbeDone ||
               !gMaliCtlExt->Ext->ProbeOk || gMaliCtlExt->Ext->GpuBase == NULL ||
               !gMaliCtlExt->Ext->McuStarted) {
        st = MALI_STATUS_DEVICE_NOT_READY;
    } else {
        ext = gMaliCtlExt->Ext;
        st = mali_uapi_dispatch(
            ext,
            sp->Parameters.DeviceIoControl.IoControlCode,
            Irp->AssociatedIrp.SystemBuffer,
            sp->Parameters.DeviceIoControl.InputBufferLength,
            sp->Parameters.DeviceIoControl.OutputBufferLength,
            &info);
    }
    Irp->IoStatus.Status = st;
    Irp->IoStatus.Information = info;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return st;
}

static NTSTATUS MtkMaliIoctl(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    if (gMaliCtlDevice != NULL && DeviceObject == gMaliCtlDevice) {
        return MtkMaliCtlIoctl(DeviceObject, Irp);
    }
#ifdef MTKMALI_WDDM
    if (gMaliPrevIoctl != NULL && gMaliPrevIoctl != MtkMaliIoctl) {
        return gMaliPrevIoctl(DeviceObject, Irp);
    }
#endif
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

/* ---- WDDM KMDOD integration hooks (called from mtkmali_wddm.c) ---- */

#ifdef MTKMALI_WDDM

void MtkMaliWddmLog(const char *line)
{
    mali_log_line(line);
}

void *MtkMaliWddmAdapterCreate(PDEVICE_OBJECT Pdo)
{
    MTKMALI_DEV_EXT *ext = (MTKMALI_DEV_EXT *)ExAllocatePoolWithTag(
        NonPagedPoolNx, sizeof(*ext), 0x694C4B4DU); /* 'iLKM' */
    if (ext == NULL) {
        return NULL;
    }
    mali_zero(ext, sizeof(*ext));
    ext->Pdo = Pdo;
    KeInitializeSpinLock(&ext->IrqLock[0]);
    KeInitializeSpinLock(&ext->IrqLock[1]);
    KeInitializeSpinLock(&ext->IrqLock[2]);
    return ext;
}

NTSTATUS MtkMaliWddmAdapterStart(void *handle, void *resource_list)
{
    MTKMALI_DEV_EXT *ext = (MTKMALI_DEV_EXT *)handle;
    PCM_RESOURCE_LIST res = (PCM_RESOURCE_LIST)resource_list;
    PCM_PARTIAL_RESOURCE_LIST list;
    ULONG i;
    char b[256];
    char *p;

    if (ext == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (res != NULL && res->Count != 0) {
        list = &res->List[0].PartialResourceList;
        for (i = 0; i < list->Count; i++) {
            PCM_PARTIAL_RESOURCE_DESCRIPTOR d = &list->PartialDescriptors[i];
            if (d->Type == CmResourceTypeMemory && ext->GpuBase == NULL) {
                PVOID va = MmMapIoSpace(d->u.Memory.Start, d->u.Memory.Length, MmNonCached);
                if (va != NULL) {
                    ext->GpuBase = va;
                    ext->GpuLen = d->u.Memory.Length;
                }
                p = b;
                p = mali_str(p, "mtkmali: WDDM MMIO phys=");
                p = mali_hex64(p, (UINT64)d->u.Memory.Start.QuadPart);
                p = mali_str(p, " len=");
                p = mali_hex32(p, d->u.Memory.Length);
                p = mali_str(p, " mapped=");
                p = mali_hex64(p, (UINT64)(UINT_PTR)va);
                p = mali_str(p, "\r\n");
                mali_log_line(b);
            } else if (d->Type == CmResourceTypeInterrupt) {
                p = b;
                p = mali_str(p, "mtkmali: WDDM IRQ vector=");
                p = mali_dec(p, d->u.Interrupt.Vector);
                p = mali_str(p, " level=");
                p = mali_dec(p, d->u.Interrupt.Level);
                p = mali_str(p, " group=");
                p = mali_dec(p, d->u.Interrupt.Group);
                p = mali_str(p, " flags=");
                p = mali_hex32(p, d->Flags);
                p = mali_str(p, "\r\n");
                mali_log_line(b);
            }
        }
    }
    if (ext->GpuBase == NULL) {
        mali_log_line("mtkmali: WDDM FAIL no MMIO resource mapped\r\n");
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    /* Quiesce the three IRQ blocks; dxgkrnl dispatches via DxgkDdiInterruptRoutine. */
    mali_wr32(ext, REG_GPU_INT_MASK, 0U);
    mali_wr32(ext, REG_MMU_INT_MASK, 0U);
    mali_wr32(ext, REG_JOB_INT_MASK, 0U);
    mali_wr32(ext, REG_GPU_INT_CLEAR, 0xFFFFFFFFU);
    mali_wr32(ext, REG_MMU_INT_CLEAR, 0xFFFFFFFFU);
    mali_wr32(ext, REG_JOB_INT_CLEAR, 0xFFFFFFFFU);
    dsb_sy();

    ext->ProbeOk = mali_probe(ext);
    ext->ProbeDone = TRUE;
    if (gMaliCtlExt != NULL) {
        gMaliCtlExt->Ext = ext;
    }
    if (ext->ProbeOk) {
        mali_log_line("mtkmali: WDDM CSF probe complete OK\r\n");
    } else {
        mali_log_line("mtkmali: WDDM CSF probe complete FAILED (display continues)\r\n");
    }
    return STATUS_SUCCESS;
}

void MtkMaliWddmAdapterStop(void *handle)
{
    MTKMALI_DEV_EXT *ext = (MTKMALI_DEV_EXT *)handle;
    if (ext == NULL) {
        return;
    }
    if (gMaliCtlExt != NULL && gMaliCtlExt->Ext == ext) {
        gMaliCtlExt->Ext = NULL;
    }
    mali_stop_hardware(ext);
    ext->ProbeDone = FALSE;
    ext->ProbeOk = FALSE;
}

void MtkMaliWddmAdapterDestroy(void *handle)
{
    MTKMALI_DEV_EXT *ext = (MTKMALI_DEV_EXT *)handle;
    if (ext == NULL) {
        return;
    }
    MtkMaliWddmAdapterStop(ext);
    ExFreePoolWithTag(ext, 0x694C4B4DU);
}

BOOLEAN MtkMaliWddmInterrupt(void *handle)
{
    return mali_common_isr(NULL, handle);
}

NTSTATUS MtkMaliWddmCreateControlDevice(PDRIVER_OBJECT DriverObject)
{
    UNICODE_STRING dev_name;
    UNICODE_STRING link_name;
    NTSTATUS st;

    RtlInitUnicodeString(&dev_name, L"\\Device\\MtkMali0");
    RtlInitUnicodeString(&link_name, L"\\DosDevices\\MtkMali0");
    st = IoCreateDevice(DriverObject, sizeof(MTKMALI_CTRL_EXT), &dev_name,
                        FILE_DEVICE_UNKNOWN, FILE_DEVICE_SECURE_OPEN, FALSE, &gMaliCtlDevice);
    if (NT_SUCCESS(st) && gMaliCtlDevice != NULL) {
        gMaliCtlDevice->Flags |= DO_BUFFERED_IO;
        gMaliCtlDevice->Flags &= ~DO_DEVICE_INITIALIZING;
        gMaliCtlExt = (MTKMALI_CTRL_EXT *)gMaliCtlDevice->DeviceExtension;
        mali_zero(gMaliCtlExt, sizeof(*gMaliCtlExt));
        gMaliCtlExt->Magic = MALI_CTRL_MAGIC;
        st = IoCreateSymbolicLink(&link_name, &dev_name);
        if (!NT_SUCCESS(st)) {
            DbgPrint("mtkmali: IoCreateSymbolicLink failed status=0x%08x\n", (UINT32)st);
            IoDeleteDevice(gMaliCtlDevice);
            gMaliCtlDevice = NULL;
            gMaliCtlExt = NULL;
        } else {
            if (DriverObject->MajorFunction[IRP_MJ_CREATE] != MtkMaliCreateClose) {
                gMaliPrevCreate = DriverObject->MajorFunction[IRP_MJ_CREATE];
            }
            if (DriverObject->MajorFunction[IRP_MJ_CLOSE] != MtkMaliCreateClose) {
                gMaliPrevClose = DriverObject->MajorFunction[IRP_MJ_CLOSE];
            }
            if (DriverObject->MajorFunction[IRP_MJ_CLEANUP] != MtkMaliCreateClose) {
                gMaliPrevCleanup = DriverObject->MajorFunction[IRP_MJ_CLEANUP];
            }
            if (DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] != MtkMaliIoctl) {
                gMaliPrevIoctl = DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL];
            }
            gMaliCtlDriver = DriverObject;
            DriverObject->MajorFunction[IRP_MJ_CREATE] = MtkMaliCreateClose;
            DriverObject->MajorFunction[IRP_MJ_CLOSE] = MtkMaliCreateClose;
            DriverObject->MajorFunction[IRP_MJ_CLEANUP] = MtkMaliCreateClose;
            DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = MtkMaliIoctl;
            DbgPrint("mtkmali: control device \\\\.\\MtkMali0 ready\n");
        }
    } else {
        DbgPrint("mtkmali: IoCreateDevice control failed status=0x%08x\n", (UINT32)st);
        st = STATUS_SUCCESS;
    }
    return st;
}

VOID MtkMaliWddmDeleteControlDevice(VOID)
{
    UNICODE_STRING link_name;
    if (gMaliCtlDevice != NULL) {
        RtlInitUnicodeString(&link_name, L"\\DosDevices\\MtkMali0");
        (void)IoDeleteSymbolicLink(&link_name);
        IoDeleteDevice(gMaliCtlDevice);
        gMaliCtlDevice = NULL;
        gMaliCtlExt = NULL;
    }
    if (gMaliCtlDriver != NULL) {
        if (gMaliPrevCreate != NULL) {
            gMaliCtlDriver->MajorFunction[IRP_MJ_CREATE] = gMaliPrevCreate;
        }
        if (gMaliPrevClose != NULL) {
            gMaliCtlDriver->MajorFunction[IRP_MJ_CLOSE] = gMaliPrevClose;
        }
        if (gMaliPrevCleanup != NULL) {
            gMaliCtlDriver->MajorFunction[IRP_MJ_CLEANUP] = gMaliPrevCleanup;
        }
        if (gMaliPrevIoctl != NULL) {
            gMaliCtlDriver->MajorFunction[IRP_MJ_DEVICE_CONTROL] = gMaliPrevIoctl;
        }
        gMaliCtlDriver = NULL;
    }
    gMaliPrevCreate = NULL;
    gMaliPrevClose = NULL;
    gMaliPrevCleanup = NULL;
    gMaliPrevIoctl = NULL;
}

__declspec(dllexport) const void * const g_MtkRelocAnchor = (const void *)&MtkMaliWddmAdapterStart;

#else /* !MTKMALI_WDDM: legacy Phase 3A WDM build (top-level Makefile) */

static VOID MtkMaliUnload(PDRIVER_OBJECT DriverObject)
{
    UNICODE_STRING link_name;
    (void)DriverObject;
    if (gMaliCtlDevice != NULL) {
        RtlInitUnicodeString(&link_name, L"\\DosDevices\\MtkMali0");
        (void)IoDeleteSymbolicLink(&link_name);
        IoDeleteDevice(gMaliCtlDevice);
        gMaliCtlDevice = NULL;
        gMaliCtlExt = NULL;
    }
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    UNICODE_STRING dev_name;
    UNICODE_STRING link_name;
    NTSTATUS st;

    (void)RegistryPath;

    DriverObject->MajorFunction[IRP_MJ_CREATE]         = MtkMaliCreateClose;
    DriverObject->MajorFunction[IRP_MJ_CLOSE]          = MtkMaliCreateClose;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = MtkMaliIoctl;
    DriverObject->MajorFunction[IRP_MJ_PNP]            = MtkMaliPnp;
    DriverObject->MajorFunction[IRP_MJ_POWER]          = MtkMaliPower;
    DriverObject->MajorFunction[IRP_MJ_SYSTEM_CONTROL] = MtkMaliPassThrough;
    DriverObject->DriverExtension->AddDevice           = MtkMaliAddDevice;
    DriverObject->DriverUnload                         = MtkMaliUnload;

    RtlInitUnicodeString(&dev_name, L"\\Device\\MtkMali0");
    RtlInitUnicodeString(&link_name, L"\\DosDevices\\MtkMali0");
    st = IoCreateDevice(DriverObject, sizeof(MTKMALI_CTRL_EXT), &dev_name,
                        FILE_DEVICE_UNKNOWN, FILE_DEVICE_SECURE_OPEN, FALSE, &gMaliCtlDevice);
    if (NT_SUCCESS(st) && gMaliCtlDevice != NULL) {
        gMaliCtlDevice->Flags |= DO_BUFFERED_IO;
        gMaliCtlDevice->Flags &= ~DO_DEVICE_INITIALIZING;
        gMaliCtlExt = (MTKMALI_CTRL_EXT *)gMaliCtlDevice->DeviceExtension;
        mali_zero(gMaliCtlExt, sizeof(*gMaliCtlExt));
        gMaliCtlExt->Magic = MALI_CTRL_MAGIC;
        st = IoCreateSymbolicLink(&link_name, &dev_name);
        if (!NT_SUCCESS(st)) {
            DbgPrint("mtkmali: IoCreateSymbolicLink failed status=0x%08x\n", (UINT32)st);
            IoDeleteDevice(gMaliCtlDevice);
            gMaliCtlDevice = NULL;
            gMaliCtlExt = NULL;
        } else {
            DbgPrint("mtkmali: control device \\\\.\\MtkMali0 ready\n");
        }
    } else {
        DbgPrint("mtkmali: IoCreateDevice control failed status=0x%08x\n", (UINT32)st);
        st = STATUS_SUCCESS;
    }

    DbgPrint("mtkmali: DriverEntry (MT6895 Phase 2A/2B CSF)\n");
    return STATUS_SUCCESS;
}

__declspec(dllexport) const void * const g_MtkRelocAnchor = (const void *)&DriverEntry;

#endif /* MTKMALI_WDDM */
