/*
 * MediaTek MT6895 / Xiaomi Civi 3 (yuechu) Mali-G610 MC6
 * Phase 4A WDDM 2.x display-only miniport (KMDOD) + native brightness.
 *
 * The UEFI SimpleFbDxe driver leaves the panel alive with a GCE-D thread 3
 * self-loop that continuously triggers DSI frames from the 1080x2400
 * (1088-pixel pitch) framebuffer at 0xfe20f000.  This miniport takes over
 * that framebuffer through DxgkCbAcquirePostDisplayOwnership and implements
 * PresentDisplayOnly by copying dirty rectangles into it.  The GPU/CSF
 * engine and the \\.\MtkMali0 control device remain owned by mtkmali.c and
 * are attached through the opaque hooks exported at the bottom of that file.
 *
 * Brightness is exposed through DXGK_BRIGHTNESS_INTERFACE_3 (_2 and v1
 * fallbacks).  The hardware sequence is the verified mtkbl.c GCE/DSI dance:
 * wait for GCE thread 3 to park on WFE TE (0x166), suspend it, send DCS 0x51
 * (12-bit big-endian) on DSI0, then always resume thread 3.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include <ntddk.h>
#ifndef FAR
#define FAR
#endif
#include <windef.h>
#include <winerror.h>
#include <wingdi.h>
#include <winddi.h>
#include <ntddvdeo.h>
#include <d3dkmddi.h>
#include <d3dkmdt.h>
#include <d3dkmthk.h>
#include <dispmprt.h>

/*
 * We build the KMDOD as a WDDM 2.4 DDI contract for maximum compatibility
 * with the Windows 11 26100 dxgkrnl.  The build script supplies
 * -DDXGKDDI_INTERFACE_VERSION=0x9006; refuse to compile with mismatched
 * header layouts (e.g. a future WDDM 3.2 struct size).
 *
 * Rev11 single-variable fix on the Rev10 baseline: keep the 2.4 DDI
 * contract (Data.Version=0x9006) and all Rev8/9/10 behavior, but report
 * DXGK_DRIVERCAPS.WDDMVersion and DXGKQAITYPE_WDDMDEVICECAPS (type 29) as
 * WDDM 2.3 (0x2300).  In dxgkrnl 26100 _UpdateLinkInfo only treats the
 * fallback UpdateMonitorLinkInfo 0xC00000BB as fatal when the reported
 * WDDMVersion is >= 2400; the 2.3 path normalizes that status to success.
 *
 * Rev12 single-variable fix on the Rev11 baseline: restore the
 * DxgkDdiGetScanLine + DxgkDdiControlInterrupt pair (VSync DDI enabled).
 * Real hardware Rev11 reached EnumVidPnCofuncModality but dxgkrnl returned
 * STATUS_GRAPHICS_INVALID_FREQUENCY (0xC01E030A) from target-mode AddMode:
 * DXGK_VIDPNTARGETMODESET_INTERFACE AddMode rejects specified target timing
 * frequencies when the adapter is not IndirectKmd and DxgkDdiControlInterrupt
 * is NULL.  CreateDisplayCore requires GetScanLine and ControlInterrupt to
 * be registered together, so both are enabled again.  Detailed VidPN /
 * CommitVidPn / PresentDisplayOnly step logging is added for verification.
 *
 * Rev13 on the Rev12 baseline: real hardware Rev12 passed EnumVidPnCofuncModality,
 * CommitVidPn and the first PresentDisplayOnly, but DWM stalled on the
 * welcome screen.  Registering DxgkDdiControlInterrupt makes dxgkrnl create
 * a BLTQUEUE_HW_VSYNC_SOURCE (DODPresent a2 = ControlInterrupt != NULL) and
 * require driver VSync notifications; our timer-backed fake VSync did not
 * sustain DWM.  Rev13 follows the Microsoft KMDOD/BDD model instead: leave
 * GetScanLine + ControlInterrupt NULL so dxgkrnl uses its built-in 60Hz
 * emulated VSync source, and report target-mode timing frequencies as
 * D3DKMDT_FREQUENCY_NOTSPECIFIED (AddModeImpl accepts unspecified target
 * timing when ControlInterrupt is NULL; dxgkrnl defaults the emulated
 * cadence to 60/1 and ignores the monitor-frequency mismatch check for
 * display-only adapters without HW VSync).  Monitor mode/EDID keep real
 * panel timing.  Rev13 also logs SetVidPnSourceVisibility arguments and
 * PresentDisplayOnly frames 1/2/5/10/50 plus every 60 frames (bounded).
 *
 * Rev14 on the Rev13 baseline: real hardware Rev13 reached Present frames
 * 1..10 with emulated VSync and visible=1 but displayed black and stopped
 * before frame 50.  Rev14 fixes the present source/copy path and adds
 * diagnostics: map pSource through an IoAllocateMdl/MmProbeAndLockPages
 * system mapping (the BDD/KMDOD contract allows a user-mode pSource),
 * force the first full-screen copy after CommitVidPn/SetVisibility/UpdatePath
 * so a partial dirty rect cannot leave a zeroed framebuffer mostly black,
 * log frames 1..20 plus 50 and every 60 frames with DirtyRect[0], mapped
 * source/destination samples and non-zero grid counts, read back the target
 * framebuffer, and log GCE thread 3 / DSI0 register state after CommitVidPn,
 * frame 1/10 and brightness writes.
 *
 * Rev17 on the Rev16 baseline: real hardware Rev16 proved all three source
 * modes and the full copy/scanout path (boot animation frames 1..20, black /
 * zero clearing frames 21..25), then stopped at the first brightness set-nits
 * call with no frame 26 and with the expected post-brightness hw_state line
 * absent from the log.  Rev17 fixes two blockers:
 *   - brightness callbacks performed ZwCreateFile/ZwWriteFile/ZwClose while
 *     holding a FAST_MUTEX (APC_LEVEL); move all brightness file logging and
 *     the post-brightness hw_state read outside the fast mutex so logging runs
 *     at PASSIVE_LEVEL and the callback is guaranteed to return;
 *   - keep pointer DDIs registered for software cursor mode but return
 *     STATUS_SUCCESS from DxgkDdiSetPointerPosition (dxgkrnl treats a
 *     non-zero status as an invalid driver status) and STATUS_NOT_SUPPORTED
 *     from DxgkDdiSetPointerShape, with bounded call logging.
 * Also log UpdateActiveVidPnPresentPath, QueryVidPnHWCapability fields and
 * empty PresentDisplayOnly calls, and add Display-class AddReg properties to
 * the INF so a real pnputil install populates VgaCompatible/HardwareInformation.
 *
 * Rev16 on the Rev15 baseline: preserve the unique mode Id assigned by
 * pfnCreateNewModeInfo in the source/target mode builders.  Rev15 zeroed the
 * whole D3DKMDT_VIDPN_SOURCE_MODE/D3DKMDT_VIDPN_TARGET_MODE struct before
 * filling it, wiping Id to 0; the second AddMode then failed with
 * STATUS_GRAPHICS_MODE_ID_MUST_BE_UNIQUE (0xC01E0324), aborting
 * EnumVidPnCofuncModality before CommitVidPn.  Extra source modes (X8/sRGB,
 * A8B8G8R8/scRGB) are now non-fatal additions after A8R8G8B8/scRGB.
 *
 * Rev15 on the Rev14 baseline: real hardware Rev14 reached Present frames
 * 1..20 (boot spinner, black clears, DWM double-buffered full-screen black
 * frames) and then re-entered EnumVidPnCofuncModality without reaching
 * frame 50.  Rev15 addresses the Windows 11 DWM/DMM KMDOD compatibility
 * gaps found against a working ARM64 KMDOD and extends diagnostics:
 * publish the canonical X8R8G8B8/sRGB source mode next to A8R8G8B8/scRGB
 * (plus optional A8B8G8R8/scRGB), accept DMM's cross-product canonical
 * source modes in CommitVidPn, preserve compatible nonempty source/target
 * mode sets across cofunctional pivots instead of widening/replacing them,
 * implement RecommendFunctionalVidPn by building and pinning a functional
 * VidPN instead of returning NO_RECOMMENDED (which lets dxgkrnl abandon the
 * target/headless), advertise 8192x8192 CDD texture capability and 4-byte
 * pitch AlignmentShift in DXGK_PRESENTATIONCAPS (all-zero caps advertised a
 * 2048-pixel ceiling below our 2400-pixel panel height), stop zeroing the
 * framebuffer on every CommitVidPn/Visibility-off (which can blank a static
 * DWM desktop until the next present), and apply D3DKMT_MOVE_RECT as true
 * screen-to-screen moves before dirty-rectangle copies.  Present logging
 * now scans the actual source and framebuffer pixels (content/black/zero
 * classification, content pixel count and bounding box) plus rect-local
 * samples for frames 1..50 and every 60 frames so small UI/spinner
 * regions are never missed; GCE/DSI hardware logs and MDL source mapping
 * are retained.
 *
 * Rev10 on the Rev9 WDDM 2.4 baseline:
 * Expose GUID_DEVINTERFACE_DOD_EXTENDED from DxgkDdiQueryInterface with a
 * DxgkDdiUpdateMonitorLinkInfo callback returning success and zero link
 * capabilities.  KMDOD has no integrated-display descriptor, so dxgkrnl
 * _UpdateLinkInfo falls back to UpdateMonitorLinkInfo.  Note that dxgkrnl
 * only queries DOD_EXTENDED when the driver object is \Driver\IndirectKmd,
 * so this interface is retained for completeness but does not affect normal
 * KMDOD instances; Rev11 addresses the fatal status through WDDMVersion.
 */
#define MTK_WDDM_ENABLE_VSYNC_DDI    1
#define MTK_WDDM_ENABLE_POINTER_DDI  1
#define MTK_WDDM_REPORTED_VERSION    DXGKDDI_WDDMv2_3

/*
 * Keep handling the newer DXGKQAITYPE_WDDMDEVICECAPS request as a harmless
 * extra even when the WDDM 2.4 headers do not declare it.
 */
#define MTK_DXGKQAITYPE_WDDMDEVICECAPS 29U
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_6)
typedef DXGK_WDDMDEVICECAPS MTK_DXGK_WDDMDEVICECAPS;
#else
typedef struct _MTK_DXGK_WDDMDEVICECAPS {
    ULONG WDDMVersion;
} MTK_DXGK_WDDMDEVICECAPS;
#endif

/* ---- opaque hooks implemented in mtkmali.c ---- */

extern void     MtkMaliWddmLog(const char *line);
extern void    *MtkMaliWddmAdapterCreate(PDEVICE_OBJECT Pdo);
extern NTSTATUS MtkMaliWddmAdapterStart(void *handle, void *resource_list);
extern void     MtkMaliWddmAdapterStop(void *handle);
extern void     MtkMaliWddmAdapterDestroy(void *handle);
extern BOOLEAN  MtkMaliWddmInterrupt(void *handle);
extern NTSTATUS MtkMaliWddmCreateControlDevice(PDRIVER_OBJECT DriverObject);
extern VOID     MtkMaliWddmDeleteControlDevice(VOID);

/* ---- constants ---- */

#define MTK_WDDM_TAG            0x4D57544BU /* 'KTWM' style pool tag */
#define MTK_MAX_CHILDREN        1U
#define MTK_MAX_VIEWS           1U

#define MTK_DSI0_PHYS           0x14017000ULL
#define MTK_DSI0_SIZE           0x1000U
#define MTK_GCE_PHYS            0x1E980000ULL
#define MTK_GCE_SIZE            0x1000U

/* DSI0 registers */
#define DSI_START               0x000U
#define DSI_INTSTA              0x00CU
#define DSI_CMDQ_SIZE           0x060U
#define DSI_RACK                0x084U
#define DSI_CMDQ0               0xD00U
#define DSI_CMDQ1               0xD04U
#define DSI_CMDQ2               0xD08U

#define DSI_LPRX_RD_RDY         (1U << 0)
#define DSI_CMD_DONE            (1U << 1)
#define DSI_TE_RDY              (1U << 2)
#define DSI_VM_DONE             (1U << 3)
#define DSI_FRAME_DONE          (1U << 4)
#define DSI_BUSY                (1U << 31)
#define DSI_DONE_FLAGS          (DSI_LPRX_RD_RDY | DSI_CMD_DONE | DSI_VM_DONE | DSI_FRAME_DONE)
#define DSI_CMDQ_SIZE_SEL       (1U << 15)

/* MIPI DSI DCS Long Write (len=3, type=0x39, config=LONG_PACKET(2)) */
#define DSI_CMDQ0_DCS_LEN3      0x00033902U

/* GCE-D thread 3 (UEFI SimpleFbDxe frame trigger loop) */
#define GCE_LOOP_THREAD         3U
#define GCE_THR_OFFSET(t)       (0x100U + 0x80U * (t))
#define GCE_THR_ENABLE_TASK     0x04U
#define GCE_THR_SUSPEND_TASK    0x08U
#define GCE_THR_CURR_STATUS     0x0CU
#define GCE_THR_WAIT_TOKEN      0x30U

#define GCE_THR_ENABLED         (1U << 0)
#define GCE_THR_SUSPENDED       (1U << 1)
#define GCE_THR_IS_WAITING      (1U << 31)
#define GCE_EVENT_MASK          0x3FFU
#define GCE_EVENT_TE            0x166U

/* Brightness range: 1..500 nits in 1-nit steps, 12-bit panel raw 1..4095. */
#define MTK_MIN_NITS            1U
#define MTK_MAX_NITS            500U
#define MTK_MIN_RAW             1U
#define MTK_MAX_RAW             4095U
#define MTK_DEFAULT_NITS        200U

/* Panel timing: active 1080x2400, total 1180x2428 at 60/90/120 Hz. */
#define MTK_PANEL_ACTIVE_CX          1080U
#define MTK_PANEL_ACTIVE_CY          2400U
#define MTK_PANEL_TOTAL_CX           1180U
#define MTK_PANEL_TOTAL_CY           2428U
#define MTK_PANEL_REFRESH_COUNT      3U
#define MTK_PANEL_DEFAULT_REFRESH_HZ 60U
#define MTK_PANEL_HSYNC_DEN          1U
#define MTK_PANEL_VSYNC_DEN          1U

static const ULONG g_MtkPanelRefreshHz[MTK_PANEL_REFRESH_COUNT] = {
    60U, 90U, 120U
};
static const ULONG g_MtkPanelHsyncHz[MTK_PANEL_REFRESH_COUNT] = {
    145680U, 218520U, 291360U
};
static const SIZE_T g_MtkPanelPixelRate[MTK_PANEL_REFRESH_COUNT] = {
    171902400ULL, 257853600ULL, 343804800ULL
};

static ULONG MtkPanelRefreshIndex(ULONG RefreshHz)
{
    ULONG Index;
    for (Index = 0; Index < MTK_PANEL_REFRESH_COUNT; Index++) {
        if (g_MtkPanelRefreshHz[Index] == RefreshHz) {
            return Index;
        }
    }
    return 0xFFFFFFFFU;
}

/* ---- logging helpers ---- */

typedef struct _MTK_LINE {
    char *Buf;
    char *Ptr;
    SIZE_T Cap;
} MTK_LINE;

static VOID MtkLineInit(MTK_LINE *L, char *Buf, SIZE_T Cap)
{
    L->Buf = Buf;
    L->Ptr = Buf;
    L->Cap = Cap;
    if (Cap != 0) {
        Buf[0] = '\0';
    }
}

static VOID MtkLineChar(MTK_LINE *L, char Ch)
{
    if ((SIZE_T)(L->Ptr - L->Buf) + 1 < L->Cap) {
        *L->Ptr++ = Ch;
        *L->Ptr = '\0';
    }
}

static VOID MtkLineStr(MTK_LINE *L, const char *Str)
{
    while (*Str != '\0') {
        MtkLineChar(L, *Str++);
    }
}

static VOID MtkLineDec(MTK_LINE *L, ULONG Value)
{
    char Tmp[12];
    int N = 0;
    if (Value == 0) {
        MtkLineChar(L, '0');
        return;
    }
    while (Value != 0 && N < 10) {
        Tmp[N++] = (char)('0' + (Value % 10U));
        Value /= 10U;
    }
    while (N > 0) {
        MtkLineChar(L, Tmp[--N]);
    }
}

static VOID MtkLineHex(MTK_LINE *L, ULONG Value)
{
    static const char Hex[] = "0123456789ABCDEF";
    int Shift;
    MtkLineStr(L, "0x");
    for (Shift = 28; Shift >= 0; Shift -= 4) {
        MtkLineChar(L, Hex[(Value >> Shift) & 0xFU]);
    }
}

static VOID MtkLogLine(MTK_LINE *L)
{
    if (L->Ptr > L->Buf) {
        MtkMaliWddmLog(L->Buf);
    }
}

/* ---- memory / barrier helpers ---- */

static VOID MtkMemZero(PVOID Dst, SIZE_T Len)
{
    UINT8 *P = (UINT8 *)Dst;
    while (Len-- != 0) {
        *P++ = 0;
    }
}

static VOID MtkMemCopy(PVOID Dst, const VOID *Src, SIZE_T Len)
{
    UINT8 *D = (UINT8 *)Dst;
    const UINT8 *S = (const UINT8 *)Src;
    while (Len-- != 0) {
        *D++ = *S++;
    }
}

static inline VOID MtkDsbSy(VOID)
{
#if defined(_M_ARM64) || defined(__aarch64__)
    __asm__ __volatile__("dsb sy" ::: "memory");
#else
    KeMemoryBarrier();
#endif
}

static inline VOID MtkDsbLd(VOID)
{
#if defined(_M_ARM64) || defined(__aarch64__)
    __asm__ __volatile__("dsb ld" ::: "memory");
#endif
}

static inline VOID MtkDsbSt(VOID)
{
#if defined(_M_ARM64) || defined(__aarch64__)
    __asm__ __volatile__("dsb st" ::: "memory");
#endif
}

static inline ULONG MtkRegRead32(volatile ULONG *Base, ULONG Offset)
{
    ULONG Value = *(volatile ULONG *)((volatile UCHAR *)Base + Offset);
    MtkDsbLd();
    return Value;
}

static inline VOID MtkRegWrite32(volatile ULONG *Base, ULONG Offset, ULONG Value)
{
    MtkDsbSt();
    *(volatile ULONG *)((volatile UCHAR *)Base + Offset) = Value;
    MtkDsbSy();
}

/* ---- device context ---- */

typedef struct _MTK_WDDM_DEV {
    PDEVICE_OBJECT Pdo;
    DXGKRNL_INTERFACE Dxgk;
    DXGK_START_INFO StartInfo;
    DXGK_DEVICE_INFO DevInfo;
    DXGK_DISPLAY_INFORMATION DispInfo;

    PVOID FrameBuffer;
    SIZE_T FrameBufferSize;
    volatile LONG DriverStarted;
    BOOLEAN FrameBufferActive;
    BOOLEAN SourceVisible;
    BOOLEAN LoggedFirstPresent;
    BOOLEAN FullscreenPresent;
    volatile LONG PresentErrorLogCount;
    volatile LONG PresentSkipLogCount;
    volatile LONG EmptyPresentLogCount;
    volatile LONG PointerPositionLogCount;
    volatile LONG PointerShapeLogCount;
    volatile LONG ScanLineCallCount;
    volatile LONG VsyncEnableCount;
    volatile LONG VsyncDisableCount;
    volatile LONG VsyncDpcCount;
    UINT SrcModeWidth;
    UINT SrcModeHeight;
    D3DKMDT_VIDPN_PRESENT_PATH_SCALING Scaling;
    D3DKMDT_VIDPN_PRESENT_PATH_ROTATION Rotation;
    DEVICE_POWER_STATE MonitorPowerState;
    DEVICE_POWER_STATE AdapterPowerState;
    volatile LONG PresentCount;

    PVOID GpuHandle;

    volatile ULONG *DsiRegs;
    volatile ULONG *GceRegs;
    FAST_MUTEX BrightnessLock;
    BOOLEAN BrightnessHwReady;
    ULONG CurrentNits;
    ULONG TargetNits;
    ULONG CurrentRaw;
    ULONG SetCount;
    ULONG LastWaitedTe;
    ULONG LastSuspendOk;
    ULONG LastDsiOk;
    ULONG BrightnessLogCount;
    volatile LONG RefCount;
    volatile LONG Removed;
    ULONG InterfaceLogMask;

    KTIMER VsyncTimer;
    KDPC VsyncDpc;
    volatile LONG VsyncEnabled;
    volatile LONG VsyncSyncFailCount;
    LARGE_INTEGER LastVsyncQpc;
    LONGLONG QpcFreq;
    volatile LONG VsyncCount;
    /* Rev18: PASSIVE VSync notification worker and panel refresh state. */
    KEVENT VsyncWake;
    KEVENT VsyncStopEvent;
    HANDLE VsyncThreadHandle;
    PVOID VsyncThreadObject;
    volatile LONG VsyncStop;
    volatile LONG VsyncNotifyEnabled;
    volatile LONG VsyncNotifyOkCount;
    volatile LONG VsyncTimerResRaised;
    volatile ULONG ActiveRefreshHz;
    BOOLEAN RefreshProgrammed;
    ULONG RefreshSwitchCount;
} MTK_WDDM_DEV;

/* ---- brightness hardware (ported from verified mtkbl.c) ---- */

static BOOLEAN MtkDsiWaitIdle(volatile ULONG *Dsi, ULONG TimeoutUs)
{
    for (;;) {
        ULONG IntSta = MtkRegRead32(Dsi, DSI_INTSTA);
        if ((IntSta & DSI_BUSY) == 0) {
            if ((IntSta & DSI_DONE_FLAGS) != 0) {
                MtkRegWrite32(Dsi, DSI_INTSTA, IntSta & ~DSI_DONE_FLAGS);
            }
            return TRUE;
        }
        if ((IntSta & DSI_DONE_FLAGS) != 0) {
            MtkRegWrite32(Dsi, DSI_RACK, 1U);
            MtkRegWrite32(Dsi, DSI_INTSTA, IntSta & ~DSI_DONE_FLAGS);
        }
        if (TimeoutUs == 0) {
            return FALSE;
        }
        {
            ULONG Step = (TimeoutUs >= 50U) ? 50U : TimeoutUs;
            KeStallExecutionProcessor(Step);
            TimeoutUs -= Step;
        }
    }
}

/* Send one MIPI-DSI DCS packet (short or long) through DSI0 CMDQ.
 * Layout matches MTK mtk_dsi_cmdq(): word0 = (len<<16)|(type<<8)|config,
 * payload bytes start at CMDQ0+4 for long packets; len<=2 is a short packet. */
