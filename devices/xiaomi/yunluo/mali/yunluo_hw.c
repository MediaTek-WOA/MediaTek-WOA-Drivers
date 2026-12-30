// SPDX-License-Identifier: MIT
// yunluo-specific replacement for vendor/MaliHw.c, not the legacy broker.
// Device start/stop and DxgkDdiSetPowerState serialize these calls; the
// latter holds SubmitMutex with normal APCs disabled, still at PASSIVE_LEVEL.
#include <ntifs.h>
#include "MaliKmd.h"
#include "ym_trace.h"
#define YM_DIAG(stage,ok,a,b,c) YLOG(stage,(ok) ? STATUS_SUCCESS : STATUS_DEVICE_POWER_FAILURE,a,b,c)
#include "yunluo_mfg.h"
#include "../keys/yunluo_fg.h"

static unsigned ym_read(YM_MFG *m, unsigned bar, unsigned offset)
{
    return READ_REGISTER_ULONG((PULONG)((PUCHAR)m->base[bar] + offset));
}
static void ym_write(YM_MFG *m, unsigned bar, unsigned offset, unsigned value)
{
    YHOT("MMIO.Write",STATUS_PENDING,bar,offset,value);
    WRITE_REGISTER_ULONG((PULONG)((PUCHAR)m->base[bar] + offset), value);
}
static void ym_delay(unsigned us)
{
    while (us) {
        ULONG wait = min(us, 25u);
        KeStallExecutionProcessor(wait);
        us -= wait;
    }
}

