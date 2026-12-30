/*
 * Xiaomi yuechu (Civi 3, MT6895) MIPI DSI Command-Mode OLED Brightness Driver
 *
 * Panel: M9 42 02 0A (1080x2400 AMOLED, DSC, CMD mode)
 * Brightness register: MIPI DCS 0x51 (12-bit, 0..4095, big-endian: {0x51, hi, lo})
 *
 * Safe synchronization with UEFI GCE Thread 3 frame refresh loop:
 *   1. Wait for GCE Thread 3 (0x1E980280) to park on WFE TE (event 0x166)
 *   2. Suspend GCE Thread 3 (THR_SUSPEND_TASK = 1, poll CURR_STATUS bit 1)
 *   3. Wait for DSI0 (0x14017000) idle (RACK handshake if needed)
 *   4. Issue DCS 0x51 Long Write via DSI_CMDQ0/1 + DSI_CMDQ_SIZE + DSI_START
 *   5. Wait for DSI0 idle (RACK handshake + clear DONE flags)
 *   6. Always resume GCE Thread 3 (THR_SUSPEND_TASK = 0)
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */

#include "win_wdm.h"
#include "mtkbl_uapi.h"

DECLSPEC_IMPORT NTSTATUS NTAPI IoCreateSymbolicLink(PUNICODE_STRING SymbolicLinkName, PUNICODE_STRING DeviceName);
DECLSPEC_IMPORT NTSTATUS NTAPI IoDeleteSymbolicLink(PUNICODE_STRING SymbolicLinkName);

/* Physical MMIO bases (mapped in yuechu UEFI MemoryMapLib.c) */
#define YUECHU_DSI0_PHYS            0x14017000ULL
#define YUECHU_DSI0_SIZE            0x1000u

#define YUECHU_GCE_PHYS             0x1E980000ULL
#define YUECHU_GCE_SIZE             0x1000u

/* DSI0 registers */
#define DSI_START                   0x000u
#define DSI_INTSTA                  0x00Cu
#define DSI_CMDQ_SIZE               0x060u
#define DSI_RACK                    0x084u
#define DSI_CMDQ0                   0xD00u
#define DSI_CMDQ1                   0xD04u

#define DSI_LPRX_RD_RDY             (1u << 0)
#define DSI_CMD_DONE                (1u << 1)
#define DSI_TE_RDY                  (1u << 2)
#define DSI_VM_DONE                 (1u << 3)
#define DSI_FRAME_DONE              (1u << 4)
#define DSI_BUSY                    (1u << 31)
#define DSI_DONE_FLAGS              (DSI_LPRX_RD_RDY | DSI_CMD_DONE | DSI_VM_DONE | DSI_FRAME_DONE)
#define DSI_CMDQ_SIZE_SEL           (1u << 15)

/* MIPI DSI DCS Long Write (len=3, type=0x39, config=LONG_PACKET(2)) */
#define DSI_CMDQ0_DCS_LEN3          0x00033902u

/* GCE-D Thread 3 (UEFI SimpleFbDxe frame trigger loop) */
#define GCE_LOOP_THREAD             3u
#define GCE_THR_OFFSET(t)           (0x100u + 0x80u * (t))
#define GCE_THR_ENABLE_TASK         0x04u
#define GCE_THR_SUSPEND_TASK        0x08u
#define GCE_THR_CURR_STATUS         0x0Cu
#define GCE_THR_CNT                 0x28u
#define GCE_THR_WAIT_TOKEN          0x30u

#define GCE_THR_ENABLED             (1u << 0)
#define GCE_THR_SUSPENDED           (1u << 1)
#define GCE_THR_IS_WAITING          (1u << 31)
#define GCE_EVENT_MASK              0x3FFu
#define GCE_EVENT_TE                0x166u

typedef struct _MTKBL_DEVICE {
    volatile ULONG *DsiRegs;
    volatile ULONG *GceRegs;
    volatile LONG   Busy;
    ULONG           CurrentRaw;
    ULONG           LastWaitedTe;
    ULONG           LastSuspendOk;
    ULONG           LastDsiOk;
    ULONG           SetCount;
} MTKBL_DEVICE, *PMTKBL_DEVICE;

static PDEVICE_OBJECT g_DevObj = NULL;