static NTSTATUS MtkDsiSendPacket(volatile ULONG *Dsi, const UINT8 *Data, ULONG Len)
{
    ULONG Words[4];
    ULONG WordCount;
    ULONG SizeReg;
    ULONG Index;

    if (Dsi == NULL || Data == NULL || Len == 0 || Len > 6) {
        return STATUS_INVALID_PARAMETER;
    }
    MtkMemZero(Words, sizeof(Words));
    if (Len > 2) {
        Words[0] = (Len << 16) | (0x39U << 8) | 0x02U;
        WordCount = 1U + (Len + 3U) / 4U;
        for (Index = 0; Index < Len; Index++) {
            Words[1U + (Index / 4U)] |= ((ULONG)Data[Index]) << ((Index % 4U) * 8U);
        }
    } else {
        ULONG Type = (Len == 1U) ? 0x05U : 0x15U;
        Words[0] = ((ULONG)Data[0] << 16) | (Type << 8);
        if (Len == 2U) {
            Words[0] |= ((ULONG)Data[1] << 24);
        }
        WordCount = 1U;
    }
    if (!MtkDsiWaitIdle(Dsi, 30000U)) {
        return STATUS_IO_TIMEOUT;
    }
    for (Index = 0; Index < WordCount; Index++) {
        MtkRegWrite32(Dsi, DSI_CMDQ0 + (Index * 4U), Words[Index]);
    }
    SizeReg = MtkRegRead32(Dsi, DSI_CMDQ_SIZE);
    MtkRegWrite32(Dsi, DSI_CMDQ_SIZE,
                  (SizeReg & ~0xFFU) | WordCount | DSI_CMDQ_SIZE_SEL);
    MtkRegWrite32(Dsi, DSI_START, 0U);
    MtkRegWrite32(Dsi, DSI_START, 1U);
    if (!MtkDsiWaitIdle(Dsi, 30000U)) {
        return STATUS_IO_TIMEOUT;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS MtkBrightnessWriteRawLocked(MTK_WDDM_DEV *Dev, ULONG Level)
{
    volatile ULONG *Dsi;
    volatile ULONG *GceThr;
    BOOLEAN Suspended = FALSE;
    ULONG WaitedTe = 0;
    ULONG SuspendOk = 0;
    ULONG DsiOk = 0;
    NTSTATUS Status = STATUS_IO_TIMEOUT;
    ULONG ThrEn;
    ULONG Waited;

    if (Dev == NULL || !Dev->BrightnessHwReady ||
        Dev->DsiRegs == NULL || Dev->GceRegs == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (Level > MTK_MAX_RAW) {
        Level = MTK_MAX_RAW;
    }

    Dsi = Dev->DsiRegs;
    GceThr = (volatile ULONG *)((volatile UCHAR *)Dev->GceRegs +
                                GCE_THR_OFFSET(GCE_LOOP_THREAD));

    /* 1. If GCE thread 3 runs, wait for the inter-frame WFE TE window. */
    ThrEn = MtkRegRead32(GceThr, GCE_THR_ENABLE_TASK);
    if ((ThrEn & GCE_THR_ENABLED) != 0) {
        for (Waited = 0; Waited < 50000U; Waited += 50U) {
            ULONG Wt = MtkRegRead32(GceThr, GCE_THR_WAIT_TOKEN);
            if ((Wt & (GCE_THR_IS_WAITING | GCE_EVENT_MASK)) ==
                (GCE_THR_IS_WAITING | GCE_EVENT_TE)) {
                WaitedTe = 1;
                break;
            }
            KeStallExecutionProcessor(50U);
        }

        /* 2. Suspend GCE thread 3. */
        MtkRegWrite32(GceThr, GCE_THR_SUSPEND_TASK, 1U);
        Suspended = TRUE;

        for (Waited = 0; Waited < 2000U; Waited += 10U) {
            if ((MtkRegRead32(GceThr, GCE_THR_CURR_STATUS) &
                 GCE_THR_SUSPENDED) != 0) {
                SuspendOk = 1;
                break;
            }
            KeStallExecutionProcessor(10U);
        }
    } else {
        SuspendOk = 1;
    }

    /* 3. Wait for DSI0 idle and send DCS 0x51 long write. */
    if (MtkDsiWaitIdle(Dsi, 30000U)) {
        ULONG Hi = (Level >> 8) & 0x0FU;
        ULONG Lo = Level & 0xFFU;
        ULONG Cmdq1 = (Lo << 16) | (Hi << 8) | 0x51U;
        ULONG SizeReg = MtkRegRead32(Dsi, DSI_CMDQ_SIZE);

        MtkRegWrite32(Dsi, DSI_CMDQ0, DSI_CMDQ0_DCS_LEN3);
        MtkRegWrite32(Dsi, DSI_CMDQ1, Cmdq1);
        MtkRegWrite32(Dsi, DSI_CMDQ_SIZE,
                      (SizeReg & ~0xFFU) | 2U | DSI_CMDQ_SIZE_SEL);
        MtkRegWrite32(Dsi, DSI_START, 0U);
        MtkRegWrite32(Dsi, DSI_START, 1U);

        /* 4. Wait for command completion and acknowledge. */
        if (MtkDsiWaitIdle(Dsi, 30000U)) {
            DsiOk = 1;
            Dev->CurrentRaw = Level;
            Status = STATUS_SUCCESS;
        }
    }

    /* 5. ALWAYS resume GCE thread 3 so display refresh never stalls. */
    if (Suspended) {
        MtkRegWrite32(GceThr, GCE_THR_SUSPEND_TASK, 0U);
    }

    Dev->LastWaitedTe = WaitedTe;
    Dev->LastSuspendOk = SuspendOk;
    Dev->LastDsiOk = DsiOk;
    return Status;
}

/* MTK panel m9_42_02_0a DSC CMD: GIR-off refresh-rate sequences
 * (panel driver giroff_60HZ / giroff_90HZ / giroff_120HZ). */
typedef struct _MTK_PANEL_DCS_CMD {
    UINT8 Len;
    UINT8 Data[6];
} MTK_PANEL_DCS_CMD;

static const MTK_PANEL_DCS_CMD g_MtkPanelSeq60Off[] = {
    { 2, { 0x2F, 0x03 } },
    { 2, { 0x5F, 0x01 } },
    { 6, { 0xF0, 0x55, 0xAA, 0x52, 0x08, 0x00 } },
    { 2, { 0x6F, 0x0A } },
    { 2, { 0xC0, 0x00 } },
    { 6, { 0xF0, 0x55, 0xAA, 0x52, 0x08, 0x02 } },
    { 2, { 0xCC, 0x30 } },
    { 2, { 0xCE, 0x01 } },
    { 2, { 0xCC, 0x00 } },
};

static const MTK_PANEL_DCS_CMD g_MtkPanelSeq90Off[] = {
    { 2, { 0x2F, 0x04 } },
    { 2, { 0x5F, 0x01 } },
    { 6, { 0xF0, 0x55, 0xAA, 0x52, 0x08, 0x00 } },
    { 2, { 0x6F, 0x0B } },
    { 2, { 0xC0, 0x80 } },
    { 6, { 0xF0, 0x55, 0xAA, 0x52, 0x08, 0x02 } },
    { 2, { 0xCC, 0x30 } },
    { 2, { 0xCE, 0x01 } },
    { 2, { 0xCC, 0x00 } },
};

static const MTK_PANEL_DCS_CMD g_MtkPanelSeq120Off[] = {
    { 2, { 0x2F, 0x02 } },
    { 2, { 0x5F, 0x01 } },
    { 6, { 0xF0, 0x55, 0xAA, 0x52, 0x08, 0x00 } },
    { 2, { 0x6F, 0x09 } },
    { 2, { 0xC0, 0x20 } },
    { 6, { 0xF0, 0x55, 0xAA, 0x52, 0x08, 0x02 } },
    { 2, { 0xCC, 0x30 } },
    { 2, { 0xCE, 0x01 } },
    { 2, { 0xCC, 0x00 } },
};

/* Called with BrightnessLock held.  Suspends the GCE frame-trigger thread
 * around the DSI command sequence and always resumes it. */
static NTSTATUS MtkPanelProgramRefreshLocked(MTK_WDDM_DEV *Dev, ULONG RefreshHz)
{
    const MTK_PANEL_DCS_CMD *Seq = NULL;
    ULONG Count = 0;
    volatile ULONG *Dsi;
    volatile ULONG *GceThr;
    BOOLEAN Suspended = FALSE;
    ULONG WaitedTe = 0;
    ULONG SuspendOk = 0;
    ULONG ThrEn;
    ULONG Waited;
    ULONG Index;
    NTSTATUS Status = STATUS_SUCCESS;

    if (Dev == NULL || !Dev->BrightnessHwReady ||
        Dev->DsiRegs == NULL || Dev->GceRegs == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }
    if (RefreshHz == 60U) {
        Seq = g_MtkPanelSeq60Off;
        Count = sizeof(g_MtkPanelSeq60Off) / sizeof(g_MtkPanelSeq60Off[0]);
    } else if (RefreshHz == 90U) {
        Seq = g_MtkPanelSeq90Off;
        Count = sizeof(g_MtkPanelSeq90Off) / sizeof(g_MtkPanelSeq90Off[0]);
    } else if (RefreshHz == 120U) {
        Seq = g_MtkPanelSeq120Off;
        Count = sizeof(g_MtkPanelSeq120Off) / sizeof(g_MtkPanelSeq120Off[0]);
    } else {
        return STATUS_INVALID_PARAMETER;
    }

    Dsi = Dev->DsiRegs;
    GceThr = (volatile ULONG *)((volatile UCHAR *)Dev->GceRegs +
                                GCE_THR_OFFSET(GCE_LOOP_THREAD));
    ThrEn = MtkRegRead32(GceThr, GCE_THR_ENABLE_TASK);
    if ((ThrEn & GCE_THR_ENABLED) != 0) {
        for (Waited = 0; Waited < 50000U; Waited += 50U) {
            ULONG Wt = MtkRegRead32(GceThr, GCE_THR_WAIT_TOKEN);
            if ((Wt & (GCE_THR_IS_WAITING | GCE_EVENT_MASK)) ==
                (GCE_THR_IS_WAITING | GCE_EVENT_TE)) {
                WaitedTe = 1;
                break;
            }
            KeStallExecutionProcessor(50U);
        }
        MtkRegWrite32(GceThr, GCE_THR_SUSPEND_TASK, 1U);
        Suspended = TRUE;
        for (Waited = 0; Waited < 2000U; Waited += 10U) {
            if ((MtkRegRead32(GceThr, GCE_THR_CURR_STATUS) &
                 GCE_THR_SUSPENDED) != 0) {
                SuspendOk = 1;
                break;
            }
            KeStallExecutionProcessor(10U);
        }
    } else {
        SuspendOk = 1;
    }

    if (!MtkDsiWaitIdle(Dsi, 30000U)) {
        Status = STATUS_IO_TIMEOUT;
    }
    for (Index = 0; NT_SUCCESS(Status) && Index < Count; Index++) {
        Status = MtkDsiSendPacket(Dsi, Seq[Index].Data, Seq[Index].Len);
        if (NT_SUCCESS(Status)) {
            KeStallExecutionProcessor(100U);
        }
    }
    if (Suspended) {
        MtkRegWrite32(GceThr, GCE_THR_SUSPEND_TASK, 0U);
    }
    Dev->LastWaitedTe = WaitedTe;
    Dev->LastSuspendOk = SuspendOk;
    Dev->LastDsiOk = NT_SUCCESS(Status) ? 1U : 0U;
    if (NT_SUCCESS(Status)) {
        Dev->ActiveRefreshHz = RefreshHz;
        Dev->RefreshProgrammed = TRUE;
        Dev->RefreshSwitchCount++;
    }
    return Status;
}

static VOID MtkPanelApplyRefresh(MTK_WDDM_DEV *Dev, ULONG RefreshHz)
{
    ULONG PrevHz;
    ULONG Switches;
    NTSTATUS Status;
    BOOLEAN Needed;
    char Buf[256];
    MTK_LINE L;

    if (Dev == NULL) {
        return;
    }
    if (RefreshHz != 60U && RefreshHz != 90U && RefreshHz != 120U) {
        RefreshHz = MTK_PANEL_DEFAULT_REFRESH_HZ;
    }
    PrevHz = Dev->ActiveRefreshHz;
    Needed = (!Dev->RefreshProgrammed || PrevHz != RefreshHz);
    Status = STATUS_SUCCESS;
    if (Needed) {
        ExAcquireFastMutex(&Dev->BrightnessLock);
        Status = MtkPanelProgramRefreshLocked(Dev, RefreshHz);
        ExReleaseFastMutex(&Dev->BrightnessLock);
    }
    Dev->ActiveRefreshHz = RefreshHz;
    Switches = Dev->RefreshSwitchCount;
    MtkLineInit(&L, Buf, sizeof(Buf));
    MtkLineStr(&L, "mtkmali: WDDM panel refresh hz=");
    MtkLineDec(&L, RefreshHz);
    MtkLineStr(&L, " prev=");
    MtkLineDec(&L, PrevHz);
    MtkLineStr(&L, " needed=");
    MtkLineDec(&L, Needed ? 1U : 0U);
    MtkLineStr(&L, " status=");
    MtkLineHex(&L, (ULONG)Status);
    MtkLineStr(&L, " switches=");
    MtkLineDec(&L, Switches);
    MtkLineStr(&L, "\r\n");
    MtkLogLine(&L);
}

static ULONG MtkRawFromNits(ULONG Nits)
{
    ULONG Raw;
    if (Nits < MTK_MIN_NITS) {
        Nits = MTK_MIN_NITS;
    }
    if (Nits > MTK_MAX_NITS) {
        Nits = MTK_MAX_NITS;
    }
    Raw = (Nits * MTK_MAX_RAW + (MTK_MAX_NITS / 2U)) / MTK_MAX_NITS;
    if (Raw < MTK_MIN_RAW) {
        Raw = MTK_MIN_RAW;
    }
    if (Raw > MTK_MAX_RAW) {
        Raw = MTK_MAX_RAW;
    }
    return Raw;
}

static ULONG MtkNitsFromPercent(ULONG Percent)
{
    ULONG Nits;
    if (Percent > 100U) {
        Percent = 100U;
    }
    Nits = (Percent * MTK_MAX_NITS + 50U) / 100U;
    if (Nits < MTK_MIN_NITS) {
        Nits = MTK_MIN_NITS;
    }
    if (Nits > MTK_MAX_NITS) {
        Nits = MTK_MAX_NITS;
    }
    return Nits;
}

static ULONG MtkPercentFromNits(ULONG Nits)
{
    ULONG Percent;
    if (Nits < MTK_MIN_NITS) {
        Nits = MTK_MIN_NITS;
    }
    if (Nits > MTK_MAX_NITS) {
        Nits = MTK_MAX_NITS;
    }
    Percent = (Nits * 100U + (MTK_MAX_NITS / 2U)) / MTK_MAX_NITS;
    if (Percent > 100U) {
        Percent = 100U;
    }
    return Percent;
}

static VOID MtkLogBrightnessSet(const char *Kind, ULONG Nits, ULONG Raw,
                                ULONG CurrentNits, NTSTATUS Status,
                                ULONG SetCount, ULONG WaitedTe,
                                ULONG SuspendOk, ULONG DsiOk)
{
    char Buf[400];
    MTK_LINE L;
    MtkLineInit(&L, Buf, sizeof(Buf));
    MtkLineStr(&L, "mtkmali: WDDM brightness ");
    MtkLineStr(&L, Kind);
    MtkLineStr(&L, " nits=");
    MtkLineDec(&L, Nits);
    MtkLineStr(&L, " raw=");
    MtkLineDec(&L, Raw);
    MtkLineStr(&L, " pct=");
    MtkLineDec(&L, MtkPercentFromNits(CurrentNits));
    MtkLineStr(&L, " status=");
    MtkLineHex(&L, (ULONG)Status);
    MtkLineStr(&L, " count=");
    MtkLineDec(&L, SetCount);
    MtkLineStr(&L, " te=");
    MtkLineDec(&L, WaitedTe);
    MtkLineStr(&L, " susp=");
    MtkLineDec(&L, SuspendOk);
    MtkLineStr(&L, " dsi=");
    MtkLineDec(&L, DsiOk);
    MtkLineStr(&L, "\r\n");
    MtkLogLine(&L);
}

typedef struct _MTK_HW_STATE_SNAPSHOT {
    ULONG ThrEn;
    ULONG ThrSusp;
    ULONG ThrStatus;
    ULONG ThrWait;
    ULONG DsiIntSta;
    ULONG DsiStart;
    ULONG DsiCmdqSize;
} MTK_HW_STATE_SNAPSHOT;

static VOID MtkReadHwStateLocked(MTK_WDDM_DEV *Dev,
                                 MTK_HW_STATE_SNAPSHOT *State)
{
    volatile ULONG *GceThr = NULL;

    if (State == NULL) {
        return;
    }
    MtkMemZero(State, sizeof(*State));
    if (Dev == NULL) {
        return;
    }
    if (Dev->GceRegs != NULL) {
        GceThr = (volatile ULONG *)((volatile UCHAR *)Dev->GceRegs +
                                    GCE_THR_OFFSET(GCE_LOOP_THREAD));
        State->ThrEn = MtkRegRead32(GceThr, GCE_THR_ENABLE_TASK);
        State->ThrSusp = MtkRegRead32(GceThr, GCE_THR_SUSPEND_TASK);
        State->ThrStatus = MtkRegRead32(GceThr, GCE_THR_CURR_STATUS);
        State->ThrWait = MtkRegRead32(GceThr, GCE_THR_WAIT_TOKEN);
    }
    if (Dev->DsiRegs != NULL) {
        State->DsiIntSta = MtkRegRead32(Dev->DsiRegs, DSI_INTSTA);
        State->DsiStart = MtkRegRead32(Dev->DsiRegs, DSI_START);
        State->DsiCmdqSize = MtkRegRead32(Dev->DsiRegs, DSI_CMDQ_SIZE);
    }
}

static VOID MtkLogHwStateSnapshot(const char *Tag,
                                  const MTK_HW_STATE_SNAPSHOT *State)
{
    char Buf[448];
    MTK_LINE L;

    if (State == NULL) {
        return;
    }
    MtkLineInit(&L, Buf, sizeof(Buf));
    MtkLineStr(&L, "mtkmali: WDDM hw_state tag=");
    MtkLineStr(&L, Tag);
    MtkLineStr(&L, " gce_en=");
    MtkLineHex(&L, State->ThrEn);
    MtkLineStr(&L, " gce_susp=");
    MtkLineHex(&L, State->ThrSusp);
    MtkLineStr(&L, " gce_status=");
    MtkLineHex(&L, State->ThrStatus);
    MtkLineStr(&L, " gce_wait=");
    MtkLineHex(&L, State->ThrWait);
    MtkLineStr(&L, " dsi_intsta=");
    MtkLineHex(&L, State->DsiIntSta);
    MtkLineStr(&L, " dsi_start=");
    MtkLineHex(&L, State->DsiStart);
    MtkLineStr(&L, " dsi_cmdq=");
    MtkLineHex(&L, State->DsiCmdqSize);
    MtkLineStr(&L, "\r\n");
    MtkLogLine(&L);
}

static VOID MtkLogHwState(MTK_WDDM_DEV *Dev, const char *Tag)
{
    MTK_HW_STATE_SNAPSHOT State;
    MtkReadHwStateLocked(Dev, &State);
    MtkLogHwStateSnapshot(Tag, &State);
}

static NTSTATUS MtkBrightnessApplyNitsLocked(MTK_WDDM_DEV *Dev, ULONG Nits)
{
    ULONG Raw;
    NTSTATUS Status;

    if (Dev == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (Nits < MTK_MIN_NITS) {
        Nits = MTK_MIN_NITS;
    }
    if (Nits > MTK_MAX_NITS) {
        Nits = MTK_MAX_NITS;
    }
    Raw = MtkRawFromNits(Nits);

    if (!Dev->BrightnessHwReady || Dev->DsiRegs == NULL || Dev->GceRegs == NULL) {
        return STATUS_DEVICE_NOT_READY;
    }

    if (Dev->SetCount != 0U && Dev->CurrentRaw == Raw) {
        Dev->TargetNits = Nits;
        Dev->CurrentNits = Nits;
        return STATUS_SUCCESS;
    }

    Status = MtkBrightnessWriteRawLocked(Dev, Raw);
    if (NT_SUCCESS(Status)) {
        Dev->CurrentNits = Nits;
        Dev->TargetNits = Nits;
        Dev->SetCount++;
    }
    return Status;
}

static NTSTATUS MtkBrightnessSetAndLog(MTK_WDDM_DEV *Dev, ULONG Nits,
                                       const char *Kind)
{
    NTSTATUS Status;
    BOOLEAN ShouldLog;
    ULONG Raw;
    ULONG CurrentNits;
    ULONG SetCount;
    ULONG WaitedTe;
    ULONG SuspendOk;
    ULONG DsiOk;
    MTK_HW_STATE_SNAPSHOT HwState;

    if (Dev == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    MtkMemZero(&HwState, sizeof(HwState));
    ExAcquireFastMutex(&Dev->BrightnessLock);
    Status = MtkBrightnessApplyNitsLocked(Dev, Nits);
    ShouldLog = (Dev->BrightnessLogCount < 24U) || !NT_SUCCESS(Status);
    if (ShouldLog) {
        Dev->BrightnessLogCount++;
        MtkReadHwStateLocked(Dev, &HwState);
    }
    Raw = Dev->CurrentRaw;
    CurrentNits = Dev->CurrentNits;
    SetCount = Dev->SetCount;
    WaitedTe = Dev->LastWaitedTe;
    SuspendOk = Dev->LastSuspendOk;
    DsiOk = Dev->LastDsiOk;
    ExReleaseFastMutex(&Dev->BrightnessLock);

    /* Never do file I/O while holding the fast mutex: ExAcquireFastMutex
     * runs at APC_LEVEL.  The Rev15/Rev16 logs ended right after the first
     * brightness log line before the post-brightness hw_state line could be
     * emitted.  Hardware state is snapshotted under the lock (so StopDevice
     * cannot unmap the registers), then both log lines are written at
     * PASSIVE_LEVEL after release. */
    if (ShouldLog) {
        MtkLogBrightnessSet(Kind, Nits, Raw, CurrentNits, Status,
                            SetCount, WaitedTe, SuspendOk, DsiOk);
        MtkLogHwStateSnapshot("after_brightness", &HwState);
    }
    return Status;
}

/* ---- brightness interface callbacks ---- */

static NTSTATUS MtkBrightnessGetPossible(PVOID Context, ULONG BufferSize,
                                         PUCHAR LevelCount,
                                         PUCHAR BrightnessLevels)
{
    ULONG Index;
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)Context;

    if (Dev == NULL || LevelCount == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    *LevelCount = 101U;
    if (BufferSize < 101U) {
        return STATUS_BUFFER_TOO_SMALL;
    }
    if (BrightnessLevels == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    for (Index = 0; Index <= 100U; Index++) {
        BrightnessLevels[Index] = (UCHAR)Index;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS MtkBrightnessSetPercent(PVOID Context, UCHAR Brightness)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)Context;
    ULONG Nits = MtkNitsFromPercent(Brightness);

    if (Dev == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    return MtkBrightnessSetAndLog(Dev, Nits, "set-pct");
}

static NTSTATUS MtkBrightnessGetPercent(PVOID Context, PUCHAR Brightness)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)Context;

    if (Dev == NULL || Brightness == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    ExAcquireFastMutex(&Dev->BrightnessLock);
    *Brightness = (UCHAR)MtkPercentFromNits(Dev->CurrentNits);
    ExReleaseFastMutex(&Dev->BrightnessLock);
    return STATUS_SUCCESS;
}

static VOID MtkBrightnessFillCaps(DXGK_BRIGHTNESS_CAPS *Caps, BOOLEAN Nits)
{
    MtkMemZero(Caps, sizeof(*Caps));
    Caps->SmoothBrightness = 1U;
    Caps->AdaptiveBrightness = 0U;
    Caps->NitsBrightness = Nits ? 1U : 0U;
}

static NTSTATUS MtkBrightnessGetCaps2(PVOID Context,
                                      DXGK_BRIGHTNESS_CAPS *Caps)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)Context;
    if (Dev == NULL || Caps == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    MtkBrightnessFillCaps(Caps, FALSE);
    return STATUS_SUCCESS;
}

static NTSTATUS MtkBrightnessGetCaps3(PVOID Context, ULONG ChildUid,
                                      DXGK_BRIGHTNESS_CAPS *Caps)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)Context;
    UNREFERENCED_PARAMETER(ChildUid);
    if (Dev == NULL || Caps == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    MtkBrightnessFillCaps(Caps, TRUE);
    return STATUS_SUCCESS;
}

static NTSTATUS MtkBrightnessSetState(PVOID Context,
                                      DXGK_BRIGHTNESS_STATE *State)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)Context;
    if (Dev == NULL || State == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS MtkBrightnessSetOptimization(PVOID Context,
                                             DXGK_BACKLIGHT_OPTIMIZATION_LEVEL Level)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)Context;
    if (Dev == NULL || KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    if ((ULONG)Level > 4U) {
        return STATUS_INVALID_PARAMETER;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS MtkBrightnessSetOptimization3(PVOID Context, ULONG ChildUid,
                                              DXGK_BACKLIGHT_OPTIMIZATION_LEVEL Level)
{
    UNREFERENCED_PARAMETER(ChildUid);
    return MtkBrightnessSetOptimization(Context, Level);
}

static NTSTATUS MtkBrightnessGetReduction(PVOID Context,
                                          DXGK_BACKLIGHT_INFO *Info)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)Context;
    ULONG Index;
    ULONG Percent;

    if (Dev == NULL || Info == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    MtkMemZero(Info, sizeof(*Info));
    ExAcquireFastMutex(&Dev->BrightnessLock);
    Percent = MtkPercentFromNits(Dev->CurrentNits);
    ExReleaseFastMutex(&Dev->BrightnessLock);
    Info->BacklightUsersetting = (USHORT)(Percent * 100U);
    Info->BacklightEffective = Info->BacklightUsersetting;
    for (Index = 0; Index < 256U; Index++) {
        USHORT Value = (USHORT)((Index << 8) | Index);
        Info->GammaRamp.Red[Index] = Value;
        Info->GammaRamp.Green[Index] = Value;
        Info->GammaRamp.Blue[Index] = Value;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS MtkBrightnessSet3(PVOID Context, ULONG ChildUid,
                                  PDXGK_BRIGHTNESS_SET_IN In)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)Context;
    ULONG Millinits;
    ULONG Nits;

    UNREFERENCED_PARAMETER(ChildUid);
    if (Dev == NULL || In == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    Millinits = In->BrightnessMillinits;
    Nits = (Millinits + 500U) / 1000U;
    if (Nits < MTK_MIN_NITS) {
        Nits = MTK_MIN_NITS;
    }
    if (Nits > MTK_MAX_NITS) {
        Nits = MTK_MAX_NITS;
    }
    return MtkBrightnessSetAndLog(Dev, Nits, "set-nits");
}

static NTSTATUS MtkBrightnessGet3(PVOID Context, ULONG ChildUid,
                                  PDXGK_BRIGHTNESS_GET_OUT Out)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)Context;

    UNREFERENCED_PARAMETER(ChildUid);
    if (Dev == NULL || Out == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    MtkMemZero(Out, sizeof(*Out));
    ExAcquireFastMutex(&Dev->BrightnessLock);
    Out->CurrentBrightnessMillinits = Dev->CurrentNits * 1000U;
    Out->TargetBrightnessMillinits = Dev->TargetNits * 1000U;
    ExReleaseFastMutex(&Dev->BrightnessLock);
    return STATUS_SUCCESS;
}

static NTSTATUS MtkBrightnessGetNitRanges(PVOID Context, ULONG ChildUid,
                                          PDXGK_BRIGHTNESS_GET_NIT_RANGES_OUT Out)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)Context;

    UNREFERENCED_PARAMETER(ChildUid);
    if (Dev == NULL || Out == NULL ||
        KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return STATUS_INVALID_PARAMETER;
    }
    MtkMemZero(Out, sizeof(*Out));
    Out->NormalRangeCount = 1U;
    Out->RangeCount = 1U;
    Out->PreferredMaximumBrightness = MTK_MAX_NITS * 1000U;
    Out->SupportedRanges[0].MinimumLevelMillinit = MTK_MIN_NITS * 1000U;
    Out->SupportedRanges[0].MaximumLevelMillinit = MTK_MAX_NITS * 1000U;
    Out->SupportedRanges[0].StepSizeMillinit = 1000U;
    return STATUS_SUCCESS;
}

static VOID MtkBrightnessInterfaceReference(PVOID Context)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)Context;
    if (Dev != NULL) {
        InterlockedIncrement(&Dev->RefCount);
    }
}

static VOID MtkBrightnessInterfaceDereference(PVOID Context)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)Context;
    if (Dev != NULL) {
        LONG Refs = InterlockedDecrement(&Dev->RefCount);
        if (Refs == 0 &&
            InterlockedCompareExchange(&Dev->Removed, 0, 0) != 0 &&
            KeGetCurrentIrql() <= DISPATCH_LEVEL) {
            ExFreePoolWithTag(Dev, MTK_WDDM_TAG);
        }
    }
}

static const GUID MtkGuidBrightness1 = {
    0xFDE5BBA4U, 0xB3F9U, 0x46FBU,
    { 0xBDU, 0xAAU, 0x07U, 0x28U, 0xCEU, 0x31U, 0x00U, 0xB4U }
};
static const GUID MtkGuidBrightness2 = {
    0x148A3C98U, 0x0ECDU, 0x465AU,
    { 0xB6U, 0x34U, 0xB0U, 0x5FU, 0x19U, 0x5FU, 0x77U, 0x39U }
};
static const GUID MtkGuidBrightness3 = {
    0x197A4A6EU, 0x0391U, 0x4322U,
    { 0x96U, 0xEAU, 0xC2U, 0x76U, 0x0FU, 0x88U, 0x1DU, 0x3AU }
};
/* GUID_DEVINTERFACE_DOD_EXTENDED ({cec9ab31-31ec-4f5a-8768-ab478376b1c9}):
 * dxgkrnl asks KMDOD drivers for this extended DDI table during adapter
 * start; callback slot 1 is DxgkDdiUpdateMonitorLinkInfo, which WDDM 2.4
 * _UpdateLinkInfo requires when no integrated display descriptor exists. */
static const GUID MtkGuidDodExtended = {
    0xCEC9AB31U, 0x31ECU, 0x4F5AU,
    { 0x87U, 0x68U, 0xABU, 0x47U, 0x83U, 0x76U, 0xB1U, 0xC9U }
};

/* ABI of the 80-byte DOD_EXTENDED interface queried by dxgkrnl
 * (a3=80, a4=1): 4-byte {Size=0x50, Version=1} header, 28 reserved bytes,
 * then six callbacks at offsets 0x20..0x48.  Slot 5 (offset 0x28) is
 * UpdateMonitorLinkInfo. */
typedef struct _MTK_DOD_EXTENDED_INTERFACE {
    USHORT Size;
    USHORT Version;
    UCHAR  Reserved[28];
    PVOID  pfnSlot20;
    PVOID  pfnUpdateMonitorLinkInfo;
    PVOID  pfnDisplayDetectControl;
    PVOID  pfnQueryConnectionChange;
    PVOID  pfnSetTargetAdjustedColorimetry2;
    PVOID  pfnBeginExclusiveAccess;
} MTK_DOD_EXTENDED_INTERFACE;

typedef char MtkDodInterfaceSizeCheck[
    (sizeof(MTK_DOD_EXTENDED_INTERFACE) == 80) ? 1 : -1];
typedef char MtkDodLinkInfoOffsetCheck[
    (__builtin_offsetof(MTK_DOD_EXTENDED_INTERFACE, pfnUpdateMonitorLinkInfo) == 0x28) ? 1 : -1];

