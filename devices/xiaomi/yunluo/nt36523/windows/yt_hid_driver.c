// SPDX-License-Identifier: BSD-2-Clause-Patent
// Windows HIDClass/mshidkmdf consumer for the source-derived UNIXNU pipeline.
#include <ntifs.h>
#include <wdf.h>
#include <hidport.h>
#include "../core/yt_firmware.h"
#include "../hid/yt_touch_session.h"
#include "nt36523_fw01.h"

#define GPIO_ADDRESS 0x10005000ull
#define LOG(...) DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL, "[YUNLUO-HID] " __VA_ARGS__)
typedef struct DEVICE_CONTEXT {
    WDFDEVICE Device;
    WDFWAITLOCK Lock;
    HANDLE PollThread;
    WDFQUEUE Reads;
    PUCHAR Gpio;
    LARGE_INTEGER Frequency;
    volatile LONG Stop, Removed, ClockFault, Ready;
    YT_CONTEXT Core;
    YT_FW_STARTUP Startup;
    YT_TOUCH_SESSION Session;
    YT_CONTACT Current[YT_MAX_CONTACTS];
    size_t ContactCount;
    int FrameStatus;
    uint64_t LastValidNs;
    uint32_t Rotation;
    HID_DESCRIPTOR Descriptor;
} DEVICE_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, GetContext)
DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD DeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE PrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE ReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY D0Entry;
EVT_WDF_DEVICE_D0_EXIT D0Exit;
EVT_WDF_DEVICE_SURPRISE_REMOVAL SurpriseRemoval;
KSTART_ROUTINE PollThread;
EVT_WDF_IO_QUEUE_IO_INTERNAL_DEVICE_CONTROL HidIoctl;

static NTSTATUS NtStatus(int code) {
    switch (code) {
    case YT_OK: return STATUS_SUCCESS;
    case YT_CANCELLED: return STATUS_CANCELLED;
    case YT_TIMEOUT: return STATUS_IO_TIMEOUT;
    case YT_ID_MISMATCH: return STATUS_DEVICE_NOT_CONNECTED;
    case YT_DENIED: return STATUS_ACCESS_DENIED;
    case YT_INVALID: return STATUS_INVALID_PARAMETER;
    case YT_UNCALIBRATED: return STATUS_DEVICE_NOT_READY;
    default: return STATUS_DEVICE_DATA_ERROR;
    }
}
static int Stopped(void *user) {
    DEVICE_CONTEXT *c = user;
    return InterlockedCompareExchange(&c->Stop, 0, 0) ||
           InterlockedCompareExchange(&c->Removed, 0, 0) ||
           InterlockedCompareExchange(&c->ClockFault, 0, 0);
}
static int Read32(void *user, uint32_t offset, uint32_t *value) {
    DEVICE_CONTEXT *c = user;
    if (!c->Gpio || !value || offset > YT_GPIO_BYTES - 4u || (offset & 3u) ||
        InterlockedCompareExchange(&c->Removed, 0, 0)) return -1;
    *value = READ_REGISTER_ULONG((volatile ULONG *)(c->Gpio + offset));
    return 0;
}
static int Write32(void *user, uint32_t offset, uint32_t value) {
    DEVICE_CONTEXT *c = user;
    if (!c->Gpio || offset > YT_GPIO_BYTES - 4u || (offset & 3u) ||
        InterlockedCompareExchange(&c->Removed, 0, 0)) return -1;
    WRITE_REGISTER_ULONG((volatile ULONG *)(c->Gpio + offset), value);
    KeMemoryBarrier();
    return 0;
}
static uint64_t NowNs(void *user) {
    DEVICE_CONTEXT *c = user;
    LARGE_INTEGER counter = KeQueryPerformanceCounter(NULL);
    uint64_t ticks, hz;
    if (counter.QuadPart < 0 || c->Frequency.QuadPart < 100000 ||
        c->Frequency.QuadPart > 1000000000) {
        InterlockedExchange(&c->ClockFault, 1);
        return 0;
    }
    ticks = (uint64_t)counter.QuadPart; hz = (uint64_t)c->Frequency.QuadPart;
    return (ticks / hz) * 1000000000ull + (ticks % hz) * 1000000000ull / hz;
}
static void DelayNs(void *user, uint32_t ns) {
    DEVICE_CONTEXT *c = user;
    uint64_t start = NowNs(c);
    ULONG guard;
    for (guard = 0; guard < 100000u; ++guard) {
        if (Stopped(c) || NowNs(c) - start >= ns) return;
        YieldProcessor();
    }
    InterlockedExchange(&c->ClockFault, 1);
}
static void SleepMs(void *user, uint32_t ms) {
    DEVICE_CONTEXT *c = user;
    LARGE_INTEGER interval;
    if (Stopped(c)) return;
    interval.QuadPart = -(LONGLONG)ms * 10000;
    (void)KeDelayExecutionThread(KernelMode, FALSE, &interval);
}

