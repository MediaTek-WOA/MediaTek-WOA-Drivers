// SPDX-License-Identifier: BSD-2-Clause-Patent
// ACPI\YBAT0001 only. All hardware work runs on a passive, nonperiodic timer.
#include <ntddk.h>
// Clang emits the const context descriptor read-only, unlike the MSVC default.
#define WDF_TYPE_DEFAULT_SECTION_NAME ".rdata$wdf"
#include <wdf.h>
#include <batclass.h>
#include "../keys/yunluo_fg.h"

static unsigned rd8(PUCHAR p) { return READ_REGISTER_UCHAR(p); }
static unsigned rd16(PUCHAR p) { return READ_REGISTER_USHORT((PUSHORT)p); }
static unsigned rd32(PUCHAR p) { return READ_REGISTER_ULONG((PULONG)p); }
static void wr8(PUCHAR p, unsigned v) { WRITE_REGISTER_UCHAR(p,(UCHAR)v); }
static void wr16(PUCHAR p, unsigned v) { WRITE_REGISTER_USHORT((PUSHORT)p,(USHORT)v); }
static void wr32(PUCHAR p, unsigned v) { WRITE_REGISTER_ULONG((PULONG)p,v); }
static void delay_us(unsigned n) { KeStallExecutionProcessor(n); }
#include "bus.h"
#include "power.h"

static const struct { ULONG base, size; } bars[]={
    {0x11017000,4096},{0x11e00000,4096},{0x1101b000,4096},{0x11e02000,4096},
    {0x100000b0,4},{0x10001080,0x14}
};

typedef struct {
    PUCHAR map[RTL_NUMBER_OF(bars)];
    YP_BUS bq,cc;
    YP_STATE state;
    WDFTIMER timer;
    PVOID batt;
    EX_RUNDOWN_REF io;
    KSPIN_LOCK lock;
    BOOLEAN active, armed, valid;
    BATTERY_NOTIFY watch;
    BATTERY_STATUS latest;
    ULONG tag, errors;
} YP_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(YP_CONTEXT, GetContext)

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD AddDevice;
static EVT_WDF_OBJECT_CONTEXT_CLEANUP Cleanup;
static EVT_WDF_DEVICE_PREPARE_HARDWARE Prepare;
static EVT_WDF_DEVICE_RELEASE_HARDWARE Release;
static EVT_WDF_DEVICE_D0_ENTRY Enter;
static EVT_WDF_DEVICE_D0_EXIT Leave;
static EVT_WDF_TIMER Poll;
static EVT_WDFDEVICE_WDM_IRP_PREPROCESS Ioctl;

// A transient, kernel-only connection to YBTN. Never hold a handle across a
// sample or wait for YBTN to enter D0. Absence leaves the voltage estimator.
static void Gauge(WDFDEVICE dev, YUNLUO_FG_SNAPSHOT *fg)
{
    PWSTR names=NULL;
    PFILE_OBJECT file=NULL;
    PDEVICE_OBJECT target;
    WDFIOTARGET io;
    UNICODE_STRING name;
    YUNLUO_FG_SNAPSHOT data={0};
    ULONG_PTR bytes=0;
    if (!NT_SUCCESS(IoGetDeviceInterfaces(&GUID_YUNLUO_FG,NULL,0,&names))) return;
    RtlInitUnicodeString(&name,names);
    NTSTATUS status=name.Length ? IoGetDeviceObjectPointer(&name,FILE_READ_DATA,&file,&target)
                                : STATUS_NO_SUCH_DEVICE;
    ExFreePool(names);
    if (!NT_SUCCESS(status)) return;
    if (NT_SUCCESS(WdfIoTargetCreate(dev,WDF_NO_OBJECT_ATTRIBUTES,&io))) {
        WDF_IO_TARGET_OPEN_PARAMS op;
        WDF_IO_TARGET_OPEN_PARAMS_INIT_EXISTING_DEVICE(&op,target);
        op.TargetFileObject=file;
        if (NT_SUCCESS(WdfIoTargetOpen(io,&op))) {
            WDF_MEMORY_DESCRIPTOR mem;
            WDF_REQUEST_SEND_OPTIONS options;
            WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&mem,&data,sizeof(data));
            WDF_REQUEST_SEND_OPTIONS_INIT(&options,WDF_REQUEST_SEND_OPTION_SYNCHRONOUS);
            WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&options,WDF_REL_TIMEOUT_IN_MS(100));
            status=WdfIoTargetSendInternalIoctlSynchronously(io,NULL,IOCTL_YUNLUO_FG_SNAPSHOT,
                                                           NULL,&mem,&options,&bytes);
            if (status==STATUS_SUCCESS && bytes==sizeof(data) && (data.Valid&YFG_INFO)) *fg=data;
            WdfIoTargetClose(io);
        }
        WdfObjectDelete(io);
    }
    ObDereferenceObject(file);
}

