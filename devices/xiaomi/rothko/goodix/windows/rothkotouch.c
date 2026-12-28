// SPDX-License-Identifier: BSD-2-Clause-Patent
// ACPI\ROTH0001: KMDF function driver below the inbox mshidkmdf upper filter.
#include <ntifs.h>
#include <wdf.h>
#include <hidport.h>
#include "rt_reports.h"

#define MS_TICKS(ms) ((ULONGLONG)(ms) * 10000)
static const LONGLONG Address[] = { 0x11016000, 0x10005000 };
static const ULONG Length[] = { 0x100, 0x1000 };

typedef struct {
    WDFDEVICE Device;
    WDFQUEUE Reads;
    WDFWAITLOCK Lifecycle;
    HANDLE Thread;
    KEVENT Stop;
    volatile LONG Ready, Removed;
    PUCHAR Base[2];
    rt_device Core;
    RT_REPORTS Reports;
    HID_DESCRIPTOR Descriptor;
    ULONG Gpio4C0, Gpio4D0, Gpio100, PinsReady;
    ULONG ValidFrames, LastPointCount, InputReports, Errors, Restarts, Timeouts;
    int LastCoreError;
} RT_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(RT_CONTEXT, Context)

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD DeviceAdd;
static EVT_WDF_DEVICE_PREPARE_HARDWARE PrepareHardware;
static EVT_WDF_DEVICE_RELEASE_HARDWARE ReleaseHardware;
static EVT_WDF_DEVICE_D0_ENTRY D0Entry;
static EVT_WDF_DEVICE_D0_EXIT D0Exit;
static EVT_WDF_DEVICE_SURPRISE_REMOVAL SurpriseRemoval;
static EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL HidIoctl;
static KSTART_ROUTINE PollThread;

// Best effort, PASSIVE_LEVEL only. No registry handle survives PnP removal.
static void Diagnostics(RT_CONTEXT *c, NTSTATUS startStatus) {
    WDFKEY key;
    NTSTATUS status = WdfDeviceOpenRegistryKey(c->Device, PLUGPLAY_REGKEY_DEVICE,
                                              KEY_SET_VALUE, WDF_NO_OBJECT_ATTRIBUTES, &key);
    if (!NT_SUCCESS(status)) return;
#define WRITE_DWORD(name, value) do { \
    DECLARE_CONST_UNICODE_STRING(field, L##name); \
    (void)WdfRegistryAssignULong(key, &field, (ULONG)(value)); \
} while (0)
    WRITE_DWORD("StartStatus", startStatus);
    WRITE_DWORD("Gpio4C0", c->Gpio4C0);
    WRITE_DWORD("Gpio4D0", c->Gpio4D0);
    WRITE_DWORD("Gpio100", c->Gpio100);
    WRITE_DWORD("PinsReady", c->PinsReady);
    WRITE_DWORD("LastCoreError", c->LastCoreError);
    WRITE_DWORD("ValidFrames", c->ValidFrames);
    WRITE_DWORD("LastPointCount", c->LastPointCount);
    WRITE_DWORD("InputReports", c->InputReports);
    WRITE_DWORD("PollErrors", c->Errors);
    WRITE_DWORD("Restarts", c->Restarts);
    WRITE_DWORD("Timeouts", c->Timeouts);
    WRITE_DWORD("CoreReady", c->Core.ready);
    WRITE_DWORD("ProductId", c->Core.pid);
    WRITE_DWORD("ConfigId", c->Core.config);
    WRITE_DWORD("LastAck", c->Core.last_ack);
    WRITE_DWORD("IoErrors", c->Core.io_errors);
#undef WRITE_DWORD
    WdfRegistryClose(key);
}

static int Removed(RT_CONTEXT *c) {
    return InterlockedCompareExchange(&c->Removed, 0, 0) != 0;
}

static volatile ULONG *Register(RT_CONTEXT *c, unsigned region, unsigned offset) {
    if (region >= RTL_NUMBER_OF(Length) || !c->Base[region] || (offset & 3) ||
        offset > Length[region] - sizeof(ULONG) || Removed(c)) return NULL;
    return (volatile ULONG *)(c->Base[region] + offset);
}