static NTSTATUS RailComplete(PDEVICE_OBJECT device, PIRP irp, PVOID context)
{
    UNREFERENCED_PARAMETER(device);
    UNREFERENCED_PARAMETER(irp);
    KeSetEvent((PKEVENT)context, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

static NTSTATUS Rails(BOOLEAN on)
{
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
    PWSTR paths = NULL;
    NTSTATUS status = IoGetDeviceInterfaces(&GUID_YUNLUO_FG, NULL, 0, &paths);
    YLOG("PMIC.IoGetDeviceInterfaces",status,on,GUID_YUNLUO_FG.Data1,paths && *paths);
    if (!NT_SUCCESS(status)) return status;
    UNICODE_STRING name;
    PFILE_OBJECT file = NULL;
    PDEVICE_OBJECT device;
    RtlInitUnicodeString(&name, paths);
    if (!name.Length || paths[name.Length / sizeof(WCHAR) + 1])
        status = STATUS_DEVICE_NOT_READY;
    else
        status = IoGetDeviceObjectPointer(&name, FILE_READ_ATTRIBUTES, &file, &device);
    YLOG("PMIC.IoGetDeviceObjectPointer",status,on,name.Length,file!=NULL);
    if (paths) ExFreePool(paths);
    if (!NT_SUCCESS(status)) return status;

    PIRP irp = IoAllocateIrp(device->StackSize, FALSE);
    if (!irp) {
        ObDereferenceObject(file);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    KEVENT done;
    KeInitializeEvent(&done, NotificationEvent, FALSE);
    PIO_STACK_LOCATION next = IoGetNextIrpStackLocation(irp);
    RtlZeroMemory(next, sizeof(*next));
    next->MajorFunction = IRP_MJ_INTERNAL_DEVICE_CONTROL;
    next->FileObject = file;
    next->Parameters.DeviceIoControl.IoControlCode = on ? IOCTL_YUNLUO_GPU_ON : IOCTL_YUNLUO_GPU_OFF;
    irp->RequestorMode = KernelMode;
    irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
    IoSetCompletionRoutine(irp, RailComplete, &done, TRUE, TRUE, TRUE);
    YLOG("PMIC.IoCallDriver.enter",STATUS_PENDING,on,next->Parameters.DeviceIoControl.IoControlCode,0);
    status=IoCallDriver(device, irp);
    YLOG("PMIC.IoCallDriver.exit",status,on,0,0);
    LARGE_INTEGER timeout = {.QuadPart = -2500000};
    if (KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, &timeout) == STATUS_TIMEOUT) {
        // Own the IRP until the completion routine has run. A concurrent
        // successful ON must still be paired with OFF, not lost on timeout.
        YLOG("PMIC.Wait.timeout",STATUS_IO_TIMEOUT,on,250,0);
        IoCancelIrp(irp);
        KeWaitForSingleObject(&done, Executive, KernelMode, FALSE, NULL);
    }
    status = irp->IoStatus.Status;
    YLOG("PMIC.Completion",status,on,0,0);
    IoFreeIrp(irp);
    ObDereferenceObject(file);
    return status;
}

VOID MaliHwCleanup(PMALI_KMD_DEVICE h)
{
    // The GPU register aperture itself belongs to DxgkCbMapMemory.
    for (unsigned i = 1; i < YM_COUNT; ++i) {
        if (h->Mfg.base[i]) MmUnmapIoSpace(h->Mfg.base[i], ym_bars[i].size);
        h->Mfg.base[i] = NULL;
    }
    if (h->HardwareOwner) ZwClose(h->HardwareOwner);
    h->HardwareOwner = NULL;
}

NTSTATUS MaliHwInitializeMappedGpu(PMALI_KMD_DEVICE h, PVOID registers, ULONG length)
{
    if (!h->Soc || h->Soc->SocId != MALI_SOC_MT6789 || !registers || length != ym_bars[YM_GPU].size)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    UNICODE_STRING name;
    RtlInitUnicodeString(&name, L"\\KernelObjects\\RennsProject-Mali-G57-Owner");
    OBJECT_ATTRIBUTES attr;
    InitializeObjectAttributes(&attr, &name, OBJ_KERNEL_HANDLE, NULL, NULL);
    NTSTATUS status = ZwCreateEvent(&h->HardwareOwner, EVENT_MODIFY_STATE, &attr, NotificationEvent, FALSE);
    YLOG("Owner.ZwCreateEvent",status,0,0,0);
    if (!NT_SUCCESS(status)) return status;
    // Driver.c validated every range against the translated resource list.
    // Mapping is not a probe: no GPU or MFG_TOP reads before clock enable.
    for (unsigned i = 1; i < YM_COUNT; ++i) {
        PHYSICAL_ADDRESS address = {.QuadPart = ym_bars[i].address};
        h->Mfg.base[i] = MmMapIoSpaceEx(address, ym_bars[i].size,
            (ym_bars[i].readonly ? PAGE_READONLY : PAGE_READWRITE) | PAGE_NOCACHE);
        YLOG("Resource.MmMapIoSpaceEx",h->Mfg.base[i] ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES,i,ym_bars[i].address,ym_bars[i].size);
        if (!h->Mfg.base[i]) {
            MaliHwCleanup(h);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    h->ExternalGpuMapping = TRUE;
    h->Base[MTK_REGION_GPU] = h->Mfg.base[YM_GPU] = registers;
    h->Base[MTK_REGION_MFG_TOP] = h->Mfg.base[YM_TOP];
    h->MapSize[MTK_REGION_GPU] = length;
    h->MapSize[MTK_REGION_MFG_TOP] = ym_bars[YM_TOP].size;
    return STATUS_SUCCESS;
}

VOID MaliHwGetPwrStatus(PMALI_KMD_DEVICE h, MALI_KMD_PWR_STATUS *p)
{
    RtlZeroMemory(p, sizeof(*p));
    p->RawPwrStatus = ym_read(&h->Mfg, YM_STATUS, 0);
    p->RawPwrStatus2nd = ym_read(&h->Mfg, YM_STATUS, 4);
    p->MfgMaskExpected = YM_DOMAINS;
    p->MfgMaskActual = p->RawPwrStatus & YM_DOMAINS;
    p->Powered = ym_valid(p->RawPwrStatus) && ym_valid(p->RawPwrStatus2nd) &&
        (p->RawPwrStatus & p->RawPwrStatus2nd & YM_DOMAINS) == YM_DOMAINS;
}

static int ResetGpu(YM_MFG *m)
{
    YLOG("GPU.SoftReset.enter",STATUS_PENDING,0,0,0);
    ym_write(m,YM_GPU,MALI_GPU_IRQ_CLEAR,MALI_RESET_COMPLETED);
    ym_write(m,YM_GPU,MALI_GPU_COMMAND,MALI_GPU_COMMAND_SOFT_RESET);
    if (!ym_wait(m,YM_GPU,MALI_GPU_IRQ_RAWSTAT,MALI_RESET_COMPLETED,MALI_RESET_COMPLETED)) return 0;
    YLOG("GPU.SoftReset.complete",STATUS_SUCCESS,0,0,0);
    ym_write(m,YM_GPU,MALI_GPU_IRQ_CLEAR,MALI_RESET_COMPLETED);
    return 1;
}

NTSTATUS MaliHwPowerOn(PMALI_KMD_DEVICE h)
{
    YM_MFG *m = &h->Mfg;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL || h->RailsRequested || !ym_off_confirmed(m))
        return STATUS_DEVICE_BUSY;
    // Clear any unfinished YBTN rollback from a previous suspend only when
    // neither MFG power requests nor either set of SPM ACKs is asserted.
    NTSTATUS status = Rails(FALSE);
    if (!NT_SUCCESS(status)) return status;
    status = Rails(TRUE);
    if (!NT_SUCCESS(status)) return status;
    h->RailsRequested = TRUE;
    YLOG("MFG.Start",STATUS_PENDING,0,0,0);
    if (!ym_start(m)) return STATUS_DEVICE_POWER_FAILURE;
    YLOG("GPU.FirstRead.enter",STATUS_PENDING,m->domains,m->clockHz,m->running);
    h->GpuIdRegister = ym_read(m,YM_GPU,MALI_GPU_ID);
    YLOG("GPU.FirstRead.id",h->GpuIdRegister==0x90930010u ? STATUS_SUCCESS : STATUS_DEVICE_CONFIGURATION_ERROR,h->GpuIdRegister,0x90930010,0);
    if (h->GpuIdRegister != 0x90930010u) return STATUS_DEVICE_CONFIGURATION_ERROR;
    if (!ResetGpu(m)) return STATUS_IO_TIMEOUT;
    h->CoreFeatures = ym_read(m,YM_GPU,MALI_CORE_FEATURES);
    h->MmuFeatures = ym_read(m,YM_GPU,MALI_MMU_FEATURES);
    h->ShaderPresent = ym_read(m,YM_GPU,0x100);
    unsigned l2 = ym_read(m,YM_GPU,0x120), tiler = ym_read(m,YM_GPU,0x110);
    YLOG("GPU.Present",STATUS_SUCCESS,h->ShaderPresent,l2,tiler);
    YLOG("GPU.Features",STATUS_SUCCESS,h->CoreFeatures,h->MmuFeatures,0);
    // L2_PRESENT is a coherency-group mask, not a shader count. Both cores
    // may share slice 0 or expose an additional group at the second stack.
    if (h->ShaderPresent != 5 || !(l2 & 1) || (l2 & ~h->ShaderPresent) || tiler != 1)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    ym_write(m,YM_GPU,0x1a0,l2);
    if (!ym_wait(m,YM_GPU,0x160,l2,l2)) return STATUS_IO_TIMEOUT;
    ym_write(m,YM_GPU,0x190,tiler);
    ym_write(m,YM_GPU,0x180,h->ShaderPresent);
    if (!ym_wait(m,YM_GPU,0x150,tiler,tiler) || !ym_wait(m,YM_GPU,0x140,5,5)) return STATUS_IO_TIMEOUT;
    h->PowerState = MALI_POWER_ON;
    YLOG("GPU.CoresReady",STATUS_SUCCESS,h->ShaderPresent,l2,tiler);
    return STATUS_SUCCESS;
}

NTSTATUS MaliHwPowerOffOwnedGpu(PMALI_KMD_DEVICE h)
{
    if (!h->RailsRequested) return STATUS_SUCCESS;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) return STATUS_INVALID_DEVICE_STATE;
    YM_MFG *m = &h->Mfg;
    // A failed start cannot have submitted jobs. Never reset an unclocked
    // GPU just because the four MTCMOS ACKs happen to be set.
    if (h->PowerState == MALI_POWER_ON) {
        if (!m->running || !ym_power(m,YM_DOMAINS,YM_DOMAINS) ||
            !ym_wait(m,YM_TOP,0,1,0) || !ResetGpu(m)) return STATUS_IO_TIMEOUT;
        h->PowerState = MALI_POWER_OFF;
    }
    YLOG("MFG.Stop",STATUS_PENDING,m->domains,m->bgTouched,m->muxDirty);
    if (!ym_stop(m)) return STATUS_DEVICE_POWER_FAILURE;
    NTSTATUS status = Rails(FALSE);
    if (NT_SUCCESS(status)) h->RailsRequested = FALSE;
    return status;
}

static int ValidIo(PMALI_KMD_DEVICE h, ULONG block, ULONG offset)
{
    return h->Mfg.running && (block == MTK_REGION_GPU || block == MTK_REGION_MFG_TOP) &&
           !(offset & 3) && offset < h->MapSize[block];
}
NTSTATUS MaliHwReadReg(PMALI_KMD_DEVICE h, ULONG block, ULONG offset, PULONG value)
{
    if (!ValidIo(h,block,offset)) return STATUS_INVALID_DEVICE_STATE;
    *value = READ_REGISTER_ULONG((PULONG)((PUCHAR)h->Base[block] + offset));
    YHOT("GPU.Read",STATUS_SUCCESS,block,offset,*value);
    return STATUS_SUCCESS;
}
NTSTATUS MaliHwWriteReg(PMALI_KMD_DEVICE h, ULONG block, ULONG offset, ULONG value)
{
    if (!ValidIo(h,block,offset)) return STATUS_INVALID_DEVICE_STATE;
    YHOT("GPU.Write",STATUS_PENDING,block,offset,value);
    WRITE_REGISTER_ULONG((PULONG)((PUCHAR)h->Base[block] + offset),value);
    return STATUS_SUCCESS;
}