static NTSTATUS APIENTRY MtkDodUpdateMonitorLinkInfo(
    const HANDLE hAdapter,
    DXGKARG_UPDATEMONITORLINKINFO *UpdateMonitorLinkInfo)
{
    (void)hAdapter;
    if (UpdateMonitorLinkInfo == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    /* No HDR/VRR/dithering link capabilities for the built-in eDP panel. */
    UpdateMonitorLinkInfo->MonitorLinkInfo.Capabilities.Value = 0;
    MtkMemZero(&UpdateMonitorLinkInfo->MonitorLinkInfo.DitheringSupport,
               sizeof(UpdateMonitorLinkInfo->MonitorLinkInfo.DitheringSupport));
    {
        char Buf[256];
        MTK_LINE L;
        MtkLineInit(&L, Buf, sizeof(Buf));
        MtkLineStr(&L, "mtkmali: WDDM DOD_EXTENDED UpdateMonitorLinkInfo target=");
        MtkLineDec(&L, (ULONG)UpdateMonitorLinkInfo->VideoPresentTargetId);
        MtkLineStr(&L, " status=");
        MtkLineHex(&L, (ULONG)STATUS_SUCCESS);
        MtkLineStr(&L, " caps=0 dither=0\r\n");
        MtkLogLine(&L);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MtkDodExtendedUnsupported(
    const HANDLE hAdapter,
    const PVOID Argument)
{
    (void)hAdapter;
    (void)Argument;
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS APIENTRY MtkDodBeginExclusiveAccess(
    const HANDLE hAdapter,
    PVOID Argument)
{
    (void)hAdapter;
    (void)Argument;
    return STATUS_SUCCESS;
}

static BOOLEAN MtkGuidEqual(const GUID *A, const GUID *B)
{
    const UCHAR *P = (const UCHAR *)A;
    const UCHAR *Q = (const UCHAR *)B;
    ULONG Index;
    for (Index = 0; Index < sizeof(GUID); Index++) {
        if (P[Index] != Q[Index]) {
            return FALSE;
        }
    }
    return TRUE;
}

static VOID MtkLogOnceMask(MTK_WDDM_DEV *Dev, UINT Bit, const char *Text,
                           USHORT Version, NTSTATUS Status)
{
    if ((Dev->InterfaceLogMask & (1U << Bit)) != 0) {
        return;
    }
    Dev->InterfaceLogMask |= (1U << Bit);
    {
        char Buf[320];
        MTK_LINE L;
        MtkLineInit(&L, Buf, sizeof(Buf));
        MtkLineStr(&L, Text);
        MtkLineStr(&L, " version=");
        MtkLineDec(&L, Version);
        MtkLineStr(&L, " status=");
        MtkLineHex(&L, (ULONG)Status);
        MtkLineStr(&L, "\r\n");
        MtkLogLine(&L);
    }
}

static VOID MtkLogDdiEnter(const char *Name)
{
    char Buf[192];
    MTK_LINE L;
    MtkLineInit(&L, Buf, sizeof(Buf));
    MtkLineStr(&L, "mtkmali: WDDM ");
    MtkLineStr(&L, Name);
    MtkLineStr(&L, " enter\r\n");
    MtkLogLine(&L);
}

static NTSTATUS MtkLogDdiExitStatus(const char *Name, NTSTATUS Status)
{
    char Buf[224];
    MTK_LINE L;
    MtkLineInit(&L, Buf, sizeof(Buf));
    MtkLineStr(&L, "mtkmali: WDDM ");
    MtkLineStr(&L, Name);
    MtkLineStr(&L, " exit status=");
    MtkLineHex(&L, (ULONG)Status);
    MtkLineStr(&L, "\r\n");
    MtkLogLine(&L);
    return Status;
}

static VOID MtkLogStepStatus(const char *Scope, const char *Step, NTSTATUS Status)
{
    char Buf[256];
    MTK_LINE L;
    MtkLineInit(&L, Buf, sizeof(Buf));
    MtkLineStr(&L, "mtkmali: WDDM ");
    MtkLineStr(&L, Scope);
    MtkLineStr(&L, " step=");
    MtkLineStr(&L, Step);
    MtkLineStr(&L, " status=");
    MtkLineHex(&L, (ULONG)Status);
    MtkLineStr(&L, "\r\n");
    MtkLogLine(&L);
}

static VOID MtkLogPathInfo(const char *Scope, const D3DKMDT_VIDPN_PRESENT_PATH *Path)
{
    char Buf[320];
    MTK_LINE L;
    if (Path == NULL) {
        return;
    }
    MtkLineInit(&L, Buf, sizeof(Buf));
    MtkLineStr(&L, "mtkmali: WDDM ");
    MtkLineStr(&L, Scope);
    MtkLineStr(&L, " path src=");
    MtkLineDec(&L, (ULONG)Path->VidPnSourceId);
    MtkLineStr(&L, " tgt=");
    MtkLineDec(&L, (ULONG)Path->VidPnTargetId);
    MtkLineStr(&L, " ptr=");
    MtkLineHex(&L, (ULONG)(ULONG_PTR)Path);
    MtkLineStr(&L, " scale=");
    MtkLineDec(&L, (ULONG)Path->ContentTransformation.Scaling);
    MtkLineStr(&L, " rot=");
    MtkLineDec(&L, (ULONG)Path->ContentTransformation.Rotation);
    MtkLineStr(&L, " gamma=");
    MtkLineDec(&L, (ULONG)Path->GammaRamp.Type);
    MtkLineStr(&L, " color=");
    MtkLineDec(&L, (ULONG)Path->VidPnTargetColorBasis);
    MtkLineStr(&L, "\r\n");
    MtkLogLine(&L);
}

static VOID MtkLogSourceModeInfo(const char *Scope, const char *Tag,
                                 const D3DKMDT_VIDPN_SOURCE_MODE *Mode,
                                 NTSTATUS Status)
{
    char Buf[352];
    MTK_LINE L;
    if (Mode == NULL) {
        MtkLineInit(&L, Buf, sizeof(Buf));
        MtkLineStr(&L, "mtkmali: WDDM ");
        MtkLineStr(&L, Scope);
        MtkLineStr(&L, " ");
        MtkLineStr(&L, Tag);
        MtkLineStr(&L, " mode=0 status=");
        MtkLineHex(&L, (ULONG)Status);
        MtkLineStr(&L, "\r\n");
        MtkLogLine(&L);
        return;
    }
    MtkLineInit(&L, Buf, sizeof(Buf));
    MtkLineStr(&L, "mtkmali: WDDM ");
    MtkLineStr(&L, Scope);
    MtkLineStr(&L, " ");
    MtkLineStr(&L, Tag);
    MtkLineStr(&L, " id=");
    MtkLineDec(&L, (ULONG)Mode->Id);
    MtkLineStr(&L, " type=");
    MtkLineDec(&L, (ULONG)Mode->Type);
    MtkLineStr(&L, " surf=");
    MtkLineDec(&L, Mode->Format.Graphics.PrimSurfSize.cx);
    MtkLineStr(&L, "x");
    MtkLineDec(&L, Mode->Format.Graphics.PrimSurfSize.cy);
    MtkLineStr(&L, " stride=");
    MtkLineDec(&L, (ULONG)Mode->Format.Graphics.Stride);
    MtkLineStr(&L, " fmt=");
    MtkLineDec(&L, (ULONG)Mode->Format.Graphics.PixelFormat);
    MtkLineStr(&L, " color=");
    MtkLineDec(&L, (ULONG)Mode->Format.Graphics.ColorBasis);
    MtkLineStr(&L, " access=");
    MtkLineDec(&L, (ULONG)Mode->Format.Graphics.PixelValueAccessMode);
    MtkLineStr(&L, " status=");
    MtkLineHex(&L, (ULONG)Status);
    MtkLineStr(&L, "\r\n");
    MtkLogLine(&L);
}

static VOID MtkLogTargetModeInfo(const char *Scope, const char *Tag,
                                 const D3DKMDT_VIDPN_TARGET_MODE *Mode,
                                 const DXGK_VIDPNTARGETMODESET_INTERFACE *Interface,
                                 D3DKMDT_HVIDPNTARGETMODESET ModeSet,
                                 NTSTATUS Status)
{
    char Buf[448];
    MTK_LINE L;
    if (Mode == NULL) {
        MtkLineInit(&L, Buf, sizeof(Buf));
        MtkLineStr(&L, "mtkmali: WDDM ");
        MtkLineStr(&L, Scope);
        MtkLineStr(&L, " ");
        MtkLineStr(&L, Tag);
        MtkLineStr(&L, " mode=0 status=");
        MtkLineHex(&L, (ULONG)Status);
        MtkLineStr(&L, "\r\n");
        MtkLogLine(&L);
        return;
    }
    MtkLineInit(&L, Buf, sizeof(Buf));
    MtkLineStr(&L, "mtkmali: WDDM ");
    MtkLineStr(&L, Scope);
    MtkLineStr(&L, " ");
    MtkLineStr(&L, Tag);
    MtkLineStr(&L, " id=");
    MtkLineDec(&L, (ULONG)Mode->Id);
    MtkLineStr(&L, " active=");
    MtkLineDec(&L, Mode->VideoSignalInfo.ActiveSize.cx);
    MtkLineStr(&L, "x");
    MtkLineDec(&L, Mode->VideoSignalInfo.ActiveSize.cy);
    MtkLineStr(&L, " total=");
    MtkLineDec(&L, Mode->VideoSignalInfo.TotalSize.cx);
    MtkLineStr(&L, "x");
    MtkLineDec(&L, Mode->VideoSignalInfo.TotalSize.cy);
    MtkLineStr(&L, " vsync=");
    MtkLineDec(&L, Mode->VideoSignalInfo.VSyncFreq.Numerator);
    MtkLineStr(&L, "/");
    MtkLineDec(&L, Mode->VideoSignalInfo.VSyncFreq.Denominator);
    MtkLineStr(&L, " hsync=");
    MtkLineDec(&L, Mode->VideoSignalInfo.HSyncFreq.Numerator);
    MtkLineStr(&L, "/");
    MtkLineDec(&L, Mode->VideoSignalInfo.HSyncFreq.Denominator);
    MtkLineStr(&L, " pclk=");
    MtkLineDec(&L, (ULONG)Mode->VideoSignalInfo.PixelRate);
    MtkLineStr(&L, " scan=");
    MtkLineDec(&L, (ULONG)Mode->VideoSignalInfo.ScanLineOrdering);
    MtkLineStr(&L, " pref=");
    MtkLineDec(&L, (ULONG)Mode->Preference);
    MtkLineStr(&L, " interface=");
    MtkLineHex(&L, (ULONG)(ULONG_PTR)Interface);
    MtkLineStr(&L, " modeset=");
    MtkLineHex(&L, (ULONG)(ULONG_PTR)ModeSet);
    MtkLineStr(&L, " status=");
    MtkLineHex(&L, (ULONG)Status);
    MtkLineStr(&L, "\r\n");
    MtkLogLine(&L);
}

/* ---- framebuffer helpers ---- */

static VOID MtkFbZero(MTK_WDDM_DEV *Dev)
{
    SIZE_T Len;
    volatile UINT8 *Dst;

    if (Dev == NULL || Dev->FrameBuffer == NULL || Dev->FrameBufferSize == 0) {
        return;
    }
    Dst = (volatile UINT8 *)Dev->FrameBuffer;
    Len = Dev->FrameBufferSize;
    while ((Len & 7U) == 0 && Len != 0) {
        volatile UINT64 *D64 = (volatile UINT64 *)Dst;
        SIZE_T Count = Len >> 3;
        while (Count-- != 0) {
            *D64++ = 0;
        }
        Len = 0;
    }
    if (Len != 0) {
        while (Len-- != 0) {
            *Dst++ = 0;
        }
    }
    MtkDsbSy();
}

static VOID MtkCopySpan(volatile UINT8 *Dst, const UINT8 *Src, SIZE_T Len)
{
    if (((((UINT_PTR)Dst | (UINT_PTR)Src) & 7U) == 0) && ((Len & 7U) == 0)) {
        volatile UINT64 *D64 = (volatile UINT64 *)Dst;
        const UINT64 *S64 = (const UINT64 *)Src;
        SIZE_T Count = Len >> 3;
        while (Count-- != 0) {
            *D64++ = *S64++;
        }
    } else if (((((UINT_PTR)Dst | (UINT_PTR)Src) & 3U) == 0) &&
               ((Len & 3U) == 0)) {
        volatile UINT32 *D32 = (volatile UINT32 *)Dst;
        const UINT32 *S32 = (const UINT32 *)Src;
        SIZE_T Count = Len >> 2;
        while (Count-- != 0) {
            *D32++ = *S32++;
        }
    } else {
        SIZE_T Index;
        for (Index = 0; Index < Len; Index++) {
            Dst[Index] = Src[Index];
        }
    }
}

static SIZE_T MtkCopyRect32(MTK_WDDM_DEV *Dev,
                            const UINT8 *SrcBase, LONG SrcPitch,
                            LONG DstX, LONG DstY,
                            LONG SrcX, LONG SrcY,
                            LONG Width, LONG Height)
{
    LONG X0 = 0;
    LONG Y0 = 0;
    LONG X1 = Width;
    LONG Y1 = Height;
    LONG SrcW;
    LONG SrcH;
    LONG DstW;
    LONG DstH;
    LONG Row;
    UINT8 *DstStart;

    if (Dev == NULL || Dev->FrameBuffer == NULL || SrcBase == NULL ||
        SrcPitch <= 0 || Width <= 0 || Height <= 0) {
        return 0;
    }

    SrcW = (LONG)(Dev->SrcModeWidth ? Dev->SrcModeWidth : Dev->DispInfo.Width);
    SrcH = (LONG)(Dev->SrcModeHeight ? Dev->SrcModeHeight : Dev->DispInfo.Height);
    DstW = (LONG)Dev->DispInfo.Width;
    DstH = (LONG)Dev->DispInfo.Height;

    if (DstX < 0) {
        X0 = -DstX;
    }
    if (DstY < 0) {
        Y0 = -DstY;
    }
    if (DstX + X1 > DstW) {
        X1 = DstW - DstX;
    }
    if (DstY + Y1 > DstH) {
        Y1 = DstH - DstY;
    }
    if (SrcX + X0 < 0) {
        X0 = -SrcX;
    }
    if (SrcY + Y0 < 0) {
        Y0 = -SrcY;
    }
    if (SrcX + X1 > SrcW) {
        X1 = SrcW - SrcX;
    }
    if (SrcY + Y1 > SrcH) {
        Y1 = SrcH - SrcY;
    }
    if (X0 >= X1 || Y0 >= Y1) {
        return 0;
    }

    DstStart = (UINT8 *)Dev->FrameBuffer +
               (SIZE_T)(DstY + Y0) * Dev->DispInfo.Pitch +
               (SIZE_T)(DstX + X0) * 4U;

    {
        LONG CopyBytes = (X1 - X0) * 4L;
        Height = Y1 - Y0;
        SrcBase = SrcBase + (SIZE_T)(SrcY + Y0) * (SIZE_T)SrcPitch +
                  (SIZE_T)(SrcX + X0) * 4U;

        for (Row = 0; Row < Height; Row++) {
            MtkCopySpan((volatile UINT8 *)DstStart, SrcBase, (SIZE_T)CopyBytes);
            DstStart += Dev->DispInfo.Pitch;
            SrcBase += SrcPitch;
        }
        return (SIZE_T)CopyBytes * (SIZE_T)Height;
    }
}

static VOID MtkCopySpanOverlap(volatile UINT8 *Dst, const UINT8 *Src, SIZE_T Len)
{
    volatile ULONG *D32 = (volatile ULONG *)Dst;
    const ULONG *S32 = (const ULONG *)Src;
    SIZE_T Count = Len / 4U;
    SIZE_T Index;

    if (Count == 0) {
        return;
    }
    if (Dst > Src && Dst < Src + Len) {
        for (Index = Count; Index > 0; Index--) {
            D32[Index - 1] = S32[Index - 1];
        }
    } else {
        for (Index = 0; Index < Count; Index++) {
            D32[Index] = S32[Index];
        }
    }
}

static SIZE_T MtkMoveScreenRect(MTK_WDDM_DEV *Dev,
                                LONG SrcX, LONG SrcY,
                                LONG DstLeft, LONG DstTop,
                                LONG DstRight, LONG DstBottom)
{
    LONG W;
    LONG H;
    LONG X0;
    LONG Y0;
    LONG X1;
    LONG Y1;
    LONG DstW;
    LONG DstH;
    LONG Width;
    LONG Height;
    LONG Row;
    SIZE_T Bytes;

    if (Dev == NULL || Dev->FrameBuffer == NULL) {
        return 0;
    }
    W = DstRight - DstLeft;
    H = DstBottom - DstTop;
    if (W <= 0 || H <= 0) {
        return 0;
    }
    DstW = (LONG)Dev->DispInfo.Width;
    DstH = (LONG)Dev->DispInfo.Height;
    X0 = 0;
    Y0 = 0;
    X1 = W;
    Y1 = H;
    if (DstLeft < 0) {
        X0 = -DstLeft;
    }
    if (DstTop < 0) {
        Y0 = -DstTop;
    }
    if (DstLeft + X1 > DstW) {
        X1 = DstW - DstLeft;
    }
    if (DstTop + Y1 > DstH) {
        Y1 = DstH - DstTop;
    }
    /* Clip the source rectangle by the same deltas. */
    if (SrcX + X0 < 0) {
        X0 = -SrcX;
    }
    if (SrcY + Y0 < 0) {
        Y0 = -SrcY;
    }
    if (SrcX + X1 > DstW) {
        X1 = DstW - SrcX;
    }
    if (SrcY + Y1 > DstH) {
        Y1 = DstH - SrcY;
    }
    if (X0 >= X1 || Y0 >= Y1) {
        return 0;
    }
    Width = X1 - X0;
    Height = Y1 - Y0;
    Bytes = (SIZE_T)Width * 4U;

    if (DstTop + Y0 > SrcY + Y0) {
        for (Row = Height - 1; Row >= 0; Row--) {
            UINT8 *DstRow = (UINT8 *)Dev->FrameBuffer +
                (SIZE_T)(DstTop + Y0 + Row) * (SIZE_T)Dev->DispInfo.Pitch +
                (SIZE_T)(DstLeft + X0) * 4U;
            const UINT8 *SrcRow = (const UINT8 *)Dev->FrameBuffer +
                (SIZE_T)(SrcY + Y0 + Row) * (SIZE_T)Dev->DispInfo.Pitch +
                (SIZE_T)(SrcX + X0) * 4U;
            MtkCopySpanOverlap((volatile UINT8 *)DstRow, SrcRow, Bytes);
        }
    } else {
        for (Row = 0; Row < Height; Row++) {
            UINT8 *DstRow = (UINT8 *)Dev->FrameBuffer +
                (SIZE_T)(DstTop + Y0 + Row) * (SIZE_T)Dev->DispInfo.Pitch +
                (SIZE_T)(DstLeft + X0) * 4U;
            const UINT8 *SrcRow = (const UINT8 *)Dev->FrameBuffer +
                (SIZE_T)(SrcY + Y0 + Row) * (SIZE_T)Dev->DispInfo.Pitch +
                (SIZE_T)(SrcX + X0) * 4U;
            MtkCopySpanOverlap((volatile UINT8 *)DstRow, SrcRow, Bytes);
        }
    }
    return Bytes * (SIZE_T)Height;
}

typedef struct _MTK_SURFACE_SAMPLE {
    ULONG Center;
    ULONG NonZero;
    ULONG Total;
    ULONG CornerTL;
    ULONG CornerBR;
    ULONG ContentPixels;
    ULONG BlackPixels;
    ULONG ZeroPixels;
    ULONG TotalPixels;
    ULONG FirstContent;
    LONG FirstContentX;
    LONG FirstContentY;
    LONG ContentLeft;
    LONG ContentTop;
    LONG ContentRight;
    LONG ContentBottom;
    BOOLEAN HasContent;
    BOOLEAN FullScan;
} MTK_SURFACE_SAMPLE;

static VOID MtkAnalyzeSurface32(const UINT8 *Base, LONG Pitch,
                                LONG Width, LONG Height,
                                LONG Left, LONG Top, LONG Right, LONG Bottom,
                                BOOLEAN FullScan, MTK_SURFACE_SAMPLE *Out)
{
    LONG X;
    LONG Y;
    ULONG Nz = 0;
    ULONG GridTotal = 0;

    if (Out == NULL) {
        return;
    }
    MtkMemZero(Out, sizeof(*Out));
    if (Base == NULL || Pitch <= 0 || Width <= 0 || Height <= 0) {
        return;
    }
    if (Left < 0) {
        Left = 0;
    }
    if (Top < 0) {
        Top = 0;
    }
    if (Right > Width) {
        Right = Width;
    }
    if (Bottom > Height) {
        Bottom = Height;
    }
    if (Right <= Left || Bottom <= Top) {
        return;
    }

    Out->Center = *(const volatile ULONG *)(Base +
        (SIZE_T)((Top + Bottom) / 2) * (SIZE_T)Pitch +
        (SIZE_T)((Left + Right) / 2) * 4U);
    Out->CornerTL = *(const volatile ULONG *)(Base +
        (SIZE_T)Top * (SIZE_T)Pitch + (SIZE_T)Left * 4U);
    Out->CornerBR = *(const volatile ULONG *)(Base +
        (SIZE_T)(Bottom - 1) * (SIZE_T)Pitch +
        (SIZE_T)(Right - 1) * 4U);

    {
        LONG RegionW = Right - Left;
        LONG RegionH = Bottom - Top;
        for (Y = 0; Y < 8; Y++) {
            LONG Sy = Top + ((RegionH > 1) ?
                (LONG)(((SIZE_T)Y * (SIZE_T)(RegionH - 1)) / 7U) : 0);
            for (X = 0; X < 8; X++) {
                LONG Sx = Left + ((RegionW > 1) ?
                    (LONG)(((SIZE_T)X * (SIZE_T)(RegionW - 1)) / 7U) : 0);
                ULONG Val = *(const volatile ULONG *)(Base +
                    (SIZE_T)Sy * (SIZE_T)Pitch + (SIZE_T)Sx * 4U);
                if ((Val & 0x00FFFFFFU) != 0) {
                    Nz++;
                }
                GridTotal++;
            }
        }
    }
    Out->NonZero = Nz;
    Out->Total = GridTotal;
    Out->FullScan = FullScan;

    if (!FullScan) {
        return;
    }

    Out->ContentLeft = Width;
    Out->ContentTop = Height;
    Out->ContentRight = -1;
    Out->ContentBottom = -1;
    Out->TotalPixels = (ULONG)((Right - Left) * (Bottom - Top));
    for (Y = Top; Y < Bottom; Y++) {
        const volatile ULONG *Row = (const volatile ULONG *)(
            Base + (SIZE_T)Y * (SIZE_T)Pitch);
        for (X = Left; X < Right; X++) {
            ULONG Val = Row[X];
            if ((Val & 0x00FFFFFFU) != 0) {
                if (!Out->HasContent) {
                    Out->HasContent = TRUE;
                    Out->FirstContent = Val;
                    Out->FirstContentX = X;
                    Out->FirstContentY = Y;
                }
                Out->ContentPixels++;
                if (X < Out->ContentLeft) {
                    Out->ContentLeft = X;
                }
                if (X > Out->ContentRight) {
                    Out->ContentRight = X;
                }
                if (Y < Out->ContentTop) {
                    Out->ContentTop = Y;
                }
                if (Y > Out->ContentBottom) {
                    Out->ContentBottom = Y;
                }
            } else if (Val == 0) {
                Out->ZeroPixels++;
            } else {
                Out->BlackPixels++;
            }
        }
    }
}

static const char *MtkSampleKind(const MTK_SURFACE_SAMPLE *Sample)
{
    if (Sample == NULL) {
        return "NONE";
    }
    if (!Sample->FullScan) {
        return (Sample->NonZero != 0) ? "GRIDNZ" : "GRIDZERO";
    }
    if (Sample->ContentPixels != 0) {
        return "CONTENT";
    }
    if (Sample->ZeroPixels == Sample->TotalPixels) {
        return "ZERO";
    }
    if (Sample->BlackPixels == Sample->TotalPixels) {
        return "BLACK";
    }
    return "MIX";
}

/* ---- VSync notification worker (PASSIVE thread -> DIRQL callback) ----
 * Mirrors the KMDOD sample pattern: the worker thread calls
 * DxgkCbSynchronizeExecution, whose DIRQL callback calls
 * DxgkCbNotifyInterrupt(DXGK_INTERRUPT_DISPLAYONLY_VSYNC) and queues the
 * display DPC.  It runs at the selected 60/90/120 Hz panel cadence. */

typedef struct _MTK_VSYNC_NOTIFY_CTX {
    MTK_WDDM_DEV *Dev;
    DXGKARGCB_NOTIFY_INTERRUPT_DATA Data;
} MTK_VSYNC_NOTIFY_CTX;

static ULONG MtkVsyncCurrentHz(MTK_WDDM_DEV *Dev)
{
    ULONG Hz;
    if (Dev == NULL) {
        return MTK_PANEL_DEFAULT_REFRESH_HZ;
    }
    Hz = Dev->ActiveRefreshHz;
    if (Hz != 60U && Hz != 90U && Hz != 120U) {
        Hz = MTK_PANEL_DEFAULT_REFRESH_HZ;
    }
    return Hz;
}

static BOOLEAN MtkVsyncNotifyAtDirql(PVOID Context)
{
    MTK_VSYNC_NOTIFY_CTX *N = (MTK_VSYNC_NOTIFY_CTX *)Context;
    MTK_WDDM_DEV *Dev;

    if (N == NULL || N->Dev == NULL) {
        return FALSE;
    }
    Dev = N->Dev;
    if (Dev->Dxgk.DxgkCbNotifyInterrupt == NULL ||
        Dev->Dxgk.DeviceHandle == NULL) {
        return FALSE;
    }
    N->Data.InterruptType = DXGK_INTERRUPT_DISPLAYONLY_VSYNC;
    N->Data.DisplayOnlyVsync.VidPnTargetId = 0;
    Dev->Dxgk.DxgkCbNotifyInterrupt(Dev->Dxgk.DeviceHandle, &N->Data);
    if (Dev->Dxgk.DxgkCbQueueDpc != NULL) {
        (void)Dev->Dxgk.DxgkCbQueueDpc(Dev->Dxgk.DeviceHandle);
    }
    Dev->LastVsyncQpc = KeQueryPerformanceCounter(NULL);
    InterlockedIncrement(&Dev->VsyncCount);
    return TRUE;
}

static VOID MtkVsyncWorker(PVOID Context)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)Context;

    if (Dev == NULL) {
        PsTerminateSystemThread(STATUS_SUCCESS);
        return;
    }
    while (InterlockedCompareExchange(&Dev->VsyncStop, 0, 0) == 0) {
        if (InterlockedCompareExchange(&Dev->VsyncNotifyEnabled, 0, 0) == 0) {
            KeWaitForSingleObject(&Dev->VsyncWake, Executive, KernelMode,
                                  FALSE, NULL);
            continue;
        }
        {
            MTK_VSYNC_NOTIFY_CTX N;
            BOOLEAN Ret = FALSE;
            NTSTATUS Status = STATUS_UNSUCCESSFUL;
            LARGE_INTEGER Freq;
            LARGE_INTEGER Anchor;
            LARGE_INTEGER Target;
            LONGLONG QpcFreq;
            LONGLONG Period;
            ULONG Hz;

            MtkMemZero(&N, sizeof(N));
            N.Dev = Dev;
            if (Dev->Dxgk.DxgkCbSynchronizeExecution != NULL &&
                Dev->Dxgk.DeviceHandle != NULL) {
                Status = Dev->Dxgk.DxgkCbSynchronizeExecution(
                    Dev->Dxgk.DeviceHandle, MtkVsyncNotifyAtDirql,
                    &N, 0, &Ret);
            }
            if (!NT_SUCCESS(Status) || !Ret) {
                LONG Fails = InterlockedIncrement(&Dev->VsyncSyncFailCount);
                if (Fails <= 4) {
                    char Buf[224];
                    MTK_LINE L;
                    MtkLineInit(&L, Buf, sizeof(Buf));
                    MtkLineStr(&L, "mtkmali: WDDM vsync notify FAIL status=");
                    MtkLineHex(&L, (ULONG)Status);
                    MtkLineStr(&L, " ret=");
                    MtkLineDec(&L, Ret ? 1U : 0U);
                    MtkLineStr(&L, " fails=");
                    MtkLineDec(&L, (ULONG)Fails);
                    MtkLineStr(&L, "\r\n");
                    MtkLogLine(&L);
                }
            } else {
                LONG Ok = InterlockedIncrement(&Dev->VsyncNotifyOkCount);
                if (Ok <= 2 || (Ok % 600) == 0) {
                    char Buf[224];
                    MTK_LINE L;
                    MtkLineInit(&L, Buf, sizeof(Buf));
                    MtkLineStr(&L, "mtkmali: WDDM vsync notify ok=");
                    MtkLineDec(&L, (ULONG)Ok);
                    MtkLineStr(&L, " hz=");
                    MtkLineDec(&L, MtkVsyncCurrentHz(Dev));
                    MtkLineStr(&L, " fails=");
                    MtkLineDec(&L, (ULONG)InterlockedCompareExchange(
                        &Dev->VsyncSyncFailCount, 0, 0));
                    MtkLineStr(&L, "\r\n");
                    MtkLogLine(&L);
                }
            }
            Anchor = KeQueryPerformanceCounter(&Freq);
            QpcFreq = (Freq.QuadPart > 0) ? Freq.QuadPart : 1;
            Hz = MtkVsyncCurrentHz(Dev);
            Period = QpcFreq / (LONGLONG)Hz;
            if (Period < 1) {
                Period = 1;
            }
            Target.QuadPart = Anchor.QuadPart + Period;
            while (InterlockedCompareExchange(&Dev->VsyncStop, 0, 0) == 0 &&
                   InterlockedCompareExchange(&Dev->VsyncNotifyEnabled, 0, 0) != 0) {
                LARGE_INTEGER Now = KeQueryPerformanceCounter(&Freq);
                LONGLONG Rem = Target.QuadPart - Now.QuadPart;
                ULONGLONG RemUs;
                if (Rem <= 0) {
                    break;
                }
                RemUs = ((ULONGLONG)Rem * 1000000ULL) /
                        (ULONGLONG)QpcFreq;
                if (RemUs > 400ULL) {
                    LONGLONG DelayUs = (LONGLONG)RemUs - 300LL;
                    LARGE_INTEGER Iv;
                    if (DelayUs > 1000LL) {
                        DelayUs = 1000LL;
                    }
                    Iv.QuadPart = -(DelayUs * 10LL);
                    (void)KeDelayExecutionThread(KernelMode, FALSE, &Iv);
                } else {
                    ULONG SpinUs = (ULONG)RemUs;
                    if (SpinUs < 20U) {
                        SpinUs = 20U;
                    }
                    KeStallExecutionProcessor(SpinUs);
                }
            }
        }
    }
    KeSetEvent(&Dev->VsyncStopEvent, IO_NO_INCREMENT, FALSE);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static VOID MtkVsyncNotifyEnable(MTK_WDDM_DEV *Dev)
{
    if (Dev == NULL) {
        return;
    }
    if (InterlockedCompareExchange(&Dev->VsyncTimerResRaised, 0, 0) == 0) {
        (void)ExSetTimerResolution(5000U, TRUE);
        InterlockedExchange(&Dev->VsyncTimerResRaised, 1);
    }
    InterlockedExchange(&Dev->VsyncNotifyEnabled, 1);
    KeSetEvent(&Dev->VsyncWake, IO_NO_INCREMENT, FALSE);
}

static VOID MtkVsyncNotifyDisable(MTK_WDDM_DEV *Dev)
{
    if (Dev == NULL) {
        return;
    }
    InterlockedExchange(&Dev->VsyncNotifyEnabled, 0);
    if (InterlockedCompareExchange(&Dev->VsyncTimerResRaised, 0, 0) != 0) {
        InterlockedExchange(&Dev->VsyncTimerResRaised, 0);
        (void)ExSetTimerResolution(5000U, FALSE);
    }
    KeSetEvent(&Dev->VsyncWake, IO_NO_INCREMENT, FALSE);
}

static VOID MtkVsyncThreadStart(MTK_WDDM_DEV *Dev)
{
    HANDLE ThreadHandle = NULL;
    PVOID ThreadObject = NULL;
    NTSTATUS Status;

    if (Dev == NULL || Dev->VsyncThreadObject != NULL) {
        return;
    }
    InterlockedExchange(&Dev->VsyncStop, 0);
    InterlockedExchange(&Dev->VsyncNotifyEnabled, 0);
    KeClearEvent(&Dev->VsyncStopEvent);
    KeClearEvent(&Dev->VsyncWake);
    Status = PsCreateSystemThread(&ThreadHandle, THREAD_ALL_ACCESS, NULL,
                                  NULL, NULL, MtkVsyncWorker, Dev);
    if (!NT_SUCCESS(Status) || ThreadHandle == NULL) {
        MtkMaliWddmLog("mtkmali: WDDM vsync thread create FAILED\r\n");
        return;
    }
    Status = ObReferenceObjectByHandle(ThreadHandle, THREAD_ALL_ACCESS, NULL,
                                       KernelMode, &ThreadObject, NULL);
    (void)ZwClose(ThreadHandle);
    if (!NT_SUCCESS(Status) || ThreadObject == NULL) {
        MtkMaliWddmLog("mtkmali: WDDM vsync thread reference FAILED\r\n");
        return;
    }
    Dev->VsyncThreadObject = ThreadObject;
    MtkMaliWddmLog("mtkmali: WDDM vsync thread started\r\n");
}

static VOID MtkVsyncStop(MTK_WDDM_DEV *Dev)
{
    if (Dev == NULL) {
        return;
    }
    MtkVsyncNotifyDisable(Dev);
    InterlockedExchange(&Dev->VsyncStop, 1);
    KeSetEvent(&Dev->VsyncWake, IO_NO_INCREMENT, FALSE);
    if (Dev->VsyncThreadObject != NULL) {
        (void)KeWaitForSingleObject(Dev->VsyncThreadObject, Executive,
                                    KernelMode, FALSE, NULL);
        ObDereferenceObject(Dev->VsyncThreadObject);
        Dev->VsyncThreadObject = NULL;
    }
}

/* ---- common helpers ---- */

static BOOLEAN MtkIsActive(MTK_WDDM_DEV *Dev)
{
    return Dev != NULL &&
           InterlockedCompareExchange(&Dev->DriverStarted, 0, 0) != 0;
}

static VOID MtkLogStartInfo(MTK_WDDM_DEV *Dev, const char *Tag,
                            const DXGK_DISPLAY_INFORMATION *Info,
                            BOOLEAN AdapterOk, BOOLEAN MapOk)
{
    char Buf[400];
    MTK_LINE L;
    MtkLineInit(&L, Buf, sizeof(Buf));
    MtkLineStr(&L, "mtkmali: WDDM ");
    MtkLineStr(&L, Tag);
    MtkLineStr(&L, " width=");
    MtkLineDec(&L, Info->Width);
    MtkLineStr(&L, " height=");
    MtkLineDec(&L, Info->Height);
    MtkLineStr(&L, " pitch=");
    MtkLineDec(&L, Info->Pitch);
    MtkLineStr(&L, " format=");
    MtkLineDec(&L, (ULONG)Info->ColorFormat);
    MtkLineStr(&L, " phys=");
    MtkLineHex(&L, (ULONG)((ULONGLONG)Info->PhysicAddress.QuadPart >> 32));
    MtkLineHex(&L, (ULONG)Info->PhysicAddress.QuadPart);
    MtkLineStr(&L, " target=");
    MtkLineDec(&L, Info->TargetId);
    MtkLineStr(&L, " gpu=");
    MtkLineDec(&L, AdapterOk ? 1U : 0U);
    MtkLineStr(&L, " fbmap=");
    MtkLineDec(&L, MapOk ? 1U : 0U);
    MtkLineStr(&L, "\r\n");
    MtkLogLine(&L);
}

static VOID MtkBlackOutSource(MTK_WDDM_DEV *Dev)
{
    if (MtkIsActive(Dev) && Dev->FrameBufferActive) {
        MtkFbZero(Dev);
    }
}

/* ---- PnP DDIs ---- */

static NTSTATUS MtkDdiAddDevice(PDEVICE_OBJECT PhysicalDeviceObject,
                                PVOID *MiniportDeviceContext)
{
    MTK_WDDM_DEV *Dev;

    if (PhysicalDeviceObject == NULL || MiniportDeviceContext == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    *MiniportDeviceContext = NULL;

    Dev = (MTK_WDDM_DEV *)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(*Dev), MTK_WDDM_TAG);
    if (Dev == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    MtkMemZero(Dev, sizeof(*Dev));
    Dev->Pdo = PhysicalDeviceObject;
    Dev->MonitorPowerState = PowerDeviceD0;
    Dev->AdapterPowerState = PowerDeviceD0;
    Dev->SourceVisible = TRUE;
    Dev->CurrentNits = MTK_DEFAULT_NITS;
    Dev->TargetNits = MTK_DEFAULT_NITS;
    Dev->CurrentRaw = MtkRawFromNits(MTK_DEFAULT_NITS);
    Dev->RefCount = 1;
    Dev->Removed = 0;
    Dev->QpcFreq = 1;
    ExInitializeFastMutex(&Dev->BrightnessLock);
    KeInitializeEvent(&Dev->VsyncWake, NotificationEvent, FALSE);
    KeInitializeEvent(&Dev->VsyncStopEvent, NotificationEvent, FALSE);
    Dev->ActiveRefreshHz = MTK_PANEL_DEFAULT_REFRESH_HZ;
    Dev->RefreshProgrammed = FALSE;
    Dev->RefreshSwitchCount = 0;
    InterlockedExchange(&Dev->VsyncStop, 0);
    InterlockedExchange(&Dev->VsyncNotifyEnabled, 0);
    InterlockedExchange(&Dev->VsyncNotifyOkCount, 0);
    InterlockedExchange(&Dev->VsyncTimerResRaised, 0);

    *MiniportDeviceContext = Dev;
    return STATUS_SUCCESS;
}

static NTSTATUS MtkDdiStopDeviceInternal(MTK_WDDM_DEV *Dev);

static NTSTATUS MtkDdiRemoveDevice(PVOID MiniportDeviceContext)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)MiniportDeviceContext;
    LONG Refs;

    if (Dev == NULL) {
        return STATUS_SUCCESS;
    }

    (void)MtkDdiStopDeviceInternal(Dev);
    InterlockedExchange(&Dev->Removed, 1);
    Refs = InterlockedDecrement(&Dev->RefCount);
    if (Refs == 0) {
        ExFreePoolWithTag(Dev, MTK_WDDM_TAG);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS MtkDdiStartDevice(PVOID MiniportDeviceContext,
                                  DXGK_START_INFO *DxgkStartInfo,
                                  DXGKRNL_INTERFACE *DxgkInterface,
                                  ULONG *NumberOfVideoPresentSources,
                                  ULONG *NumberOfChildren)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)MiniportDeviceContext;
    NTSTATUS Status;
    PHYSICAL_ADDRESS DsiPa;
    PHYSICAL_ADDRESS GcePa;
    LARGE_INTEGER Freq;
    BOOLEAN GpuOk = FALSE;
    BOOLEAN MapOk = FALSE;

    if (Dev == NULL || DxgkStartInfo == NULL || DxgkInterface == NULL ||
        NumberOfVideoPresentSources == NULL || NumberOfChildren == NULL) {
        return STATUS_INVALID_PARAMETER;
    }
    if (MtkIsActive(Dev)) {
        return STATUS_SUCCESS;
    }

    Dev->StartInfo = *DxgkStartInfo;
    Dev->Dxgk = *DxgkInterface;

    Status = Dev->Dxgk.DxgkCbGetDeviceInformation(
        Dev->Dxgk.DeviceHandle, &Dev->DevInfo);
    if (!NT_SUCCESS(Status)) {
        MtkMaliWddmLog("mtkmali: WDDM StartDevice GetDeviceInformation FAILED\r\n");
        return Status;
    }

    MtkMemZero(&Dev->DispInfo, sizeof(Dev->DispInfo));
    Status = Dev->Dxgk.DxgkCbAcquirePostDisplayOwnership(
        Dev->Dxgk.DeviceHandle, &Dev->DispInfo);
    if (!NT_SUCCESS(Status) || Dev->DispInfo.Width == 0 ||
        Dev->DispInfo.Height == 0 || Dev->DispInfo.Pitch < Dev->DispInfo.Width * 4U ||
        Dev->DispInfo.PhysicAddress.QuadPart == 0) {
        MtkLogStartInfo(Dev, "AcquirePostDisplayOwnership FAILED",
                        &Dev->DispInfo, FALSE, FALSE);
        return NT_SUCCESS(Status) ? STATUS_UNSUCCESSFUL : Status;
    }
    if (Dev->DispInfo.TargetId == D3DDDI_ID_UNINITIALIZED) {
        /* UEFI handoff leaves TargetId unset; map the only internal panel to 0. */
        Dev->DispInfo.TargetId = 0;
        MtkMaliWddmLog("mtkmali: WDDM corrected TargetId 0xFFFFFFFF -> 0\r\n");
    }

    Dev->FrameBufferSize = (SIZE_T)Dev->DispInfo.Pitch * Dev->DispInfo.Height;
    Dev->FrameBuffer = MmMapIoSpaceEx(Dev->DispInfo.PhysicAddress,
                                      Dev->FrameBufferSize,
                                      PAGE_READWRITE | PAGE_WRITECOMBINE);
    if (Dev->FrameBuffer == NULL) {
        Dev->FrameBuffer = MmMapIoSpaceEx(Dev->DispInfo.PhysicAddress,
                                          Dev->FrameBufferSize,
                                          PAGE_READWRITE | PAGE_NOCACHE);
    }
    if (Dev->FrameBuffer == NULL) {
        MtkLogStartInfo(Dev, "framebuffer map FAILED", &Dev->DispInfo,
                        FALSE, FALSE);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    MapOk = TRUE;

    Dev->SrcModeWidth = Dev->DispInfo.Width;
    Dev->SrcModeHeight = Dev->DispInfo.Height;
    Dev->FrameBufferActive = FALSE;
    Dev->SourceVisible = TRUE;
    Dev->FullscreenPresent = TRUE;
    Dev->Scaling = D3DKMDT_VPPS_IDENTITY;
    Dev->Rotation = D3DKMDT_VPPR_IDENTITY;
    Dev->MonitorPowerState = PowerDeviceD0;
    Dev->AdapterPowerState = PowerDeviceD0;
    Dev->LoggedFirstPresent = FALSE;
    Dev->PresentCount = 0;
    Dev->EmptyPresentLogCount = 0;
    Dev->PointerPositionLogCount = 0;
    Dev->PointerShapeLogCount = 0;
    Dev->InterfaceLogMask = 0;
    Dev->BrightnessLogCount = 0;
    Dev->SetCount = 0;
    Dev->CurrentNits = MTK_DEFAULT_NITS;
    Dev->TargetNits = MTK_DEFAULT_NITS;
    Dev->CurrentRaw = MtkRawFromNits(MTK_DEFAULT_NITS);
    Dev->LastWaitedTe = 0;
    Dev->LastSuspendOk = 0;
    Dev->LastDsiOk = 0;
    Dev->VsyncSyncFailCount = 0;
    Dev->VsyncCount = 0;
    Dev->ScanLineCallCount = 0;
    Dev->VsyncEnableCount = 0;
    Dev->VsyncDisableCount = 0;
    Dev->VsyncDpcCount = 0;
    Dev->VsyncNotifyOkCount = 0;
    Dev->ActiveRefreshHz = MTK_PANEL_DEFAULT_REFRESH_HZ;
    Dev->RefreshProgrammed = FALSE;
    Dev->RefreshSwitchCount = 0;
    Freq = KeQueryPerformanceCounter(NULL);
    Dev->QpcFreq = (Freq.QuadPart > 0) ? Freq.QuadPart : 1;
    Dev->LastVsyncQpc = KeQueryPerformanceCounter(NULL);

    /* Attach the existing Phase 3A GPU/CSF engine behind the display device. */
    Dev->GpuHandle = MtkMaliWddmAdapterCreate(Dev->Pdo);
    if (Dev->GpuHandle != NULL) {
        PVOID ResourceList = (PVOID)Dev->DevInfo.TranslatedResourceList;
        Status = MtkMaliWddmAdapterStart(Dev->GpuHandle, ResourceList);
        if (NT_SUCCESS(Status)) {
            GpuOk = TRUE;
        } else {
            PVOID Failed = InterlockedExchangePointer(
                (PVOID volatile *)&Dev->GpuHandle, NULL);
            if (Failed != NULL) {
                MtkMaliWddmAdapterDestroy(Failed);
            }
        }
    }

    /* Map DSI0 and GCE for brightness control. */
    DsiPa.QuadPart = (LONGLONG)MTK_DSI0_PHYS;
    GcePa.QuadPart = (LONGLONG)MTK_GCE_PHYS;
    ExAcquireFastMutex(&Dev->BrightnessLock);
    Dev->DsiRegs = (volatile ULONG *)MmMapIoSpace(DsiPa, MTK_DSI0_SIZE, MmNonCached);
    Dev->GceRegs = (volatile ULONG *)MmMapIoSpace(GcePa, MTK_GCE_SIZE, MmNonCached);
    Dev->BrightnessHwReady = (Dev->DsiRegs != NULL && Dev->GceRegs != NULL);
    if (!Dev->BrightnessHwReady) {
        if (Dev->DsiRegs != NULL) {
            MmUnmapIoSpace((PVOID)Dev->DsiRegs, MTK_DSI0_SIZE);
            Dev->DsiRegs = NULL;
        }
        if (Dev->GceRegs != NULL) {
            MmUnmapIoSpace((PVOID)Dev->GceRegs, MTK_GCE_SIZE);
            Dev->GceRegs = NULL;
        }
    }
    ExReleaseFastMutex(&Dev->BrightnessLock);

    InterlockedExchange(&Dev->DriverStarted, 1);
    InterlockedExchange(&Dev->VsyncEnabled, 0);
    MtkVsyncThreadStart(Dev);

    MtkLogStartInfo(Dev, "StartDevice OK", &Dev->DispInfo, GpuOk, MapOk);
    if (!Dev->BrightnessHwReady) {
        MtkMaliWddmLog("mtkmali: WDDM brightness MMIO map FAILED (display continues)\r\n");
    }

    *NumberOfVideoPresentSources = MTK_MAX_VIEWS;
    *NumberOfChildren = MTK_MAX_CHILDREN;
    return STATUS_SUCCESS;
}

typedef struct _MTK_RETIRE_GPU_CONTEXT {
    MTK_WDDM_DEV *Dev;
    PVOID Handle;
} MTK_RETIRE_GPU_CONTEXT;

static BOOLEAN MtkRetireGpuAtDirql(PVOID Context)
{
    MTK_RETIRE_GPU_CONTEXT *Ctx = (MTK_RETIRE_GPU_CONTEXT *)Context;
    Ctx->Handle = InterlockedExchangePointer(
        (PVOID volatile *)&Ctx->Dev->GpuHandle, NULL);
    return TRUE;
}

static PVOID MtkTakeGpuHandle(MTK_WDDM_DEV *Dev)
{
    MTK_RETIRE_GPU_CONTEXT Ctx;
    PVOID Present;

    Present = InterlockedCompareExchangePointer(
        (PVOID volatile *)&Dev->GpuHandle, NULL, NULL);
    if (Present == NULL) {
        return NULL;
    }
    Ctx.Dev = Dev;
    Ctx.Handle = NULL;
    if (Dev->Dxgk.DxgkCbSynchronizeExecution != NULL &&
        Dev->Dxgk.DeviceHandle != NULL) {
        BOOLEAN Ret = FALSE;
        NTSTATUS Status = Dev->Dxgk.DxgkCbSynchronizeExecution(
            Dev->Dxgk.DeviceHandle, MtkRetireGpuAtDirql, &Ctx, 0, &Ret);
        if (NT_SUCCESS(Status) && Ret) {
            return Ctx.Handle;
        }
    }
    return InterlockedExchangePointer(
        (PVOID volatile *)&Dev->GpuHandle, NULL);
}

static NTSTATUS MtkDdiStopDeviceInternal(MTK_WDDM_DEV *Dev)
{
    PVOID Gpu;

    if (Dev == NULL) {
        return STATUS_SUCCESS;
    }

    MtkVsyncStop(Dev);
    InterlockedExchange(&Dev->DriverStarted, 0);

    Gpu = MtkTakeGpuHandle(Dev);
    if (Gpu != NULL) {
        MtkMaliWddmAdapterDestroy(Gpu);
    }

    ExAcquireFastMutex(&Dev->BrightnessLock);
    if (Dev->DsiRegs != NULL) {
        MmUnmapIoSpace((PVOID)Dev->DsiRegs, MTK_DSI0_SIZE);
        Dev->DsiRegs = NULL;
    }
    if (Dev->GceRegs != NULL) {
        MmUnmapIoSpace((PVOID)Dev->GceRegs, MTK_GCE_SIZE);
        Dev->GceRegs = NULL;
    }
    Dev->BrightnessHwReady = FALSE;
    ExReleaseFastMutex(&Dev->BrightnessLock);

    if (Dev->FrameBuffer != NULL) {
        MmUnmapIoSpace(Dev->FrameBuffer, Dev->FrameBufferSize);
        Dev->FrameBuffer = NULL;
        Dev->FrameBufferSize = 0;
    }
    Dev->FrameBufferActive = FALSE;
    return STATUS_SUCCESS;
}

static NTSTATUS MtkDdiStopDevice(PVOID MiniportDeviceContext)
{
    NTSTATUS Status;

    MtkMaliWddmLog("mtkmali: WDDM StopDevice enter\r\n");
    Status = MtkDdiStopDeviceInternal((MTK_WDDM_DEV *)MiniportDeviceContext);
    {
        char Buf[160];
        MTK_LINE L;
        MtkLineInit(&L, Buf, sizeof(Buf));
        MtkLineStr(&L, "mtkmali: WDDM StopDevice exit status=");
        MtkLineHex(&L, (ULONG)Status);
        MtkLineStr(&L, "\r\n");
        MtkLogLine(&L);
    }
    return Status;
}

static VOID MtkDdiResetDevice(PVOID MiniportDeviceContext)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)MiniportDeviceContext;
    UNREFERENCED_PARAMETER(Dev);
}

static NTSTATUS MtkDdiDispatchIoRequest(PVOID MiniportDeviceContext,
                                        ULONG VidPnSourceId,
                                        VIDEO_REQUEST_PACKET *VideoRequestPacket)
{
    UNREFERENCED_PARAMETER(MiniportDeviceContext);
    UNREFERENCED_PARAMETER(VidPnSourceId);
    UNREFERENCED_PARAMETER(VideoRequestPacket);
    return STATUS_NOT_IMPLEMENTED;
}

static BOOLEAN MtkDdiInterruptRoutine(PVOID MiniportDeviceContext,
                                      ULONG MessageNumber)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)MiniportDeviceContext;
    PVOID Gpu;

    UNREFERENCED_PARAMETER(MessageNumber);
    if (Dev == NULL) {
        return FALSE;
    }
    Gpu = InterlockedCompareExchangePointer(
        (PVOID volatile *)&Dev->GpuHandle, NULL, NULL);
    if (Gpu == NULL) {
        return FALSE;
    }
    return MtkMaliWddmInterrupt(Gpu);
}

