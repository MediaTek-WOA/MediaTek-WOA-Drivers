// SPDX-License-Identifier: BSD-2-Clause-Patent
// Redmi Pad (yunluo) MT6789 I2C3 / I2C7, KMDF 1.15 + SpbCx 1.1.
// ACPI YUNI0001, integer _UID 3 or 7. _CRS is exactly the ordered RW ranges
// in yi_layout, no IRQ or DMA. Before OS handoff and on resume, firmware must
// ensure TOP_I2C_SEL (26M, MAINPLL/32 or UNIVPLL/20), IFRAO_I2C_PSEUDO and
// IMPC[0] for I2C3 are on and retained. ICLK() reports this handoff per D0.
// Only I2C7 owns a runtime gate: IMPN STA/CLR/SET bit 0 at 0x11f01e00.
#include <ntddk.h>
// These are non-shared, const WDF context descriptors. Clang would otherwise
// emit a second, read-only .data section alongside the writable WDF bind data.
#define WDF_TYPE_DEFAULT_SECTION_NAME ".rdata$yi"
#include <wdf.h>
#include <spbcx.h>
#include <reshub.h>
#include <acpiioct.h>
#include <stdint.h>

static uint8_t yi_rd8(uint8_t *p) { return READ_REGISTER_UCHAR(p); }
static unsigned yi_rd16(uint8_t *p) { return READ_REGISTER_USHORT((PUSHORT)p); }
static unsigned yi_rd32(uint8_t *p) { return READ_REGISTER_ULONG((PULONG)p); }
static void yi_wr8(uint8_t *p, uint8_t v) { WRITE_REGISTER_UCHAR(p, v); }
static void yi_wr16(uint8_t *p, unsigned v) { WRITE_REGISTER_USHORT((PUSHORT)p, (USHORT)v); }
static void yi_wr32(uint8_t *p, unsigned v) { WRITE_REGISTER_ULONG((PULONG)p, v); }
static void yi_stall(unsigned us) { KeStallExecutionProcessor(us); }
static int yi_cancelled(void *request) { return WdfRequestIsCanceled((WDFREQUEST)request); }

static uint64_t yi_now_us(void)
{
    ULONG64 stamp;
    return KeQueryInterruptTimePrecise(&stamp) / 10;
}

static void yi_sleep(void)
{
    LARGE_INTEGER delay;
    delay.QuadPart = -1000; // relative, 100 us; scheduling can round this up
    KeDelayExecutionThread(KernelMode, FALSE, &delay);
}

#include "controller.h"

C_ASSERT(sizeof(PNP_SERIAL_BUS_DESCRIPTOR) == 12);
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(YI_BUS, GetBus)
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(YI_TARGET, GetTarget)

DRIVER_INITIALIZE DriverEntry;
static EVT_WDF_DRIVER_DEVICE_ADD AddDevice;
static EVT_WDF_DEVICE_PREPARE_HARDWARE PrepareHardware;
static EVT_WDF_DEVICE_RELEASE_HARDWARE ReleaseHardware;
static EVT_WDF_DEVICE_D0_ENTRY EnterD0;
static EVT_WDF_DEVICE_D0_EXIT ExitD0;
static EVT_SPB_TARGET_CONNECT Connect;
static EVT_SPB_TARGET_DISCONNECT Disconnect;
static EVT_SPB_CONTROLLER_READ Read;
static EVT_SPB_CONTROLLER_WRITE Write;
static EVT_SPB_CONTROLLER_SEQUENCE Sequence;

static NTSTATUS BusStatus(YI_RESULT result)
{
    switch (result) {
    case YiOk:          return STATUS_SUCCESS;
    case YiInvalid:     return STATUS_INVALID_PARAMETER;
    case YiOffline:     return STATUS_DEVICE_NOT_READY;
    case YiBusy:        return STATUS_DEVICE_BUSY;
    case YiNack:        return STATUS_NO_SUCH_DEVICE;
    case YiArbitration: return STATUS_DEVICE_PROTOCOL_ERROR;
    case YiTimeout:     return STATUS_IO_TIMEOUT;
    case YiCancelled:   return STATUS_CANCELLED;
    default:            return STATUS_DEVICE_HARDWARE_ERROR;
    }
}