static void Poll(WDFTIMER timer)
{
    WDFDEVICE dev=(WDFDEVICE)WdfTimerGetParentObject(timer);
    YP_CONTEXT *c=GetContext(dev);
    YUNLUO_FG_SNAPSHOT fg={0};
    YP_SAMPLE a={0};
    BATTERY_STATUS next={0};
    KIRQL irql;
    BOOLEAN signal=FALSE;
    int source=0, ok=0, failed=c->state.write_failed;
    DbgPrintEx(DPFLTR_IHVDRIVER_ID,DPFLTR_INFO_LEVEL,"YBAT: All battery polls started by woaphone - rain.buyaowole\n");
    Gauge(dev,&fg);
    int absent=(fg.Valid&YFG_INFO) && (fg.Baton&2);
    if (!absent && yp_begin(&c->cc)) {
        source=yp_source(&c->cc);
        yp_end(&c->cc);
    }
    if (!absent && yp_begin(&c->bq)) {
        ok=yp_charger(&c->bq,&c->state,&a,source,&fg);
        yp_end(&c->bq);
    }
    if (!failed && c->state.write_failed)
        DbgPrintEx(DPFLTR_IHVDRIVER_ID,DPFLTR_ERROR_LEVEL,"YBAT: BQ write unconfirmed, blocking writes\n");
    if (ok) ok=yp_estimate(&c->state,&a,&fg);
    if (ok) {
        next.Voltage=a.mv ? (ULONG)a.mv : BATTERY_UNKNOWN_VOLTAGE;
        next.Capacity=a.capacity;
        next.Rate=a.has_current && a.mv ? (LONG)(a.ma*a.mv/1000) : (LONG)BATTERY_UNKNOWN_RATE;
        if (a.online) next.PowerState|=BATTERY_POWER_ON_LINE;
        if (!a.online || (a.has_current && a.ma<0)) next.PowerState|=BATTERY_DISCHARGING;
        else if (a.charging) next.PowerState|=BATTERY_CHARGING;
        if (!a.capacity && (next.PowerState&BATTERY_DISCHARGING)) next.PowerState|=BATTERY_CRITICAL;
    }
    KeAcquireSpinLock(&c->lock,&irql);
    if (c->active) {
        if (ok) {
            c->errors=0;
            if (!c->valid) {
                if (!++c->tag) ++c->tag;
                signal=TRUE;
            }
            if (c->latest.PowerState!=next.PowerState ||
                (c->armed && (next.PowerState!=c->watch.PowerState ||
                 next.Capacity<c->watch.LowCapacity || next.Capacity>c->watch.HighCapacity))) signal=TRUE;
            c->latest=next;
            c->valid=TRUE;
        } else if (absent || ++c->errors>=3) {
            signal=c->valid;
            c->valid=FALSE;
            c->state.seeded=c->state.have_car=0;
        }
        if (signal) c->armed=FALSE;
        WdfTimerStart(timer,WDF_REL_TIMEOUT_IN_MS(ok ? 3000 : 1500));
    }
    KeReleaseSpinLock(&c->lock,irql);
    if (signal) BatteryClassStatusNotify(c->batt);
}

static NTSTATUS QueryTag(PVOID ctx, PULONG tag)
{
    YP_CONTEXT *c=ctx;
    KIRQL irql;
    KeAcquireSpinLock(&c->lock,&irql);
    *tag=c->valid ? c->tag : BATTERY_TAG_INVALID;
    KeReleaseSpinLock(&c->lock,irql);
    return *tag ? STATUS_SUCCESS : STATUS_NO_SUCH_DEVICE;
}

static NTSTATUS QueryStatus(PVOID ctx, ULONG tag, PBATTERY_STATUS out)
{
    YP_CONTEXT *c=ctx;
    KIRQL irql;
    KeAcquireSpinLock(&c->lock,&irql);
    NTSTATUS st=c->valid && tag==c->tag ? STATUS_SUCCESS : STATUS_NO_SUCH_DEVICE;
    if (NT_SUCCESS(st)) *out=c->latest;
    KeReleaseSpinLock(&c->lock,irql);
    return st;
}