static VOID MtkDdiDpcRoutine(PVOID MiniportDeviceContext)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)MiniportDeviceContext;

    if (!MtkIsActive(Dev)) {
        return;
    }
    if (Dev->Dxgk.DxgkCbNotifyDpc != NULL) {
        Dev->Dxgk.DxgkCbNotifyDpc(Dev->Dxgk.DeviceHandle);
    }
}

static NTSTATUS MtkDdiQueryChildRelations(PVOID MiniportDeviceContext,
                                          DXGK_CHILD_DESCRIPTOR *ChildRelations,
                                          ULONG ChildRelationsSize)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)MiniportDeviceContext;
    ULONG Count;
    ULONG Fill;
    UNREFERENCED_PARAMETER(Dev);

    if (ChildRelations == NULL ||
        ChildRelationsSize < sizeof(DXGK_CHILD_DESCRIPTOR)) {
        char Buf[256];
        MTK_LINE L;
        MtkLineInit(&L, Buf, sizeof(Buf));
        MtkLineStr(&L, "mtkmali: WDDM QueryChildRelations invalid size=");
        MtkLineDec(&L, ChildRelationsSize);
        MtkLineStr(&L, " status=");
        MtkLineHex(&L, (ULONG)STATUS_INVALID_PARAMETER);
        MtkLineStr(&L, "\r\n");
        MtkLogLine(&L);
        return STATUS_INVALID_PARAMETER;
    }

    Count = ChildRelationsSize / sizeof(DXGK_CHILD_DESCRIPTOR);
    Fill = (Count > MTK_MAX_CHILDREN) ? MTK_MAX_CHILDREN : Count;
    {
        char Buf[256];
        MTK_LINE L;
        MtkLineInit(&L, Buf, sizeof(Buf));
        MtkLineStr(&L, "mtkmali: WDDM QueryChildRelations enter size=");
        MtkLineDec(&L, ChildRelationsSize);
        MtkLineStr(&L, " entries=");
        MtkLineDec(&L, Count);
        MtkLineStr(&L, " fill=");
        MtkLineDec(&L, Fill);
        MtkLineStr(&L, "\r\n");
        MtkLogLine(&L);
    }

    MtkMemZero(ChildRelations, ChildRelationsSize);
    if (Fill > 0) {
        ChildRelations[0].ChildDeviceType = TypeVideoOutput;
        ChildRelations[0].ChildCapabilities.HpdAwareness =
            HpdAwarenessAlwaysConnected;
        ChildRelations[0].ChildCapabilities.Type.VideoOutput.InterfaceTechnology =
            D3DKMDT_VOT_INTERNAL;
        ChildRelations[0].ChildCapabilities.Type.VideoOutput.MonitorOrientationAwareness =
            D3DKMDT_MOA_NONE;
        ChildRelations[0].ChildCapabilities.Type.VideoOutput.SupportsSdtvModes = FALSE;
        ChildRelations[0].AcpiUid = 0;
        ChildRelations[0].ChildUid = 0;
    }
    {
        char Buf[384];
        MTK_LINE L;
        MtkLineInit(&L, Buf, sizeof(Buf));
        MtkLineStr(&L, "mtkmali: WDDM QueryChildRelations exit count=");
        MtkLineDec(&L, Fill);
        MtkLineStr(&L, " hpd=always status=");
        MtkLineHex(&L, (ULONG)STATUS_SUCCESS);
        MtkLineStr(&L, " type=");
        MtkLineDec(&L, (ULONG)ChildRelations[0].ChildDeviceType);
        MtkLineStr(&L, " hpd_enum=");
        MtkLineDec(&L, (ULONG)ChildRelations[0].ChildCapabilities.HpdAwareness);
        MtkLineStr(&L, " iface=");
        MtkLineDec(&L, (ULONG)ChildRelations[0].ChildCapabilities.Type.VideoOutput.InterfaceTechnology);
        MtkLineStr(&L, " orient=");
        MtkLineDec(&L, (ULONG)ChildRelations[0].ChildCapabilities.Type.VideoOutput.MonitorOrientationAwareness);
        MtkLineStr(&L, " sdtv=");
        MtkLineDec(&L, (ULONG)ChildRelations[0].ChildCapabilities.Type.VideoOutput.SupportsSdtvModes);
        MtkLineStr(&L, " acpi_uid=");
        MtkLineDec(&L, ChildRelations[0].AcpiUid);
        MtkLineStr(&L, " child_uid=");
        MtkLineDec(&L, ChildRelations[0].ChildUid);
        MtkLineStr(&L, "\r\n");
        MtkLogLine(&L);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS MtkDdiQueryChildStatus(PVOID MiniportDeviceContext,
                                       DXGK_CHILD_STATUS *ChildStatus,
                                       BOOLEAN NonDestructiveOnly)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)MiniportDeviceContext;
    NTSTATUS Status = STATUS_INVALID_PARAMETER;
    BOOLEAN Connected = FALSE;
    UNREFERENCED_PARAMETER(NonDestructiveOnly);

    if (Dev == NULL || ChildStatus == NULL) {
        MtkMaliWddmLog("mtkmali: WDDM QueryChildStatus invalid context/arg\r\n");
        return STATUS_INVALID_PARAMETER;
    }
    {
        char Buf[256];
        MTK_LINE L;
        MtkLineInit(&L, Buf, sizeof(Buf));
        MtkLineStr(&L, "mtkmali: WDDM QueryChildStatus enter uid=");
        MtkLineDec(&L, ChildStatus->ChildUid);
        MtkLineStr(&L, " type=");
        MtkLineDec(&L, (ULONG)ChildStatus->Type);
        MtkLineStr(&L, " nonDestructive=");
        MtkLineDec(&L, NonDestructiveOnly ? 1U : 0U);
        MtkLineStr(&L, "\r\n");
        MtkLogLine(&L);
    }
    if (ChildStatus->ChildUid >= MTK_MAX_CHILDREN) {
        Status = STATUS_INVALID_PARAMETER;
        goto Exit;
    }
    switch (ChildStatus->Type) {
    case StatusConnection:
        /* The internal eDP/DSI panel is hard-wired; HPD is AlwaysConnected. */
        Connected = TRUE;
        ChildStatus->HotPlug.Connected = TRUE;
        Status = STATUS_SUCCESS;
        break;
    case StatusRotation:
        Status = STATUS_INVALID_PARAMETER;
        break;
    default:
        Status = STATUS_NOT_SUPPORTED;
        break;
    }
Exit:
    {
        char Buf[256];
        MTK_LINE L;
        MtkLineInit(&L, Buf, sizeof(Buf));
        MtkLineStr(&L, "mtkmali: WDDM QueryChildStatus exit uid=");
        MtkLineDec(&L, ChildStatus->ChildUid);
        MtkLineStr(&L, " type=");
        MtkLineDec(&L, (ULONG)ChildStatus->Type);
        MtkLineStr(&L, " connected=");
        MtkLineDec(&L, Connected ? 1U : 0U);
        MtkLineStr(&L, " status=");
        MtkLineHex(&L, (ULONG)Status);
        MtkLineStr(&L, "\r\n");
        MtkLogLine(&L);
    }
    return Status;
}

/*
 * Built-in panel EDID 1.4 for the real Xiaomi Civi 3 OLED panel
 * (m9_42_02_0a_dsc_cmd, 1080x2400).  Three DTDs expose 60/90/120 Hz with
 * total 1180x2428 (hfp/hsw/hbp=40/20/40, vfp/vsw/vbp=10/2/16); the monitor
 * name descriptor carries the panel model M9_42_02_0A, manufacturer PNP ID
 * remains XMI.  Checksum makes the 128-byte base block sum to 0 mod 256.
 */
static const UINT8 g_MtkPanelEdid[128] = {
    0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x61, 0xA9, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00,
    0x01, 0x24, 0x01, 0x04, 0xA5, 0x06, 0x0D, 0x78, 0x02, 0xEE, 0x91, 0xA3, 0x54, 0x4C, 0x99, 0x26,
    0x0F, 0x50, 0x54, 0x00, 0x00, 0x00, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x26, 0x43, 0x38, 0x64, 0x40, 0x60, 0x1C, 0x90, 0x28, 0x14,
    0xA2, 0x00, 0x44, 0x98, 0x00, 0x00, 0x00, 0x1A, 0xB9, 0x64, 0x38, 0x64, 0x40, 0x60, 0x1C, 0x90,
    0x28, 0x14, 0xA2, 0x00, 0x44, 0x98, 0x00, 0x00, 0x00, 0x1A, 0x4C, 0x86, 0x38, 0x64, 0x40, 0x60,
    0x1C, 0x90, 0x28, 0x14, 0xA2, 0x00, 0x44, 0x98, 0x00, 0x00, 0x00, 0x1A, 0x00, 0x00, 0x00, 0xFC,
    0x00, 0x4D, 0x39, 0x5F, 0x34, 0x32, 0x5F, 0x30, 0x32, 0x5F, 0x30, 0x41, 0x0A, 0x20, 0x00, 0xCC,
};

static NTSTATUS MtkDdiQueryDeviceDescriptor(PVOID MiniportDeviceContext,
                                            ULONG ChildUid,
                                            DXGK_DEVICE_DESCRIPTOR *DeviceDescriptor)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)MiniportDeviceContext;
    NTSTATUS Status;
    ULONG Offset = 0;
    ULONG Length = 0;
    ULONG CopyLen = 0;
    char Buf[288];
    MTK_LINE L;

    if (DeviceDescriptor != NULL) {
        Offset = DeviceDescriptor->DescriptorOffset;
        Length = DeviceDescriptor->DescriptorLength;
    }
    MtkLineInit(&L, Buf, sizeof(Buf));
    MtkLineStr(&L, "mtkmali: WDDM QueryDeviceDescriptor enter uid=");
    MtkLineDec(&L, ChildUid);
    MtkLineStr(&L, " off=");
    MtkLineDec(&L, Offset);
    MtkLineStr(&L, " len=");
    MtkLineDec(&L, Length);
    MtkLineStr(&L, "\r\n");
    MtkLogLine(&L);

    if (Dev == NULL || DeviceDescriptor == NULL ||
        ChildUid >= MTK_MAX_CHILDREN) {
        Status = STATUS_GRAPHICS_CHILD_DESCRIPTOR_NOT_SUPPORTED;
    } else if (Offset >= sizeof(g_MtkPanelEdid)) {
        Status = STATUS_MONITOR_NO_MORE_DESCRIPTOR_DATA;
    } else {
        CopyLen = (ULONG)sizeof(g_MtkPanelEdid) - Offset;
        if (CopyLen > Length) {
            CopyLen = Length;
        }
        if (CopyLen != 0) {
            if (DeviceDescriptor->DescriptorBuffer == NULL) {
                CopyLen = 0;
                Status = STATUS_INVALID_PARAMETER;
            } else {
                MtkMemCopy(DeviceDescriptor->DescriptorBuffer,
                           &g_MtkPanelEdid[Offset], CopyLen);
                Status = STATUS_SUCCESS;
            }
        } else {
            Status = STATUS_SUCCESS;
        }
    }

    MtkLineInit(&L, Buf, sizeof(Buf));
    MtkLineStr(&L, "mtkmali: WDDM QueryDeviceDescriptor exit uid=");
    MtkLineDec(&L, ChildUid);
    MtkLineStr(&L, " off=");
    MtkLineDec(&L, Offset);
    MtkLineStr(&L, " copy=");
    MtkLineDec(&L, CopyLen);
    MtkLineStr(&L, " status=");
    MtkLineHex(&L, (ULONG)Status);
    MtkLineStr(&L, "\r\n");
    MtkLogLine(&L);
    return Status;
}

static NTSTATUS MtkDdiSetPowerState(PVOID MiniportDeviceContext,
                                    ULONG HardwareUid,
                                    DEVICE_POWER_STATE DevicePowerState,
                                    POWER_ACTION ActionType)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)MiniportDeviceContext;
    NTSTATUS Status = STATUS_SUCCESS;
    char Buf[224];
    MTK_LINE L;
    UNREFERENCED_PARAMETER(ActionType);

    if (Dev == NULL) {
        MtkMaliWddmLog("mtkmali: WDDM SetPowerState invalid context\r\n");
        return STATUS_INVALID_PARAMETER;
    }
    if (HardwareUid == DISPLAY_ADAPTER_HW_ID) {
        Dev->AdapterPowerState = DevicePowerState;
    } else if (HardwareUid < MTK_MAX_CHILDREN) {
        Dev->MonitorPowerState = DevicePowerState;
    } else {
        Status = STATUS_INVALID_PARAMETER;
    }
    MtkLineInit(&L, Buf, sizeof(Buf));
    MtkLineStr(&L, "mtkmali: WDDM SetPowerState uid=");
    MtkLineDec(&L, HardwareUid);
    MtkLineStr(&L, " state=");
    MtkLineDec(&L, (ULONG)DevicePowerState);
    MtkLineStr(&L, " status=");
    MtkLineHex(&L, (ULONG)Status);
    MtkLineStr(&L, "\r\n");
    MtkLogLine(&L);
    return Status;
}

static VOID MtkDdiUnload(VOID)
{
    MtkMaliWddmDeleteControlDevice();
}

/* ---- adapter info / interface / pointer ---- */

static NTSTATUS APIENTRY MtkDdiQueryAdapterInfo(
    const HANDLE hAdapter,
    const DXGKARG_QUERYADAPTERINFO *QueryAdapterInfo)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)hAdapter;
    NTSTATUS Status = STATUS_NOT_SUPPORTED;

    if (Dev == NULL || QueryAdapterInfo == NULL) {
        MtkMaliWddmLog("mtkmali: WDDM QueryAdapterInfo invalid context/arg\r\n");
        return STATUS_INVALID_PARAMETER;
    }
    if (QueryAdapterInfo->pOutputData == NULL) {
        char Buf[256];
        MTK_LINE L;
        MtkLineInit(&L, Buf, sizeof(Buf));
        MtkLineStr(&L, "mtkmali: WDDM QueryAdapterInfo invalid type=");
        MtkLineDec(&L, (ULONG)QueryAdapterInfo->Type);
        MtkLineStr(&L, " size=");
        MtkLineDec(&L, QueryAdapterInfo->OutputDataSize);
        MtkLineStr(&L, " null-buffer status=");
        MtkLineHex(&L, (ULONG)STATUS_INVALID_PARAMETER);
        MtkLineStr(&L, "\r\n");
        MtkLogLine(&L);
        return STATUS_INVALID_PARAMETER;
    }
    {
        char Buf[256];
        MTK_LINE L;
        MtkLineInit(&L, Buf, sizeof(Buf));
        MtkLineStr(&L, "mtkmali: WDDM QueryAdapterInfo enter type=");
        MtkLineDec(&L, (ULONG)QueryAdapterInfo->Type);
        MtkLineStr(&L, " size=");
        MtkLineDec(&L, QueryAdapterInfo->OutputDataSize);
        MtkLineStr(&L, "\r\n");
        MtkLogLine(&L);
    }

    switch ((ULONG)QueryAdapterInfo->Type) {
    case DXGKQAITYPE_DRIVERCAPS: {
        DXGK_DRIVERCAPS *Caps;
        if (QueryAdapterInfo->OutputDataSize < sizeof(DXGK_DRIVERCAPS)) {
            Status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        Caps = (DXGK_DRIVERCAPS *)QueryAdapterInfo->pOutputData;
        MtkMemZero(Caps, QueryAdapterInfo->OutputDataSize);
        Caps->WDDMVersion = MTK_WDDM_REPORTED_VERSION;
        Caps->HighestAcceptableAddress.QuadPart = -1;
        Caps->SupportNonVGA = TRUE;
        Caps->SupportSmoothRotation = FALSE;
        /* Rev15: zero PresentationCaps advertised a 2048x2048 CDD texture
         * ceiling (2^(shift+11)), which is below our 1080x2400 panel height
         * and can make Windows 11 DWM size/refuse its composition target.
         * Advertise 8192x8192 and the documented >=4-byte pitch alignment. */
        Caps->PresentationCaps.AlignmentShift = 2;
        Caps->PresentationCaps.MaxTextureWidthShift = 2;
        Caps->PresentationCaps.MaxTextureHeightShift = 2;
        Status = STATUS_SUCCESS;
        {
            char Buf[512];
            MTK_LINE L;
            MtkLineInit(&L, Buf, sizeof(Buf));
            MtkLineStr(&L, "mtkmali: WDDM DRIVERCAPS wddm=");
            MtkLineHex(&L, (ULONG)Caps->WDDMVersion);
            MtkLineStr(&L, " hiaddr=");
            MtkLineHex(&L, (ULONG)Caps->HighestAcceptableAddress.QuadPart);
            MtkLineStr(&L, " ptr=");
            MtkLineDec(&L, Caps->MaxPointerWidth);
            MtkLineStr(&L, "/");
            MtkLineDec(&L, Caps->MaxPointerHeight);
            MtkLineStr(&L, " ptrcaps=");
            MtkLineHex(&L, Caps->PointerCaps.Value);
            MtkLineStr(&L, " nonvga=");
            MtkLineDec(&L, Caps->SupportNonVGA ? 1U : 0U);
            MtkLineStr(&L, " smooth=");
            MtkLineDec(&L, Caps->SupportSmoothRotation ? 1U : 0U);
            MtkLineStr(&L, " directflip=");
            MtkLineDec(&L, Caps->SupportDirectFlip ? 1U : 0U);
            MtkLineStr(&L, " mpo=");
            MtkLineDec(&L, Caps->SupportMultiPlaneOverlay ? 1U : 0U);
            MtkLineStr(&L, " rpm=");
            MtkLineDec(&L, Caps->SupportRuntimePowerManagement ? 1U : 0U);
            MtkLineStr(&L, " surprise=");
            MtkLineDec(&L, Caps->SupportSurpriseRemoval ? 1U : 0U);
            MtkLineStr(&L, " texshift=");
            MtkLineDec(&L, Caps->PresentationCaps.MaxTextureWidthShift);
            MtkLineStr(&L, "/");
            MtkLineDec(&L, Caps->PresentationCaps.MaxTextureHeightShift);
            MtkLineStr(&L, " align=");
            MtkLineDec(&L, Caps->PresentationCaps.AlignmentShift);
            MtkLineStr(&L, "\r\n");
            MtkLogLine(&L);
        }
        {
            char Buf[384];
            MTK_LINE L;
            MtkLineInit(&L, Buf, sizeof(Buf));
            MtkLineStr(&L, "mtkmali: WDDM DRIVERCAPS misc=");
            MtkLineHex(&L, Caps->MiscCaps.Value);
            MtkLineStr(&L, " present=");
            MtkLineHex(&L, Caps->PresentationCaps.Value);
            MtkLineStr(&L, " sched=");
            MtkLineHex(&L, Caps->SchedulingCaps.Value);
            MtkLineStr(&L, " mem=");
            MtkLineHex(&L, Caps->MemoryManagementCaps.Value);
            MtkLineStr(&L, " size=");
            MtkLineDec(&L, (ULONG)QueryAdapterInfo->OutputDataSize);
            MtkLineStr(&L, "\r\n");
            MtkLogLine(&L);
        }
        break;
    }
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_0)
    case DXGKQAITYPE_DISPLAY_DRIVERCAPS_EXTENSION: {
        DXGK_DISPLAY_DRIVERCAPS_EXTENSION *Ext;
        if (QueryAdapterInfo->OutputDataSize <
            sizeof(DXGK_DISPLAY_DRIVERCAPS_EXTENSION)) {
            Status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        Ext = (DXGK_DISPLAY_DRIVERCAPS_EXTENSION *)QueryAdapterInfo->pOutputData;
        MtkMemZero(Ext, QueryAdapterInfo->OutputDataSize);
        Ext->VirtualModeSupport = 1;
        Status = STATUS_SUCCESS;
        break;
    }
#endif
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM2_2)
    case DXGKQAITYPE_QUERYCOLORIMETRYOVERRIDES: {
        /* Rev9 single-variable fix: type 19 (52-byte DXGK_COLORIMETRY) is
         * NOT an optional query that may return STATUS_NOT_SUPPORTED.  The
         * documented KMDOD contract is: return STATUS_SUCCESS and leave the
         * zeroed output buffer untouched when the driver has no overrides.
         * Rev4..Rev8 returned 0xC00000BB here, which made Dxgkrnl fail adapter
         * display initialization with FailureReason=11/Status=0xC00000BB
         * before any VidPn DDI. */
        if (QueryAdapterInfo->OutputDataSize < sizeof(DXGK_COLORIMETRY)) {
            Status = STATUS_BUFFER_TOO_SMALL;
        } else {
            MtkMemZero(QueryAdapterInfo->pOutputData,
                       QueryAdapterInfo->OutputDataSize);
            Status = STATUS_SUCCESS;
        }
        {
            char Buf[288];
            MTK_LINE L;
            MtkLineInit(&L, Buf, sizeof(Buf));
            MtkLineStr(&L, "mtkmali: WDDM Colorimetry type=19 size=");
            MtkLineDec(&L, (ULONG)QueryAdapterInfo->OutputDataSize);
            MtkLineStr(&L, " status=");
            MtkLineHex(&L, (ULONG)Status);
            MtkLineStr(&L, " (zeroed, no overrides)\r\n");
            MtkLogLine(&L);
        }
        break;
    }
#endif
    case DXGKQAITYPE_DISPLAYID_DESCRIPTOR: {
        /* Rev8 kept in Rev9: reject the optional DisplayID descriptor query
         * instead of returning success with Length=0/pDescriptor=NULL.
         * Base EDID alone supplies the panel timing. */
        Status = STATUS_NOT_SUPPORTED;
        {
            char Buf[256];
            MTK_LINE L;
            MtkLineInit(&L, Buf, sizeof(Buf));
            MtkLineStr(&L, "mtkmali: WDDM DisplayID type=20 size=");
            MtkLineDec(&L, (ULONG)QueryAdapterInfo->OutputDataSize);
            MtkLineStr(&L, " status=");
            MtkLineHex(&L, (ULONG)Status);
            MtkLineStr(&L, " (EDID only)\r\n");
            MtkLogLine(&L);
        }
        break;
    }
    case DXGKQAITYPE_64BITONLYCAPS: {
        DXGK_64_BIT_ONLY_CAPS *Only64;
        if (QueryAdapterInfo->OutputDataSize <
            sizeof(DXGK_64_BIT_ONLY_CAPS)) {
            Status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        Only64 = (DXGK_64_BIT_ONLY_CAPS *)QueryAdapterInfo->pOutputData;
        MtkMemZero(Only64, QueryAdapterInfo->OutputDataSize);
        Only64->SupportsOnly64Bit = 0;
        Status = STATUS_SUCCESS;
        break;
    }
    case MTK_DXGKQAITYPE_WDDMDEVICECAPS: {
        MTK_DXGK_WDDMDEVICECAPS *DeviceCaps;
        if (QueryAdapterInfo->OutputDataSize <
            sizeof(MTK_DXGK_WDDMDEVICECAPS)) {
            Status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        DeviceCaps = (MTK_DXGK_WDDMDEVICECAPS *)QueryAdapterInfo->pOutputData;
        MtkMemZero(DeviceCaps, QueryAdapterInfo->OutputDataSize);
        DeviceCaps->WDDMVersion = MTK_WDDM_REPORTED_VERSION;
        Status = STATUS_SUCCESS;
        break;
    }
    default:
        Status = STATUS_NOT_SUPPORTED;
        break;
    }

    {
        char Buf[320];
        MTK_LINE L;
        MtkLineInit(&L, Buf, sizeof(Buf));
        MtkLineStr(&L, "mtkmali: WDDM QueryAdapterInfo exit type=");
        MtkLineDec(&L, (ULONG)QueryAdapterInfo->Type);
        MtkLineStr(&L, " size=");
        MtkLineDec(&L, QueryAdapterInfo->OutputDataSize);
        MtkLineStr(&L, " status=");
        MtkLineHex(&L, (ULONG)Status);
        MtkLineStr(&L, "\r\n");
        MtkLogLine(&L);
    }
    return Status;
}

static NTSTATUS APIENTRY MtkDdiQueryInterface(
    const PVOID MiniportDeviceContext,
    PQUERY_INTERFACE QueryInterface)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)MiniportDeviceContext;
    USHORT GuidVersion = 0;
    USHORT Version;
    SIZE_T Required = 0;
    NTSTATUS Status;

    if (Dev == NULL || QueryInterface == NULL ||
        QueryInterface->InterfaceType == NULL || QueryInterface->Interface == NULL) {
        MtkMaliWddmLog("mtkmali: WDDM QueryInterface invalid context/arg\r\n");
        return STATUS_INVALID_PARAMETER;
    }
    {
        char Buf[256];
        MTK_LINE L;
        MtkLineInit(&L, Buf, sizeof(Buf));
        MtkLineStr(&L, "mtkmali: WDDM QueryInterface enter guid=");
        MtkLineHex(&L, QueryInterface->InterfaceType->Data1);
        MtkLineStr(&L, " version=");
        MtkLineDec(&L, (ULONG)QueryInterface->Version);
        MtkLineStr(&L, " size=");
        MtkLineDec(&L, (ULONG)QueryInterface->Size);
        MtkLineStr(&L, "\r\n");
        MtkLogLine(&L);
    }
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        char Buf[192];
        MTK_LINE L;
        MtkLineInit(&L, Buf, sizeof(Buf));
        MtkLineStr(&L, "mtkmali: WDDM QueryInterface exit guid=");
        MtkLineHex(&L, QueryInterface->InterfaceType->Data1);
        MtkLineStr(&L, " status=");
        MtkLineHex(&L, (ULONG)STATUS_INVALID_DEVICE_STATE);
        MtkLineStr(&L, "\r\n");
        MtkLogLine(&L);
        return STATUS_INVALID_DEVICE_STATE;
    }

    if (MtkGuidEqual(QueryInterface->InterfaceType, &MtkGuidDodExtended)) {
        MTK_DOD_EXTENDED_INTERFACE *Iface;
        if (QueryInterface->Size < sizeof(MTK_DOD_EXTENDED_INTERFACE)) {
            {
                char Buf[224];
                MTK_LINE L;
                MtkLineInit(&L, Buf, sizeof(Buf));
                MtkLineStr(&L, "mtkmali: WDDM QueryInterface DOD_EXTENDED small size=");
                MtkLineDec(&L, (ULONG)QueryInterface->Size);
                MtkLineStr(&L, " status=");
                MtkLineHex(&L, (ULONG)STATUS_BUFFER_TOO_SMALL);
                MtkLineStr(&L, "\r\n");
                MtkLogLine(&L);
            }
            return STATUS_BUFFER_TOO_SMALL;
        }
        Iface = (MTK_DOD_EXTENDED_INTERFACE *)QueryInterface->Interface;
        MtkMemZero(Iface, sizeof(*Iface));
        Iface->Size = (USHORT)sizeof(*Iface);
        Iface->Version = 1;
        Iface->pfnSlot20 = (PVOID)MtkDodExtendedUnsupported;
        Iface->pfnUpdateMonitorLinkInfo = (PVOID)MtkDodUpdateMonitorLinkInfo;
        Iface->pfnDisplayDetectControl = (PVOID)MtkDodExtendedUnsupported;
        Iface->pfnQueryConnectionChange = (PVOID)MtkDodExtendedUnsupported;
        Iface->pfnSetTargetAdjustedColorimetry2 = (PVOID)MtkDodExtendedUnsupported;
        Iface->pfnBeginExclusiveAccess = (PVOID)MtkDodBeginExclusiveAccess;
        {
            char Buf[256];
            MTK_LINE L;
            MtkLineInit(&L, Buf, sizeof(Buf));
            MtkLineStr(&L, "mtkmali: WDDM QueryInterface DOD_EXTENDED granted guid=");
            MtkLineHex(&L, QueryInterface->InterfaceType->Data1);
            MtkLineStr(&L, " size=");
            MtkLineDec(&L, (ULONG)Iface->Size);
            MtkLineStr(&L, " version=");
            MtkLineDec(&L, (ULONG)Iface->Version);
            MtkLineStr(&L, " status=");
            MtkLineHex(&L, (ULONG)STATUS_SUCCESS);
            MtkLineStr(&L, " update_link_info=1\r\n");
            MtkLogLine(&L);
        }
        return STATUS_SUCCESS;
    }

    if (MtkGuidEqual(QueryInterface->InterfaceType, &MtkGuidBrightness3)) {
        GuidVersion = DXGK_BRIGHTNESS_INTERFACE_VERSION_3;
    } else if (MtkGuidEqual(QueryInterface->InterfaceType, &MtkGuidBrightness2)) {
        GuidVersion = DXGK_BRIGHTNESS_INTERFACE_VERSION_2;
    } else if (MtkGuidEqual(QueryInterface->InterfaceType, &MtkGuidBrightness1)) {
        GuidVersion = DXGK_BRIGHTNESS_INTERFACE_VERSION_1;
    } else {
        char Buf[192];
        MTK_LINE L;
        MtkLineInit(&L, Buf, sizeof(Buf));
        MtkLineStr(&L, "mtkmali: WDDM QueryInterface exit guid=");
        MtkLineHex(&L, QueryInterface->InterfaceType->Data1);
        MtkLineStr(&L, " status=");
        MtkLineHex(&L, (ULONG)STATUS_NOT_SUPPORTED);
        MtkLineStr(&L, "\r\n");
        MtkLogLine(&L);
        return STATUS_NOT_SUPPORTED;
    }

    Version = QueryInterface->Version;
    if (Version < DXGK_BRIGHTNESS_INTERFACE_VERSION_1 ||
        Version > DXGK_BRIGHTNESS_INTERFACE_VERSION_3) {
        Version = GuidVersion;
    }

    switch (Version) {
    case DXGK_BRIGHTNESS_INTERFACE_VERSION_1:
        Required = sizeof(DXGK_BRIGHTNESS_INTERFACE);
        break;
    case DXGK_BRIGHTNESS_INTERFACE_VERSION_2:
        Required = sizeof(DXGK_BRIGHTNESS_INTERFACE_2);
        break;
    case DXGK_BRIGHTNESS_INTERFACE_VERSION_3:
        Required = sizeof(DXGK_BRIGHTNESS_INTERFACE_3);
        break;
    default:
        Required = 0;
        break;
    }
    if (Required == 0) {
        MtkLogOnceMask(Dev, 3, "mtkmali: WDDM brightness QueryInterface unsupported",
                       Version, STATUS_NOT_SUPPORTED);
        {
            char Buf[192];
            MTK_LINE L;
            MtkLineInit(&L, Buf, sizeof(Buf));
            MtkLineStr(&L, "mtkmali: WDDM QueryInterface exit guid=");
            MtkLineHex(&L, QueryInterface->InterfaceType->Data1);
            MtkLineStr(&L, " version=");
            MtkLineDec(&L, (ULONG)Version);
            MtkLineStr(&L, " status=");
            MtkLineHex(&L, (ULONG)STATUS_NOT_SUPPORTED);
            MtkLineStr(&L, "\r\n");
            MtkLogLine(&L);
        }
        return STATUS_NOT_SUPPORTED;
    }
    if (QueryInterface->Size < Required) {
        MtkLogOnceMask(Dev, 3, "mtkmali: WDDM brightness QueryInterface small",
                       Version, STATUS_BUFFER_TOO_SMALL);
        {
            char Buf[192];
            MTK_LINE L;
            MtkLineInit(&L, Buf, sizeof(Buf));
            MtkLineStr(&L, "mtkmali: WDDM QueryInterface exit guid=");
            MtkLineHex(&L, QueryInterface->InterfaceType->Data1);
            MtkLineStr(&L, " version=");
            MtkLineDec(&L, (ULONG)Version);
            MtkLineStr(&L, " status=");
            MtkLineHex(&L, (ULONG)STATUS_BUFFER_TOO_SMALL);
            MtkLineStr(&L, "\r\n");
            MtkLogLine(&L);
        }
        return STATUS_BUFFER_TOO_SMALL;
    }

    if (Version == DXGK_BRIGHTNESS_INTERFACE_VERSION_3) {
        PDXGK_BRIGHTNESS_INTERFACE_3 Iface =
            (PDXGK_BRIGHTNESS_INTERFACE_3)QueryInterface->Interface;
        MtkMemZero(Iface, sizeof(*Iface));
        Iface->Size = (USHORT)sizeof(*Iface);
        Iface->Version = Version;
        Iface->Context = Dev;
        Iface->InterfaceReference = MtkBrightnessInterfaceReference;
        Iface->InterfaceDereference = MtkBrightnessInterfaceDereference;
        Iface->SetBrightness = MtkBrightnessSet3;
        Iface->GetBrightness = MtkBrightnessGet3;
        Iface->GetBrightnessCaps = MtkBrightnessGetCaps3;
        Iface->GetNitRanges = MtkBrightnessGetNitRanges;
        Iface->SetBacklightOptimization = MtkBrightnessSetOptimization3;
    } else if (Version == DXGK_BRIGHTNESS_INTERFACE_VERSION_2) {
        PDXGK_BRIGHTNESS_INTERFACE_2 Iface =
            (PDXGK_BRIGHTNESS_INTERFACE_2)QueryInterface->Interface;
        MtkMemZero(Iface, sizeof(*Iface));
        Iface->Size = (USHORT)sizeof(*Iface);
        Iface->Version = Version;
        Iface->Context = Dev;
        Iface->InterfaceReference = MtkBrightnessInterfaceReference;
        Iface->InterfaceDereference = MtkBrightnessInterfaceDereference;
        Iface->GetPossibleBrightness = MtkBrightnessGetPossible;
        Iface->SetBrightness = MtkBrightnessSetPercent;
        Iface->GetBrightness = MtkBrightnessGetPercent;
        Iface->GetBrightnessCaps = MtkBrightnessGetCaps2;
        Iface->SetBrightnessState = MtkBrightnessSetState;
        Iface->SetBacklightOptimization = MtkBrightnessSetOptimization;
        Iface->GetBacklightReduction = MtkBrightnessGetReduction;
    } else {
        PDXGK_BRIGHTNESS_INTERFACE Iface =
            (PDXGK_BRIGHTNESS_INTERFACE)QueryInterface->Interface;
        MtkMemZero(Iface, sizeof(*Iface));
        Iface->Size = (USHORT)sizeof(*Iface);
        Iface->Version = Version;
        Iface->Context = Dev;
        Iface->InterfaceReference = MtkBrightnessInterfaceReference;
        Iface->InterfaceDereference = MtkBrightnessInterfaceDereference;
        Iface->GetPossibleBrightness = MtkBrightnessGetPossible;
        Iface->SetBrightness = MtkBrightnessSetPercent;
        Iface->GetBrightness = MtkBrightnessGetPercent;
    }

    InterlockedIncrement(&Dev->RefCount);
    Status = STATUS_SUCCESS;

    if (Version == DXGK_BRIGHTNESS_INTERFACE_VERSION_3) {
        MtkLogOnceMask(Dev, 0, "mtkmali: WDDM brightness interface granted v3",
                       Version, Status);
    } else if (Version == DXGK_BRIGHTNESS_INTERFACE_VERSION_2) {
        MtkLogOnceMask(Dev, 1, "mtkmali: WDDM brightness interface granted v2",
                       Version, Status);
    } else {
        MtkLogOnceMask(Dev, 2, "mtkmali: WDDM brightness interface granted v1",
                       Version, Status);
    }
    {
        char Buf[192];
        MTK_LINE L;
        MtkLineInit(&L, Buf, sizeof(Buf));
        MtkLineStr(&L, "mtkmali: WDDM QueryInterface exit guid=");
        MtkLineHex(&L, QueryInterface->InterfaceType->Data1);
        MtkLineStr(&L, " version=");
        MtkLineDec(&L, (ULONG)Version);
        MtkLineStr(&L, " status=");
        MtkLineHex(&L, (ULONG)Status);
        MtkLineStr(&L, "\r\n");
        MtkLogLine(&L);
    }
    return Status;
}