// Integer-only ACPI contract. ICLK() returns zero unless the platform has
// handed over an idle, exclusive bus with stable parent clocks and pins and
// (for I2C3) IMPC[0] already ungated. It returns the input rate, NOT SCL Hz.
// Neither this driver nor AML should remap YBAT's clock resources.
static NTSTATUS AcpiInteger(WDFDEVICE device, const char name[4], ULONG *value)
{
    ACPI_EVAL_INPUT_BUFFER_V1 input = {0};
    union {
        ACPI_EVAL_OUTPUT_BUFFER_V1 output;
        UCHAR bytes[sizeof(ACPI_EVAL_OUTPUT_BUFFER_V1) + sizeof(ULONG)];
    } reply = {0};
    WDF_MEMORY_DESCRIPTOR in, out;
    WDF_REQUEST_SEND_OPTIONS options;
    ULONG_PTR count = 0;
    input.Signature = ACPI_EVAL_INPUT_BUFFER_SIGNATURE_V1;
    RtlCopyMemory(input.MethodName, name, 4);
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&in, &input, sizeof(input));
    WDF_MEMORY_DESCRIPTOR_INIT_BUFFER(&out, &reply, sizeof(reply));
    WDF_REQUEST_SEND_OPTIONS_INIT(&options, WDF_REQUEST_SEND_OPTION_SYNCHRONOUS);
    WDF_REQUEST_SEND_OPTIONS_SET_TIMEOUT(&options, WDF_REL_TIMEOUT_IN_SEC(1));
    NTSTATUS status = WdfIoTargetSendIoctlSynchronously(WdfDeviceGetIoTarget(device),
        NULL, IOCTL_ACPI_EVAL_METHOD_V1, &in, &out, &options, &count);
    if (!NT_SUCCESS(status)) return status;
    const ACPI_EVAL_OUTPUT_BUFFER_V1 *r = &reply.output;
    const ACPI_METHOD_ARGUMENT_V1 *arg = r->Argument;
    if (count < sizeof(*r) || count > sizeof(reply) ||
        r->Signature != ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE_V1 ||
        r->Length > count || r->Length < sizeof(*r) || r->Count != 1 ||
        arg->Type != ACPI_METHOD_ARGUMENT_INTEGER ||
        (arg->DataLength != 4 && arg->DataLength != 8) ||
        r->Length < sizeof(*r) - sizeof(ULONG) + arg->DataLength)
        return STATUS_ACPI_INVALID_DATA;
    ULONGLONG number = 0;
    RtlCopyMemory(&number, reply.bytes + sizeof(*r) - sizeof(ULONG), arg->DataLength);
    if (number > MAXULONG) return STATUS_ACPI_INVALID_DATA;
    *value = (ULONG)number;
    return STATUS_SUCCESS;
}

static int ExclusiveMemory(PCM_PARTIAL_RESOURCE_DESCRIPTOR d)
{
    return d && d->Type == CmResourceTypeMemory &&
           d->ShareDisposition == CmResourceShareDeviceExclusive &&
           !(d->Flags & (CM_RESOURCE_MEMORY_WRITEABILITY_MASK | CM_RESOURCE_MEMORY_LARGE |
                         CM_RESOURCE_MEMORY_CACHEABLE | CM_RESOURCE_MEMORY_PREFETCHABLE)) &&
           d->u.Memory.Length != 0;
}