// The session tracks last DELIVERED IDs. If HIDClass has no pending read, keep
// that session unchanged; the next read still receives missing-contact UP edges.
static WDFREQUEST PrepareReport(DEVICE_CONTEXT *c, NTSTATUS *status, ULONG_PTR *bytes) {
    WDFREQUEST request = NULL;
    YT_TOUCH_SESSION next = c->Session;
    UCHAR report[YT_HID_REPORT_BYTES];
    PVOID buffer;
    uint64_t now = NowNs(c);
    int frameStatus = c->FrameStatus, made;
    *bytes = 0; *status = STATUS_SUCCESS;
    next.LastGoodNs = c->LastValidNs;
    if (now < c->LastValidNs || now - c->LastValidNs >= 100000000u) frameStatus = YT_BAD_FRAME;
    made = YtSessionFrame(&next, c->Current, c->ContactCount, frameStatus, now, report);
    if (made != 1) return NULL;
    *status = WdfIoQueueRetrieveNextRequest(c->Reads, &request);
    if (!NT_SUCCESS(*status)) return NULL;
    *status = WdfRequestRetrieveOutputBuffer(request, sizeof(report), &buffer, NULL);
    if (NT_SUCCESS(*status)) {
        RtlCopyMemory(buffer, report, sizeof(report));
        c->Session = next; *bytes = sizeof(report);
    }
    return request;
}
static void Deliver(DEVICE_CONTEXT *c) {
    WDFREQUEST request;
    NTSTATUS status;
    ULONG_PTR bytes;
    WdfWaitLockAcquire(c->Lock, NULL);
    if (!InterlockedCompareExchange(&c->Ready, 0, 0) || Stopped(c)) {
        WdfWaitLockRelease(c->Lock); return;
    }
    request = PrepareReport(c, &status, &bytes);
    WdfWaitLockRelease(c->Lock);
    if (request) WdfRequestCompleteWithInformation(request, status, bytes);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING registry) {
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, DeviceAdd);
    config.DriverPoolTag = 'HnuY';
    return WdfDriverCreate(driver, registry, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}
