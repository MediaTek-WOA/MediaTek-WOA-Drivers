// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "kmdf.h"
#include <bthxddi.h>

C_ASSERT(KMDF_VERSION_MAJOR == 1 && KMDF_VERSION_MINOR == 15);
C_ASSERT(NTDDI_VERSION == NTDDI_WIN10_VB);
C_ASSERT(FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Data) == YB_CONTEXT);
C_ASSERT(FIELD_OFFSET(BTHX_HCI_READ_WRITE_CONTEXT, Type) == 4);
C_ASSERT(HciPacketCommand == YB_COMMAND && HciPacketAclData == YB_ACL && HciPacketEvent == YB_EVENT);

enum { Inbox, Write, EventRead, AclRead, QueueCount };
struct YUN_BT {
    WDFQUEUE queue[QueueCount];
    WDFREQUEST writing;
    ULONG writeBytes;
    BOOLEAN accepting, negotiated;
    WDFINTERRUPT interrupt;
    PUCHAR base;
    YB_PIO pio;     /* interrupt lock */
    YB_LINK link;   /* serialized worker only */
};

static uint64_t millis(void)
{
    return KeQueryInterruptTime() / 10000u;
}

static NTSTATUS statusOf(YB_RESULT r)
{
    switch (r) {
    case YbOk:       return STATUS_SUCCESS;
    case YbBusy:     return STATUS_DEVICE_BUSY;
    case YbInvalid:  return STATUS_INVALID_PARAMETER;
    case YbSmall:    return STATUS_BUFFER_TOO_SMALL;
    case YbProtocol: return STATUS_DEVICE_PROTOCOL_ERROR;
    case YbRejected: return STATUS_DEVICE_DATA_ERROR;
    case YbOverflow: return STATUS_DATA_OVERRUN;
    case YbTimeout:  return STATUS_IO_TIMEOUT;
    case YbHardware: return STATUS_DEVICE_HARDWARE_ERROR;
    default:         return STATUS_DEVICE_NOT_READY;
    }
}

static uint32_t read32(void *base, unsigned offset)
{
    return READ_REGISTER_ULONG((PULONG)((PUCHAR)base + offset));
}

static uint8_t pop(void *base)
{
    return READ_REGISTER_UCHAR((PUCHAR)base);
}

static void push(void *base, uint8_t data)
{
    WRITE_REGISTER_UCHAR((PUCHAR)base, data);
    __dsb(_ARM64_BARRIER_SY);
}

YB_IRQ YunBtInterrupt(YUN_BT *bt)
{
    return YbPioCapture(&bt->pio);
}

typedef struct {
    YUN_BT *bt;
    YB_BURST *burst;
    YB_RESULT result;
} SYNC;

static EVT_WDF_INTERRUPT_SYNCHRONIZE transferLocked;
static BOOLEAN transferLocked(WDFINTERRUPT interrupt, WDFCONTEXT context)
{
    SYNC *s = context;
    YUN_BT *bt = s->bt;
    UNREFERENCED_PARAMETER(interrupt);
    if (s->burst) {
        s->result = YbPioExchange(&bt->pio, s->burst);
    } else {
        YB_PORT port = { bt->base, read32, pop, push };
        s->result = YbPioAttach(&bt->pio, &port, &bt->link);
        if (s->result != YbOk)
            bt->pio.port.base = NULL;
    }
    return TRUE;
}

/* Do not keep popping FIFO data during request rundown. Actual masking
 * and disconnection of the level source remain the parent's responsibility. */
static EVT_WDF_INTERRUPT_SYNCHRONIZE endLocked;
static BOOLEAN endLocked(WDFINTERRUPT interrupt, WDFCONTEXT context)
{
    YUN_BT *bt = context;
    UNREFERENCED_PARAMETER(interrupt);
    if (bt->link.phase == YbFault)
        bt->pio.error = bt->link.fault;
    else
        bt->pio.active = 0;
    return TRUE;
}

static YB_RESULT exchange(void *context, YB_BURST *burst)
{
    YUN_BT *bt = context;
    SYNC s = { bt, burst, YbHardware };
    WdfInterruptSynchronize(bt->interrupt, transferLocked, &s);
    return s.result;
}

/* Manual, non-power-managed queues. The framework handles cancellation
 * while queued. Nothing can race a request completion on another worker.
 * The owner must call Detach before D0 exit, including surprise removal. */
