// SPDX-License-Identifier: BSD-2-Clause-Patent
// ACPI\YUNB0001 owns the only PWRAP mapping. VHF handles HID reads and
// cancellation. Kernel clients can request a gauge snapshot or the fixed
// GPU rail pair. Never drop rails on YBTN suspend: GPU0 must stop MFG first.
#include <ntddk.h>
// Clang otherwise emits the const context descriptor as a second, read-only .data.
#define WDF_TYPE_DEFAULT_SECTION_NAME ".rdata$yk"
#include <wdf.h>
#include <vhf.h>
#include "buttons.h"
#include "yunluo_fg.h"
#include "gauge.h"
#include "rails.h"

static unsigned yk_read(void *base, unsigned offset)
{
    return READ_REGISTER_ULONG((PULONG)((PUCHAR)base + offset));
}
static void yk_write(void *base, unsigned offset, unsigned value)
{
    WRITE_REGISTER_ULONG((PULONG)((PUCHAR)base + offset), value);
}
static void yk_delay_us(void) { KeStallExecutionProcessor(1); }

static UCHAR ReportDescriptor[] = {
    // Consumer Control: volume increment / decrement, two bits + padding.
    0x05,0x0c, 0x09,0x01, 0xa1,0x01, 0x85,YK_CONSUMER,
    0x15,0x00, 0x25,0x01, 0x75,0x01, 0x95,0x02,
    0x09,0xe9, 0x09,0xea, 0x81,0x02, 0x75,0x06, 0x95,0x01, 0x81,0x03, 0xc0,
    // Generic Desktop / System Control: Windows applies its power policy.
    0x05,0x01, 0x09,0x80, 0xa1,0x01, 0x85,YK_SYSTEM,
    0x15,0x00, 0x25,0x01, 0x75,0x01, 0x95,0x01,
    0x09,0x81, 0x81,0x02, 0x75,0x07, 0x95,0x01, 0x81,0x03, 0xc0
};
C_ASSERT(sizeof(YK_REPORT) == 2);

typedef struct {
    PUCHAR pwrap, kpd;
    VHFHANDLE vhf;
    WDFTIMER timer;
    WDFWAITLOCK lock;
    BOOLEAN active;
    YK_SAMPLES samples;
    YK_RAILS rails;
    UCHAR sent[3], cleanup;
} BUTTONS;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(BUTTONS, Context)
DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD AddDevice;
static EVT_WDF_DEVICE_PREPARE_HARDWARE Prepare;
static EVT_WDF_DEVICE_RELEASE_HARDWARE Release;
static EVT_WDF_DEVICE_D0_ENTRY D0Entry;
static EVT_WDF_DEVICE_D0_EXIT D0Exit;
static EVT_WDF_TIMER Poll;
static EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL Snapshot;
static EVT_WDF_OBJECT_CONTEXT_CLEANUP Cleanup;