static unsigned Read32(void *ctx, unsigned region, unsigned offset) {
    volatile ULONG *reg = Register(ctx, region, offset);
    return reg ? READ_REGISTER_ULONG(reg) : 0;
}

static void Write32(void *ctx, unsigned region, unsigned offset, unsigned value) {
    volatile ULONG *reg = Register(ctx, region, offset);
    if (reg) WRITE_REGISTER_ULONG(reg, value);
}

static void DelayUs(void *ctx, unsigned us) {
    RT_CONTEXT *c = ctx;
    if (us >= 1000) {
        LARGE_INTEGER delay;
        delay.QuadPart = -(LONGLONG)us * 10;
        (void)KeWaitForSingleObject(&c->Stop, Executive, KernelMode, FALSE, &delay);
        return;
    }
    while (us && !Removed(c)) {
        unsigned chunk = us > 50 ? 50 : us;
        KeStallExecutionProcessor(chunk);
        us -= chunk;
    }
}

static NTSTATUS InitializeCore(RT_CONTEXT *c) {
    RtlZeroMemory(&c->Core, sizeof(c->Core));
    // UEFI owns pin mux, reset and clocks. Never probe SPI on an unprepared
    // boot, including a D0 transition or a retry after a controller reset.
    c->Gpio4C0 = Read32(c, 1, 0x4c0);
    c->Gpio4D0 = Read32(c, 1, 0x4d0);
    c->Gpio100 = Read32(c, 1, 0x100);
    c->PinsReady = (c->Gpio4C0 >> 28) == 2 && (c->Gpio4D0 & 0xfff) == 0x222 &&
                   (c->Gpio100 & 8) != 0;
    if (!c->PinsReady) return STATUS_DEVICE_NOT_READY;
    c->Core.bus = (rt_bus){ .ctx = c, .read32 = Read32, .write32 = Write32, .delay_us = DelayUs };
    int rc = rt_init(&c->Core);
    if (Removed(c)) return STATUS_DEVICE_REMOVED;
    if (!rc) return STATUS_SUCCESS;
    c->LastCoreError = rc;
    return STATUS_DEVICE_HARDWARE_ERROR;
}

static void Unmap(RT_CONTEXT *c) {
    for (unsigned i = 0; i < RTL_NUMBER_OF(Length); ++i) {
        if (c->Base[i]) MmUnmapIoSpace(c->Base[i], Length[i]);
        c->Base[i] = NULL;
    }
}

static NTSTATUS PrepareHardware(WDFDEVICE device, WDFCMRESLIST raw, WDFCMRESLIST translated) {
    RT_CONTEXT *c = Context(device);
    ULONG count = WdfCmResourceListGetCount(translated), n = 0;
    NTSTATUS status = STATUS_DEVICE_CONFIGURATION_ERROR;
    WdfWaitLockAcquire(c->Lifecycle, NULL);
    if (Removed(c) || WdfCmResourceListGetCount(raw) != count) goto done;
    for (ULONG i = 0; i < count; ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR r = WdfCmResourceListGetDescriptor(raw, i);
        PCM_PARTIAL_RESOURCE_DESCRIPTOR t = WdfCmResourceListGetDescriptor(translated, i);
        if (!r || !t) goto done;
        if (t->Type != CmResourceTypeMemory) continue;
        if (n >= RTL_NUMBER_OF(Length) || r->Type != CmResourceTypeMemory ||
            r->u.Memory.Start.QuadPart != Address[n] || t->u.Memory.Start.QuadPart != Address[n] ||
            r->u.Memory.Length != Length[n] || t->u.Memory.Length != Length[n]) goto done;
        c->Base[n] = MmMapIoSpaceEx(t->u.Memory.Start, Length[n], PAGE_READWRITE | PAGE_NOCACHE);
        if (!c->Base[n]) { status = STATUS_INSUFFICIENT_RESOURCES; goto done; }
        ++n;
    }
    if (n == RTL_NUMBER_OF(Length)) status = STATUS_SUCCESS;
done:
    if (!NT_SUCCESS(status)) {
        Unmap(c);
        Diagnostics(c, status);
    }
    WdfWaitLockRelease(c->Lifecycle);
    return status;
}