static inline ULONG
RegRead(volatile ULONG *Base, ULONG Offset)
{
    ULONG Val = *(volatile ULONG *)((volatile UCHAR *)Base + Offset);
    __asm__ __volatile__("dsb ld" ::: "memory");
    return Val;
}

static inline VOID
RegWrite(volatile ULONG *Base, ULONG Offset, ULONG Val)
{
    __asm__ __volatile__("dsb st" ::: "memory");
    *(volatile ULONG *)((volatile UCHAR *)Base + Offset) = Val;
    __asm__ __volatile__("dsb sy" ::: "memory");
}

static BOOLEAN
DsiWaitIdle(volatile ULONG *Dsi, ULONG TimeoutUs)
{
    for (;;) {
        ULONG IntSta = RegRead(Dsi, DSI_INTSTA);
        if ((IntSta & DSI_BUSY) == 0) {
            if ((IntSta & DSI_DONE_FLAGS) != 0) {
                RegWrite(Dsi, DSI_INTSTA, IntSta & ~DSI_DONE_FLAGS);
            }
            return TRUE;
        }
        if ((IntSta & DSI_DONE_FLAGS) != 0) {
            RegWrite(Dsi, DSI_RACK, 1u);
            RegWrite(Dsi, DSI_INTSTA, IntSta & ~DSI_DONE_FLAGS);
        }
        if (TimeoutUs == 0) {
            return FALSE;
        }
        ULONG Step = (TimeoutUs >= 50u) ? 50u : TimeoutUs;
        KeStallExecutionProcessor(Step);
        TimeoutUs -= Step;
    }
}

static NTSTATUS
MtkBlSetBrightnessRaw(PMTKBL_DEVICE Dev, ULONG Level)
{
    if (Level > MTKBL_MAX_RAW) {
        Level = MTKBL_MAX_RAW;
    }

    if (__sync_val_compare_and_swap(&Dev->Busy, 0, 1) != 0) {
        return STATUS_DEVICE_DATA_ERROR;
    }

    volatile ULONG *Dsi = Dev->DsiRegs;
    volatile ULONG *GceThr = (volatile ULONG *)((volatile UCHAR *)Dev->GceRegs +
                                                GCE_THR_OFFSET(GCE_LOOP_THREAD));
    BOOLEAN Suspended = FALSE;
    ULONG WaitedTe = 0;
    ULONG SuspendOk = 0;
    ULONG DsiOk = 0;
    NTSTATUS Status = STATUS_IO_TIMEOUT;

    /* 1. If GCE Thread 3 is running, wait for the inter-frame WFE TE window */
    ULONG ThrEn = RegRead(GceThr, GCE_THR_ENABLE_TASK);
    if ((ThrEn & GCE_THR_ENABLED) != 0) {
        for (ULONG Waited = 0; Waited < 50000u; Waited += 50u) {
            ULONG Wt = RegRead(GceThr, GCE_THR_WAIT_TOKEN);
            if ((Wt & (GCE_THR_IS_WAITING | GCE_EVENT_MASK)) ==
                (GCE_THR_IS_WAITING | GCE_EVENT_TE)) {
                WaitedTe = 1;
                break;
            }
            KeStallExecutionProcessor(50u);
        }

        /* 2. Suspend GCE Thread 3 */
        RegWrite(GceThr, GCE_THR_SUSPEND_TASK, 1u);
        Suspended = TRUE;

        for (ULONG Waited = 0; Waited < 2000u; Waited += 10u) {
            if ((RegRead(GceThr, GCE_THR_CURR_STATUS) & GCE_THR_SUSPENDED) != 0) {
                SuspendOk = 1;
                break;
            }
            KeStallExecutionProcessor(10u);
        }
    } else {
        SuspendOk = 1;
    }

    /* 3. Ensure DSI0 is completely idle before programming CMDQ */
    if (DsiWaitIdle(Dsi, 30000u)) {
        ULONG Hi = (Level >> 8) & 0x0Fu;
        ULONG Lo = Level & 0xFFu;
        ULONG Cmdq1 = (Lo << 16) | (Hi << 8) | 0x51u;
        ULONG SizeReg = RegRead(Dsi, DSI_CMDQ_SIZE);

        /* 4. Issue DCS 0x51 Long Write (3 bytes: 0x51, hi, lo) */
        RegWrite(Dsi, DSI_CMDQ0, DSI_CMDQ0_DCS_LEN3);
        RegWrite(Dsi, DSI_CMDQ1, Cmdq1);
        RegWrite(Dsi, DSI_CMDQ_SIZE, (SizeReg & ~0xFFu) | 2u | DSI_CMDQ_SIZE_SEL);
        RegWrite(Dsi, DSI_START, 0u);
        RegWrite(Dsi, DSI_START, 1u);

        /* 5. Wait for command completion and acknowledge */
        if (DsiWaitIdle(Dsi, 30000u)) {
            DsiOk = 1;
            Dev->CurrentRaw = Level;
            Dev->SetCount++;
            Status = STATUS_SUCCESS;
        }
    }

    /* 6. ALWAYS resume GCE Thread 3 so display refresh never stalls */
    if (Suspended) {
        RegWrite(GceThr, GCE_THR_SUSPEND_TASK, 0u);
    }

    Dev->LastWaitedTe = WaitedTe;
    Dev->LastSuspendOk = SuspendOk;
    Dev->LastDsiOk = DsiOk;

    __sync_lock_release(&Dev->Busy);
    return Status;
}