static void Snapshot(WDFQUEUE queue, WDFREQUEST request, size_t outputLength,
                     size_t inputLength, ULONG code)
{
    BUTTONS *b = Context(WdfIoQueueGetDevice(queue));
    YUNLUO_FG_SNAPSHOT *out;
    if (WdfRequestGetRequestorMode(request) != KernelMode || inputLength) {
        WdfRequestComplete(request, STATUS_INVALID_DEVICE_REQUEST);
        return;
    }
    if (!outputLength && (code == IOCTL_YUNLUO_GPU_ON || code == IOCTL_YUNLUO_GPU_OFF)) {
        WdfWaitLockAcquire(b->lock, NULL);
        int ok = b->active && (code == IOCTL_YUNLUO_GPU_ON
            ? rails_on(b->pwrap, &b->samples.pending, &b->rails)
            : rails_off(b->pwrap, &b->samples.pending, &b->rails));
        WdfWaitLockRelease(b->lock);
        WdfRequestComplete(request, ok ? STATUS_SUCCESS : STATUS_DEVICE_NOT_READY);
        return;
    }
    if (code != IOCTL_YUNLUO_FG_SNAPSHOT) {
        WdfRequestComplete(request, STATUS_INVALID_DEVICE_REQUEST);
        return;
    }
    if (outputLength < sizeof(*out)) {
        WdfRequestComplete(request, STATUS_BUFFER_TOO_SMALL);
        return;
    }
    NTSTATUS status = WdfRequestRetrieveOutputBuffer(request, sizeof(*out), (PVOID *)&out, NULL);
    if (NT_SUCCESS(status)) {
        status = STATUS_DEVICE_NOT_READY;
        WdfWaitLockAcquire(b->lock, NULL);
        if (b->active) {
            RtlZeroMemory(out, sizeof(*out));
            yfg_snapshot(b->pwrap, &b->samples.pending, &b->cleanup, out);
            status = out->Valid ? STATUS_SUCCESS : STATUS_IO_TIMEOUT;
        }
        WdfWaitLockRelease(b->lock);
    }
    WdfRequestCompleteWithInformation(request, status, NT_SUCCESS(status) ? sizeof(*out) : 0);
}

static void Poll(WDFTIMER timer)
{
    BUTTONS *b = Context((WDFDEVICE)WdfTimerGetParentObject(timer));
    WdfWaitLockAcquire(b->lock, NULL);
    if (b->active) {
        USHORT en = READ_REGISTER_USHORT((PUSHORT)(b->kpd + YK_ENABLE));
        USHORT mem = READ_REGISTER_USHORT((PUSHORT)(b->kpd + YK_MEM1));
        yk_sample(&b->samples, b->pwrap, en, mem);
        for (unsigned i = 0; i < 2; i++) {
            YK_REPORT report = yk_next(&b->samples, b->sent);
            if (!report.id) break;
            HID_XFER_PACKET packet = {(PUCHAR)&report, sizeof(report), report.id};
            // With VHF default buffering the caller can reuse the packet on return.
            if (!NT_SUCCESS(VhfReadReportSubmit(b->vhf, &packet))) break;
            b->sent[report.id] = report.bits;
        }
        WdfTimerStart(timer, WDF_REL_TIMEOUT_IN_MS(YK_POLL_MS));
    }
    WdfWaitLockRelease(b->lock);
}