NTSTATUS YunBtCreate(WDFDEVICE device, YUN_BT **out)
{
    WDFMEMORY memory;
    WDF_OBJECT_ATTRIBUTES attr;
    WDF_IO_QUEUE_CONFIG config;
    YUN_BT *bt;
    *out = NULL;
    WDF_OBJECT_ATTRIBUTES_INIT(&attr);
    attr.ParentObject = device;
    NTSTATUS st = WdfMemoryCreate(&attr, NonPagedPoolNx, 'tBnY', sizeof(*bt),
                                  &memory, (void **)&bt);
    if (!NT_SUCCESS(st))
        return st;
    RtlZeroMemory(bt, sizeof(*bt));
    WDF_IO_QUEUE_CONFIG_INIT(&config, WdfIoQueueDispatchManual);
    config.PowerManaged = WdfFalse;
    for (unsigned i = 0; i < QueueCount; ++i) {
        st = WdfIoQueueCreate(device, &config, WDF_NO_OBJECT_ATTRIBUTES, &bt->queue[i]);
        if (!NT_SUCCESS(st))
            return st; /* fail AddDevice: device children are WDF-owned */
        WdfIoQueuePurgeSynchronously(bt->queue[i]);
    }
    st = WdfDeviceConfigureRequestDispatching(device, bt->queue[Inbox],
                                              WdfRequestTypeDeviceControlInternal);
    if (NT_SUCCESS(st))
        *out = bt;
    return st;
}

/* Require an unambiguous, exclusive BTIF-only endpoint. A shared CONNSYS
 * register window, DMA channel or a merely large enough BAR is not BTIF. */
static NTSTATUS resources(WDFCMRESLIST list, PHYSICAL_ADDRESS *address)
{
    unsigned mmio = 0, irq = 0;
    for (ULONG i = 0; i < WdfCmResourceListGetCount(list); ++i) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR r = WdfCmResourceListGetDescriptor(list, i);
        if (!r)
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        if (r->Type == CmResourceTypeMemory) {
            if (++mmio != 1 || r->u.Memory.Start.QuadPart != YB_BTIF_BASE ||
                r->u.Memory.Length != YB_BTIF_SPAN || r->ShareDisposition != CmResourceShareDeviceExclusive ||
                (r->Flags & (CM_RESOURCE_MEMORY_READ_ONLY | CM_RESOURCE_MEMORY_WRITE_ONLY |
                             CM_RESOURCE_MEMORY_PREFETCHABLE | CM_RESOURCE_MEMORY_COMBINEDWRITE |
                             CM_RESOURCE_MEMORY_CACHEABLE)))
                return STATUS_DEVICE_CONFIGURATION_ERROR;
            *address = r->u.Memory.Start;
        } else if (r->Type == CmResourceTypeInterrupt) {
            if (++irq != 1 || (r->Flags & (CM_RESOURCE_INTERRUPT_LATCHED | CM_RESOURCE_INTERRUPT_MESSAGE)) ||
                r->ShareDisposition != CmResourceShareDeviceExclusive)
                return STATUS_DEVICE_CONFIGURATION_ERROR;
        } else if (r->Type == CmResourceTypeMemoryLarge || r->Type == CmResourceTypeDma ||
                   r->Type == CmResourceTypePort) {
            return STATUS_DEVICE_CONFIGURATION_ERROR;
        }
    }
    return mmio == 1 && irq == 1 ? STATUS_SUCCESS : STATUS_DEVICE_CONFIGURATION_ERROR;
}