#if MTK_WDDM_ENABLE_POINTER_DDI
static NTSTATUS APIENTRY MtkDdiSetPointerPosition(
    const HANDLE hAdapter,
    const DXGKARG_SETPOINTERPOSITION *SetPointerPosition)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)hAdapter;
    LONG Call;

    if (!MtkIsActive(Dev)) {
        return STATUS_UNSUCCESSFUL;
    }
    if (SetPointerPosition == NULL ||
        SetPointerPosition->VidPnSourceId >= MTK_MAX_VIEWS) {
        return STATUS_INVALID_PARAMETER;
    }
    Call = InterlockedIncrement(&Dev->PointerPositionLogCount);
    if (Call <= 16) {
        char Buf[320];
        MTK_LINE L;
        MtkLineInit(&L, Buf, sizeof(Buf));
        MtkLineStr(&L, "mtkmali: WDDM SetPointerPosition source=");
        MtkLineDec(&L, (ULONG)SetPointerPosition->VidPnSourceId);
        MtkLineStr(&L, " x=");
        MtkLineDec(&L, (ULONG)SetPointerPosition->X);
        MtkLineStr(&L, " y=");
        MtkLineDec(&L, (ULONG)SetPointerPosition->Y);
        MtkLineStr(&L, " visible=");
        MtkLineDec(&L, SetPointerPosition->Flags.Visible ? 1U : 0U);
        MtkLineStr(&L, " count=");
        MtkLineDec(&L, (ULONG)Call);
        MtkLineStr(&L, " status=0x00000000\r\n");
        MtkLogLine(&L);
    }
    /* PointerCaps is zero and SetPointerShape returns NOT_SUPPORTED, so DWM
     * draws a software cursor.  dxgkrnl treats any non-zero NTSTATUS from
     * this DDI as an invalid driver status, even when no hardware cursor is
     * advertised; always succeed for a valid request. */
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MtkDdiSetPointerShape(
    const HANDLE hAdapter,
    const DXGKARG_SETPOINTERSHAPE *SetPointerShape)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)hAdapter;
    LONG Call;

    if (!MtkIsActive(Dev)) {
        return STATUS_UNSUCCESSFUL;
    }
    if (SetPointerShape == NULL ||
        SetPointerShape->VidPnSourceId >= MTK_MAX_VIEWS) {
        return STATUS_INVALID_PARAMETER;
    }
    Call = InterlockedIncrement(&Dev->PointerShapeLogCount);
    if (Call <= 16) {
        char Buf[352];
        MTK_LINE L;
        MtkLineInit(&L, Buf, sizeof(Buf));
        MtkLineStr(&L, "mtkmali: WDDM SetPointerShape source=");
        MtkLineDec(&L, (ULONG)SetPointerShape->VidPnSourceId);
        MtkLineStr(&L, " flags=");
        MtkLineHex(&L, SetPointerShape->Flags.Value);
        MtkLineStr(&L, " width=");
        MtkLineDec(&L, SetPointerShape->Width);
        MtkLineStr(&L, " height=");
        MtkLineDec(&L, SetPointerShape->Height);
        MtkLineStr(&L, " pitch=");
        MtkLineDec(&L, SetPointerShape->Pitch);
        MtkLineStr(&L, " xhot=");
        MtkLineDec(&L, SetPointerShape->XHot);
        MtkLineStr(&L, " yhot=");
        MtkLineDec(&L, SetPointerShape->YHot);
        MtkLineStr(&L, " pixels=");
        MtkLineHex(&L, (ULONG)(ULONG_PTR)SetPointerShape->pPixels);
        MtkLineStr(&L, " count=");
        MtkLineDec(&L, (ULONG)Call);
        MtkLineStr(&L, " status=0xC00000BB\r\n");
        MtkLogLine(&L);
    }
    /* No hardware cursor: tell dxgkrnl to draw a software cursor. */
    return STATUS_NOT_SUPPORTED;
}
#endif /* MTK_WDDM_ENABLE_POINTER_DDI */

/* ---- VidPN DDIs ---- */

static BOOLEAN MtkIsSourceModeValid(MTK_WDDM_DEV *Dev,
                                    const D3DKMDT_VIDPN_SOURCE_MODE *Mode);
static BOOLEAN MtkIsPathValidEx(const D3DKMDT_VIDPN_PRESENT_PATH *Path,
                                BOOLEAN AllowUnpinned);
static BOOLEAN MtkTargetModeMatches(const MTK_WDDM_DEV *Dev,
                                    const D3DKMDT_VIDPN_TARGET_MODE *Mode);
static NTSTATUS MtkAddSourceModes(
    MTK_WDDM_DEV *Dev,
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *Interface,
    D3DKMDT_HVIDPNSOURCEMODESET ModeSet,
    const char *Scope);
static NTSTATUS MtkAddSingleTargetMode(
    MTK_WDDM_DEV *Dev,
    const DXGK_VIDPNTARGETMODESET_INTERFACE *Interface,
    D3DKMDT_HVIDPNTARGETMODESET ModeSet,
    const char *Scope);

static BOOLEAN MtkSourceModeSetWasConsumed(NTSTATUS Status);
static BOOLEAN MtkTargetModeSetWasConsumed(NTSTATUS Status);

static NTSTATUS APIENTRY MtkDdiIsSupportedVidPn(
    const HANDLE hAdapter,
    DXGKARG_ISSUPPORTEDVIDPN *IsSupportedVidPn)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)hAdapter;
    const DXGK_VIDPN_INTERFACE *VidPnInterface = NULL;
    D3DKMDT_HVIDPNTOPOLOGY Topology = 0;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *TopologyInterface = NULL;
    const D3DKMDT_VIDPN_PRESENT_PATH *Path = NULL;
    NTSTATUS Status;
    BOOLEAN Supported = TRUE;
    SIZE_T NumPaths = 0;
    D3DDDI_VIDEO_PRESENT_SOURCE_ID SourceId = 0;
    D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId = 0;

    MtkLogDdiEnter("IsSupportedVidPn");
    if (!MtkIsActive(Dev) || IsSupportedVidPn == NULL) {
        return MtkLogDdiExitStatus("IsSupportedVidPn",
                                   STATUS_UNSUCCESSFUL);
    }
    if (IsSupportedVidPn->hDesiredVidPn == 0) {
        IsSupportedVidPn->IsVidPnSupported = TRUE;
        return MtkLogDdiExitStatus("IsSupportedVidPn", STATUS_SUCCESS);
    }
    IsSupportedVidPn->IsVidPnSupported = FALSE;

    Status = Dev->Dxgk.DxgkCbQueryVidPnInterface(
        IsSupportedVidPn->hDesiredVidPn, DXGK_VIDPN_INTERFACE_VERSION_V1,
        &VidPnInterface);
    if (!NT_SUCCESS(Status)) {
        return MtkLogDdiExitStatus("IsSupportedVidPn", Status);
    }
    Status = VidPnInterface->pfnGetTopology(
        IsSupportedVidPn->hDesiredVidPn, &Topology, &TopologyInterface);
    if (!NT_SUCCESS(Status)) {
        return MtkLogDdiExitStatus("IsSupportedVidPn", Status);
    }
    Status = TopologyInterface->pfnGetNumPaths(Topology, &NumPaths);
    if (!NT_SUCCESS(Status)) {
        return MtkLogDdiExitStatus("IsSupportedVidPn", Status);
    }
    if (NumPaths == 0) {
        IsSupportedVidPn->IsVidPnSupported = TRUE;
        return MtkLogDdiExitStatus("IsSupportedVidPn", STATUS_SUCCESS);
    }
    if (NumPaths != 1) {
        Supported = FALSE;
    } else {
        Status = TopologyInterface->pfnAcquireFirstPathInfo(Topology, &Path);
        if (!NT_SUCCESS(Status)) {
            return MtkLogDdiExitStatus("IsSupportedVidPn", Status);
        }
        SourceId = Path->VidPnSourceId;
        TargetId = Path->VidPnTargetId;
        if (!MtkIsPathValidEx(Path, TRUE)) {
            Supported = FALSE;
        }
        (void)TopologyInterface->pfnReleasePathInfo(Topology, Path);
        Path = NULL;

        if (Supported) {
            D3DKMDT_HVIDPNSOURCEMODESET SourceModeSet = 0;
            const DXGK_VIDPNSOURCEMODESET_INTERFACE *SourceInterface = NULL;
            const D3DKMDT_VIDPN_SOURCE_MODE *PinnedSource = NULL;

            if (NT_SUCCESS(VidPnInterface->pfnAcquireSourceModeSet(
                    IsSupportedVidPn->hDesiredVidPn, SourceId,
                    &SourceModeSet, &SourceInterface))) {
                if (NT_SUCCESS(SourceInterface->pfnAcquirePinnedModeInfo(
                        SourceModeSet, &PinnedSource)) &&
                    PinnedSource != NULL) {
                    if (!MtkIsSourceModeValid(Dev, PinnedSource)) {
                        Supported = FALSE;
                    }
                    (void)SourceInterface->pfnReleaseModeInfo(
                        SourceModeSet, PinnedSource);
                }
                (void)VidPnInterface->pfnReleaseSourceModeSet(
                    IsSupportedVidPn->hDesiredVidPn, SourceModeSet);
            }
        }
        if (Supported) {
            D3DKMDT_HVIDPNTARGETMODESET TargetModeSet = 0;
            const DXGK_VIDPNTARGETMODESET_INTERFACE *TargetInterface = NULL;
            const D3DKMDT_VIDPN_TARGET_MODE *PinnedTarget = NULL;

            if (NT_SUCCESS(VidPnInterface->pfnAcquireTargetModeSet(
                    IsSupportedVidPn->hDesiredVidPn, TargetId,
                    &TargetModeSet, &TargetInterface))) {
                if (NT_SUCCESS(TargetInterface->pfnAcquirePinnedModeInfo(
                        TargetModeSet, &PinnedTarget)) &&
                    PinnedTarget != NULL) {
                    if (!MtkTargetModeMatches(Dev, PinnedTarget)) {
                        Supported = FALSE;
                    }
                    (void)TargetInterface->pfnReleaseModeInfo(
                        TargetModeSet, PinnedTarget);
                }
                (void)VidPnInterface->pfnReleaseTargetModeSet(
                    IsSupportedVidPn->hDesiredVidPn, TargetModeSet);
            }
        }
    }
    IsSupportedVidPn->IsVidPnSupported = Supported;
    MtkLogStepStatus("IsSupportedVidPn",
                     Supported ? "Supported" : "Unsupported", STATUS_SUCCESS);
    return MtkLogDdiExitStatus("IsSupportedVidPn", STATUS_SUCCESS);
}

static NTSTATUS APIENTRY MtkDdiRecommendFunctionalVidPn(
    const HANDLE hAdapter,
    const DXGKARG_RECOMMENDFUNCTIONALVIDPN *RecommendFunctionalVidPn)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)hAdapter;
    D3DKMDT_HVIDPN VidPn = 0;
    const DXGK_VIDPN_INTERFACE *VidPnInterface = NULL;
    D3DKMDT_HVIDPNTOPOLOGY Topology = 0;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *TopologyInterface = NULL;
    D3DKMDT_VIDPN_PRESENT_PATH *Path = NULL;
    D3DKMDT_HVIDPNSOURCEMODESET SourceModeSet = 0;
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *SourceInterface = NULL;
    D3DKMDT_HVIDPNTARGETMODESET TargetModeSet = 0;
    const DXGK_VIDPNTARGETMODESET_INTERFACE *TargetInterface = NULL;
    const D3DKMDT_VIDPN_SOURCE_MODE *FirstSource = NULL;
    const D3DKMDT_VIDPN_TARGET_MODE *FirstTarget = NULL;
    BOOLEAN SourceOwned = FALSE;
    BOOLEAN TargetOwned = FALSE;
    NTSTATUS Status = STATUS_UNSUCCESSFUL;

    MtkLogDdiEnter("RecommendFunctionalVidPn");
    if (!MtkIsActive(Dev) || RecommendFunctionalVidPn == NULL ||
        RecommendFunctionalVidPn->hRecommendedFunctionalVidPn == 0) {
        return MtkLogDdiExitStatus("RecommendFunctionalVidPn",
                                   STATUS_INVALID_PARAMETER);
    }
    VidPn = RecommendFunctionalVidPn->hRecommendedFunctionalVidPn;
    {
        char Buf[320];
        MTK_LINE L;
        MtkLineInit(&L, Buf, sizeof(Buf));
        MtkLineStr(&L, "mtkmali: WDDM RecommendFunctionalVidPn args vidpn=");
        MtkLineHex(&L, (ULONG)(ULONG_PTR)VidPn);
        MtkLineStr(&L, " targets=");
        MtkLineDec(&L, RecommendFunctionalVidPn->NumberOfVidPnTargets);
        MtkLineStr(&L, " reason=");
        MtkLineDec(&L, (ULONG)RecommendFunctionalVidPn->RequestReason);
        MtkLineStr(&L, "\r\n");
        MtkLogLine(&L);
    }

    Status = Dev->Dxgk.DxgkCbQueryVidPnInterface(
        VidPn, DXGK_VIDPN_INTERFACE_VERSION_V1, &VidPnInterface);
    MtkLogStepStatus("RecommendFunctionalVidPn", "QueryVidPnInterface", Status);
    if (!NT_SUCCESS(Status)) {
        goto Done;
    }
    Status = VidPnInterface->pfnGetTopology(VidPn, &Topology, &TopologyInterface);
    MtkLogStepStatus("RecommendFunctionalVidPn", "GetTopology", Status);
    if (!NT_SUCCESS(Status)) {
        goto Done;
    }

    /* Build the one source 0 -> target 0 path. */
    Status = TopologyInterface->pfnCreateNewPathInfo(Topology, &Path);
    MtkLogStepStatus("RecommendFunctionalVidPn", "CreateNewPathInfo", Status);
    if (!NT_SUCCESS(Status)) {
        goto Done;
    }
    MtkMemZero(Path, sizeof(*Path));
    Path->VidPnSourceId = 0;
    Path->VidPnTargetId = 0;
    Path->ImportanceOrdinal = D3DKMDT_VPPI_PRIMARY;
    Path->ContentTransformation.Scaling = D3DKMDT_VPPS_IDENTITY;
    Path->ContentTransformation.ScalingSupport.Identity = 1;
    Path->ContentTransformation.Rotation = D3DKMDT_VPPR_IDENTITY;
    Path->ContentTransformation.RotationSupport.Identity = 1;
    Path->ContentTransformation.RotationSupport.Offset0 = 1;
    Path->VidPnTargetColorBasis = D3DKMDT_CB_SCRGB;
    Path->VidPnTargetColorCoeffDynamicRanges.FirstChannel = 8;
    Path->VidPnTargetColorCoeffDynamicRanges.SecondChannel = 8;
    Path->VidPnTargetColorCoeffDynamicRanges.ThirdChannel = 8;
    Path->VidPnTargetColorCoeffDynamicRanges.FourthChannel = 0;
    Path->Content = D3DKMDT_VPPC_GRAPHICS;
    Path->CopyProtection.CopyProtectionType = D3DKMDT_VPPMT_NOPROTECTION;
    Path->CopyProtection.CopyProtectionSupport.NoProtection = 1;
    Path->GammaRamp.Type = D3DDDI_GAMMARAMP_DEFAULT;
    Path->GammaRamp.DataSize = 0;
    Status = TopologyInterface->pfnAddPath(Topology, Path);
    MtkLogStepStatus("RecommendFunctionalVidPn", "AddPath", Status);
    if (!NT_SUCCESS(Status)) {
        (void)TopologyInterface->pfnReleasePathInfo(Topology, Path);
        Path = NULL;
        goto Done;
    }
    Path = NULL;

    /* Source mode set: add A8/scRGB first, then X8/sRGB and optional
     * A8B8G8R8/scRGB; pin the first (native A8/scRGB) mode. */
    Status = VidPnInterface->pfnCreateNewSourceModeSet(
        VidPn, 0, &SourceModeSet, &SourceInterface);
    MtkLogStepStatus("RecommendFunctionalVidPn", "CreateNewSourceModeSet", Status);
    if (!NT_SUCCESS(Status)) {
        goto Done;
    }
    SourceOwned = TRUE;
    Status = MtkAddSourceModes(Dev, SourceInterface, SourceModeSet,
                               "RecommendFunctionalVidPn");
    if (!NT_SUCCESS(Status)) {
        goto Done;
    }
    Status = SourceInterface->pfnAcquireFirstModeInfo(SourceModeSet, &FirstSource);
    MtkLogStepStatus("RecommendFunctionalVidPn", "Source.AcquireFirstMode", Status);
    if (!NT_SUCCESS(Status) || FirstSource == NULL) {
        if (NT_SUCCESS(Status)) {
            Status = STATUS_UNSUCCESSFUL;
        }
        goto Done;
    }
    {
        D3DKMDT_VIDEO_PRESENT_SOURCE_MODE_ID SourceModeId = FirstSource->Id;
        (void)SourceInterface->pfnReleaseModeInfo(SourceModeSet, FirstSource);
        FirstSource = NULL;
        Status = SourceInterface->pfnPinMode(SourceModeSet, SourceModeId);
        MtkLogStepStatus("RecommendFunctionalVidPn", "Source.PinMode", Status);
        if (!NT_SUCCESS(Status)) {
            goto Done;
        }
    }
    Status = VidPnInterface->pfnAssignSourceModeSet(VidPn, 0, SourceModeSet);
    MtkLogStepStatus("RecommendFunctionalVidPn", "AssignSourceModeSet", Status);
    if (MtkSourceModeSetWasConsumed(Status)) {
        SourceOwned = FALSE;
        SourceModeSet = 0;
        SourceInterface = NULL;
    }
    if (!NT_SUCCESS(Status)) {
        goto Done;
    }

    /* Target mode set: single native panel timing, pin it. */
    Status = VidPnInterface->pfnCreateNewTargetModeSet(
        VidPn, 0, &TargetModeSet, &TargetInterface);
    MtkLogStepStatus("RecommendFunctionalVidPn", "CreateNewTargetModeSet", Status);
    if (!NT_SUCCESS(Status)) {
        goto Done;
    }
    TargetOwned = TRUE;
    Status = MtkAddSingleTargetMode(Dev, TargetInterface, TargetModeSet,
                                    "RecommendFunctionalVidPn");
    if (!NT_SUCCESS(Status)) {
        goto Done;
    }
    Status = TargetInterface->pfnAcquireFirstModeInfo(TargetModeSet, &FirstTarget);
    MtkLogStepStatus("RecommendFunctionalVidPn", "Target.AcquireFirstMode", Status);
    if (!NT_SUCCESS(Status) || FirstTarget == NULL) {
        if (NT_SUCCESS(Status)) {
            Status = STATUS_UNSUCCESSFUL;
        }
        goto Done;
    }
    {
        D3DKMDT_VIDEO_PRESENT_TARGET_MODE_ID TargetModeId = FirstTarget->Id;
        (void)TargetInterface->pfnReleaseModeInfo(TargetModeSet, FirstTarget);
        FirstTarget = NULL;
        Status = TargetInterface->pfnPinMode(TargetModeSet, TargetModeId);
        MtkLogStepStatus("RecommendFunctionalVidPn", "Target.PinMode", Status);
        if (!NT_SUCCESS(Status)) {
            goto Done;
        }
    }
    Status = VidPnInterface->pfnAssignTargetModeSet(VidPn, 0, TargetModeSet);
    MtkLogStepStatus("RecommendFunctionalVidPn", "AssignTargetModeSet", Status);
    if (MtkTargetModeSetWasConsumed(Status)) {
        TargetOwned = FALSE;
        TargetModeSet = 0;
        TargetInterface = NULL;
    }
    if (!NT_SUCCESS(Status)) {
        goto Done;
    }
    Status = STATUS_SUCCESS;

Done:
    if (FirstSource != NULL && SourceInterface != NULL && SourceModeSet != 0) {
        (void)SourceInterface->pfnReleaseModeInfo(SourceModeSet, FirstSource);
    }
    if (FirstTarget != NULL && TargetInterface != NULL && TargetModeSet != 0) {
        (void)TargetInterface->pfnReleaseModeInfo(TargetModeSet, FirstTarget);
    }
    if (SourceOwned && SourceModeSet != 0 && VidPnInterface != NULL) {
        (void)VidPnInterface->pfnReleaseSourceModeSet(VidPn, SourceModeSet);
    }
    if (TargetOwned && TargetModeSet != 0 && VidPnInterface != NULL) {
        (void)VidPnInterface->pfnReleaseTargetModeSet(VidPn, TargetModeSet);
    }
    if (Path != NULL && TopologyInterface != NULL && Topology != 0) {
        (void)TopologyInterface->pfnReleasePathInfo(Topology, Path);
    }
    return MtkLogDdiExitStatus("RecommendFunctionalVidPn", Status);
}

static D3DDDI_VIDEO_PRESENT_SOURCE_ID MtkFindSourceForTarget(
    D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId, BOOLEAN DefaultToZero)
{
    if (TargetId < MTK_MAX_CHILDREN) {
        return 0;
    }
    return DefaultToZero ? 0 : D3DDDI_ID_UNINITIALIZED;
}