// KMDF owns cancellation while a read is on the manual queue. Once retrieved,
// complete it immediately; never park an unreferenced IRP or an output pointer.
static void Deliver(RT_CONTEXT *c) {
    WDFREQUEST request;
    PVOID buffer;
    NTSTATUS status;
    if (!c->Reports.Pending || !NT_SUCCESS(WdfIoQueueRetrieveNextRequest(c->Reads, &request))) return;
    status = WdfRequestRetrieveOutputBuffer(request, YT_HID_REPORT_BYTES, &buffer, NULL);
    if (NT_SUCCESS(status)) {
        if (WdfRequestIsCanceled(request)) status = STATUS_CANCELLED;
        else if (!ReportsDeliver(&c->Reports, KeQueryInterruptTime() * 100, buffer))
            status = STATUS_DEVICE_DATA_ERROR;
        else ++c->InputReports;
    }
    WdfRequestCompleteWithInformation(request, status, NT_SUCCESS(status) ? YT_HID_REPORT_BYTES : 0);
}

static void PollThread(PVOID context) {
    RT_CONTEXT *c = context;
    LARGE_INTEGER interval;
    ULONGLONG lastFrame = 0, lastWrite = KeQueryInterruptTime(), retryAt = 0;
    unsigned failures = 0, attempts = 0;
    BOOLEAN dirty = FALSE;
    interval.QuadPart = -(LONGLONG)MS_TICKS(8);
    Diagnostics(c, STATUS_SUCCESS);
    while (!KeReadStateEvent(&c->Stop) && !Removed(c)) {
        ULONGLONG now = KeQueryInterruptTime();
        if (retryAt && now >= retryAt) {
            // A working controller must produce a valid frame to earn a new
            // retry budget. Don't reset a permanently failed SPI bus forever.
            if (attempts == 3) {
                c->Core.ready = 0;
                InterlockedExchange(&c->Ready, 0);
                Diagnostics(c, STATUS_SUCCESS);
                WdfDeviceSetFailed(c->Device, WdfDeviceFailedNoRestart);
                break;
            }
            ++attempts;
            ++c->Restarts;
            dirty = TRUE;
            retryAt = NT_SUCCESS(InitializeCore(c)) ? 0 : now + MS_TICKS(500);
        }
        if (!retryAt && !Removed(c) && !KeReadStateEvent(&c->Stop)) {
            rt_frame frame;
            int rc = rt_poll(&c->Core, &frame);
            now = KeQueryInterruptTime();
            if (KeReadStateEvent(&c->Stop) || Removed(c)) break;
            if (rc == 1 && ReportsFrame(&c->Reports, &frame)) {
                ++c->ValidFrames;
                c->LastPointCount = frame.count;
                lastFrame = now;
                attempts = failures = 0;
                dirty = TRUE;
            } else if (rc == 0) {
                // Idle is not a bus error or an immediate finger-up.
                failures = 0;
            } else {
                c->LastCoreError = rc < 0 ? rc : RT_FRAME;
                ++c->Errors;
                ++failures;
                dirty = TRUE;
            }
            BOOLEAN stale = c->Reports.Count && now - lastFrame >= MS_TICKS(c->Reports.Session.StaleMs);
            if (stale || failures >= 3 || rc == RT_RESET) {
                if (stale) ++c->Timeouts;
                ReportsRelease(&c->Reports);
                if (failures >= 3 || rc == RT_RESET) retryAt = now + MS_TICKS(50);
                failures = 0;
                dirty = TRUE;
            }
        }
        Deliver(c);
        if (dirty && now - lastWrite >= MS_TICKS(5000)) {
            Diagnostics(c, STATUS_SUCCESS);
            lastWrite = now;
            dirty = FALSE;
        }
        if (KeWaitForSingleObject(&c->Stop, Executive, KernelMode, FALSE, &interval) != STATUS_TIMEOUT) break;
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static NTSTATUS D0Entry(WDFDEVICE device, WDF_POWER_DEVICE_STATE previous) {
    RT_CONTEXT *c = Context(device);
    OBJECT_ATTRIBUTES attrs;
    NTSTATUS status = STATUS_DEVICE_REMOVED;
    UNREFERENCED_PARAMETER(previous);
    WdfWaitLockAcquire(c->Lifecycle, NULL);
    if (!Removed(c) && c->Base[0] && c->Base[1]) {
        KeClearEvent(&c->Stop);
        status = InitializeCore(c);
        if (NT_SUCCESS(status)) {
            InitializeObjectAttributes(&attrs, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
            status = PsCreateSystemThread(&c->Thread, SYNCHRONIZE, &attrs, NULL, NULL, PollThread, c);
            if (NT_SUCCESS(status)) {
                WdfIoQueueStart(c->Reads);
                InterlockedExchange(&c->Ready, 1);
            }
        }
    }
    if (!NT_SUCCESS(status)) Diagnostics(c, status);
    WdfWaitLockRelease(c->Lifecycle);
    return status;
}

// Surprise removal can race D0 callbacks. The worker never takes Lifecycle;
// join it before completing the final UP, purging reads or unmapping registers.
static void StopDevice(RT_CONTEXT *c, BOOLEAN release) {
    WdfWaitLockAcquire(c->Lifecycle, NULL);
    InterlockedExchange(&c->Ready, 0);
    KeSetEvent(&c->Stop, IO_NO_INCREMENT, FALSE);
    if (c->Thread) {
        (void)ZwWaitForSingleObject(c->Thread, FALSE, NULL);
        (void)ZwClose(c->Thread);
        c->Thread = NULL;
        ReportsRelease(&c->Reports);
        Deliver(c);
        WdfIoQueuePurgeSynchronously(c->Reads);
        if (!Removed(c)) Diagnostics(c, STATUS_SUCCESS);
    }
    if (release) Unmap(c);
    WdfWaitLockRelease(c->Lifecycle);
}

static NTSTATUS D0Exit(WDFDEVICE device, WDF_POWER_DEVICE_STATE target) {
    UNREFERENCED_PARAMETER(target);
    StopDevice(Context(device), FALSE);
    return STATUS_SUCCESS;
}

static void SurpriseRemoval(WDFDEVICE device) {
    RT_CONTEXT *c = Context(device);
    InterlockedExchange(&c->Removed, 1);
    StopDevice(c, FALSE);
}

static NTSTATUS ReleaseHardware(WDFDEVICE device, WDFCMRESLIST resources) {
    UNREFERENCED_PARAMETER(resources);
    StopDevice(Context(device), TRUE);
    return STATUS_SUCCESS;
}

static NTSTATUS CopyOutput(WDFREQUEST request, const void *data, size_t size) {
    PVOID buffer;
    NTSTATUS status = WdfRequestRetrieveOutputBuffer(request, size, &buffer, NULL);
    if (NT_SUCCESS(status)) {
        RtlCopyMemory(buffer, data, size);
        WdfRequestSetInformation(request, size);
    }
    return status;
}

static void HidIoctl(WDFQUEUE queue, WDFREQUEST request, size_t outputBytes,
                     size_t inputBytes, ULONG code) {
    RT_CONTEXT *c = Context(WdfIoQueueGetDevice(queue));
    NTSTATUS status = STATUS_NOT_SUPPORTED;
    UNREFERENCED_PARAMETER(inputBytes);
    if (WdfRequestGetRequestorMode(request) != KernelMode) {
        WdfRequestComplete(request, STATUS_ACCESS_DENIED);
        return;
    }
    switch (code) {
    case IOCTL_HID_GET_DEVICE_DESCRIPTOR:
        status = CopyOutput(request, &c->Descriptor, sizeof(c->Descriptor));
        break;
    case IOCTL_HID_GET_REPORT_DESCRIPTOR:
        status = CopyOutput(request, YtTouchReportDescriptor, YtTouchReportDescriptorBytes);
        break;
    case IOCTL_HID_GET_DEVICE_ATTRIBUTES: {
        HID_DEVICE_ATTRIBUTES attrs = {0};
        attrs.Size = sizeof(attrs);
        attrs.VendorID = 0x27c6;
        attrs.ProductID = 0x9916;
        attrs.VersionNumber = 0x0100;
        status = CopyOutput(request, &attrs, sizeof(attrs));
        break;
    }
    case IOCTL_HID_READ_REPORT:
        if (!InterlockedCompareExchange(&c->Ready, 0, 0) || Removed(c)) {
            status = STATUS_DEVICE_NOT_READY;
            break;
        }
        status = WdfRequestForwardToIoQueue(request, c->Reads);
        if (NT_SUCCESS(status)) return;
        break;
    case IOCTL_HID_GET_FEATURE: {
        PHID_XFER_PACKET packet = WdfRequestWdmGetIrp(request)->UserBuffer;
        if (outputBytes < sizeof(*packet) || !packet || !packet->reportBuffer ||
            packet->reportId != YT_HID_CAPS_REPORT_ID || packet->reportBufferLen < 2) {
            status = STATUS_INVALID_PARAMETER;
            break;
        }
        packet->reportBuffer[0] = YT_HID_CAPS_REPORT_ID;
        packet->reportBuffer[1] = YT_HID_CONTACTS;
        WdfRequestSetInformation(request, 2);
        status = STATUS_SUCCESS;
        break;
    }
    case IOCTL_HID_GET_STRING: {
        PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(WdfRequestWdmGetIrp(request));
        ULONG_PTR id = (ULONG_PTR)stack->Parameters.DeviceIoControl.Type3InputBuffer & 0xffff;
        static const WCHAR vendor[] = L"Goodix", product[] = L"GT9916 Touchscreen", serial[] = L"ROTH0001";
        if (id == HID_STRING_ID_IMANUFACTURER) status = CopyOutput(request, vendor, sizeof(vendor));
        else if (id == HID_STRING_ID_IPRODUCT) status = CopyOutput(request, product, sizeof(product));
        else if (id == HID_STRING_ID_ISERIALNUMBER) status = CopyOutput(request, serial, sizeof(serial));
        else status = STATUS_INVALID_PARAMETER;
        break;
    }
    default: break;
    }
    WdfRequestComplete(request, status);
}

static NTSTATUS DeviceAdd(WDFDRIVER driver, PWDFDEVICE_INIT init) {
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_IO_QUEUE_CONFIG queue;
    WDFDEVICE device;
    NTSTATUS status;
    UNREFERENCED_PARAMETER(driver);
    WdfDeviceInitSetPowerPolicyOwnership(init, FALSE);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = PrepareHardware;
    pnp.EvtDeviceReleaseHardware = ReleaseHardware;
    pnp.EvtDeviceD0Entry = D0Entry;
    pnp.EvtDeviceD0Exit = D0Exit;
    pnp.EvtDeviceSurpriseRemoval = SurpriseRemoval;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &pnp);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, RT_CONTEXT);
    attrs.ExecutionLevel = WdfExecutionLevelPassive;
    attrs.SynchronizationScope = WdfSynchronizationScopeNone;
    status = WdfDeviceCreate(&init, &attrs, &device);
    if (!NT_SUCCESS(status)) return status;
    RT_CONTEXT *c = Context(device);
    c->Device = device;
    KeInitializeEvent(&c->Stop, NotificationEvent, FALSE);
    if (ReportsInit(&c->Reports) != YT_OK) return STATUS_INVALID_PARAMETER;
    c->Descriptor.bLength = sizeof(HID_DESCRIPTOR);
    c->Descriptor.bDescriptorType = HID_HID_DESCRIPTOR_TYPE;
    c->Descriptor.bcdHID = HID_REVISION;
    c->Descriptor.bNumDescriptors = 1;
    c->Descriptor.DescriptorList[0].bReportType = HID_REPORT_DESCRIPTOR_TYPE;
    c->Descriptor.DescriptorList[0].wReportLength = (USHORT)YtTouchReportDescriptorBytes;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs);
    attrs.ParentObject = device;
    status = WdfWaitLockCreate(&attrs, &c->Lifecycle);
    if (!NT_SUCCESS(status)) return status;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queue, WdfIoQueueDispatchParallel);
    queue.PowerManaged = WdfFalse;
    queue.EvtIoInternalDeviceControl = HidIoctl;
    status = WdfIoQueueCreate(device, &queue, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) return status;
    WDF_IO_QUEUE_CONFIG_INIT(&queue, WdfIoQueueDispatchManual);
    queue.PowerManaged = WdfFalse;
    return WdfIoQueueCreate(device, &queue, WDF_NO_OBJECT_ATTRIBUTES, &c->Reads);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING path) {
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, DeviceAdd);
    config.DriverPoolTag = 'TkoR';
    return WdfDriverCreate(driver, path, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}