NTSTATUS YunBtStart(YUN_BT *bt, WDFCMRESLIST translated, WDFINTERRUPT interrupt,
                    const YB_GRANT *grant)
{
    PHYSICAL_ADDRESS address = {0};
    if (bt->base || !translated || !interrupt)
        return STATUS_INVALID_DEVICE_STATE;
    NTSTATUS st = resources(translated, &address);
    if (!NT_SUCCESS(st))
        return st;
    st = statusOf(YbBegin(&bt->link, grant, millis()));
    if (!NT_SUCCESS(st))
        return st; /* no mapping, let alone register access, before grant */
    bt->base = MmMapIoSpaceEx(address, YB_BTIF_SPAN, PAGE_READWRITE | PAGE_NOCACHE);
    if (!bt->base) {
        RtlZeroMemory(&bt->link, sizeof(bt->link));
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    bt->interrupt = interrupt;
    st = statusOf(exchange(bt, NULL));
    if (!NT_SUCCESS(st)) {
        /* Attach never armed the ISR on this failure path. */
        MmUnmapIoSpace(bt->base, YB_BTIF_SPAN);
        bt->base = NULL;
        bt->interrupt = NULL;
        RtlZeroMemory(&bt->link, sizeof(bt->link));
        return st;
    }
    return STATUS_PENDING;
}

/* BTHX is IRP_MJ_INTERNAL_DEVICE_CONTROL / METHOD_NEITHER. Never expose
 * these to user mode or keep a raw caller buffer after completion. */
static NTSTATUS route(YUN_BT *bt, WDFREQUEST req, size_t *info)
{
    WDF_REQUEST_PARAMETERS params;
    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(req, &params);
    if (WdfRequestGetRequestorMode(req) != KernelMode || params.Type != WdfRequestTypeDeviceControlInternal)
        return STATUS_ACCESS_DENIED;
    ULONG code = params.Parameters.DeviceIoControl.IoControlCode;
    NTSTATUS st;
    void *buffer;
    unsigned target;
    if (code == IOCTL_BTHX_GET_VERSION) {
        st = WdfRequestRetrieveOutputBuffer(req, sizeof(BTHX_VERSION), &buffer, NULL);
        if (!NT_SUCCESS(st))
            return st;
        BTHX_VERSION version = { BTHX_DDI_VERSION_1 };
        RtlCopyMemory(buffer, &version, sizeof(version));
        *info = sizeof(version);
        return STATUS_SUCCESS;
    }
    if (code == IOCTL_BTHX_SET_VERSION) {
        BTHX_VERSION version;
        st = WdfRequestRetrieveInputBuffer(req, sizeof(version), &buffer, NULL);
        if (!NT_SUCCESS(st))
            return st;
        RtlCopyMemory(&version, buffer, sizeof(version));
        if (version.Version != BTHX_DDI_VERSION_1)
            return STATUS_REVISION_MISMATCH;
        bt->negotiated = TRUE;
        return STATUS_SUCCESS;
    }
    if (!bt->negotiated)
        return STATUS_INVALID_DEVICE_STATE;
    switch (code) {
    case IOCTL_BTHX_QUERY_CAPABILITIES: {
        BTHX_CAPABILITIES caps;
        RtlZeroMemory(&caps, sizeof(caps));
        caps.MaxAclTransferInSize = YB_ACL_MAX;
        caps.ScoSupport = ScoSupportNone; /* no bypass, idle or wake claims */
        st = WdfRequestRetrieveOutputBuffer(req, sizeof(caps), &buffer, NULL);
        if (!NT_SUCCESS(st))
            return st;
        RtlCopyMemory(buffer, &caps, sizeof(caps));
        *info = sizeof(caps);
        return STATUS_SUCCESS;
    }
    case IOCTL_BTHX_READ_HCI: {
        BTHX_HCI_PACKET_TYPE type;
        st = WdfRequestRetrieveInputBuffer(req, sizeof(type), &buffer, NULL);
        if (!NT_SUCCESS(st))
            return st;
        RtlCopyMemory(&type, buffer, sizeof(type));
        if (type != HciPacketEvent && type != HciPacketAclData)
            return STATUS_INVALID_PARAMETER;
        target = type == HciPacketEvent ? EventRead : AclRead;
        break;
    }
    case IOCTL_BTHX_WRITE_HCI:
        target = Write;
        break;
    default:
        return STATUS_NOT_SUPPORTED;
    }
    st = WdfRequestForwardToIoQueue(req, bt->queue[target]);
    return NT_SUCCESS(st) ? STATUS_PENDING : st;
}

static void dispatch(YUN_BT *bt)
{
    WDFREQUEST req;
    for (unsigned i = 0; i < 32; ++i) {
        if (!NT_SUCCESS(WdfIoQueueRetrieveNextRequest(bt->queue[Inbox], &req)))
            break;
        size_t info = 0;
        NTSTATUS st = route(bt, req, &info);
        if (st != STATUS_PENDING)
            WdfRequestCompleteWithInformation(req, st, info);
    }
    if (bt->writing || !NT_SUCCESS(WdfIoQueueRetrieveNextRequest(bt->queue[Write], &req)))
        return;
    void *in, *out;
    size_t length;
    NTSTATUS st = WdfRequestRetrieveInputBuffer(req, YB_CONTEXT, &in, &length);
    if (NT_SUCCESS(st))
        st = WdfRequestRetrieveOutputBuffer(req, sizeof(ULONG), &out, NULL);
    if (NT_SUCCESS(st) && WdfRequestIsCanceled(req))
        st = STATUS_CANCELLED;
    if (NT_SUCCESS(st))
        st = statusOf(YbWrite(&bt->link, in, length, millis()));
    if (!NT_SUCCESS(st)) {
        WdfRequestComplete(req, st);
        return;
    }
    bt->writing = req;
    bt->writeBytes = (ULONG)(length - YB_CONTEXT);
}

static void finishWrite(YUN_BT *bt, NTSTATUS st)
{
    WDFREQUEST req = bt->writing;
    if (!req)
        return;
    bt->writing = NULL;
    /* Once committed, finish the frame even if cancelled. A partial write
     * cannot be retried or discarded without corrupting the STP stream. */
    if (WdfRequestIsCanceled(req))
        st = STATUS_CANCELLED;
    if (NT_SUCCESS(st)) {
        void *out;
        st = WdfRequestRetrieveOutputBuffer(req, sizeof(ULONG), &out, NULL);
        if (NT_SUCCESS(st))
            RtlCopyMemory(out, &bt->writeBytes, sizeof(ULONG));
    }
    WdfRequestCompleteWithInformation(req, st, NT_SUCCESS(st) ? sizeof(ULONG) : 0);
}

static void drain(YUN_BT *bt, unsigned type)
{
    int event = type == YB_EVENT;
    WDFQUEUE queue = bt->queue[event ? EventRead : AclRead];
    YB_QUEUE *q = event ? &bt->link.events : &bt->link.acls;
    for (unsigned i = 0; q->count && i < 32; ++i) {
        WDFREQUEST req;
        if (!NT_SUCCESS(WdfIoQueueRetrieveNextRequest(queue, &req)))
            break;
        void *out;
        size_t capacity, info = 0;
        NTSTATUS st = WdfRequestRetrieveOutputBuffer(req, YB_CONTEXT, &out, &capacity);
        if (NT_SUCCESS(st) && WdfRequestIsCanceled(req))
            st = STATUS_CANCELLED;
        if (NT_SUCCESS(st))
            st = statusOf(YbRead(&bt->link, type, out, capacity, &info));
        WdfRequestCompleteWithInformation(req, st, info);
    }
}

static void purge(YUN_BT *bt, NTSTATUS reason)
{
    finishWrite(bt, reason); /* must precede synchronous purge of Write */
    if (bt->accepting) {
        bt->accepting = bt->negotiated = FALSE;
        for (unsigned i = 0; i < QueueCount; ++i)
            WdfIoQueuePurgeSynchronously(bt->queue[i]);
    }
}

NTSTATUS YunBtPump(YUN_BT *bt, YB_PHASE *phase)
{
    *phase = bt->link.phase;
    if (!bt->base)
        return STATUS_DEVICE_NOT_READY;
    if (*phase == YbFault)
        return statusOf(bt->link.fault);
    if (*phase == YbClosed)
        return STATUS_INVALID_DEVICE_STATE;
    if (bt->accepting) {
        if (bt->writing && WdfRequestIsCanceled(bt->writing) && YbDiscardUnsent(&bt->link) == YbOk)
            finishWrite(bt, STATUS_CANCELLED);
        dispatch(bt);
        drain(bt, YB_EVENT);
        drain(bt, YB_ACL);
    }
    NTSTATUS st = statusOf(YbService(&bt->link, millis(), exchange, bt));
    *phase = bt->link.phase;
    if (*phase == YbFault || *phase == YbClosed)
        WdfInterruptSynchronize(bt->interrupt, endLocked, bt);
    if (!NT_SUCCESS(st)) {
        purge(bt, st);
        return st;
    }
    if (*phase != YbOnline)
        return *phase == YbClosed ? STATUS_SUCCESS : STATUS_PENDING;
    if (!bt->accepting) {
        for (unsigned i = QueueCount; i > 0; --i)
            WdfIoQueueStart(bt->queue[i - 1]); /* inbox last */
        bt->accepting = TRUE;
    }
    if (!bt->link.tx.size)
        finishWrite(bt, STATUS_SUCCESS);
    drain(bt, YB_EVENT);
    drain(bt, YB_ACL);
    return STATUS_SUCCESS;
}

NTSTATUS YunBtBeginStop(YUN_BT *bt)
{
    NTSTATUS st = statusOf(YbShutdown(&bt->link, millis()));
    if (!NT_SUCCESS(st))
        return st;
    purge(bt, STATUS_DEVICE_NOT_READY);
    return STATUS_PENDING; /* continue pumping to receive WMT OFF result */
}

void YunBtDetach(YUN_BT *bt)
{
    purge(bt, STATUS_DEVICE_NOT_CONNECTED);
    bt->pio.active = 0;
    if (bt->base)
        MmUnmapIoSpace(bt->base, YB_BTIF_SPAN);
    bt->base = NULL;
    bt->interrupt = NULL;
    RtlSecureZeroMemory(&bt->pio, sizeof(bt->pio));
    RtlSecureZeroMemory(&bt->link, sizeof(bt->link));
}