static VOID MtkFillPanelVideoSignal(
    MTK_WDDM_DEV *Dev,
    D3DKMDT_VIDEO_SIGNAL_INFO *Info,
    ULONG RefreshHz)
{
    ULONG Index = MtkPanelRefreshIndex(RefreshHz);
    if (Index >= MTK_PANEL_REFRESH_COUNT) {
        Index = 0;
    }
    MtkMemZero(Info, sizeof(*Info));
    Info->VideoStandard = D3DKMDT_VSS_OTHER;
    Info->TotalSize.cx = MTK_PANEL_TOTAL_CX;
    Info->TotalSize.cy = MTK_PANEL_TOTAL_CY;
    Info->ActiveSize.cx = (Dev->DispInfo.Width != 0) ?
                          Dev->DispInfo.Width : MTK_PANEL_ACTIVE_CX;
    Info->ActiveSize.cy = (Dev->DispInfo.Height != 0) ?
                          Dev->DispInfo.Height : MTK_PANEL_ACTIVE_CY;
    Info->VSyncFreq.Numerator = g_MtkPanelRefreshHz[Index];
    Info->VSyncFreq.Denominator = MTK_PANEL_VSYNC_DEN;
    Info->HSyncFreq.Numerator = g_MtkPanelHsyncHz[Index];
    Info->HSyncFreq.Denominator = MTK_PANEL_HSYNC_DEN;
    Info->PixelRate = g_MtkPanelPixelRate[Index];
    Info->ScanLineOrdering = D3DDDI_VSSLO_PROGRESSIVE;
}

static VOID MtkFillTargetVideoSignal(
    MTK_WDDM_DEV *Dev,
    D3DKMDT_VIDEO_SIGNAL_INFO *Info,
    ULONG RefreshHz)
{
    MtkFillPanelVideoSignal(Dev, Info, RefreshHz);
#if !MTK_WDDM_ENABLE_VSYNC_DDI
    /* Rev13 fallback with GetScanLine/ControlInterrupt unregistered. */
    Info->VSyncFreq.Numerator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    Info->VSyncFreq.Denominator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    Info->HSyncFreq.Numerator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    Info->HSyncFreq.Denominator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    Info->PixelRate = (SIZE_T)D3DKMDT_FREQUENCY_NOTSPECIFIED;
#endif
}

static NTSTATUS MtkAddSingleMonitorMode(
    MTK_WDDM_DEV *Dev,
    const DXGKARG_RECOMMENDMONITORMODES *RecommendMonitorModes)
{
    ULONG Index;
    NTSTATUS FirstStatus = STATUS_SUCCESS;
    BOOLEAN Added = FALSE;

    (void)MtkFindSourceForTarget(RecommendMonitorModes->VideoPresentTargetId, TRUE);
    for (Index = 0; Index < MTK_PANEL_REFRESH_COUNT; Index++) {
        D3DKMDT_MONITOR_SOURCE_MODE *Mode = NULL;
        NTSTATUS Status;
        ULONG RefreshHz = g_MtkPanelRefreshHz[Index];

        Status = RecommendMonitorModes->pMonitorSourceModeSetInterface->pfnCreateNewModeInfo(
            RecommendMonitorModes->hMonitorSourceModeSet, &Mode);
        if (!NT_SUCCESS(Status)) {
            char Buf[224];
            MTK_LINE L;
            MtkLineInit(&L, Buf, sizeof(Buf));
            MtkLineStr(&L, "mtkmali: WDDM RecommendMonitorModes create_status=");
            MtkLineHex(&L, (ULONG)Status);
            MtkLineStr(&L, " mode_info=");
            MtkLineHex(&L, (ULONG)(ULONG_PTR)Mode);
            MtkLineStr(&L, " hz=");
            MtkLineDec(&L, RefreshHz);
            MtkLineStr(&L, "\r\n");
            MtkLogLine(&L);
            if (!Added) {
                return Status;
            }
            continue;
        }
        MtkFillPanelVideoSignal(Dev, &Mode->VideoSignalInfo, RefreshHz);
        Mode->Origin = D3DKMDT_MCO_DRIVER;
        Mode->Preference = (Index == 0) ? D3DKMDT_MP_PREFERRED :
                                          D3DKMDT_MP_NOTPREFERRED;
        Mode->ColorBasis = D3DKMDT_CB_SRGB;
        Mode->ColorCoeffDynamicRanges.FirstChannel = 8;
        Mode->ColorCoeffDynamicRanges.SecondChannel = 8;
        Mode->ColorCoeffDynamicRanges.ThirdChannel = 8;
        Mode->ColorCoeffDynamicRanges.FourthChannel = 8;
        {
            char Buf[448];
            MTK_LINE L;
            MtkLineInit(&L, Buf, sizeof(Buf));
            MtkLineStr(&L, "mtkmali: WDDM monitor mode active=");
            MtkLineDec(&L, Mode->VideoSignalInfo.ActiveSize.cx);
            MtkLineStr(&L, "x");
            MtkLineDec(&L, Mode->VideoSignalInfo.ActiveSize.cy);
            MtkLineStr(&L, " total=");
            MtkLineDec(&L, Mode->VideoSignalInfo.TotalSize.cx);
            MtkLineStr(&L, "x");
            MtkLineDec(&L, Mode->VideoSignalInfo.TotalSize.cy);
            MtkLineStr(&L, " vsync=");
            MtkLineDec(&L, Mode->VideoSignalInfo.VSyncFreq.Numerator);
            MtkLineStr(&L, "/");
            MtkLineDec(&L, Mode->VideoSignalInfo.VSyncFreq.Denominator);
            MtkLineStr(&L, " hsync=");
            MtkLineDec(&L, Mode->VideoSignalInfo.HSyncFreq.Numerator);
            MtkLineStr(&L, "/");
            MtkLineDec(&L, Mode->VideoSignalInfo.HSyncFreq.Denominator);
            MtkLineStr(&L, " pclk=");
            MtkLineDec(&L, (ULONG)Mode->VideoSignalInfo.PixelRate);
            MtkLineStr(&L, " id=");
            MtkLineDec(&L, (ULONG)Mode->Id);
            MtkLineStr(&L, " pref=");
            MtkLineDec(&L, (ULONG)Mode->Preference);
            MtkLineStr(&L, "\r\n");
            MtkLogLine(&L);
        }
        Status = RecommendMonitorModes->pMonitorSourceModeSetInterface->pfnAddMode(
            RecommendMonitorModes->hMonitorSourceModeSet, Mode);
        {
            NTSTATUS AddStatus = Status;
            if (!NT_SUCCESS(Status)) {
                if (Status == STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET) {
                    Status = STATUS_SUCCESS;
                    Added = TRUE;
                } else {
                    (void)RecommendMonitorModes->pMonitorSourceModeSetInterface->pfnReleaseModeInfo(
                        RecommendMonitorModes->hMonitorSourceModeSet, Mode);
                }
            } else {
                Added = TRUE;
            }
            {
                char Buf[288];
                MTK_LINE L;
                MtkLineInit(&L, Buf, sizeof(Buf));
                MtkLineStr(&L, "mtkmali: WDDM RecommendMonitorModes target=");
                MtkLineDec(&L, (ULONG)RecommendMonitorModes->VideoPresentTargetId);
                MtkLineStr(&L, " hz=");
                MtkLineDec(&L, RefreshHz);
                MtkLineStr(&L, " mode_info=");
                MtkLineHex(&L, (ULONG)(ULONG_PTR)Mode);
                MtkLineStr(&L, " add_status=");
                MtkLineHex(&L, (ULONG)AddStatus);
                MtkLineStr(&L, " effective_status=");
                MtkLineHex(&L, (ULONG)Status);
                MtkLineStr(&L, "\r\n");
                MtkLogLine(&L);
            }
        }
        if (!NT_SUCCESS(Status)) {
            if (!Added) {
                FirstStatus = Status;
                break;
            }
        }
    }
    return Added ? STATUS_SUCCESS : FirstStatus;
}

static NTSTATUS APIENTRY MtkDdiRecommendMonitorModes(
    const HANDLE hAdapter,
    const DXGKARG_RECOMMENDMONITORMODES *RecommendMonitorModes)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)hAdapter;
    NTSTATUS Status;

    MtkLogDdiEnter("RecommendMonitorModes");
    {
        char Buf[288];
        MTK_LINE L;
        MtkLineInit(&L, Buf, sizeof(Buf));
        MtkLineStr(&L, "mtkmali: WDDM RecommendMonitorModes args active=");
        MtkLineDec(&L, MtkIsActive(Dev) ? 1U : 0U);
        MtkLineStr(&L, " target=");
        MtkLineDec(&L, RecommendMonitorModes != NULL ?
                        (ULONG)RecommendMonitorModes->VideoPresentTargetId :
                        0xFFFFFFFFU);
        MtkLineStr(&L, " mode_set=");
        MtkLineHex(&L, RecommendMonitorModes != NULL ?
                        (ULONG)(ULONG_PTR)RecommendMonitorModes->hMonitorSourceModeSet : 0U);
        MtkLineStr(&L, " interface=");
        MtkLineHex(&L, RecommendMonitorModes != NULL ?
                        (ULONG)(ULONG_PTR)RecommendMonitorModes->pMonitorSourceModeSetInterface : 0U);
        MtkLineStr(&L, "\r\n");
        MtkLogLine(&L);
    }
    if (!MtkIsActive(Dev) || RecommendMonitorModes == NULL ||
        RecommendMonitorModes->pMonitorSourceModeSetInterface == NULL) {
        return MtkLogDdiExitStatus("RecommendMonitorModes",
                                   STATUS_UNSUCCESSFUL);
    }
    Status = MtkAddSingleMonitorMode(Dev, RecommendMonitorModes);
    return MtkLogDdiExitStatus("RecommendMonitorModes", Status);
}

static NTSTATUS MtkAddOneSourceMode(
    MTK_WDDM_DEV *Dev,
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *Interface,
    D3DKMDT_HVIDPNSOURCEMODESET ModeSet,
    D3DDDIFORMAT PixelFormat,
    D3DKMDT_COLOR_BASIS ColorBasis,
    const char *Scope,
    BOOLEAN Optional)
{
    D3DKMDT_VIDPN_SOURCE_MODE *Mode = NULL;
    NTSTATUS Status;

    Status = Interface->pfnCreateNewModeInfo(ModeSet, &Mode);
    MtkLogStepStatus(Scope, "Source.CreateNewModeInfo", Status);
    if (!NT_SUCCESS(Status)) {
        if (Optional) {
            return STATUS_SUCCESS;
        }
        MtkLogSourceModeInfo(Scope, "Source.CreateNew", Mode, Status);
        return Status;
    }
    /* Preserve the unique mode Id assigned by pfnCreateNewModeInfo.  Do not
     * zero the whole struct here: wiping Id made every added mode Id 0 and
     * the second AddMode failed with STATUS_GRAPHICS_MODE_ID_MUST_BE_UNIQUE
     * (0xC01E0324), aborting EnumVidPnCofuncModality before CommitVidPn. */
    Mode->Type = D3DKMDT_RMT_GRAPHICS;
    Mode->Format.Graphics.PrimSurfSize.cx = Dev->DispInfo.Width;
    Mode->Format.Graphics.PrimSurfSize.cy = Dev->DispInfo.Height;
    Mode->Format.Graphics.VisibleRegionSize = Mode->Format.Graphics.PrimSurfSize;
    Mode->Format.Graphics.Stride = Dev->DispInfo.Pitch;
    Mode->Format.Graphics.PixelFormat = PixelFormat;
    Mode->Format.Graphics.ColorBasis = ColorBasis;
    Mode->Format.Graphics.PixelValueAccessMode = D3DKMDT_PVAM_DIRECT;

    Status = Interface->pfnAddMode(ModeSet, Mode);
    MtkLogSourceModeInfo(Scope, "Source.AddMode", Mode, Status);
    if (!NT_SUCCESS(Status)) {
        NTSTATUS ReleaseStatus = Interface->pfnReleaseModeInfo(ModeSet, Mode);
        UNREFERENCED_PARAMETER(ReleaseStatus);
        if (Status == STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET) {
            return STATUS_SUCCESS;
        }
        if (Optional) {
            return STATUS_SUCCESS;
        }
    }
    return Status;
}

static NTSTATUS MtkAddSourceModes(
    MTK_WDDM_DEV *Dev,
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *Interface,
    D3DKMDT_HVIDPNSOURCEMODESET ModeSet,
    const char *Scope)
{
    NTSTATUS Status;

    /* KMDOD sample order: native A8R8G8B8/scRGB first so the initial
     * functional VidPN pins the BDD-compatible desktop mode. */
    Status = MtkAddOneSourceMode(Dev, Interface, ModeSet,
                                 D3DDDIFMT_A8R8G8B8, D3DKMDT_CB_SCRGB,
                                 Scope, FALSE);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    /* Windows 11 DMM canonicalizes the desktop primary to X8R8G8B8/sRGB.
     * Publish that concrete counterpart; if a future OS rejects the extra
     * mode, keep the A8/scRGB mode and continue instead of aborting the whole
     * cofunctional enumeration.  The AddMode status is still logged. */
    (void)MtkAddOneSourceMode(Dev, Interface, ModeSet,
                              D3DDDIFMT_X8R8G8B8, D3DKMDT_CB_SRGB,
                              Scope, TRUE);
    /* Optional RGBA8 representation for callers querying display modes. */
    (void)MtkAddOneSourceMode(Dev, Interface, ModeSet,
                              D3DDDIFMT_A8B8G8R8, D3DKMDT_CB_SCRGB,
                              Scope, TRUE);
    return STATUS_SUCCESS;
}

static NTSTATUS MtkAddSingleTargetMode(
    MTK_WDDM_DEV *Dev,
    const DXGK_VIDPNTARGETMODESET_INTERFACE *Interface,
    D3DKMDT_HVIDPNTARGETMODESET ModeSet,
    const char *Scope)
{
    ULONG Index;
    BOOLEAN Added = FALSE;
    NTSTATUS FirstStatus = STATUS_SUCCESS;

    for (Index = 0; Index < MTK_PANEL_REFRESH_COUNT; Index++) {
        D3DKMDT_VIDPN_TARGET_MODE *Mode = NULL;
        NTSTATUS Status;
        ULONG RefreshHz = g_MtkPanelRefreshHz[Index];

        Status = Interface->pfnCreateNewModeInfo(ModeSet, &Mode);
        MtkLogStepStatus(Scope, "Target.CreateNewModeInfo", Status);
        if (!NT_SUCCESS(Status)) {
            MtkLogTargetModeInfo(Scope, "Target.CreateNew",
                                 Mode, Interface, ModeSet, Status);
            if (!Added) {
                return Status;
            }
            continue;
        }
        /* Preserve the unique target mode Id assigned by pfnCreateNewModeInfo. */
        MtkFillTargetVideoSignal(Dev, &Mode->VideoSignalInfo, RefreshHz);
        Mode->WireFormatAndPreference.Value = 0;
        Mode->Preference = (Index == 0) ? D3DKMDT_MP_PREFERRED :
                                          D3DKMDT_MP_NOTPREFERRED;

        Status = Interface->pfnAddMode(ModeSet, Mode);
        MtkLogTargetModeInfo(Scope, "Target.AddMode",
                             Mode, Interface, ModeSet, Status);
        if (!NT_SUCCESS(Status)) {
            NTSTATUS ReleaseStatus = Interface->pfnReleaseModeInfo(ModeSet, Mode);
            UNREFERENCED_PARAMETER(ReleaseStatus);
            if (Status == STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET) {
                Added = TRUE;
                continue;
            }
            if (!Added) {
                FirstStatus = Status;
                break;
            }
        } else {
            Added = TRUE;
        }
    }
    return Added ? STATUS_SUCCESS : FirstStatus;
}

static BOOLEAN MtkSourceModeSetWasConsumed(NTSTATUS Status)
{
    return Status != STATUS_GRAPHICS_INVALID_VIDPN &&
           Status != STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE &&
           Status != STATUS_GRAPHICS_INVALID_VIDPN_SOURCEMODESET;
}

static BOOLEAN MtkTargetModeSetWasConsumed(NTSTATUS Status)
{
    return Status != STATUS_GRAPHICS_INVALID_VIDPN &&
           Status != STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET &&
           Status != STATUS_GRAPHICS_INVALID_VIDPN_TARGETMODESET;
}

static NTSTATUS MtkSourceModeSetNeedsRebuild(
    MTK_WDDM_DEV *Dev,
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *Interface,
    D3DKMDT_HVIDPNSOURCEMODESET ModeSet,
    BOOLEAN *NeedsRebuild)
{
    const D3DKMDT_VIDPN_SOURCE_MODE *Mode = NULL;
    NTSTATUS Status;

    if (NeedsRebuild == NULL || Interface == NULL || ModeSet == 0) {
        return STATUS_INVALID_PARAMETER;
    }
    *NeedsRebuild = TRUE;
    Status = Interface->pfnAcquireFirstModeInfo(ModeSet, &Mode);
    if (Status == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET ||
        (NT_SUCCESS(Status) && Mode == NULL)) {
        return STATUS_SUCCESS;
    }
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    *NeedsRebuild = FALSE;
    for (;;) {
        const D3DKMDT_VIDPN_SOURCE_MODE *Next = NULL;
        NTSTATUS ReleaseStatus;

        if (!MtkIsSourceModeValid(Dev, Mode)) {
            *NeedsRebuild = TRUE;
        }
        Status = Interface->pfnAcquireNextModeInfo(ModeSet, Mode, &Next);
        ReleaseStatus = Interface->pfnReleaseModeInfo(ModeSet, Mode);
        Mode = NULL;
        if (!NT_SUCCESS(ReleaseStatus)) {
            if (Next != NULL) {
                (void)Interface->pfnReleaseModeInfo(ModeSet, Next);
            }
            return ReleaseStatus;
        }
        if (Status == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET) {
            return STATUS_SUCCESS;
        }
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
        if (Next == NULL) {
            return STATUS_GRAPHICS_INVALID_VIDPN_SOURCEMODESET;
        }
        Mode = Next;
    }
}

static NTSTATUS MtkTargetModeSetNeedsRebuild(
    MTK_WDDM_DEV *Dev,
    const DXGK_VIDPNTARGETMODESET_INTERFACE *Interface,
    D3DKMDT_HVIDPNTARGETMODESET ModeSet,
    BOOLEAN *NeedsRebuild)
{
    const D3DKMDT_VIDPN_TARGET_MODE *Mode = NULL;
    NTSTATUS Status;

    if (NeedsRebuild == NULL || Interface == NULL || ModeSet == 0) {
        return STATUS_INVALID_PARAMETER;
    }
    *NeedsRebuild = TRUE;
    Status = Interface->pfnAcquireFirstModeInfo(ModeSet, &Mode);
    if (Status == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET ||
        (NT_SUCCESS(Status) && Mode == NULL)) {
        return STATUS_SUCCESS;
    }
    if (!NT_SUCCESS(Status)) {
        return Status;
    }
    *NeedsRebuild = FALSE;
    for (;;) {
        const D3DKMDT_VIDPN_TARGET_MODE *Next = NULL;
        NTSTATUS ReleaseStatus;

        if (!MtkTargetModeMatches(Dev, Mode)) {
            *NeedsRebuild = TRUE;
        }
        Status = Interface->pfnAcquireNextModeInfo(ModeSet, Mode, &Next);
        ReleaseStatus = Interface->pfnReleaseModeInfo(ModeSet, Mode);
        Mode = NULL;
        if (!NT_SUCCESS(ReleaseStatus)) {
            if (Next != NULL) {
                (void)Interface->pfnReleaseModeInfo(ModeSet, Next);
            }
            return ReleaseStatus;
        }
        if (Status == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET) {
            return STATUS_SUCCESS;
        }
        if (!NT_SUCCESS(Status)) {
            return Status;
        }
        if (Next == NULL) {
            return STATUS_GRAPHICS_INVALID_VIDPN_TARGETMODESET;
        }
        Mode = Next;
    }
}

static NTSTATUS APIENTRY MtkDdiEnumVidPnCofuncModality(
    const HANDLE hAdapter,
    const DXGKARG_ENUMVIDPNCOFUNCMODALITY *EnumCofuncModality)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)hAdapter;
    D3DKMDT_HVIDPNTOPOLOGY Topology = 0;
    D3DKMDT_HVIDPNSOURCEMODESET SourceModeSet = 0;
    D3DKMDT_HVIDPNTARGETMODESET TargetModeSet = 0;
    const DXGK_VIDPN_INTERFACE *VidPnInterface = NULL;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *TopologyInterface = NULL;
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *SourceModeSetInterface = NULL;
    const DXGK_VIDPNTARGETMODESET_INTERFACE *TargetModeSetInterface = NULL;
    const D3DKMDT_VIDPN_PRESENT_PATH *Path = NULL;
    const D3DKMDT_VIDPN_SOURCE_MODE *PinnedSourceMode = NULL;
    const D3DKMDT_VIDPN_TARGET_MODE *PinnedTargetMode = NULL;
    NTSTATUS Status;
    ULONG PathCount = 0;

    MtkLogDdiEnter("EnumVidPnCofuncModality");
    {
        char Buf[320];
        MTK_LINE L;
        MtkLineInit(&L, Buf, sizeof(Buf));
        MtkLineStr(&L, "mtkmali: WDDM EnumVidPnCofuncModality args active=");
        MtkLineDec(&L, MtkIsActive(Dev) ? 1U : 0U);
        MtkLineStr(&L, " vidpn=");
        MtkLineHex(&L, EnumCofuncModality != NULL ?
                        (ULONG)(ULONG_PTR)EnumCofuncModality->hConstrainingVidPn : 0U);
        MtkLineStr(&L, " pivot_type=");
        MtkLineDec(&L, EnumCofuncModality != NULL ?
                        (ULONG)EnumCofuncModality->EnumPivotType : 0xFFFFFFFFU);
        MtkLineStr(&L, " pivot_src=");
        MtkLineDec(&L, EnumCofuncModality != NULL ?
                        (ULONG)EnumCofuncModality->EnumPivot.VidPnSourceId : 0xFFFFFFFFU);
        MtkLineStr(&L, " pivot_tgt=");
        MtkLineDec(&L, EnumCofuncModality != NULL ?
                        (ULONG)EnumCofuncModality->EnumPivot.VidPnTargetId : 0xFFFFFFFFU);
        MtkLineStr(&L, "\r\n");
        MtkLogLine(&L);
    }
    if (!MtkIsActive(Dev) || EnumCofuncModality == NULL ||
        EnumCofuncModality->hConstrainingVidPn == 0) {
        MtkLogStepStatus("EnumVidPnCofuncModality", "InvalidArgs",
                         STATUS_UNSUCCESSFUL);
        return MtkLogDdiExitStatus("EnumVidPnCofuncModality",
                                   STATUS_UNSUCCESSFUL);
    }

    Status = Dev->Dxgk.DxgkCbQueryVidPnInterface(
        EnumCofuncModality->hConstrainingVidPn,
        DXGK_VIDPN_INTERFACE_VERSION_V1, &VidPnInterface);
    MtkLogStepStatus("EnumVidPnCofuncModality", "QueryVidPnInterface", Status);
    if (!NT_SUCCESS(Status)) {
        return MtkLogDdiExitStatus("EnumVidPnCofuncModality", Status);
    }
    Status = VidPnInterface->pfnGetTopology(
        EnumCofuncModality->hConstrainingVidPn, &Topology, &TopologyInterface);
    MtkLogStepStatus("EnumVidPnCofuncModality", "GetTopology", Status);
    if (!NT_SUCCESS(Status)) {
        return MtkLogDdiExitStatus("EnumVidPnCofuncModality", Status);
    }
    Status = TopologyInterface->pfnAcquireFirstPathInfo(Topology, &Path);
    MtkLogStepStatus("EnumVidPnCofuncModality", "AcquireFirstPathInfo", Status);
    if (!NT_SUCCESS(Status)) {
        return MtkLogDdiExitStatus("EnumVidPnCofuncModality", Status);
    }

    while (Status != STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET && Path != NULL) {
        PathCount++;
        MtkLogPathInfo("EnumVidPnCofuncModality", Path);
        Status = VidPnInterface->pfnAcquireSourceModeSet(
            EnumCofuncModality->hConstrainingVidPn, Path->VidPnSourceId,
            &SourceModeSet, &SourceModeSetInterface);
        MtkLogStepStatus("EnumVidPnCofuncModality", "AcquireSourceModeSet", Status);
        if (!NT_SUCCESS(Status)) {
            break;
        }
        Status = SourceModeSetInterface->pfnAcquirePinnedModeInfo(
            SourceModeSet, &PinnedSourceMode);
        MtkLogStepStatus("EnumVidPnCofuncModality", "Source.AcquirePinnedModeInfo", Status);
        if (!NT_SUCCESS(Status)) {
            break;
        }

        if (!((EnumCofuncModality->EnumPivotType == D3DKMDT_EPT_VIDPNSOURCE) &&
              (EnumCofuncModality->EnumPivot.VidPnSourceId == Path->VidPnSourceId))) {
            if (PinnedSourceMode == NULL) {
                BOOLEAN NeedsRebuild = TRUE;

                Status = MtkSourceModeSetNeedsRebuild(
                    Dev, SourceModeSetInterface, SourceModeSet, &NeedsRebuild);
                MtkLogStepStatus("EnumVidPnCofuncModality", "Source.ModeSetCheck", Status);
                if (!NT_SUCCESS(Status)) {
                    break;
                }
                if (!NeedsRebuild) {
                    Status = VidPnInterface->pfnReleaseSourceModeSet(
                        EnumCofuncModality->hConstrainingVidPn, SourceModeSet);
                    MtkLogStepStatus("EnumVidPnCofuncModality", "Source.KeepModeSet", Status);
                    SourceModeSet = 0;
                    SourceModeSetInterface = NULL;
                    if (!NT_SUCCESS(Status)) {
                        break;
                    }
                    goto SourceModeSetDone;
                }
                Status = VidPnInterface->pfnReleaseSourceModeSet(
                    EnumCofuncModality->hConstrainingVidPn, SourceModeSet);
                MtkLogStepStatus("EnumVidPnCofuncModality", "ReleaseSourceModeSet", Status);
                if (!NT_SUCCESS(Status)) {
                    break;
                }
                SourceModeSet = 0;
                Status = VidPnInterface->pfnCreateNewSourceModeSet(
                    EnumCofuncModality->hConstrainingVidPn, Path->VidPnSourceId,
                    &SourceModeSet, &SourceModeSetInterface);
                MtkLogStepStatus("EnumVidPnCofuncModality", "CreateNewSourceModeSet", Status);
                if (!NT_SUCCESS(Status)) {
                    break;
                }
                Status = MtkAddSourceModes(Dev, SourceModeSetInterface,
                                           SourceModeSet,
                                           "EnumVidPnCofuncModality");
                MtkLogStepStatus("EnumVidPnCofuncModality", "AddSourceModes", Status);
                if (!NT_SUCCESS(Status)) {
                    break;
                }
                Status = VidPnInterface->pfnAssignSourceModeSet(
                    EnumCofuncModality->hConstrainingVidPn, Path->VidPnSourceId,
                    SourceModeSet);
                MtkLogStepStatus("EnumVidPnCofuncModality", "AssignSourceModeSet", Status);
                if (MtkSourceModeSetWasConsumed(Status)) {
                    SourceModeSet = 0;
                    SourceModeSetInterface = NULL;
                }
                if (!NT_SUCCESS(Status)) {
                    break;
                }
            } else {
                MtkLogSourceModeInfo("EnumVidPnCofuncModality", "Source.Pinned",
                                     PinnedSourceMode, Status);
            }
        } else {
            MtkLogStepStatus("EnumVidPnCofuncModality", "Source.PivotSkip",
                             STATUS_SUCCESS);
        }

SourceModeSetDone:

        if (!((EnumCofuncModality->EnumPivotType == D3DKMDT_EPT_VIDPNTARGET) &&
              (EnumCofuncModality->EnumPivot.VidPnTargetId == Path->VidPnTargetId))) {
            Status = VidPnInterface->pfnAcquireTargetModeSet(
                EnumCofuncModality->hConstrainingVidPn, Path->VidPnTargetId,
                &TargetModeSet, &TargetModeSetInterface);
            MtkLogStepStatus("EnumVidPnCofuncModality", "AcquireTargetModeSet", Status);
            if (!NT_SUCCESS(Status)) {
                break;
            }
            Status = TargetModeSetInterface->pfnAcquirePinnedModeInfo(
                TargetModeSet, &PinnedTargetMode);
            MtkLogStepStatus("EnumVidPnCofuncModality", "Target.AcquirePinnedModeInfo", Status);
            if (!NT_SUCCESS(Status)) {
                break;
            }
            if (PinnedTargetMode == NULL) {
                BOOLEAN NeedsRebuild = TRUE;

                Status = MtkTargetModeSetNeedsRebuild(
                    Dev, TargetModeSetInterface, TargetModeSet, &NeedsRebuild);
                MtkLogStepStatus("EnumVidPnCofuncModality", "Target.ModeSetCheck", Status);
                if (!NT_SUCCESS(Status)) {
                    break;
                }
                if (!NeedsRebuild) {
                    Status = VidPnInterface->pfnReleaseTargetModeSet(
                        EnumCofuncModality->hConstrainingVidPn, TargetModeSet);
                    MtkLogStepStatus("EnumVidPnCofuncModality", "Target.KeepModeSet", Status);
                    TargetModeSet = 0;
                    TargetModeSetInterface = NULL;
                    if (!NT_SUCCESS(Status)) {
                        break;
                    }
                    goto TargetModeSetDone;
                }
                Status = VidPnInterface->pfnReleaseTargetModeSet(
                    EnumCofuncModality->hConstrainingVidPn, TargetModeSet);
                MtkLogStepStatus("EnumVidPnCofuncModality", "ReleaseTargetModeSet", Status);
                if (!NT_SUCCESS(Status)) {
                    break;
                }
                TargetModeSet = 0;
                Status = VidPnInterface->pfnCreateNewTargetModeSet(
                    EnumCofuncModality->hConstrainingVidPn, Path->VidPnTargetId,
                    &TargetModeSet, &TargetModeSetInterface);
                MtkLogStepStatus("EnumVidPnCofuncModality", "CreateNewTargetModeSet", Status);
                if (!NT_SUCCESS(Status)) {
                    break;
                }
                Status = MtkAddSingleTargetMode(Dev, TargetModeSetInterface,
                                                TargetModeSet,
                                                "EnumVidPnCofuncModality");
                MtkLogStepStatus("EnumVidPnCofuncModality", "AddSingleTargetMode", Status);
                if (!NT_SUCCESS(Status)) {
                    MtkLogTargetModeInfo("EnumVidPnCofuncModality", "Target.Failed",
                                         NULL, TargetModeSetInterface,
                                         TargetModeSet, Status);
                    break;
                }
                Status = VidPnInterface->pfnAssignTargetModeSet(
                    EnumCofuncModality->hConstrainingVidPn, Path->VidPnTargetId,
                    TargetModeSet);
                MtkLogStepStatus("EnumVidPnCofuncModality", "AssignTargetModeSet", Status);
                if (MtkTargetModeSetWasConsumed(Status)) {
                    TargetModeSet = 0;
                    TargetModeSetInterface = NULL;
                }
                if (!NT_SUCCESS(Status)) {
                    break;
                }
            } else {
                MtkLogTargetModeInfo("EnumVidPnCofuncModality", "Target.Pinned",
                                     PinnedTargetMode, TargetModeSetInterface,
                                     TargetModeSet, Status);
                Status = TargetModeSetInterface->pfnReleaseModeInfo(
                    TargetModeSet, PinnedTargetMode);
                MtkLogStepStatus("EnumVidPnCofuncModality", "Target.ReleasePinnedModeInfo", Status);
                PinnedTargetMode = NULL;
                if (!NT_SUCCESS(Status)) {
                    break;
                }
                Status = VidPnInterface->pfnReleaseTargetModeSet(
                    EnumCofuncModality->hConstrainingVidPn, TargetModeSet);
                MtkLogStepStatus("EnumVidPnCofuncModality", "Target.ReleaseModeSet", Status);
                TargetModeSet = 0;
                TargetModeSetInterface = NULL;
                if (!NT_SUCCESS(Status)) {
                    break;
                }
            }
        } else {
            MtkLogStepStatus("EnumVidPnCofuncModality", "Target.PivotSkip",
                             STATUS_SUCCESS);
        }

TargetModeSetDone:

        if (PinnedSourceMode != NULL) {
            Status = SourceModeSetInterface->pfnReleaseModeInfo(
                SourceModeSet, PinnedSourceMode);
            MtkLogStepStatus("EnumVidPnCofuncModality", "Source.ReleasePinnedModeInfo", Status);
            PinnedSourceMode = NULL;
            if (!NT_SUCCESS(Status)) {
                break;
            }
        }
        if (SourceModeSet != 0) {
            Status = VidPnInterface->pfnReleaseSourceModeSet(
                EnumCofuncModality->hConstrainingVidPn, SourceModeSet);
            MtkLogStepStatus("EnumVidPnCofuncModality", "Source.ReleaseModeSet", Status);
            SourceModeSet = 0;
            if (!NT_SUCCESS(Status)) {
                break;
            }
        }
        if (TargetModeSet != 0) {
            Status = VidPnInterface->pfnReleaseTargetModeSet(
                EnumCofuncModality->hConstrainingVidPn, TargetModeSet);
            MtkLogStepStatus("EnumVidPnCofuncModality", "Target.ReleaseModeSet", Status);
            TargetModeSet = 0;
            if (!NT_SUCCESS(Status)) {
                break;
            }
        }

        {
            D3DKMDT_VIDPN_PRESENT_PATH LocalPath = *Path;
            BOOLEAN Modified = FALSE;

            if (!((EnumCofuncModality->EnumPivotType == D3DKMDT_EPT_SCALING) &&
                  (EnumCofuncModality->EnumPivot.VidPnSourceId == Path->VidPnSourceId) &&
                  (EnumCofuncModality->EnumPivot.VidPnTargetId == Path->VidPnTargetId))) {
                if (Path->ContentTransformation.Scaling == D3DKMDT_VPPS_UNPINNED) {
                    MtkMemZero(&LocalPath.ContentTransformation.ScalingSupport,
                               sizeof(LocalPath.ContentTransformation.ScalingSupport));
                    LocalPath.ContentTransformation.ScalingSupport.Identity = 1;
                    Modified = TRUE;
                }
            }

            if (!((EnumCofuncModality->EnumPivotType == D3DKMDT_EPT_ROTATION) &&
                  (EnumCofuncModality->EnumPivot.VidPnSourceId == Path->VidPnSourceId) &&
                  (EnumCofuncModality->EnumPivot.VidPnTargetId == Path->VidPnTargetId))) {
                if (Path->ContentTransformation.Rotation == D3DKMDT_VPPR_UNPINNED) {
                    MtkMemZero(&LocalPath.ContentTransformation.RotationSupport,
                               sizeof(LocalPath.ContentTransformation.RotationSupport));
                    LocalPath.ContentTransformation.RotationSupport.Identity = 1;
                    LocalPath.ContentTransformation.RotationSupport.Offset0 = 1;
                    Modified = TRUE;
                }
            }

            if (Modified) {
                Status = TopologyInterface->pfnUpdatePathSupportInfo(
                    Topology, &LocalPath);
                MtkLogStepStatus("EnumVidPnCofuncModality", "UpdatePathSupportInfo", Status);
                if (!NT_SUCCESS(Status)) {
                    break;
                }
            }
        }

        {
            const D3DKMDT_VIDPN_PRESENT_PATH *NextPath = NULL;
            NTSTATUS NextStatus = TopologyInterface->pfnAcquireNextPathInfo(
                Topology, Path, &NextPath);
            NTSTATUS RelStatus = TopologyInterface->pfnReleasePathInfo(
                Topology, Path);
            MtkLogStepStatus("EnumVidPnCofuncModality", "AcquireNextPathInfo", NextStatus);
            MtkLogStepStatus("EnumVidPnCofuncModality", "ReleasePathInfo", RelStatus);
            Path = NULL;
            if (!NT_SUCCESS(RelStatus)) {
                Status = RelStatus;
                break;
            }
            Status = NextStatus;
            if (NT_SUCCESS(NextStatus) && NextPath != NULL) {
                Path = NextPath;
            } else if (NT_SUCCESS(NextStatus)) {
                Status = STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET;
                break;
            }
        }
    }

    if (Status == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET) {
        Status = STATUS_SUCCESS;
    }

    if (SourceModeSetInterface != NULL && PinnedSourceMode != NULL &&
        SourceModeSet != 0) {
        (void)SourceModeSetInterface->pfnReleaseModeInfo(SourceModeSet,
                                                         PinnedSourceMode);
    }
    if (TargetModeSetInterface != NULL && PinnedTargetMode != NULL &&
        TargetModeSet != 0) {
        (void)TargetModeSetInterface->pfnReleaseModeInfo(TargetModeSet,
                                                         PinnedTargetMode);
    }
    if (Path != NULL && TopologyInterface != NULL && Topology != 0) {
        (void)TopologyInterface->pfnReleasePathInfo(Topology, Path);
    }
    if (SourceModeSet != 0) {
        (void)VidPnInterface->pfnReleaseSourceModeSet(
            EnumCofuncModality->hConstrainingVidPn, SourceModeSet);
    }
    if (TargetModeSet != 0) {
        (void)VidPnInterface->pfnReleaseTargetModeSet(
            EnumCofuncModality->hConstrainingVidPn, TargetModeSet);
    }
    if (!NT_SUCCESS(Status)) {
        char Buf[192];
        MTK_LINE L;
        MtkLineInit(&L, Buf, sizeof(Buf));
        MtkLineStr(&L, "mtkmali: WDDM EnumVidPnCofuncModality fail paths=");
        MtkLineDec(&L, PathCount);
        MtkLineStr(&L, " status=");
        MtkLineHex(&L, (ULONG)Status);
        MtkLineStr(&L, "\r\n");
        MtkLogLine(&L);
    }
    return MtkLogDdiExitStatus("EnumVidPnCofuncModality", Status);
}