static NTSTATUS
MtkBlCreateClose(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    (void)DeviceObject;
    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS
MtkBlDeviceControl(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
    PMTKBL_DEVICE Dev = (PMTKBL_DEVICE)DeviceObject->DeviceExtension;
    PIO_STACK_LOCATION Sp = IoGetCurrentIrpStackLocation(Irp);
    ULONG Code = Sp->Parameters.DeviceIoControl.IoControlCode;
    ULONG InLen = Sp->Parameters.DeviceIoControl.InputBufferLength;
    ULONG OutLen = Sp->Parameters.DeviceIoControl.OutputBufferLength;
    PVOID Buf = Irp->AssociatedIrp.SystemBuffer;
    NTSTATUS Status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR Info = 0;

    if (Code == MTKBL_IOCTL_GET_STATUS) {
        if (OutLen < sizeof(MTKBL_STATUS) || !Buf) {
            Status = STATUS_BUFFER_TOO_SMALL;
        } else {
            volatile ULONG *GceThr = (volatile ULONG *)((volatile UCHAR *)Dev->GceRegs +
                                                        GCE_THR_OFFSET(GCE_LOOP_THREAD));
            MTKBL_STATUS *St = (MTKBL_STATUS *)Buf;
            St->current_raw = Dev->CurrentRaw;
            St->max_raw = MTKBL_MAX_RAW;
            St->gce_thr_enable = RegRead(GceThr, GCE_THR_ENABLE_TASK);
            St->gce_thr_cnt = RegRead(GceThr, GCE_THR_CNT);
            St->gce_thr_wait = RegRead(GceThr, GCE_THR_WAIT_TOKEN);
            St->dsi_intsta = RegRead(Dev->DsiRegs, DSI_INTSTA);
            St->last_waited_te = Dev->LastWaitedTe;
            St->last_suspend_ok = Dev->LastSuspendOk;
            St->last_dsi_ok = Dev->LastDsiOk;
            St->set_count = Dev->SetCount;
            Info = sizeof(MTKBL_STATUS);
            Status = STATUS_SUCCESS;
        }
    } else if (Code == MTKBL_IOCTL_SET_RAW) {
        if (InLen < sizeof(MTKBL_SET_REQ) || !Buf) {
            Status = STATUS_INVALID_PARAMETER;
        } else {
            MTKBL_SET_REQ *Req = (MTKBL_SET_REQ *)Buf;
            Status = MtkBlSetBrightnessRaw(Dev, Req->raw);
            if (OutLen >= sizeof(MTKBL_STATUS)) {
                volatile ULONG *GceThr = (volatile ULONG *)((volatile UCHAR *)Dev->GceRegs +
                                                            GCE_THR_OFFSET(GCE_LOOP_THREAD));
                MTKBL_STATUS *St = (MTKBL_STATUS *)Buf;
                St->current_raw = Dev->CurrentRaw;
                St->max_raw = MTKBL_MAX_RAW;
                St->gce_thr_enable = RegRead(GceThr, GCE_THR_ENABLE_TASK);
                St->gce_thr_cnt = RegRead(GceThr, GCE_THR_CNT);
                St->gce_thr_wait = RegRead(GceThr, GCE_THR_WAIT_TOKEN);
                St->dsi_intsta = RegRead(Dev->DsiRegs, DSI_INTSTA);
                St->last_waited_te = Dev->LastWaitedTe;
                St->last_suspend_ok = Dev->LastSuspendOk;
                St->last_dsi_ok = Dev->LastDsiOk;
                St->set_count = Dev->SetCount;
                Info = sizeof(MTKBL_STATUS);
            }
        }
    }

    Irp->IoStatus.Status = Status;
    Irp->IoStatus.Information = Info;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return Status;
}

static VOID
MtkBlUnload(PDRIVER_OBJECT DriverObject)
{
    (void)DriverObject;
    UNICODE_STRING SymLink;
    RtlInitUnicodeString(&SymLink, L"\\DosDevices\\MtkBl0");
    IoDeleteSymbolicLink(&SymLink);

    if (g_DevObj) {
        PMTKBL_DEVICE Dev = (PMTKBL_DEVICE)g_DevObj->DeviceExtension;
        if (Dev->DsiRegs) {
            MmUnmapIoSpace((PVOID)Dev->DsiRegs, YUECHU_DSI0_SIZE);
            Dev->DsiRegs = NULL;
        }
        if (Dev->GceRegs) {
            MmUnmapIoSpace((PVOID)Dev->GceRegs, YUECHU_GCE_SIZE);
            Dev->GceRegs = NULL;
        }
        IoDeleteDevice(g_DevObj);
        g_DevObj = NULL;
    }
}

NTSTATUS
DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    (void)RegistryPath;

    UNICODE_STRING DevName, SymLink;
    RtlInitUnicodeString(&DevName, L"\\Device\\MtkBl0");
    RtlInitUnicodeString(&SymLink, L"\\DosDevices\\MtkBl0");

    PDEVICE_OBJECT DevObj = NULL;
    NTSTATUS Status = IoCreateDevice(DriverObject,
                                     sizeof(MTKBL_DEVICE),
                                     &DevName,
                                     FILE_DEVICE_UNKNOWN,
                                     0,
                                     FALSE,
                                     &DevObj);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    PMTKBL_DEVICE Dev = (PMTKBL_DEVICE)DevObj->DeviceExtension;
    for (SIZE_T i = 0; i < sizeof(MTKBL_DEVICE); i++) {
        ((UCHAR *)Dev)[i] = 0;
    }
    Dev->CurrentRaw = MTKBL_DEFAULT_RAW;

    PHYSICAL_ADDRESS Pa;
    Pa.QuadPart = (LONGLONG)YUECHU_DSI0_PHYS;
    Dev->DsiRegs = (volatile ULONG *)MmMapIoSpace(Pa, YUECHU_DSI0_SIZE, MmNonCached);
    if (!Dev->DsiRegs) {
        IoDeleteDevice(DevObj);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Pa.QuadPart = (LONGLONG)YUECHU_GCE_PHYS;
    Dev->GceRegs = (volatile ULONG *)MmMapIoSpace(Pa, YUECHU_GCE_SIZE, MmNonCached);
    if (!Dev->GceRegs) {
        MmUnmapIoSpace((PVOID)Dev->DsiRegs, YUECHU_DSI0_SIZE);
        IoDeleteDevice(DevObj);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    Status = IoCreateSymbolicLink(&SymLink, &DevName);
    if (!NT_SUCCESS(Status)) {
        MmUnmapIoSpace((PVOID)Dev->GceRegs, YUECHU_GCE_SIZE);
        MmUnmapIoSpace((PVOID)Dev->DsiRegs, YUECHU_DSI0_SIZE);
        IoDeleteDevice(DevObj);
        return Status;
    }

    g_DevObj = DevObj;
    DevObj->Flags |= DO_BUFFERED_IO;
    DevObj->Flags &= ~DO_DEVICE_INITIALIZING;

    DriverObject->MajorFunction[IRP_MJ_CREATE] = MtkBlCreateClose;
    DriverObject->MajorFunction[IRP_MJ_CLOSE] = MtkBlCreateClose;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = MtkBlDeviceControl;
    DriverObject->DriverUnload = MtkBlUnload;

    return STATUS_SUCCESS;
}