static NTSTATUS QueryInfo(PVOID ctx, ULONG tag, BATTERY_QUERY_INFORMATION_LEVEL level,
                          LONG atRate, PVOID buf, ULONG size, PULONG used)
{
    static const WCHAR name[]=L"Redmi Pad (yunluo) Li-poly";
    static const WCHAR unique[]=L"YBAT0001-0";
    static const BATTERY_REPORTING_SCALE scale={YP_MWH/100,YP_MWH};
    BATTERY_INFORMATION info={0};
    BATTERY_STATUS sample;
    ULONG time=BATTERY_UNKNOWN_TIME;
    const void *data;
    *used=0;
    NTSTATUS st=QueryStatus(ctx,tag,&sample);
    if (!NT_SUCCESS(st)) return st;
    switch (level) {
    case BatteryInformation:
        info.Capabilities=BATTERY_SYSTEM_BATTERY;
        info.Technology=1;
        RtlCopyMemory(info.Chemistry,"LION",4);
        // Design estimate until a calibrated learned full capacity is available.
        info.DesignedCapacity=info.FullChargedCapacity=YP_MWH;
        info.DefaultAlert1=YP_MWH/20;
        info.DefaultAlert2=YP_MWH/10;
        data=&info; *used=sizeof(info); break;
    case BatteryGranularityInformation: data=&scale; *used=sizeof(scale); break;
    case BatteryDeviceName: data=name; *used=sizeof(name); break;
    case BatteryUniqueID: data=unique; *used=sizeof(unique); break;
    case BatteryEstimatedTime:
        if (!atRate) atRate=sample.Rate;
        if (atRate<0 && atRate!=(LONG)BATTERY_UNKNOWN_RATE)
            time=sample.Capacity*3600/(ULONG)(-atRate);
        data=&time; *used=sizeof(time); break;
    default: return STATUS_INVALID_DEVICE_REQUEST;
    }
    if (size<*used) return STATUS_BUFFER_TOO_SMALL;
    RtlCopyMemory(buf,data,*used);
    return STATUS_SUCCESS;
}

static NTSTATUS SetInfo(PVOID ctx, ULONG tag, BATTERY_SET_INFORMATION_LEVEL level, PVOID buf)
{
    (void)ctx; (void)tag; (void)level; (void)buf;
    return STATUS_NOT_SUPPORTED; // No force-charge/discharge capability advertised.
}

static NTSTATUS SetWatch(PVOID ctx, ULONG tag, PBATTERY_NOTIFY n)
{
    YP_CONTEXT *c=ctx;
    KIRQL irql;
    KeAcquireSpinLock(&c->lock,&irql);
    NTSTATUS st=c->valid && tag==c->tag ? STATUS_SUCCESS : STATUS_NO_SUCH_DEVICE;
    if (NT_SUCCESS(st)) { c->watch=*n; c->armed=TRUE; }
    KeReleaseSpinLock(&c->lock,irql);
    return st;
}

static NTSTATUS DisableWatch(PVOID ctx)
{
    YP_CONTEXT *c=ctx;
    KIRQL irql;
    KeAcquireSpinLock(&c->lock,&irql);
    c->armed=FALSE;
    KeReleaseSpinLock(&c->lock,irql);
    return STATUS_SUCCESS;
}

static NTSTATUS Ioctl(WDFDEVICE dev, PIRP irp)
{
    YP_CONTEXT *c=GetContext(dev);
    if (KeGetCurrentIrql()==PASSIVE_LEVEL && ExAcquireRundownProtection(&c->io)) {
        NTSTATUS st=c->batt ? BatteryClassIoctl(c->batt,irp) : STATUS_NOT_SUPPORTED;
        ExReleaseRundownProtection(&c->io);
        if (st!=STATUS_NOT_SUPPORTED) return st;
    }
    IoSkipCurrentIrpStackLocation(irp);
    return WdfDeviceWdmDispatchPreprocessedIrp(dev,irp);
}