static NTSTATUS APIENTRY MtkDdiSetVidPnSourceVisibility(
    const HANDLE hAdapter,
    const DXGKARG_SETVIDPNSOURCEVISIBILITY *SetVidPnSourceVisibility)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)hAdapter;

    MtkLogDdiEnter("SetVidPnSourceVisibility");
    {
        char Buf[288];
        MTK_LINE L;
        MtkLineInit(&L, Buf, sizeof(Buf));
        MtkLineStr(&L, "mtkmali: WDDM SetVidPnSourceVisibility args active=");
        MtkLineDec(&L, MtkIsActive(Dev) ? 1U : 0U);
        MtkLineStr(&L, " source=");
        MtkLineDec(&L, SetVidPnSourceVisibility != NULL ?
                        (ULONG)SetVidPnSourceVisibility->VidPnSourceId :
                        0xFFFFFFFFU);
        MtkLineStr(&L, " visible=");
        MtkLineDec(&L, (SetVidPnSourceVisibility != NULL &&
                         SetVidPnSourceVisibility->Visible) ? 1U : 0U);
        MtkLineStr(&L, " was_visible=");
        MtkLineDec(&L, (Dev != NULL && Dev->SourceVisible) ? 1U : 0U);
        MtkLineStr(&L, " fb_active=");
        MtkLineDec(&L, (Dev != NULL && Dev->FrameBufferActive) ? 1U : 0U);
        MtkLineStr(&L, " power=");
        MtkLineDec(&L, Dev != NULL ? (ULONG)Dev->MonitorPowerState : 0U);
        MtkLineStr(&L, "\r\n");
        MtkLogLine(&L);
    }
    if (!MtkIsActive(Dev) || SetVidPnSourceVisibility == NULL) {
        return MtkLogDdiExitStatus("SetVidPnSourceVisibility",
                                   STATUS_UNSUCCESSFUL);
    }
    if (SetVidPnSourceVisibility->VidPnSourceId != D3DDDI_ID_ALL &&
        SetVidPnSourceVisibility->VidPnSourceId >= MTK_MAX_VIEWS) {
        return MtkLogDdiExitStatus("SetVidPnSourceVisibility",
                                   STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE);
    }
    if (SetVidPnSourceVisibility->Visible) {
        Dev->SourceVisible = TRUE;
        Dev->FullscreenPresent = TRUE;
    } else {
        /* Rev15: do not erase the framebuffer on a visibility-off transition.
         * Windows hides the source during logon/Start/Search handoffs; zeroing
         * the scanout here leaves a static desktop black if no new present
         * arrives after visibility returns.  StartDevice/StopRelease still own
         * the initial/final blanking contract. */
        Dev->SourceVisible = FALSE;
    }
    return MtkLogDdiExitStatus("SetVidPnSourceVisibility", STATUS_SUCCESS);
}

static BOOLEAN MtkIsSourceModeValid(MTK_WDDM_DEV *Dev,
                                    const D3DKMDT_VIDPN_SOURCE_MODE *Mode)
{
    const D3DKMDT_GRAPHICS_RENDERING_FORMAT *Gfx;

    if (Dev == NULL || Mode == NULL || Mode->Type != D3DKMDT_RMT_GRAPHICS) {
        return FALSE;
    }
    Gfx = &Mode->Format.Graphics;
    if (Gfx->ColorBasis != D3DKMDT_CB_SCRGB &&
        Gfx->ColorBasis != D3DKMDT_CB_SRGB &&
        Gfx->ColorBasis != D3DKMDT_CB_UNINITIALIZED) {
        return FALSE;
    }
    if (Gfx->PixelValueAccessMode != D3DKMDT_PVAM_DIRECT) {
        return FALSE;
    }
    if (Gfx->PixelFormat != D3DDDIFMT_A8R8G8B8 &&
        Gfx->PixelFormat != D3DDDIFMT_X8R8G8B8 &&
        Gfx->PixelFormat != D3DDDIFMT_A8B8G8R8) {
        return FALSE;
    }
    if (Gfx->PrimSurfSize.cx != Dev->DispInfo.Width ||
        Gfx->PrimSurfSize.cy != Dev->DispInfo.Height) {
        return FALSE;
    }
    if (Gfx->Stride != 0 && Gfx->Stride < Dev->DispInfo.Width * 4U) {
        return FALSE;
    }
    return TRUE;
}

static BOOLEAN MtkIsPathValidEx(const D3DKMDT_VIDPN_PRESENT_PATH *Path,
                                BOOLEAN AllowUnpinned)
{
    if (Path == NULL) {
        return FALSE;
    }
    if (Path->VidPnSourceId >= MTK_MAX_VIEWS ||
        Path->VidPnTargetId >= MTK_MAX_CHILDREN) {
        return FALSE;
    }
    if (Path->GammaRamp.Type != D3DDDI_GAMMARAMP_DEFAULT) {
        return FALSE;
    }
    if (Path->ContentTransformation.Scaling != D3DKMDT_VPPS_IDENTITY &&
        Path->ContentTransformation.Scaling != D3DKMDT_VPPS_NOTSPECIFIED &&
        Path->ContentTransformation.Scaling != D3DKMDT_VPPS_UNINITIALIZED &&
        !(AllowUnpinned &&
          Path->ContentTransformation.Scaling == D3DKMDT_VPPS_UNPINNED)) {
        return FALSE;
    }
    if (Path->ContentTransformation.Rotation != D3DKMDT_VPPR_IDENTITY &&
        Path->ContentTransformation.Rotation != D3DKMDT_VPPR_NOTSPECIFIED &&
        Path->ContentTransformation.Rotation != D3DKMDT_VPPR_UNINITIALIZED &&
        !(AllowUnpinned &&
          Path->ContentTransformation.Rotation == D3DKMDT_VPPR_UNPINNED)) {
        return FALSE;
    }
    if (Path->VidPnTargetColorBasis != D3DKMDT_CB_SCRGB &&
        Path->VidPnTargetColorBasis != D3DKMDT_CB_UNINITIALIZED) {
        return FALSE;
    }
    return TRUE;
}

static BOOLEAN MtkIsPathValid(const D3DKMDT_VIDPN_PRESENT_PATH *Path)
{
    return MtkIsPathValidEx(Path, FALSE);
}

static BOOLEAN MtkTargetModeMatches(const MTK_WDDM_DEV *Dev,
                                    const D3DKMDT_VIDPN_TARGET_MODE *Mode)
{
    const D3DKMDT_VIDEO_SIGNAL_INFO *Signal;

    if (Dev == NULL || Mode == NULL) {
        return FALSE;
    }
    Signal = &Mode->VideoSignalInfo;
    if (Signal->ActiveSize.cx != Dev->DispInfo.Width ||
        Signal->ActiveSize.cy != Dev->DispInfo.Height) {
        return FALSE;
    }
    if (Signal->TotalSize.cx != MTK_PANEL_TOTAL_CX ||
        Signal->TotalSize.cy != MTK_PANEL_TOTAL_CY) {
        return FALSE;
    }
    if (Signal->ScanLineOrdering != D3DDDI_VSSLO_PROGRESSIVE) {
        return FALSE;
    }
    if (Signal->VSyncFreq.Denominator != 0 &&
        Signal->VSyncFreq.Denominator != D3DKMDT_FREQUENCY_NOTSPECIFIED &&
        Signal->VSyncFreq.Numerator != D3DKMDT_FREQUENCY_NOTSPECIFIED) {
        ULONG Hz = (Signal->VSyncFreq.Numerator +
                    (Signal->VSyncFreq.Denominator / 2U)) /
                   Signal->VSyncFreq.Denominator;
        if (MtkPanelRefreshIndex(Hz) >= MTK_PANEL_REFRESH_COUNT) {
            return FALSE;
        }
    }
    return TRUE;
}

static NTSTATUS APIENTRY MtkDdiCommitVidPn(
    const HANDLE hAdapter,
    const DXGKARG_COMMITVIDPN *CommitVidPn)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)hAdapter;
    const DXGK_VIDPN_INTERFACE *VidPnInterface = NULL;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *TopologyInterface = NULL;
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *SourceModeSetInterface = NULL;
    D3DKMDT_HVIDPNTOPOLOGY Topology = 0;
    D3DKMDT_HVIDPNSOURCEMODESET SourceModeSet = 0;
    const D3DKMDT_VIDPN_SOURCE_MODE *PinnedSourceMode = NULL;
    D3DKMDT_HVIDPNTARGETMODESET TargetModeSet = 0;
    const DXGK_VIDPNTARGETMODESET_INTERFACE *TargetModeSetInterface = NULL;
    const D3DKMDT_VIDPN_TARGET_MODE *PinnedTargetMode = NULL;
    ULONG RequestedRefreshHz = MTK_PANEL_DEFAULT_REFRESH_HZ;
    SIZE_T NumPaths = 0;
    SIZE_T NumPathsFromSource = 0;
    NTSTATUS Status;

    MtkLogDdiEnter("CommitVidPn");
    {
        char Buf[288];
        MTK_LINE L;
        MtkLineInit(&L, Buf, sizeof(Buf));
        MtkLineStr(&L, "mtkmali: WDDM CommitVidPn args active=");
        MtkLineDec(&L, MtkIsActive(Dev) ? 1U : 0U);
        MtkLineStr(&L, " vidpn=");
        MtkLineHex(&L, CommitVidPn != NULL ?
                        (ULONG)(ULONG_PTR)CommitVidPn->hFunctionalVidPn : 0U);
        MtkLineStr(&L, " src=");
        MtkLineDec(&L, CommitVidPn != NULL ?
                        (ULONG)CommitVidPn->AffectedVidPnSourceId : 0xFFFFFFFFU);
        MtkLineStr(&L, " transition=");
        MtkLineDec(&L, (CommitVidPn != NULL && CommitVidPn->Flags.PathPowerTransition) ? 1U : 0U);
        MtkLineStr(&L, " powered_off=");
        MtkLineDec(&L, (CommitVidPn != NULL && CommitVidPn->Flags.PathPoweredOff) ? 1U : 0U);
        MtkLineStr(&L, "\r\n");
        MtkLogLine(&L);
    }
    if (!MtkIsActive(Dev) || CommitVidPn == NULL ||
        CommitVidPn->AffectedVidPnSourceId >= MTK_MAX_VIEWS) {
        MtkLogStepStatus("CommitVidPn", "InvalidArgs", STATUS_UNSUCCESSFUL);
        return MtkLogDdiExitStatus("CommitVidPn", STATUS_UNSUCCESSFUL);
    }
    if (CommitVidPn->Flags.PathPoweredOff) {
        MtkLogStepStatus("CommitVidPn", "PathPoweredOff", STATUS_SUCCESS);
        return MtkLogDdiExitStatus("CommitVidPn", STATUS_SUCCESS);
    }

    Status = Dev->Dxgk.DxgkCbQueryVidPnInterface(
        CommitVidPn->hFunctionalVidPn, DXGK_VIDPN_INTERFACE_VERSION_V1,
        &VidPnInterface);
    MtkLogStepStatus("CommitVidPn", "QueryVidPnInterface", Status);
    if (!NT_SUCCESS(Status)) {
        goto Exit;
    }
    Status = VidPnInterface->pfnGetTopology(
        CommitVidPn->hFunctionalVidPn, &Topology, &TopologyInterface);
    MtkLogStepStatus("CommitVidPn", "GetTopology", Status);
    if (!NT_SUCCESS(Status)) {
        goto Exit;
    }
    Status = TopologyInterface->pfnGetNumPaths(Topology, &NumPaths);
    MtkLogStepStatus("CommitVidPn", "GetNumPaths", Status);
    if (!NT_SUCCESS(Status)) {
        goto Exit;
    }
    {
        char Buf[192];
        MTK_LINE L;
        MtkLineInit(&L, Buf, sizeof(Buf));
        MtkLineStr(&L, "mtkmali: WDDM CommitVidPn num_paths=");
        MtkLineDec(&L, (ULONG)NumPaths);
        MtkLineStr(&L, "\r\n");
        MtkLogLine(&L);
    }

    if (NumPaths != 0) {
        Status = VidPnInterface->pfnAcquireSourceModeSet(
            CommitVidPn->hFunctionalVidPn, CommitVidPn->AffectedVidPnSourceId,
            &SourceModeSet, &SourceModeSetInterface);
        MtkLogStepStatus("CommitVidPn", "AcquireSourceModeSet", Status);
        if (!NT_SUCCESS(Status)) {
            goto Exit;
        }
        Status = SourceModeSetInterface->pfnAcquirePinnedModeInfo(
            SourceModeSet, &PinnedSourceMode);
        MtkLogStepStatus("CommitVidPn", "Source.AcquirePinnedModeInfo", Status);
        if (!NT_SUCCESS(Status)) {
            goto Exit;
        }
    }

    if (PinnedSourceMode == NULL) {
        MtkLogStepStatus("CommitVidPn", "NoPinnedSourceMode", STATUS_SUCCESS);
        Dev->FrameBufferActive = FALSE;
        Status = STATUS_SUCCESS;
        goto Exit;
    }
    MtkLogSourceModeInfo("CommitVidPn", "Source.Pinned", PinnedSourceMode, Status);

    if (!MtkIsSourceModeValid(Dev, PinnedSourceMode)) {
        MtkLogSourceModeInfo("CommitVidPn", "Source.Invalid",
                             PinnedSourceMode,
                             STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE);
        Status = STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
        goto Exit;
    }

    {
        NTSTATUS TargetStatus = VidPnInterface->pfnAcquireTargetModeSet(
            CommitVidPn->hFunctionalVidPn, 0, &TargetModeSet,
            &TargetModeSetInterface);
        MtkLogStepStatus("CommitVidPn", "AcquireTargetModeSet", TargetStatus);
        if (NT_SUCCESS(TargetStatus) && TargetModeSetInterface != NULL) {
            TargetStatus = TargetModeSetInterface->pfnAcquirePinnedModeInfo(
                TargetModeSet, &PinnedTargetMode);
            MtkLogStepStatus("CommitVidPn", "Target.AcquirePinnedModeInfo",
                             TargetStatus);
            if (!NT_SUCCESS(TargetStatus)) {
                PinnedTargetMode = NULL;
            }
        } else {
            TargetModeSet = 0;
            TargetModeSetInterface = NULL;
        }
    }
    if (PinnedTargetMode != NULL) {
        ULONG Num = PinnedTargetMode->VideoSignalInfo.VSyncFreq.Numerator;
        ULONG Den = PinnedTargetMode->VideoSignalInfo.VSyncFreq.Denominator;
        if (Num != D3DKMDT_FREQUENCY_NOTSPECIFIED &&
            Den != 0 && Den != D3DKMDT_FREQUENCY_NOTSPECIFIED) {
            ULONG Hz = (Num + (Den / 2U)) / Den;
            if (MtkPanelRefreshIndex(Hz) < MTK_PANEL_REFRESH_COUNT) {
                RequestedRefreshHz = Hz;
            }
        }
        {
            char Buf[256];
            MTK_LINE L;
            MtkLineInit(&L, Buf, sizeof(Buf));
            MtkLineStr(&L, "mtkmali: WDDM CommitVidPn target mode vsync=");
            MtkLineDec(&L, Num);
            MtkLineStr(&L, "/");
            MtkLineDec(&L, Den);
            MtkLineStr(&L, " requested_hz=");
            MtkLineDec(&L, RequestedRefreshHz);
            MtkLineStr(&L, "\r\n");
            MtkLogLine(&L);
        }
    }

    Status = TopologyInterface->pfnGetNumPathsFromSource(
        Topology, CommitVidPn->AffectedVidPnSourceId, &NumPathsFromSource);
    MtkLogStepStatus("CommitVidPn", "GetNumPathsFromSource", Status);
    if (!NT_SUCCESS(Status)) {
        goto Exit;
    }
    if (NumPathsFromSource == 0) {
        MtkLogStepStatus("CommitVidPn", "NoPathsFromSource", STATUS_SUCCESS);
        Dev->FrameBufferActive = FALSE;
        Status = STATUS_SUCCESS;
        goto Exit;
    }

    {
        SIZE_T PathIndex;
        for (PathIndex = 0; PathIndex < NumPathsFromSource; PathIndex++) {
            D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId = D3DDDI_ID_UNINITIALIZED;
            const D3DKMDT_VIDPN_PRESENT_PATH *Path = NULL;

            Status = TopologyInterface->pfnEnumPathTargetsFromSource(
                Topology, CommitVidPn->AffectedVidPnSourceId, PathIndex, &TargetId);
            MtkLogStepStatus("CommitVidPn", "EnumPathTargetsFromSource", Status);
            if (!NT_SUCCESS(Status)) {
                goto Exit;
            }
            {
                char Buf[224];
                MTK_LINE L;
                MtkLineInit(&L, Buf, sizeof(Buf));
                MtkLineStr(&L, "mtkmali: WDDM CommitVidPn path_index=");
                MtkLineDec(&L, (ULONG)PathIndex);
                MtkLineStr(&L, " target=");
                MtkLineDec(&L, (ULONG)TargetId);
                MtkLineStr(&L, "\r\n");
                MtkLogLine(&L);
            }
            Status = TopologyInterface->pfnAcquirePathInfo(
                Topology, CommitVidPn->AffectedVidPnSourceId, TargetId, &Path);
            MtkLogStepStatus("CommitVidPn", "AcquirePathInfo", Status);
            if (!NT_SUCCESS(Status)) {
                goto Exit;
            }
            MtkLogPathInfo("CommitVidPn", Path);
            if (!MtkIsPathValid(Path)) {
                MtkLogPathInfo("CommitVidPn", Path);
                (void)TopologyInterface->pfnReleasePathInfo(Topology, Path);
                Status = STATUS_GRAPHICS_VIDPN_MODALITY_NOT_SUPPORTED;
                MtkLogStepStatus("CommitVidPn", "InvalidPath", Status);
                goto Exit;
            }
            Dev->Scaling = Path->ContentTransformation.Scaling;
            Dev->Rotation = Path->ContentTransformation.Rotation;
            Dev->SrcModeWidth = PinnedSourceMode->Format.Graphics.PrimSurfSize.cx;
            Dev->SrcModeHeight = PinnedSourceMode->Format.Graphics.PrimSurfSize.cy;
            Dev->FrameBufferActive = TRUE;
            Status = TopologyInterface->pfnReleasePathInfo(Topology, Path);
            MtkLogStepStatus("CommitVidPn", "ReleasePathInfo", Status);
            if (!NT_SUCCESS(Status)) {
                goto Exit;
            }
        }
    }

    MtkPanelApplyRefresh(Dev, RequestedRefreshHz);

    /* Rev15: blank once for the initial PnP/mode commit, then preserve the
     * existing scanout content across later re-commits.  A mode re-commit
     * while DWM is static must not wipe the panel to black waiting for a
     * present that may never come; the next present still rebuilds the
     * complete image via FullscreenPresent. */
    if (Dev->PresentCount == 0) {
        MtkFbZero(Dev);
    }
    Dev->FullscreenPresent = TRUE;
    MtkLogStartInfo(Dev, "CommitVidPn OK", &Dev->DispInfo,
                    Dev->GpuHandle != NULL, TRUE);
    MtkLogHwState(Dev, "commit");

    if (Dev->Scaling == D3DKMDT_VPPS_NOTSPECIFIED ||
        Dev->Scaling == D3DKMDT_VPPS_UNINITIALIZED) {
        Dev->Scaling = D3DKMDT_VPPS_IDENTITY;
    }
    if (Dev->Rotation == D3DKMDT_VPPR_NOTSPECIFIED ||
        Dev->Rotation == D3DKMDT_VPPR_UNINITIALIZED) {
        Dev->Rotation = D3DKMDT_VPPR_IDENTITY;
    }
    Status = STATUS_SUCCESS;

Exit:
    if (TargetModeSetInterface != NULL && PinnedTargetMode != NULL &&
        TargetModeSet != 0) {
        (void)TargetModeSetInterface->pfnReleaseModeInfo(TargetModeSet,
                                                         PinnedTargetMode);
    }
    if (VidPnInterface != NULL && TargetModeSet != 0 &&
        CommitVidPn->hFunctionalVidPn != 0) {
        (void)VidPnInterface->pfnReleaseTargetModeSet(
            CommitVidPn->hFunctionalVidPn, TargetModeSet);
    }
    if (SourceModeSetInterface != NULL && PinnedSourceMode != NULL &&
        SourceModeSet != 0) {
        (void)SourceModeSetInterface->pfnReleaseModeInfo(SourceModeSet,
                                                         PinnedSourceMode);
    }
    if (VidPnInterface != NULL && CommitVidPn->hFunctionalVidPn != 0 &&
        SourceModeSet != 0) {
        (void)VidPnInterface->pfnReleaseSourceModeSet(
            CommitVidPn->hFunctionalVidPn, SourceModeSet);
    }
    if (!NT_SUCCESS(Status)) {
        MtkLogStepStatus("CommitVidPn", "ExitFailure", Status);
    }
    return MtkLogDdiExitStatus("CommitVidPn", Status);
}

static NTSTATUS APIENTRY MtkDdiUpdateActiveVidPnPresentPath(
    const HANDLE hAdapter,
    const DXGKARG_UPDATEACTIVEVIDPNPRESENTPATH *UpdatePath)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)hAdapter;

    MtkLogDdiEnter("UpdateActiveVidPnPresentPath");
    if (!MtkIsActive(Dev) || UpdatePath == NULL) {
        return MtkLogDdiExitStatus("UpdateActiveVidPnPresentPath",
                                   STATUS_UNSUCCESSFUL);
    }
    MtkLogPathInfo("UpdateActiveVidPnPresentPath",
                   &UpdatePath->VidPnPresentPathInfo);
    if (!MtkIsPathValid(&UpdatePath->VidPnPresentPathInfo)) {
        return MtkLogDdiExitStatus("UpdateActiveVidPnPresentPath",
                                   STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE);
    }
    Dev->Scaling = UpdatePath->VidPnPresentPathInfo.ContentTransformation.Scaling;
    Dev->Rotation = UpdatePath->VidPnPresentPathInfo.ContentTransformation.Rotation;
    Dev->FullscreenPresent = TRUE;
    return MtkLogDdiExitStatus("UpdateActiveVidPnPresentPath", STATUS_SUCCESS);
}

static NTSTATUS APIENTRY MtkDdiQueryVidPnHWCapability(
    const HANDLE hAdapter,
    DXGKARG_QUERYVIDPNHWCAPABILITY *VidPnHWCaps)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)hAdapter;

    MtkLogDdiEnter("QueryVidPnHWCapability");
    if (!MtkIsActive(Dev) || VidPnHWCaps == NULL ||
        VidPnHWCaps->SourceId >= MTK_MAX_VIEWS ||
        VidPnHWCaps->TargetId >= MTK_MAX_CHILDREN) {
        return MtkLogDdiExitStatus("QueryVidPnHWCapability",
                                   STATUS_UNSUCCESSFUL);
    }
    MtkMemZero(&VidPnHWCaps->VidPnHWCaps,
               sizeof(VidPnHWCaps->VidPnHWCaps));
    {
        char Buf[320];
        MTK_LINE L;
        MtkLineInit(&L, Buf, sizeof(Buf));
        MtkLineStr(&L, "mtkmali: WDDM QueryVidPnHWCapability args src=");
        MtkLineDec(&L, (ULONG)VidPnHWCaps->SourceId);
        MtkLineStr(&L, " tgt=");
        MtkLineDec(&L, (ULONG)VidPnHWCaps->TargetId);
        MtkLineStr(&L, " rot=");
        MtkLineDec(&L, VidPnHWCaps->VidPnHWCaps.DriverRotation);
        MtkLineStr(&L, " scale=");
        MtkLineDec(&L, VidPnHWCaps->VidPnHWCaps.DriverScaling);
        MtkLineStr(&L, " clone=");
        MtkLineDec(&L, VidPnHWCaps->VidPnHWCaps.DriverCloning);
        MtkLineStr(&L, " color=");
        MtkLineDec(&L, VidPnHWCaps->VidPnHWCaps.DriverColorConvert);
        MtkLineStr(&L, " linked=");
        MtkLineDec(&L, VidPnHWCaps->VidPnHWCaps.DriverLinkedAdapaterOutput);
        MtkLineStr(&L, " remote=");
        MtkLineDec(&L, VidPnHWCaps->VidPnHWCaps.DriverRemoteDisplay);
        MtkLineStr(&L, "\r\n");
        MtkLogLine(&L);
    }
    return MtkLogDdiExitStatus("QueryVidPnHWCapability", STATUS_SUCCESS);
}

/* ---- Present / system display ---- */

static VOID MtkLogPresentIssue(MTK_WDDM_DEV *Dev, const char *Reason,
                               const DXGKARG_PRESENT_DISPLAYONLY *Present,
                               NTSTATUS Status)
{
    LONG Count;
    char Buf[448];
    MTK_LINE L;

    if (Dev == NULL) {
        return;
    }
    Count = InterlockedIncrement(&Dev->PresentErrorLogCount);
    if (Count > 8) {
        return;
    }
    MtkLineInit(&L, Buf, sizeof(Buf));
    MtkLineStr(&L, "mtkmali: WDDM PresentDisplayOnly issue=");
    MtkLineStr(&L, Reason);
    MtkLineStr(&L, " status=");
    MtkLineHex(&L, (ULONG)Status);
    MtkLineStr(&L, " active=");
    MtkLineDec(&L, MtkIsActive(Dev) ? 1U : 0U);
    MtkLineStr(&L, " source=");
    MtkLineDec(&L, Present != NULL ? (ULONG)Present->VidPnSourceId : 0xFFFFFFFFU);
    MtkLineStr(&L, " flags=");
    MtkLineHex(&L, Present != NULL ? (ULONG)Present->Flags.Value : 0U);
    MtkLineStr(&L, " src=");
    MtkLineHex(&L, Present != NULL ? (ULONG)(ULONG_PTR)Present->pSource : 0U);
    MtkLineStr(&L, " pitch=");
    MtkLineDec(&L, Present != NULL ? (ULONG)Present->Pitch : 0U);
    MtkLineStr(&L, " bpp=");
    MtkLineDec(&L, Present != NULL ? (ULONG)Present->BytesPerPixel : 0U);
    MtkLineStr(&L, " moves=");
    MtkLineDec(&L, Present != NULL ? Present->NumMoves : 0U);
    MtkLineStr(&L, " dirty=");
    MtkLineDec(&L, Present != NULL ? Present->NumDirtyRects : 0U);
    MtkLineStr(&L, " visible=");
    MtkLineDec(&L, Dev->SourceVisible ? 1U : 0U);
    MtkLineStr(&L, " fb_active=");
    MtkLineDec(&L, Dev->FrameBufferActive ? 1U : 0U);
    MtkLineStr(&L, " power=");
    MtkLineDec(&L, (ULONG)Dev->MonitorPowerState);
    MtkLineStr(&L, " count=");
    MtkLineDec(&L, (ULONG)InterlockedCompareExchange(&Dev->PresentCount, 0, 0));
    MtkLineStr(&L, "\r\n");
    MtkLogLine(&L);
}

static BOOLEAN MtkShouldDetailPresent(LONG Frame)
{
    return (Frame >= 1 && Frame <= 50) || Frame == 100 ||
           (Frame >= 60 && (Frame % 60) == 0);
}

static VOID MtkLineSampleBox(MTK_LINE *L, const MTK_SURFACE_SAMPLE *Sample)
{
    if (!Sample->HasContent) {
        MtkLineStr(L, "none");
        return;
    }
    MtkLineDec(L, (ULONG)Sample->ContentLeft);
    MtkLineStr(L, ",");
    MtkLineDec(L, (ULONG)Sample->ContentTop);
    MtkLineStr(L, ",");
    MtkLineDec(L, (ULONG)Sample->ContentRight);
    MtkLineStr(L, ",");
    MtkLineDec(L, (ULONG)Sample->ContentBottom);
}