static NTSTATUS Prepare(WDFDEVICE device, WDFCMRESLIST raw, WDFCMRESLIST translated)
{
    UNREFERENCED_PARAMETER(raw);
    BUTTONS *b = Context(device);
    for (ULONG i = 0; i < WdfCmResourceListGetCount(translated); ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d = WdfCmResourceListGetDescriptor(translated, i);
        if (!d || d->Type != CmResourceTypeMemory) continue;
        PUCHAR *bar;
        switch (d->u.Memory.Start.QuadPart) {
        case YK_PWRAP_BASE: bar = &b->pwrap; break;
        case YK_KPD_BASE: bar = &b->kpd; break;
        default: return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
        if (*bar || d->u.Memory.Length != YK_PAGE) return STATUS_DEVICE_CONFIGURATION_ERROR;
        *bar = MmMapIoSpaceEx(d->u.Memory.Start, YK_PAGE, PAGE_READWRITE | PAGE_NOCACHE);
        if (!*bar) return STATUS_INSUFFICIENT_RESOURCES;
    }
    return b->pwrap && b->kpd ? STATUS_SUCCESS : STATUS_DEVICE_CONFIGURATION_ERROR;
}

static NTSTATUS Release(WDFDEVICE device, WDFCMRESLIST translated)
{
    UNREFERENCED_PARAMETER(translated);
    BUTTONS *b = Context(device);
    if (b->pwrap) MmUnmapIoSpace(b->pwrap, YK_PAGE);
    if (b->kpd) MmUnmapIoSpace(b->kpd, YK_PAGE);
    b->pwrap = b->kpd = NULL;
    return STATUS_SUCCESS;
}

static NTSTATUS D0Entry(WDFDEVICE device, WDF_POWER_DEVICE_STATE previous)
{
    UNREFERENCED_PARAMETER(previous);
    BUTTONS *b = Context(device);
    WdfWaitLockAcquire(b->lock, NULL);
    // A PWRAP reply can arrive while the device is quiescing.
    UCHAR pending = b->samples.pending;
    RtlZeroMemory(&b->samples, sizeof(b->samples));
    b->samples.pending = pending;
    b->active = TRUE;
    WdfTimerStart(b->timer, WDF_REL_TIMEOUT_IN_MS(YK_POLL_MS));
    WdfWaitLockRelease(b->lock);
    return STATUS_SUCCESS;
}

static NTSTATUS D0Exit(WDFDEVICE device, WDF_POWER_DEVICE_STATE target)
{
    UNREFERENCED_PARAMETER(target);
    BUTTONS *b = Context(device);
    WdfWaitLockAcquire(b->lock, NULL);
    b->active = FALSE;
    WdfWaitLockRelease(b->lock);
    WdfTimerStop(b->timer, TRUE);
    return STATUS_SUCCESS;
}

static void Cleanup(WDFOBJECT device)
{
    BUTTONS *b = Context((WDFDEVICE)device);
    if (b->vhf) VhfDelete(b->vhf, TRUE);
}

static NTSTATUS AddDevice(WDFDRIVER driver, PWDFDEVICE_INIT init)
{
    UNREFERENCED_PARAMETER(driver);
    WDF_PNPPOWER_EVENT_CALLBACKS cb;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&cb);
    cb.EvtDevicePrepareHardware = Prepare;
    cb.EvtDeviceReleaseHardware = Release;
    cb.EvtDeviceD0Entry = D0Entry;
    cb.EvtDeviceD0Exit = D0Exit;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &cb);
    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, BUTTONS);
    attr.ExecutionLevel = WdfExecutionLevelPassive;
    attr.EvtCleanupCallback = Cleanup;
    WDFDEVICE device;
    NTSTATUS status = WdfDeviceCreate(&init, &attr, &device);
    if (!NT_SUCCESS(status)) return status;
    BUTTONS *b = Context(device);
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = device;
    status = WdfWaitLockCreate(&attr, &b->lock);
    if (!NT_SUCCESS(status)) return status;
    WDF_TIMER_CONFIG tc;
    WDF_TIMER_CONFIG_INIT(&tc, Poll);
    tc.AutomaticSerialization = FALSE;
    attr.ExecutionLevel = WdfExecutionLevelPassive;
    status = WdfTimerCreate(&tc, &attr, &b->timer);
    if (!NT_SUCCESS(status)) return status;
    WDF_IO_QUEUE_CONFIG queue;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queue, WdfIoQueueDispatchSequential);
    queue.EvtIoInternalDeviceControl = Snapshot;
    // Complete promptly outside D0, even if the battery stack is resuming first.
    queue.PowerManaged = WdfFalse;
    status = WdfIoQueueCreate(device, &queue, WDF_NO_OBJECT_ATTRIBUTES, NULL);
    if (!NT_SUCCESS(status)) return status;
    status = WdfDeviceCreateDeviceInterface(device, &GUID_YUNLUO_FG, NULL);
    if (!NT_SUCCESS(status)) return status;
    VHF_CONFIG vhf;
    VHF_CONFIG_INIT(&vhf, WdfDeviceWdmGetDeviceObject(device), sizeof(ReportDescriptor), ReportDescriptor);
    vhf.VendorID = 0x0e8d;
    vhf.ProductID = 0x6789;
    vhf.VersionNumber = 0x0100;
    status = VhfCreate(&vhf, &b->vhf);
    if (!NT_SUCCESS(status)) return status;
    return VhfStart(b->vhf);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING path)
{
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, AddDevice);
    return WdfDriverCreate(driver, path, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}