static NTSTATUS Prepare(WDFDEVICE dev, WDFCMRESLIST raw, WDFCMRESLIST resources)
{
    (void)raw;
    YP_CONTEXT *c=GetContext(dev);
    for (ULONG i=0;i<WdfCmResourceListGetCount(resources);++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR d=WdfCmResourceListGetDescriptor(resources,i);
        if (!d || d->Type!=CmResourceTypeMemory) continue;
        for (ULONG j=0;j<RTL_NUMBER_OF(bars);++j) {
            if (d->u.Memory.Start.QuadPart!=bars[j].base) continue;
            if (c->map[j] || d->u.Memory.Length!=bars[j].size) return STATUS_DEVICE_CONFIGURATION_ERROR;
            ULONG access=j==4 ? PAGE_READONLY : PAGE_READWRITE;
            c->map[j]=MmMapIoSpaceEx(d->u.Memory.Start,bars[j].size,access|PAGE_NOCACHE);
            if (!c->map[j]) return STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    for (ULONG j=0;j<RTL_NUMBER_OF(bars);++j)
        if (!c->map[j]) return STATUS_DEVICE_CONFIGURATION_ERROR;
    c->bq=(YP_BUS){c->map[0],c->map[2],c->map[4],c->map[5],2,0x6a,0};
    c->cc=(YP_BUS){c->map[1],c->map[3],c->map[4],c->map[5],1,0x60,0};
    RtlZeroMemory(&c->state,sizeof(c->state));
    return STATUS_SUCCESS;
}

static NTSTATUS Release(WDFDEVICE dev, WDFCMRESLIST resources)
{
    (void)resources;
    YP_CONTEXT *c=GetContext(dev);
    for (ULONG i=0;i<RTL_NUMBER_OF(bars);++i) {
        if (c->map[i]) MmUnmapIoSpace(c->map[i],bars[i].size);
        c->map[i]=NULL;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS Enter(WDFDEVICE dev, WDF_POWER_DEVICE_STATE previous)
{
    (void)previous;
    YP_CONTEXT *c=GetContext(dev);
    c->state.shot=c->state.have_car=0;
    c->active=TRUE;
    WdfTimerStart(c->timer,WDF_REL_TIMEOUT_IN_MS(10));
    return STATUS_SUCCESS;
}

static NTSTATUS Leave(WDFDEVICE dev, WDF_POWER_DEVICE_STATE target)
{
    (void)target;
    YP_CONTEXT *c=GetContext(dev);
    KIRQL irql;
    KeAcquireSpinLock(&c->lock,&irql);
    c->active=FALSE;
    KeReleaseSpinLock(&c->lock,irql);
    WdfTimerStop(c->timer,TRUE);
    return STATUS_SUCCESS;
}

static void Cleanup(WDFOBJECT object)
{
    YP_CONTEXT *c=GetContext((WDFDEVICE)object);
    ExWaitForRundownProtectionRelease(&c->io);
    if (c->batt) BatteryClassUnload(c->batt);
}

static NTSTATUS AddDevice(WDFDRIVER driver, PWDFDEVICE_INIT init)
{
    (void)driver;
    WDF_PNPPOWER_EVENT_CALLBACKS cb;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&cb);
    cb.EvtDevicePrepareHardware=Prepare;
    cb.EvtDeviceReleaseHardware=Release;
    cb.EvtDeviceD0Entry=Enter;
    cb.EvtDeviceD0Exit=Leave;
    WdfDeviceInitSetPnpPowerEventCallbacks(init,&cb);
    WdfDeviceInitSetDeviceType(init,FILE_DEVICE_BATTERY);
    NTSTATUS st=WdfDeviceInitAssignWdmIrpPreprocessCallback(init,Ioctl,IRP_MJ_DEVICE_CONTROL,NULL,0);
    if (!NT_SUCCESS(st)) return st;
    WDF_OBJECT_ATTRIBUTES attr;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr,YP_CONTEXT);
    attr.ExecutionLevel=WdfExecutionLevelPassive;
    attr.EvtCleanupCallback=Cleanup;
    WDFDEVICE dev;
    st=WdfDeviceCreate(&init,&attr,&dev);
    if (!NT_SUCCESS(st)) return st;
    YP_CONTEXT *c=GetContext(dev);
    KeInitializeSpinLock(&c->lock);
    ExInitializeRundownProtection(&c->io);
    WDF_TIMER_CONFIG cfg;
    WDF_TIMER_CONFIG_INIT(&cfg,Poll);
    cfg.AutomaticSerialization=FALSE;
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ExecutionLevel=WdfExecutionLevelPassive;
    attr.ParentObject=dev;
    st=WdfTimerCreate(&cfg,&attr,&c->timer);
    if (!NT_SUCCESS(st)) return st;
    BATTERY_MINIPORT_INFO mi={0};
    mi.MajorVersion=BATTERY_CLASS_MAJOR_VERSION;
    mi.MinorVersion=BATTERY_CLASS_MINOR_VERSION;
    mi.Context=c;
    mi.Pdo=WdfDeviceWdmGetPhysicalDevice(dev);
    mi.QueryTag=QueryTag;
    mi.QueryInformation=QueryInfo;
    mi.SetInformation=SetInfo;
    mi.QueryStatus=QueryStatus;
    mi.SetStatusNotify=SetWatch;
    mi.DisableStatusNotify=DisableWatch;
    return BatteryClassInitializeDevice(&mi,&c->batt);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING path)
{
    WDF_DRIVER_CONFIG cfg;
    WDF_DRIVER_CONFIG_INIT(&cfg,AddDevice);
    return WdfDriverCreate(driver,path,WDF_NO_OBJECT_ATTRIBUTES,&cfg,WDF_NO_HANDLE);
}