static NTSTATUS APIENTRY MtkDdiPresentDisplayOnly(
    const HANDLE hAdapter,
    const DXGKARG_PRESENT_DISPLAYONLY *Present)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)hAdapter;
    const UINT8 *Src;
    LONG SrcPitch;
    LONG SrcW;
    LONG SrcH;
    ULONG Index;
    BOOLEAN Fault = FALSE;
    BOOLEAN ForceFull;
    BOOLEAN HasRect0 = FALSE;
    BOOLEAN FullScan = FALSE;
    RECT Rect0;
    PMDL Mdl = NULL;
    PVOID Mapped = NULL;
    KPROCESSOR_MODE AccessMode;
    NTSTATUS MapStatus = STATUS_SUCCESS;
    SIZE_T MapSpan;
    SIZE_T CopyBytes = 0;
    MTK_SURFACE_SAMPLE SrcSample;
    MTK_SURFACE_SAMPLE FbSample;
    MTK_SURFACE_SAMPLE RectSample;
    MTK_SURFACE_SAMPLE FbRectSample;
    ULONG FbBoxCenter = 0;
    ULONG FbFirstContent = 0;
    BOOLEAN HasFbBox = FALSE;
    BOOLEAN HasFbFirst = FALSE;
    LONG NextFrame;

    MtkMemZero(&Rect0, sizeof(Rect0));
    MtkMemZero(&SrcSample, sizeof(SrcSample));
    MtkMemZero(&FbSample, sizeof(FbSample));
    MtkMemZero(&RectSample, sizeof(RectSample));
    MtkMemZero(&FbRectSample, sizeof(FbRectSample));

    if (!MtkIsActive(Dev) || Present == NULL ||
        Present->VidPnSourceId >= MTK_MAX_VIEWS) {
        MtkLogPresentIssue(Dev, "invalid_args", Present,
                           STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }
    if (Present->BytesPerPixel < 4U) {
        MtkLogPresentIssue(Dev, "bpp_lt_4", Present, STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }
    if (Present->NumMoves == 0 && Present->NumDirtyRects == 0 &&
        Present->pSource == NULL) {
        LONG EmptyCall = InterlockedIncrement(&Dev->EmptyPresentLogCount);
        if (EmptyCall <= 8) {
            char Buf[288];
            MTK_LINE L;
            MtkLineInit(&L, Buf, sizeof(Buf));
            MtkLineStr(&L, "mtkmali: WDDM PresentDisplayOnly empty count=");
            MtkLineDec(&L, (ULONG)EmptyCall);
            MtkLineStr(&L, " source=");
            MtkLineDec(&L, (ULONG)Present->VidPnSourceId);
            MtkLineStr(&L, " flags=");
            MtkLineHex(&L, Present->Flags.Value);
            MtkLineStr(&L, " visible=");
            MtkLineDec(&L, Dev->SourceVisible ? 1U : 0U);
            MtkLineStr(&L, " fb_active=");
            MtkLineDec(&L, Dev->FrameBufferActive ? 1U : 0U);
            MtkLineStr(&L, " power=");
            MtkLineDec(&L, (ULONG)Dev->MonitorPowerState);
            MtkLineStr(&L, "\r\n");
            MtkLogLine(&L);
        }
        return STATUS_SUCCESS;
    }
    if (Present->pSource == NULL || Present->Pitch <= 0) {
        MtkLogPresentIssue(Dev, "invalid_source_or_pitch", Present,
                           STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }
    if (Dev->MonitorPowerState > PowerDeviceD0 || !Dev->SourceVisible ||
        !Dev->FrameBufferActive || Dev->FrameBuffer == NULL) {
        if (InterlockedIncrement(&Dev->PresentSkipLogCount) <= 8) {
            char Buf[320];
            MTK_LINE L;
            MtkLineInit(&L, Buf, sizeof(Buf));
            MtkLineStr(&L, "mtkmali: WDDM PresentDisplayOnly skip power=");
            MtkLineDec(&L, (ULONG)Dev->MonitorPowerState);
            MtkLineStr(&L, " visible=");
            MtkLineDec(&L, Dev->SourceVisible ? 1U : 0U);
            MtkLineStr(&L, " fb_active=");
            MtkLineDec(&L, Dev->FrameBufferActive ? 1U : 0U);
            MtkLineStr(&L, " fb=");
            MtkLineHex(&L, (ULONG)(ULONG_PTR)Dev->FrameBuffer);
            MtkLineStr(&L, " moves=");
            MtkLineDec(&L, Present->NumMoves);
            MtkLineStr(&L, " dirty=");
            MtkLineDec(&L, Present->NumDirtyRects);
            MtkLineStr(&L, "\r\n");
            MtkLogLine(&L);
        }
        return STATUS_SUCCESS;
    }

    NextFrame = InterlockedCompareExchange(&Dev->PresentCount, 0, 0) + 1;
    FullScan = MtkShouldDetailPresent(NextFrame);

    SrcPitch = Present->Pitch;
    SrcW = (LONG)(Dev->SrcModeWidth ? Dev->SrcModeWidth : Dev->DispInfo.Width);
    SrcH = (LONG)(Dev->SrcModeHeight ? Dev->SrcModeHeight : Dev->DispInfo.Height);
    if (SrcW <= 0 || SrcH <= 0) {
        MtkLogPresentIssue(Dev, "invalid_source_size", Present,
                           STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }
    MapSpan = (SIZE_T)SrcPitch * (SIZE_T)(SrcH - 1) +
              (SIZE_T)SrcW * (SIZE_T)Present->BytesPerPixel;
    if (MapSpan == 0 || MapSpan > 0xFFFFFFFFU) {
        MtkLogPresentIssue(Dev, "invalid_source_span", Present,
                           STATUS_INVALID_PARAMETER);
        return STATUS_INVALID_PARAMETER;
    }

    if (Present->NumDirtyRects != 0 && Present->pDirtyRect != NULL) {
        Rect0 = Present->pDirtyRect[0];
        HasRect0 = TRUE;
    } else if (Present->NumMoves != 0 && Present->pMoves != NULL) {
        Rect0 = Present->pMoves[0].DestRect;
        HasRect0 = TRUE;
    }

    /* BDD/KMDOD contract: pSource may be a user-mode virtual address in the
     * presenting process.  Map it through an MDL before sampling/copying so
     * kernel access is independent of the current process page table state. */
    Mdl = IoAllocateMdl((PVOID)Present->pSource, (ULONG)MapSpan,
                        FALSE, FALSE, NULL);
    if (Mdl == NULL) {
        MtkLogPresentIssue(Dev, "source_mdl_alloc_fail", Present,
                           STATUS_INSUFFICIENT_RESOURCES);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    AccessMode = ((UINT_PTR)Present->pSource <= (UINT_PTR)MM_USER_PROBE_ADDRESS) ?
                 UserMode : KernelMode;
    __try {
        MmProbeAndLockPages(Mdl, AccessMode, IoReadAccess);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        MapStatus = GetExceptionCode();
    }
    if (!NT_SUCCESS(MapStatus)) {
        IoFreeMdl(Mdl);
        MtkLogPresentIssue(Dev, "source_probe_fail", Present, MapStatus);
        return MapStatus;
    }
    Mapped = MmGetSystemAddressForMdlSafe(Mdl, NormalPagePriority);
    if (Mapped == NULL) {
        MmUnlockPages(Mdl);
        IoFreeMdl(Mdl);
        MtkLogPresentIssue(Dev, "source_map_fail", Present,
                           STATUS_INSUFFICIENT_RESOURCES);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Src = (const UINT8 *)Mapped;

    MtkAnalyzeSurface32(Src, SrcPitch, SrcW, SrcH, 0, 0, SrcW, SrcH,
                        FullScan, &SrcSample);

    ForceFull = Dev->FullscreenPresent;
    Dev->FullscreenPresent = FALSE;

    __try {
        if (ForceFull ||
            (Present->NumMoves == 0 && Present->NumDirtyRects == 0)) {
            CopyBytes += MtkCopyRect32(Dev, Src, SrcPitch, 0, 0, 0, 0,
                                       SrcW, SrcH);
        } else {
            if (Present->pMoves != NULL) {
                for (Index = 0; Index < Present->NumMoves; Index++) {
                    const D3DKMT_MOVE_RECT *Move = &Present->pMoves[Index];
                    /* D3DKMT_MOVE_RECT is a screen-to-screen move inside the
                     * destination scanout; complete all moves before copying
                     * the dirty rectangles from pSource. */
                    CopyBytes += MtkMoveScreenRect(
                        Dev,
                        Move->SourcePoint.x, Move->SourcePoint.y,
                        Move->DestRect.left, Move->DestRect.top,
                        Move->DestRect.right, Move->DestRect.bottom);
                }
            }
            if (Present->pDirtyRect != NULL) {
                for (Index = 0; Index < Present->NumDirtyRects; Index++) {
                    const RECT *Rect = &Present->pDirtyRect[Index];
                    LONG Width = Rect->right - Rect->left;
                    LONG Height = Rect->bottom - Rect->top;
                    CopyBytes += MtkCopyRect32(Dev, Src, SrcPitch,
                                               Rect->left, Rect->top,
                                               Rect->left, Rect->top,
                                               Width, Height);
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Fault = TRUE;
    }

    MtkDsbSy();
    /* The framebuffer is write-combined MMIO: keep reads tiny (8x8 grid
     * plus a few targeted content pixels) instead of scanning 10 MiB. */
    MtkAnalyzeSurface32((const UINT8 *)Dev->FrameBuffer,
                        (LONG)Dev->DispInfo.Pitch,
                        (LONG)Dev->DispInfo.Width,
                        (LONG)Dev->DispInfo.Height,
                        0, 0,
                        (LONG)Dev->DispInfo.Width,
                        (LONG)Dev->DispInfo.Height,
                        FALSE, &FbSample);

    if (SrcSample.HasContent) {
        LONG Bx = (SrcSample.ContentLeft + SrcSample.ContentRight) / 2;
        LONG By = (SrcSample.ContentTop + SrcSample.ContentBottom) / 2;
        if (Bx < 0) Bx = 0;
        if (By < 0) By = 0;
        if (Bx >= (LONG)Dev->DispInfo.Width) Bx = (LONG)Dev->DispInfo.Width - 1;
        if (By >= (LONG)Dev->DispInfo.Height) By = (LONG)Dev->DispInfo.Height - 1;
        FbBoxCenter = *(const volatile ULONG *)(
            (const UINT8 *)Dev->FrameBuffer +
            (SIZE_T)By * (SIZE_T)Dev->DispInfo.Pitch +
            (SIZE_T)Bx * 4U);
        HasFbBox = TRUE;
        if (SrcSample.FirstContentX >= 0 && SrcSample.FirstContentY >= 0 &&
            SrcSample.FirstContentX < (LONG)Dev->DispInfo.Width &&
            SrcSample.FirstContentY < (LONG)Dev->DispInfo.Height) {
            FbFirstContent = *(const volatile ULONG *)(
                (const UINT8 *)Dev->FrameBuffer +
                (SIZE_T)SrcSample.FirstContentY * (SIZE_T)Dev->DispInfo.Pitch +
                (SIZE_T)SrcSample.FirstContentX * 4U);
            HasFbFirst = TRUE;
        }
    }

    if (FullScan && HasRect0) {
        if (Rect0.left <= 0 && Rect0.top <= 0 &&
            Rect0.right >= SrcW && Rect0.bottom >= SrcH) {
            RectSample = SrcSample;
            FbRectSample = FbSample;
        } else {
            MtkAnalyzeSurface32(Src, SrcPitch, SrcW, SrcH,
                                Rect0.left, Rect0.top,
                                Rect0.right, Rect0.bottom,
                                TRUE, &RectSample);
            MtkAnalyzeSurface32((const UINT8 *)Dev->FrameBuffer,
                                (LONG)Dev->DispInfo.Pitch,
                                (LONG)Dev->DispInfo.Width,
                                (LONG)Dev->DispInfo.Height,
                                Rect0.left, Rect0.top,
                                Rect0.right, Rect0.bottom,
                                FALSE, &FbRectSample);
        }
    }

    MmUnlockPages(Mdl);
    IoFreeMdl(Mdl);

    {
        LONG Frame = InterlockedIncrement(&Dev->PresentCount);

        if (Fault) {
            Dev->FullscreenPresent = TRUE;
            MtkLogPresentIssue(Dev, "source_or_copy_fault", Present,
                               STATUS_UNSUCCESSFUL);
            if (Frame < 4) {
                MtkMaliWddmLog("mtkmali: WDDM PresentDisplayOnly source fault\r\n");
            }
            return STATUS_UNSUCCESSFUL;
        }
        if (MtkShouldDetailPresent(Frame)) {
            char Buf[512];
            MTK_LINE L;
            MtkLineInit(&L, Buf, sizeof(Buf));
            MtkLineStr(&L, "mtkmali: WDDM ");
            if (Frame == 1) {
                Dev->LoggedFirstPresent = TRUE;
                MtkLineStr(&L, "first ");
            }
            MtkLineStr(&L, "PresentDisplayOnly frame=");
            MtkLineDec(&L, (ULONG)Frame);
            MtkLineStr(&L, " moves=");
            MtkLineDec(&L, Present->NumMoves);
            MtkLineStr(&L, " dirty=");
            MtkLineDec(&L, Present->NumDirtyRects);
            MtkLineStr(&L, " bpp=");
            MtkLineDec(&L, Present->BytesPerPixel);
            MtkLineStr(&L, " pitch=");
            MtkLineDec(&L, (ULONG)Present->Pitch);
            MtkLineStr(&L, " flags=");
            MtkLineHex(&L, (ULONG)Present->Flags.Value);
            MtkLineStr(&L, " src=");
            MtkLineHex(&L, (ULONG)(ULONG_PTR)Present->pSource);
            MtkLineStr(&L, " dst=");
            MtkLineHex(&L, (ULONG)(ULONG_PTR)Dev->FrameBuffer);
            MtkLineStr(&L, " full=");
            MtkLineDec(&L, ForceFull ? 1U : 0U);
            MtkLineStr(&L, " rect=");
            if (HasRect0) {
                MtkLineDec(&L, (ULONG)Rect0.left);
                MtkLineStr(&L, ",");
                MtkLineDec(&L, (ULONG)Rect0.top);
                MtkLineStr(&L, ",");
                MtkLineDec(&L, (ULONG)Rect0.right);
                MtkLineStr(&L, ",");
                MtkLineDec(&L, (ULONG)Rect0.bottom);
            } else {
                MtkLineStr(&L, "full");
            }
            MtkLineStr(&L, " copy=");
            MtkLineDec(&L, (ULONG)CopyBytes);
            MtkLineStr(&L, " visible=");
            MtkLineDec(&L, Dev->SourceVisible ? 1U : 0U);
            MtkLineStr(&L, " fb_active=");
            MtkLineDec(&L, Dev->FrameBufferActive ? 1U : 0U);
            MtkLineStr(&L, " power=");
            MtkLineDec(&L, (ULONG)Dev->MonitorPowerState);
            MtkLineStr(&L, " vsync=");
            MtkLineDec(&L, (ULONG)InterlockedCompareExchange(
                                &Dev->VsyncCount, 0, 0));
            MtkLineStr(&L, " src_c=");
            MtkLineHex(&L, SrcSample.Center);
            MtkLineStr(&L, " src_k=");
            MtkLineStr(&L, MtkSampleKind(&SrcSample));
            MtkLineStr(&L, " src_px=");
            MtkLineDec(&L, SrcSample.ContentPixels);
            MtkLineStr(&L, "/");
            MtkLineDec(&L, SrcSample.TotalPixels);
            MtkLineStr(&L, " src_bb=");
            MtkLineSampleBox(&L, &SrcSample);
            MtkLineStr(&L, " src_nz=");
            MtkLineDec(&L, SrcSample.NonZero);
            MtkLineStr(&L, "/");
            MtkLineDec(&L, SrcSample.Total);
            MtkLineStr(&L, " src_tl=");
            MtkLineHex(&L, SrcSample.CornerTL);
            if (SrcSample.HasContent) {
                MtkLineStr(&L, " src_first=");
                MtkLineHex(&L, SrcSample.FirstContent);
                MtkLineStr(&L, " src_fxy=");
                MtkLineDec(&L, (ULONG)SrcSample.FirstContentX);
                MtkLineStr(&L, ",");
                MtkLineDec(&L, (ULONG)SrcSample.FirstContentY);
            }
            MtkLineStr(&L, "\r\n");
            MtkLogLine(&L);

            /* Keep the detailed framebuffer/rect diagnostic on a separate
             * line: mtkmali.c's log writer truncates each line at 511 chars. */
            MtkLineInit(&L, Buf, sizeof(Buf));
            MtkLineStr(&L, "mtkmali: WDDM PresentFB frame=");
            MtkLineDec(&L, (ULONG)Frame);
            MtkLineStr(&L, " rect_c=");
            if (HasRect0) {
                MtkLineHex(&L, RectSample.Center);
                MtkLineStr(&L, " rect_k=");
                MtkLineStr(&L, MtkSampleKind(&RectSample));
                MtkLineStr(&L, " rect_px=");
                MtkLineDec(&L, RectSample.ContentPixels);
                MtkLineStr(&L, "/");
                MtkLineDec(&L, RectSample.TotalPixels);
                MtkLineStr(&L, " rect_bb=");
                MtkLineSampleBox(&L, &RectSample);
            } else {
                MtkLineStr(&L, "0 rect_k=NONE");
            }
            MtkLineStr(&L, " fb_c=");
            MtkLineHex(&L, FbSample.Center);
            MtkLineStr(&L, " fb_nz=");
            MtkLineDec(&L, FbSample.NonZero);
            MtkLineStr(&L, "/");
            MtkLineDec(&L, FbSample.Total);
            MtkLineStr(&L, " fb_tl=");
            MtkLineHex(&L, FbSample.CornerTL);
            MtkLineStr(&L, " fb_br=");
            MtkLineHex(&L, FbSample.CornerBR);
            if (HasFbBox) {
                MtkLineStr(&L, " fb_box=");
                MtkLineHex(&L, FbBoxCenter);
            }
            if (HasFbFirst) {
                MtkLineStr(&L, " fb_first=");
                MtkLineHex(&L, FbFirstContent);
            }
            if (HasRect0) {
                MtkLineStr(&L, " fbr_c=");
                MtkLineHex(&L, FbRectSample.Center);
                MtkLineStr(&L, " fbr_nz=");
                MtkLineDec(&L, FbRectSample.NonZero);
                MtkLineStr(&L, "/");
                MtkLineDec(&L, FbRectSample.Total);
            }
            MtkLineStr(&L, "\r\n");
            MtkLogLine(&L);
            if (Frame == 1) {
                MtkLogHwState(Dev, "present1");
            } else if (Frame == 10) {
                MtkLogHwState(Dev, "present10");
            } else if (Frame == 20) {
                MtkLogHwState(Dev, "present20");
            }
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MtkDdiStopDeviceAndReleasePostDisplayOwnership(
    PVOID MiniportDeviceContext,
    D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId,
    DXGK_DISPLAY_INFORMATION *DisplayInfo)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)MiniportDeviceContext;
    NTSTATUS Status;

    {
        char Buf[288];
        MTK_LINE L;
        MtkLineInit(&L, Buf, sizeof(Buf));
        MtkLineStr(&L, "mtkmali: WDDM StopDeviceAndRelease enter target=");
        MtkLineDec(&L, (ULONG)TargetId);
        MtkLineStr(&L, " active=");
        MtkLineDec(&L, MtkIsActive(Dev) ? 1U : 0U);
        MtkLineStr(&L, " started=");
        MtkLineDec(&L, Dev != NULL ?
                        (ULONG)InterlockedCompareExchange(&Dev->DriverStarted, 0, 0) : 0U);
        MtkLineStr(&L, " fb_active=");
        MtkLineDec(&L, (Dev != NULL && Dev->FrameBufferActive) ? 1U : 0U);
        MtkLineStr(&L, " display_info=");
        MtkLineHex(&L, (ULONG)(ULONG_PTR)DisplayInfo);
        MtkLineStr(&L, " present_count=");
        MtkLineDec(&L, Dev != NULL ? (ULONG)Dev->PresentCount : 0U);
        MtkLineStr(&L, "\r\n");
        MtkLogLine(&L);
    }
    if (Dev == NULL || DisplayInfo == NULL || TargetId >= MTK_MAX_CHILDREN) {
        MtkMaliWddmLog("mtkmali: WDDM StopDeviceAndRelease invalid parameter\r\n");
        return STATUS_INVALID_PARAMETER;
    }
    MtkBlackOutSource(Dev);
    *DisplayInfo = Dev->DispInfo;
    Status = MtkDdiStopDeviceInternal(Dev);
    {
        char Buf[224];
        MTK_LINE L;
        MtkLineInit(&L, Buf, sizeof(Buf));
        MtkLineStr(&L, "mtkmali: WDDM StopDeviceAndRelease exit status=");
        MtkLineHex(&L, (ULONG)Status);
        MtkLineStr(&L, " target=");
        MtkLineDec(&L, (ULONG)TargetId);
        MtkLineStr(&L, "\r\n");
        MtkLogLine(&L);
    }
    return Status;
}

static NTSTATUS APIENTRY MtkDdiSystemDisplayEnable(
    PVOID MiniportDeviceContext,
    D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId,
    PDXGKARG_SYSTEM_DISPLAY_ENABLE_FLAGS Flags,
    UINT *Width,
    UINT *Height,
    D3DDDIFORMAT *ColorFormat)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)MiniportDeviceContext;
    UNREFERENCED_PARAMETER(Flags);

    if (Dev == NULL || Width == NULL || Height == NULL || ColorFormat == NULL) {
        return STATUS_UNSUCCESSFUL;
    }
    if (TargetId != D3DDDI_ID_UNINITIALIZED && TargetId >= MTK_MAX_CHILDREN) {
        return STATUS_UNSUCCESSFUL;
    }
    if (Dev->FrameBuffer == NULL || Dev->DispInfo.Width == 0 ||
        Dev->DispInfo.Height == 0) {
        return STATUS_UNSUCCESSFUL;
    }
    *Width = Dev->DispInfo.Width;
    *Height = Dev->DispInfo.Height;
    *ColorFormat = Dev->DispInfo.ColorFormat;
    return STATUS_SUCCESS;
}

static VOID APIENTRY MtkDdiSystemDisplayWrite(
    PVOID MiniportDeviceContext,
    VOID *Source,
    UINT SourceWidth,
    UINT SourceHeight,
    UINT SourceStride,
    UINT PositionX,
    UINT PositionY)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)MiniportDeviceContext;
    const UINT8 *Src = (const UINT8 *)Source;
    LONG DstW;
    LONG DstH;
    LONG ClipLeft = 0;
    LONG ClipTop = 0;
    LONG ClipRight;
    LONG ClipBottom;
    LONG DstX;
    LONG DstY;
    LONG Row;
    UINT8 *DstRow;

    if (Dev == NULL || Source == NULL || Dev->FrameBuffer == NULL) {
        return;
    }
    DstW = (LONG)Dev->DispInfo.Width;
    DstH = (LONG)Dev->DispInfo.Height;
    ClipRight = (LONG)SourceWidth;
    ClipBottom = (LONG)SourceHeight;
    DstX = (LONG)PositionX;
    DstY = (LONG)PositionY;

    if (DstX < 0) {
        ClipLeft = -DstX;
        DstX = 0;
    }
    if (DstY < 0) {
        ClipTop = -DstY;
        DstY = 0;
    }
    if (DstX + (ClipRight - ClipLeft) > DstW) {
        ClipRight = ClipLeft + (DstW - DstX);
    }
    if (DstY + (ClipBottom - ClipTop) > DstH) {
        ClipBottom = ClipTop + (DstH - DstY);
    }
    if (ClipRight <= ClipLeft || ClipBottom <= ClipTop) {
        return;
    }

    DstRow = (UINT8 *)Dev->FrameBuffer +
             (SIZE_T)DstY * Dev->DispInfo.Pitch +
             (SIZE_T)DstX * 4U;
    Src = Src + (SIZE_T)ClipTop * SourceStride + (SIZE_T)ClipLeft * 4U;
    for (Row = ClipTop; Row < ClipBottom; Row++) {
        MtkCopySpan((volatile UINT8 *)DstRow, Src,
                    (SIZE_T)(ClipRight - ClipLeft) * 4U);
        DstRow += Dev->DispInfo.Pitch;
        Src += SourceStride;
    }
    MtkDsbSy();
}

/* ---- VSync DDIs ---- */

#if MTK_WDDM_ENABLE_VSYNC_DDI
static NTSTATUS APIENTRY MtkDdiControlInterrupt(
    const HANDLE hAdapter,
    const DXGK_INTERRUPT_TYPE InterruptType,
    BOOLEAN EnableInterrupt)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)hAdapter;

    if (!MtkIsActive(Dev)) {
        return STATUS_UNSUCCESSFUL;
    }
    if (InterruptType != DXGK_INTERRUPT_DISPLAYONLY_VSYNC) {
        return STATUS_NOT_SUPPORTED;
    }
    if (EnableInterrupt) {
        InterlockedIncrement(&Dev->VsyncEnableCount);
        MtkVsyncNotifyEnable(Dev);
    } else {
        InterlockedIncrement(&Dev->VsyncDisableCount);
        MtkVsyncNotifyDisable(Dev);
    }
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY MtkDdiGetScanLine(
    const HANDLE hAdapter,
    DXGKARG_GETSCANLINE *GetScanLine)
{
    MTK_WDDM_DEV *Dev = (MTK_WDDM_DEV *)hAdapter;
    LARGE_INTEGER Now;
    ULONGLONG Elapsed;
    ULONGLONG Period;
    ULONGLONG Height;
    ULONG Hz;
    ULONG Line;
    LONGLONG QpcFreq;

    if (!MtkIsActive(Dev) || GetScanLine == NULL) {
        return STATUS_UNSUCCESSFUL;
    }
    if (GetScanLine->VidPnTargetId >= MTK_MAX_CHILDREN) {
        return STATUS_INVALID_PARAMETER;
    }
    InterlockedIncrement(&Dev->ScanLineCallCount);
    Now = KeQueryPerformanceCounter(NULL);
    Elapsed = (ULONGLONG)(Now.QuadPart - Dev->LastVsyncQpc.QuadPart);
    Hz = MtkVsyncCurrentHz(Dev);
    QpcFreq = (Dev->QpcFreq > 0) ? Dev->QpcFreq : 1;
    Period = (ULONGLONG)QpcFreq / (ULONGLONG)Hz;
    if (Period == 0) {
        Period = 1;
    }
    Height = Dev->DispInfo.Height ? Dev->DispInfo.Height : 1;
    Elapsed %= Period;
    Line = (ULONG)((Elapsed * Height) / Period);
    if (Line >= Height) {
        Line = (ULONG)(Height - 1);
    }
    GetScanLine->ScanLine = (UINT)Line;
    GetScanLine->InVerticalBlank = FALSE;
    return STATUS_SUCCESS;
}
#endif /* MTK_WDDM_ENABLE_VSYNC_DDI */

/* ---- DriverEntry ---- */

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    KMDDOD_INITIALIZATION_DATA Data;
    NTSTATUS Status;

    MtkMemZero(&Data, sizeof(Data));
    Data.Version = DXGKDDI_INTERFACE_VERSION_WDDM2_4;
    {
        char Buf[512];
        MTK_LINE L;
        MtkLineInit(&L, Buf, sizeof(Buf));
        MtkLineStr(&L, "mtkmali: WDDM DriverEntry Data.Version=");
        MtkLineHex(&L, (ULONG)Data.Version);
        MtkLineStr(&L, " WDDMVersion=");
        MtkLineHex(&L, (ULONG)MTK_WDDM_REPORTED_VERSION);
        MtkLineStr(&L, " vsync_ddi=");
        MtkLineDec(&L, (ULONG)MTK_WDDM_ENABLE_VSYNC_DDI);
        MtkLineStr(&L, " pointer_ddi=");
        MtkLineDec(&L, (ULONG)MTK_WDDM_ENABLE_POINTER_DDI);
        MtkLineStr(&L, " rev=18 wddmversion_override=0x2300 vsync_thread=1 target_freq=specified panel_refresh=60/90/120 panel_name=M9_42_02_0A mdl_source=1 fullscreen_present=1 x8_srgb_modes=1 keep_mode_set=1 recommend_functional=1 moves_screen=1 no_commit_blackout=1 present_fullscan=1 pointer_soft=1 brightness_log_unlocked=1 dod_extended=1 update_link_info=success displayid=NOT_SUPPORTED colorimetry=zero-success\r\n");
        MtkLogLine(&L);
    }

    Data.DxgkDdiAddDevice = MtkDdiAddDevice;
    Data.DxgkDdiStartDevice = MtkDdiStartDevice;
    Data.DxgkDdiStopDevice = MtkDdiStopDevice;
    Data.DxgkDdiResetDevice = MtkDdiResetDevice;
    Data.DxgkDdiRemoveDevice = MtkDdiRemoveDevice;
    Data.DxgkDdiDispatchIoRequest = MtkDdiDispatchIoRequest;
    Data.DxgkDdiInterruptRoutine = MtkDdiInterruptRoutine;
    Data.DxgkDdiDpcRoutine = MtkDdiDpcRoutine;
    Data.DxgkDdiQueryChildRelations = MtkDdiQueryChildRelations;
    Data.DxgkDdiQueryChildStatus = MtkDdiQueryChildStatus;
    Data.DxgkDdiQueryDeviceDescriptor = MtkDdiQueryDeviceDescriptor;
    Data.DxgkDdiSetPowerState = MtkDdiSetPowerState;
    Data.DxgkDdiUnload = MtkDdiUnload;
    Data.DxgkDdiQueryInterface = MtkDdiQueryInterface;
    Data.DxgkDdiQueryAdapterInfo = MtkDdiQueryAdapterInfo;
#if MTK_WDDM_ENABLE_POINTER_DDI
    Data.DxgkDdiSetPointerPosition = MtkDdiSetPointerPosition;
    Data.DxgkDdiSetPointerShape = MtkDdiSetPointerShape;
#else
    /* MaxPointerWidth/Height are zero (software cursor). */
    Data.DxgkDdiSetPointerPosition = NULL;
    Data.DxgkDdiSetPointerShape = NULL;
#endif
    Data.DxgkDdiIsSupportedVidPn = MtkDdiIsSupportedVidPn;
    Data.DxgkDdiRecommendFunctionalVidPn = MtkDdiRecommendFunctionalVidPn;
    Data.DxgkDdiEnumVidPnCofuncModality = MtkDdiEnumVidPnCofuncModality;
    Data.DxgkDdiSetVidPnSourceVisibility = MtkDdiSetVidPnSourceVisibility;
    Data.DxgkDdiCommitVidPn = MtkDdiCommitVidPn;
    Data.DxgkDdiUpdateActiveVidPnPresentPath = MtkDdiUpdateActiveVidPnPresentPath;
    Data.DxgkDdiRecommendMonitorModes = MtkDdiRecommendMonitorModes;
    Data.DxgkDdiQueryVidPnHWCapability = MtkDdiQueryVidPnHWCapability;
    Data.DxgkDdiPresentDisplayOnly = MtkDdiPresentDisplayOnly;
    Data.DxgkDdiStopDeviceAndReleasePostDisplayOwnership =
        MtkDdiStopDeviceAndReleasePostDisplayOwnership;
    Data.DxgkDdiSystemDisplayEnable = MtkDdiSystemDisplayEnable;
    Data.DxgkDdiSystemDisplayWrite = MtkDdiSystemDisplayWrite;
#if MTK_WDDM_ENABLE_VSYNC_DDI
    /* Rev12: dxgkrnl target-mode AddMode requires DxgkDdiControlInterrupt
     * (and CreateDisplayCore requires GetScanLine together with it) before
     * it accepts specified target timing frequencies. */
    Data.DxgkDdiGetScanLine = MtkDdiGetScanLine;
    Data.DxgkDdiControlInterrupt = MtkDdiControlInterrupt;
#else
    Data.DxgkDdiGetScanLine = NULL;
    Data.DxgkDdiControlInterrupt = NULL;
#endif

    Status = DxgkInitializeDisplayOnlyDriver(DriverObject, RegistryPath, &Data);
    if (!NT_SUCCESS(Status)) {
        DbgPrint("mtkmali: DxgkInitializeDisplayOnlyDriver failed status=0x%08x\n",
                 (ULONG)Status);
        return Status;
    }

    Status = MtkMaliWddmCreateControlDevice(DriverObject);
    if (!NT_SUCCESS(Status)) {
        DbgPrint("mtkmali: control device create failed status=0x%08x\n",
                 (ULONG)Status);
    }

    DbgPrint("mtkmali: WDDM KMDOD DriverEntry ready\n");
    return STATUS_SUCCESS;
}