NTSTATUS DeviceAdd(WDFDRIVER driver, PWDFDEVICE_INIT init) {
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attrs;
    WDF_IO_QUEUE_CONFIG queue;
    WDFDEVICE device;
    DEVICE_CONTEXT *c;
    NTSTATUS status;
    UNREFERENCED_PARAMETER(driver);
    WdfDeviceInitSetPowerPolicyOwnership(init, FALSE);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = PrepareHardware; pnp.EvtDeviceReleaseHardware = ReleaseHardware;
    pnp.EvtDeviceD0Entry = D0Entry; pnp.EvtDeviceD0Exit = D0Exit;
    pnp.EvtDeviceSurpriseRemoval = SurpriseRemoval;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &pnp);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attrs, DEVICE_CONTEXT);
    attrs.ExecutionLevel = WdfExecutionLevelPassive;
    attrs.SynchronizationScope = WdfSynchronizationScopeNone;
    status = WdfDeviceCreate(&init, &attrs, &device);
    if (!NT_SUCCESS(status)) return status;
    c = GetContext(device); c->Device = device;
    c->Descriptor.bLength = sizeof(HID_DESCRIPTOR);
    c->Descriptor.bDescriptorType = HID_HID_DESCRIPTOR_TYPE; c->Descriptor.bcdHID = HID_REVISION;
    c->Descriptor.bNumDescriptors = 1;
    c->Descriptor.DescriptorList[0].bReportType = HID_REPORT_DESCRIPTOR_TYPE;
    c->Descriptor.DescriptorList[0].wReportLength = (USHORT)YtTouchReportDescriptorBytes;
    WDF_OBJECT_ATTRIBUTES_INIT(&attrs); attrs.ParentObject = device;
    status = WdfWaitLockCreate(&attrs, &c->Lock);
    if (!NT_SUCCESS(status)) return status;
    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&queue, WdfIoQueueDispatchParallel);
    queue.PowerManaged = WdfFalse; queue.EvtIoInternalDeviceControl = HidIoctl;
    status = WdfIoQueueCreate(device, &queue, WDF_NO_OBJECT_ATTRIBUTES, WDF_NO_HANDLE);
    if (!NT_SUCCESS(status)) return status;
    WDF_IO_QUEUE_CONFIG_INIT(&queue, WdfIoQueueDispatchManual); queue.PowerManaged = WdfFalse;
    return WdfIoQueueCreate(device, &queue, WDF_NO_OBJECT_ATTRIBUTES, &c->Reads);
}
NTSTATUS PrepareHardware(WDFDEVICE device, WDFCMRESLIST raw, WDFCMRESLIST translated) {
    DEVICE_CONTEXT *c = GetContext(device);
    ULONG count = WdfCmResourceListGetCount(translated), i, memories = 0;
    PHYSICAL_ADDRESS address = {0};
    YT_OPS ops = {0};
    WDFKEY key;
    DECLARE_CONST_UNICODE_STRING(rotation, L"TouchRotation");
    if (c->Gpio || WdfCmResourceListGetCount(raw) != count) return STATUS_DEVICE_CONFIGURATION_ERROR;
    for (i = 0; i < count; ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR r = WdfCmResourceListGetDescriptor(raw, i);
        PCM_PARTIAL_RESOURCE_DESCRIPTOR t = WdfCmResourceListGetDescriptor(translated, i);
        if (!r || !t) return STATUS_DEVICE_CONFIGURATION_ERROR;
        if (t->Type != CmResourceTypeMemory) continue;
        ++memories;
        if (r->Type != CmResourceTypeMemory || r->u.Memory.Start.QuadPart != GPIO_ADDRESS ||
            t->u.Memory.Start.QuadPart != GPIO_ADDRESS || r->u.Memory.Length != YT_GPIO_BYTES ||
            t->u.Memory.Length != YT_GPIO_BYTES || r->ShareDisposition != CmResourceShareDeviceExclusive ||
            t->ShareDisposition != CmResourceShareDeviceExclusive) return STATUS_DEVICE_CONFIGURATION_ERROR;
        address = t->u.Memory.Start;
    }
    if (memories != 1) return STATUS_DEVICE_CONFIGURATION_ERROR;
    (void)KeQueryPerformanceCounter(&c->Frequency);
    if (c->Frequency.QuadPart < 100000 || c->Frequency.QuadPart > 1000000000) return STATUS_NOT_SUPPORTED;
    c->Gpio = MmMapIoSpaceEx(address, YT_GPIO_BYTES, PAGE_READWRITE | PAGE_NOCACHE);
    if (!c->Gpio) return STATUS_INSUFFICIENT_RESOURCES;
    ops.User = c; ops.Read32 = Read32; ops.Write32 = Write32; ops.NowNs = NowNs;
    ops.DelayNs = DelayNs; ops.Cancelled = Stopped;
    if (YtInitialize(&c->Core, &ops, 100000) != YT_OK) {
        MmUnmapIoSpace(c->Gpio, YT_GPIO_BYTES); c->Gpio = NULL;
        return STATUS_INVALID_PARAMETER;
    }
    c->Rotation = 0;
    if (NT_SUCCESS(WdfDeviceOpenRegistryKey(device, PLUGPLAY_REGKEY_DEVICE, KEY_QUERY_VALUE,
                                            WDF_NO_OBJECT_ATTRIBUTES, &key))) {
        ULONG value = 0;
        if (NT_SUCCESS(WdfRegistryQueryULong(key, &rotation, &value)) && value == 180) c->Rotation = 180;
        WdfRegistryClose(key);
    }
    return STATUS_SUCCESS;
}
NTSTATUS D0Entry(WDFDEVICE device, WDF_POWER_DEVICE_STATE previous) {
    DEVICE_CONTEXT *c = GetContext(device);
    YT_FW_CORE_ADAPTER adapter;
    YT_FW_BUS bus;
    uint8_t id[6];
    int result;
    NTSTATUS status;
    OBJECT_ATTRIBUTES attributes;
    UNREFERENCED_PARAMETER(previous);
    if (!c->Gpio || InterlockedCompareExchange(&c->Removed, 0, 0)) return STATUS_DEVICE_REMOVED;
    InterlockedExchange(&c->Stop, 0); InterlockedExchange(&c->ClockFault, 0);
    result = YtPreparePins(&c->Core, 1);
    if (result == YT_OK) result = YtCalibrateIdentity(&c->Core, 962, id);
    adapter.Core = &c->Core; adapter.SleepUser = c; adapter.SleepMs = SleepMs; adapter.StartupPermission = 1;
    if (result == YT_OK) result = YtFirmwareBusFromCore(&bus, &adapter);
    if (result == YT_OK) result = YtStartFirmware(&c->Startup, &bus, kNvtFw01, sizeof(kNvtFw01), 0x0d, 1);
    if (result == YT_OK) result = YtSessionInitialize(&c->Session, &c->Startup.Info, c->Rotation, 100);
    LOG("startup=%d stage=%u attempt=%u state=%02x fw=%u raw=%u,%u rate=%u align=%u\n",
        result, c->Startup.Stage, c->Startup.Attempt, c->Startup.ResetState,
        c->Startup.Info.Version, c->Startup.Info.MaxX, c->Startup.Info.MaxY,
        c->Core.MeasuredKhz, c->Core.Alignment);
    if (result != YT_OK) {
        (void)YtRestorePins(&c->Core); return NtStatus(result);
    }
    c->FrameStatus = YT_BAD_FRAME; c->ContactCount = 0; c->LastValidNs = NowNs(c);
    WdfIoQueueStart(c->Reads); InterlockedExchange(&c->Ready, 1);
    InitializeObjectAttributes(&attributes, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    status = PsCreateSystemThread(&c->PollThread, THREAD_ALL_ACCESS, &attributes,
                                  NULL, NULL, PollThread, c);
    if (!NT_SUCCESS(status)) {
        InterlockedExchange(&c->Ready, 0); (void)YtRestorePins(&c->Core);
        return status;
    }
    return STATUS_SUCCESS;
}
void PollThread(PVOID context) {
    DEVICE_CONTEXT *c = context;
    uint8_t frame[YT_FRAME_BYTES];
    while (!Stopped(c)) {
        WdfWaitLockAcquire(c->Lock, NULL);
        if (Stopped(c)) { WdfWaitLockRelease(c->Lock); break; }
        c->FrameStatus = YtReadFrame(&c->Core, frame, c->Current, &c->ContactCount);
        if (c->FrameStatus == YT_OK) {
            size_t i;
            for (i = 0; i < c->ContactCount; ++i) {
                if (c->Current[i].X >= c->Session.MaxX || c->Current[i].Y >= c->Session.MaxY) {
                    c->FrameStatus = YT_BAD_FRAME; c->ContactCount = 0; break;
                }
            }
            if (c->FrameStatus == YT_OK) c->LastValidNs = NowNs(c);
        }
        WdfWaitLockRelease(c->Lock);
        Deliver(c); SleepMs(c, 8);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}
static void StopDevice(DEVICE_CONTEXT *c) {
    uint8_t release[YT_HID_REPORT_BYTES];
    WDFREQUEST request = NULL;
    NTSTATUS status = STATUS_SUCCESS;
    ULONG_PTR bytes = 0;
    PVOID buffer;
    InterlockedExchange(&c->Stop, 1);
    if (c->PollThread) {
        (void)ZwWaitForSingleObject(c->PollThread, FALSE, NULL);
        (void)ZwClose(c->PollThread); c->PollThread = NULL;
    }
    WdfWaitLockAcquire(c->Lock, NULL);
    if (c->Session.Initialized && YtSessionRelease(&c->Session, NowNs(c), release) == 1 &&
        NT_SUCCESS(WdfIoQueueRetrieveNextRequest(c->Reads, &request))) {
        status = WdfRequestRetrieveOutputBuffer(request, sizeof(release), &buffer, NULL);
        if (NT_SUCCESS(status)) { RtlCopyMemory(buffer, release, sizeof(release)); bytes = sizeof(release); }
    }
    InterlockedExchange(&c->Ready, 0);
    if (c->Gpio && !InterlockedCompareExchange(&c->Removed, 0, 0)) {
        int restored = YtRestorePins(&c->Core);
        if (restored != YT_OK) LOG("pin restore failed=%d\n", restored);
    }
    WdfWaitLockRelease(c->Lock);
    if (request) WdfRequestCompleteWithInformation(request, status, bytes);
    WdfIoQueuePurgeSynchronously(c->Reads);
}
NTSTATUS D0Exit(WDFDEVICE device, WDF_POWER_DEVICE_STATE target) {
    UNREFERENCED_PARAMETER(target); StopDevice(GetContext(device)); return STATUS_SUCCESS;
}
void SurpriseRemoval(WDFDEVICE device) {
    DEVICE_CONTEXT *c = GetContext(device); InterlockedExchange(&c->Removed, 1); StopDevice(c);
}
NTSTATUS ReleaseHardware(WDFDEVICE device, WDFCMRESLIST resources) {
    DEVICE_CONTEXT *c = GetContext(device);
    UNREFERENCED_PARAMETER(resources); StopDevice(c);
    if (c->Gpio) { MmUnmapIoSpace(c->Gpio, YT_GPIO_BYTES); c->Gpio = NULL; }
    return STATUS_SUCCESS;
}
static NTSTATUS CopyOutput(WDFREQUEST request, const void *data, size_t bytes) {
    PVOID out;
    NTSTATUS status = WdfRequestRetrieveOutputBuffer(request, bytes, &out, NULL);
    if (NT_SUCCESS(status)) { RtlCopyMemory(out, data, bytes); WdfRequestSetInformation(request, bytes); }
    return status;
}
void HidIoctl(WDFQUEUE queue, WDFREQUEST request, size_t outputBytes, size_t inputBytes, ULONG code) {
    DEVICE_CONTEXT *c = GetContext(WdfIoQueueGetDevice(queue));
    NTSTATUS status = STATUS_NOT_SUPPORTED;
    UNREFERENCED_PARAMETER(outputBytes); UNREFERENCED_PARAMETER(inputBytes);
    if (WdfRequestGetRequestorMode(request) != KernelMode) {
        WdfRequestComplete(request, STATUS_ACCESS_DENIED); return;
    }
    switch (code) {
    case IOCTL_HID_GET_DEVICE_DESCRIPTOR:
        status = CopyOutput(request, &c->Descriptor, sizeof(c->Descriptor)); break;
    case IOCTL_HID_GET_REPORT_DESCRIPTOR:
        status = CopyOutput(request, YtTouchReportDescriptor, YtTouchReportDescriptorBytes); break;
    case IOCTL_HID_GET_DEVICE_ATTRIBUTES: {
        HID_DEVICE_ATTRIBUTES attributes = {0};
        attributes.Size = sizeof(attributes); attributes.VendorID = 0xffff;
        attributes.ProductID = 0x3652; attributes.VersionNumber = 0x0100;
        status = CopyOutput(request, &attributes, sizeof(attributes)); break;
    }
    case IOCTL_HID_READ_REPORT:
        if (!InterlockedCompareExchange(&c->Ready, 0, 0) || Stopped(c)) { status = STATUS_DEVICE_NOT_READY; break; }
        status = WdfRequestForwardToIoQueue(request, c->Reads);
        // Only the dedicated poll thread completes ordinary input reports.
        if (NT_SUCCESS(status)) return;
        break;
    case IOCTL_HID_GET_FEATURE: {
        PHID_XFER_PACKET packet = (PHID_XFER_PACKET)WdfRequestWdmGetIrp(request)->UserBuffer;
        if (outputBytes < sizeof(HID_XFER_PACKET) || !packet || !packet->reportBuffer ||
            packet->reportId != YT_HID_CAPS_REPORT_ID || packet->reportBufferLen < 2) {
            status = STATUS_INVALID_PARAMETER; break;
        }
        packet->reportBuffer[0] = YT_HID_CAPS_REPORT_ID; packet->reportBuffer[1] = YT_HID_CONTACTS;
        WdfRequestSetInformation(request, 2); status = STATUS_SUCCESS; break;
    }
    case IOCTL_HID_GET_STRING: {
        PIO_STACK_LOCATION stack = IoGetCurrentIrpStackLocation(WdfRequestWdmGetIrp(request));
        ULONG_PTR id = (ULONG_PTR)stack->Parameters.DeviceIoControl.Type3InputBuffer & 0xffffu;
        static const WCHAR manufacturer[] = L"yunluo";
        static const WCHAR product[] = L"NT36523 Touchscreen";
        static const WCHAR serial[] = L"YUNLUO-L83";
        if (id == HID_STRING_ID_IMANUFACTURER) status = CopyOutput(request, manufacturer, sizeof(manufacturer));
        else if (id == HID_STRING_ID_IPRODUCT) status = CopyOutput(request, product, sizeof(product));
        else if (id == HID_STRING_ID_ISERIALNUMBER) status = CopyOutput(request, serial, sizeof(serial));
        else status = STATUS_INVALID_PARAMETER;
        break;
    }
    default: break;
    }
    WdfRequestComplete(request, status);
}