static NTSTATUS PrepareHardware(WDFDEVICE device, WDFCMRESLIST raw, WDFCMRESLIST translated)
{
    YI_BUS *bus = GetBus(device);
    ULONG uid;
    NTSTATUS status = AcpiInteger(device, "_UID", &uid);
    if (!NT_SUCCESS(status)) return status;
    ULONG count = WdfCmResourceListGetCount(translated);
    if (!count || count > 2 || WdfCmResourceListGetCount(raw) != count)
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    PHYSICAL_ADDRESS pa[2] = {0};
    ULONG size[2] = {0};
    for (ULONG i = 0; i < count; ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR r = WdfCmResourceListGetDescriptor(raw, i);
        PCM_PARTIAL_RESOURCE_DESCRIPTOR t = WdfCmResourceListGetDescriptor(translated, i);
        if (!ExclusiveMemory(r) || !ExclusiveMemory(t) ||
            r->u.Memory.Start.QuadPart != t->u.Memory.Start.QuadPart ||
            r->u.Memory.Length != t->u.Memory.Length) return STATUS_DEVICE_CONFIGURATION_ERROR;
        pa[i] = t->u.Memory.Start;
        size[i] = t->u.Memory.Length;
    }
    if (!yi_layout(uid, pa[0].QuadPart, size[0], pa[1].QuadPart, size[1]))
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    // Map only the exact translated descriptors, and only after all checks.
    bus->ctl = MmMapIoSpaceEx(pa[0], size[0], PAGE_READWRITE | PAGE_NOCACHE);
    if (!bus->ctl) return STATUS_INSUFFICIENT_RESOURCES;
    if (count == 2) {
        bus->gate = MmMapIoSpaceEx(pa[1], size[1], PAGE_READWRITE | PAGE_NOCACHE);
        if (!bus->gate) {
            MmUnmapIoSpace(bus->ctl, size[0]);
            bus->ctl = NULL;
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS ReleaseHardware(WDFDEVICE device, WDFCMRESLIST translated)
{
    UNREFERENCED_PARAMETER(translated);
    YI_BUS *bus = GetBus(device);
    if (bus->gate) MmUnmapIoSpace(bus->gate, YI_GATE_SIZE);
    if (bus->ctl) MmUnmapIoSpace(bus->ctl, YI_CTL_SIZE);
    RtlZeroMemory(bus, sizeof(*bus));
    return STATUS_SUCCESS;
}

static NTSTATUS EnterD0(WDFDEVICE device, WDF_POWER_DEVICE_STATE previous)
{
    UNREFERENCED_PARAMETER(previous);
    ULONG hz;
    NTSTATUS status = AcpiInteger(device, "ICLK", &hz);
    if (!NT_SUCCESS(status)) return status;
    return BusStatus(yi_power_up(GetBus(device), hz));
}

static NTSTATUS ExitD0(WDFDEVICE device, WDF_POWER_DEVICE_STATE next)
{
    UNREFERENCED_PARAMETER(next);
    // The sequential power-managed controller queue has drained by now.
    yi_power_down(GetBus(device));
    return STATUS_SUCCESS;
}

static NTSTATUS NTAPI Connect(WDFDEVICE device, SPBTARGET target)
{
    UNREFERENCED_PARAMETER(device);
    SPB_CONNECTION_PARAMETERS p;
    SPB_CONNECTION_PARAMETERS_INIT(&p);
    SpbTargetGetConnectionParameters(target, &p);
    PRH_QUERY_CONNECTION_PROPERTIES_OUTPUT_BUFFER rh = p.ConnectionParameters;
    if (!rh || rh->Version != RH_QUERY_CONNECTION_PROPERTIES_OUTPUT_VERSION ||
        !yi_target(rh->ConnectionProperties, rh->PropertiesLength, GetTarget(target)))
        return STATUS_NOT_SUPPORTED;
    return STATUS_SUCCESS;
}

static VOID NTAPI Disconnect(WDFDEVICE device, SPBTARGET target)
{
    UNREFERENCED_PARAMETER(device);
    RtlZeroMemory(GetTarget(target), sizeof(YI_TARGET));
}

static NTSTATUS Capture(SPBREQUEST request, SPB_REQUEST_TYPE type, size_t length,
                        ULONG count, YI_TRANSFER *x)
{
    SPB_REQUEST_PARAMETERS p;
    SPB_REQUEST_PARAMETERS_INIT(&p);
    SpbRequestGetParameters(request, &p);
    if (p.Type != type || !count || count > 2) return STATUS_NOT_SUPPORTED;
    if (type == SpbRequestTypeSequence) {
        if (count != p.SequenceTransferCount) return STATUS_INVALID_PARAMETER;
    } else if (p.Position != SpbRequestSequencePositionSingle) {
        return STATUS_NOT_SUPPORTED; // no cross-request bus hold
    }
    for (ULONG i = 0; i < count; ++i) {
        SPB_TRANSFER_DESCRIPTOR d;
        PMDL mdl = NULL;
        SPB_TRANSFER_DESCRIPTOR_INIT(&d);
        SpbRequestGetTransferParameters(request, i, &d, &mdl);
        int read = d.Direction == SpbTransferDirectionFromDevice;
        if ((!read && d.Direction != SpbTransferDirectionToDevice) ||
            (type != SpbRequestTypeSequence &&
             (d.TransferLength != length || read != (type == SpbRequestTypeRead))))
            return STATUS_INVALID_PARAMETER;
        if (!yi_segment(count, i, read, d.TransferLength, d.DelayInUs))
            return STATUS_NOT_SUPPORTED;
        size_t remaining = d.TransferLength;
        for (; mdl; mdl = mdl->Next) {
            ULONG n = MmGetMdlByteCount(mdl);
            if (!n || n > remaining) return STATUS_INVALID_BUFFER_SIZE;
            uint8_t *pData = MmGetSystemAddressForMdlSafe(mdl, NormalPagePriority | MdlMappingNoExecute);
            if (!pData) return STATUS_INSUFFICIENT_RESOURCES;
            if (!yi_append(x, read, pData, n)) return STATUS_INVALID_BUFFER_SIZE;
            remaining -= n;
        }
        if (remaining) return STATUS_INVALID_BUFFER_SIZE;
    }
    return STATUS_SUCCESS;
}

static void Execute(WDFDEVICE device, SPBTARGET target, SPBREQUEST request,
                    SPB_REQUEST_TYPE type, size_t length, ULONG count)
{
    YI_TRANSFER x = {0};
    NTSTATUS status = STATUS_INVALID_DEVICE_STATE;
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        status = Capture(request, type, length, count, &x);
        if (NT_SUCCESS(status))
            status = BusStatus(yi_transfer(GetBus(device), GetTarget(target), &x, request));
    }
    WdfRequestSetInformation((WDFREQUEST)request, NT_SUCCESS(status) ? x.tx_count + x.rx_count : 0);
    SpbRequestComplete(request, status);
}

static VOID NTAPI Read(WDFDEVICE device, SPBTARGET target, SPBREQUEST request, size_t length)
{
    Execute(device, target, request, SpbRequestTypeRead, length, 1);
}

static VOID NTAPI Write(WDFDEVICE device, SPBTARGET target, SPBREQUEST request, size_t length)
{
    Execute(device, target, request, SpbRequestTypeWrite, length, 1);
}

static VOID NTAPI Sequence(WDFDEVICE device, SPBTARGET target, SPBREQUEST request, ULONG count)
{
    Execute(device, target, request, SpbRequestTypeSequence, 0, count);
}

static NTSTATUS AddDevice(WDFDRIVER driver, PWDFDEVICE_INIT init)
{
    UNREFERENCED_PARAMETER(driver);
    NTSTATUS status = SpbDeviceInitConfig(init);
    if (!NT_SUCCESS(status)) return status;
    WDF_PNPPOWER_EVENT_CALLBACKS power;
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&power);
    power.EvtDevicePrepareHardware = PrepareHardware;
    power.EvtDeviceReleaseHardware = ReleaseHardware;
    power.EvtDeviceD0Entry = EnterD0;
    power.EvtDeviceD0Exit = ExitD0;
    WdfDeviceInitSetPnpPowerEventCallbacks(init, &power);
    WDF_OBJECT_ATTRIBUTES attributes;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, YI_BUS);
    attributes.ExecutionLevel = WdfExecutionLevelPassive;
    WDFDEVICE device;
    status = WdfDeviceCreate(&init, &attributes, &device);
    if (!NT_SUCCESS(status)) return status;
    SPB_CONTROLLER_CONFIG config;
    SPB_CONTROLLER_CONFIG_INIT(&config);
    config.ControllerDispatchType = WdfIoQueueDispatchSequential;
    config.PowerManaged = WdfTrue;
    config.EvtSpbTargetConnect = Connect;
    config.EvtSpbTargetDisconnect = Disconnect;
    config.EvtSpbIoRead = Read;
    config.EvtSpbIoWrite = Write;
    config.EvtSpbIoSequence = Sequence;
    status = SpbDeviceInitialize(device, &config);
    if (!NT_SUCCESS(status)) return status;
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attributes, YI_TARGET);
    SpbControllerSetTargetAttributes(device, &attributes);
    return STATUS_SUCCESS;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING registry)
{
    WDF_DRIVER_CONFIG config;
    WDF_DRIVER_CONFIG_INIT(&config, AddDevice);
    return WdfDriverCreate(driver, registry, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}
