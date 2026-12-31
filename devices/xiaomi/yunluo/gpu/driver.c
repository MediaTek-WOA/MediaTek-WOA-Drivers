#include "driver.h"

#define YG_TAG 'DoGY'
C_ASSERT(NTDDI_VERSION == NTDDI_WIN10_VB);
C_ASSERT(DXGKDDI_INTERFACE_VERSION == DXGKDDI_INTERFACE_VERSION_WIN8);
DRIVER_INITIALIZE DriverEntry;

static NTSTATUS Add(PDEVICE_OBJECT pdo, PVOID *context)
{
    UNREFERENCED_PARAMETER(pdo);
    *context = NULL;
    YG_ADAPTER *a = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*a), YG_TAG);
    if (!a) return STATUS_INSUFFICIENT_RESOURCES;
    KeInitializeMutex(&a->lock, 0);
    a->console = -1;
    *context = a;
    return STATUS_SUCCESS;
}

static NTSTATUS Start(PVOID context, PDXGK_START_INFO info, PDXGKRNL_INTERFACE dx,
                      PULONG sources, PULONG children)
{
    UNREFERENCED_PARAMETER(info);
    YG_ADAPTER *a = context;
    DXGK_DISPLAY_INFORMATION post = {0};
    YG_SCREEN s;
    NTSTATUS status = STATUS_INVALID_DEVICE_STATE;
    DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_INFO_LEVEL, "yunluodod: You r on EL2 now - rain.buyaowole-woaphone-4k\n");
    *sources = *children = 0;
    YgLock(a);
    if (a->screen.front || dx->Size < RTL_SIZEOF_THROUGH_FIELD(DXGKRNL_INTERFACE, DxgkCbAcquirePostDisplayOwnership) ||
        !dx->DxgkCbAcquirePostDisplayOwnership || !dx->DxgkCbQueryVidPnInterface) goto done;
    status = dx->DxgkCbAcquirePostDisplayOwnership(dx->DeviceHandle, &post);
    if (!NT_SUCCESS(status)) {
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL, "yunluodod: POST ownership failed %08lx\n", status);
        goto done;
    }

    /* Never infer an address from ACPI GPU0, and never reapply UEFI's OVL flip.
     * BGRX and BGRA have identical channel positions; OVL ignores byte three. */
    if ((post.ColorFormat != D3DDDIFMT_X8R8G8B8 && post.ColorFormat != D3DDDIFMT_A8R8G8B8) ||
        !YgLayout(&s, post.PhysicAddress.QuadPart, post.Width, post.Height, post.Pitch)) {
        DbgPrintEx(DPFLTR_IHVVIDEO_ID, DPFLTR_ERROR_LEVEL,
                   "yunluodod: incompatible POST %ux%u pitch %u format %u or outside Display Reserved\n",
                   post.Width, post.Height, post.Pitch, (UINT)post.ColorFormat);
        status = STATUS_NOT_SUPPORTED;
        goto done;
    }
    status = STATUS_INSUFFICIENT_RESOURCES;
    s.shadow = ExAllocatePool2(POOL_FLAG_PAGED, s.bytes, YG_TAG);
    if (!s.shadow) goto done;
    s.front = MmMapIoSpace(post.PhysicAddress, s.bytes, MmWriteCombined);
    if (!s.front) {
        ExFreePoolWithTag(s.shadow, YG_TAG);
        goto done;
    }
    post.TargetId = 0;
    a->post = post;
    RtlCopyMemory(&a->dx, dx, min(dx->Size, sizeof(a->dx)));
    a->screen = s;
    a->adapterOn = a->panelOn = a->visible = TRUE;
    a->active = a->validImage = FALSE;
    InterlockedExchange(&a->console, 0);
    *sources = *children = 1;
    status = STATUS_SUCCESS;
done:
    YgUnlock(a);
    return status;
}

static NTSTATUS Detach(YG_ADAPTER *a, PDXGK_DISPLAY_INFORMATION handoff)
{
    NTSTATUS status = STATUS_SUCCESS;
    YgLock(a);
    if (a->screen.front) {
        /* The high-IRQL system display path never waits for the passive lock. */
        LARGE_INTEGER delay;
        delay.QuadPart = -10000;
        while (InterlockedCompareExchange(&a->console, -1, 0) == 1)
            KeDelayExecutionThread(KernelMode, FALSE, &delay);
        if (handoff) *handoff = a->post;
        KeMemoryBarrier();
        MmUnmapIoSpace(a->screen.front, a->screen.bytes);
        ExFreePoolWithTag(a->screen.shadow, YG_TAG);
        RtlZeroMemory(&a->screen, sizeof(a->screen));
        RtlZeroMemory(&a->post, sizeof(a->post));
        RtlZeroMemory(&a->dx, sizeof(a->dx));
        a->active = a->validImage = FALSE;
    } else if (handoff) {
        status = STATUS_DEVICE_NOT_READY;
    }
    YgUnlock(a);
    return status;
}

static NTSTATUS Stop(PVOID context) { return Detach(context, NULL); }
static NTSTATUS Release(PVOID context, D3DDDI_VIDEO_PRESENT_TARGET_ID id,
                        PDXGK_DISPLAY_INFORMATION display)
{
    if (id && id != D3DDDI_ID_UNINITIALIZED) return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET;
    return Detach(context, display);
}
static NTSTATUS Remove(PVOID context)
{
    Stop(context);
    ExFreePoolWithTag(context, YG_TAG);
    return STATUS_SUCCESS;
}
static VOID Unload(VOID) {}
static VOID Reset(PVOID context)
{
    UNREFERENCED_PARAMETER(context);
    /* There is no hardware command queue to reset. Keep the POST mode. */
    KeMemoryBarrier();
}

static NTSTATUS Relations(PVOID context, PDXGK_CHILD_DESCRIPTOR list, ULONG bytes)
{
    UNREFERENCED_PARAMETER(context);
    if (bytes < 2 * sizeof(*list)) return STATUS_BUFFER_TOO_SMALL;
    RtlZeroMemory(list, bytes);
    list->ChildDeviceType = TypeVideoOutput;
    list->ChildCapabilities.HpdAwareness = HpdAwarenessAlwaysConnected;
    list->ChildCapabilities.Type.VideoOutput.InterfaceTechnology = D3DKMDT_VOT_INTERNAL;
    list->ChildCapabilities.Type.VideoOutput.MonitorOrientationAwareness = D3DKMDT_MOA_NONE;
    return STATUS_SUCCESS;
}
static NTSTATUS ChildStatus(PVOID context, PDXGK_CHILD_STATUS child, BOOLEAN nondestructive)
{
    UNREFERENCED_PARAMETER(context);
    UNREFERENCED_PARAMETER(nondestructive);
    if (child->ChildUid) return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET;
    if (child->Type != StatusConnection) return STATUS_NOT_SUPPORTED;
    child->HotPlug.Connected = TRUE;
    return STATUS_SUCCESS;
}
static NTSTATUS Descriptor(PVOID context, ULONG id, PDXGK_DEVICE_DESCRIPTOR descriptor)
{
    UNREFERENCED_PARAMETER(context);
    UNREFERENCED_PARAMETER(descriptor);
    return id ? STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET : STATUS_GRAPHICS_CHILD_DESCRIPTOR_NOT_SUPPORTED;
}
static NTSTATUS APIENTRY AdapterInfo(HANDLE context, const DXGKARG_QUERYADAPTERINFO *q)
{
    UNREFERENCED_PARAMETER(context);
    if (q->Type != DXGKQAITYPE_DRIVERCAPS) return STATUS_NOT_SUPPORTED;
    DXGK_DRIVERCAPS *caps = q->pOutputData;
    if (!caps || q->OutputDataSize < sizeof(*caps)) return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(caps, q->OutputDataSize);
    caps->WDDMVersion = DXGKDDI_WDDMv1_2;
    caps->SupportNonVGA = TRUE;
    caps->HighestAcceptableAddress.QuadPart = -1;
    return STATUS_SUCCESS;
}

/* Repaint on unblank even if DWM sends no further damage. A panel power
 * request only controls software blanking; this driver does not own the PMIC. */
void YgTransition(YG_ADAPTER *a, BOOLEAN wasVisible)
{
    BOOLEAN show = YgVisible(a);
    if (a->screen.front && show != wasVisible && (!show || a->validImage)) {
        YgShow(&a->screen, show);
        KeMemoryBarrier();
    }
}
static NTSTATUS Power(PVOID context, ULONG id, DEVICE_POWER_STATE state, POWER_ACTION action)
{
    UNREFERENCED_PARAMETER(action);
    if (id != DISPLAY_ADAPTER_HW_ID && id != 0) return STATUS_INVALID_PARAMETER;
    YG_ADAPTER *a = context;
    YgLock(a);
    BOOLEAN wasVisible = YgVisible(a);
    if (id == DISPLAY_ADAPTER_HW_ID) a->adapterOn = state == PowerDeviceD0;
    else a->panelOn = state == PowerDeviceD0;
    YgTransition(a, wasVisible);
    YgUnlock(a);
    return STATUS_SUCCESS;
}
static NTSTATUS APIENTRY Visibility(HANDLE context, const DXGKARG_SETVIDPNSOURCEVISIBILITY *v)
{
    if (v->VidPnSourceId && v->VidPnSourceId != D3DDDI_ID_ALL)
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE;
    YG_ADAPTER *a = context;
    YgLock(a);
    BOOLEAN wasVisible = YgVisible(a);
    a->visible = v->Visible;
    YgTransition(a, wasVisible);
    YgUnlock(a);
    return STATUS_SUCCESS;
}

static NTSTATUS APIENTRY Present(HANDLE context, const DXGKARG_PRESENT_DISPLAYONLY *p)
{
    if (p->VidPnSourceId) return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE;
    if (!p->pSource || p->BytesPerPixel != 4 || p->Pitch <= 0 || (ULONG)p->Pitch > YG_MAX_PITCH)
        return STATUS_INVALID_PARAMETER;
    YG_ADAPTER *a = context;
    NTSTATUS status = STATUS_DEVICE_NOT_READY;
    YgLock(a);
    if (a->screen.front && a->active) {
        YG_FRAME f = { p->pSource, p->Pitch, p->BytesPerPixel, p->NumMoves,
                       p->NumDirtyRects, p->pMoves, p->pDirtyRect };
        /* Synchronous only: retain no OS pointers after return. The primary can
         * be pageable. Never allow a user range to cross into kernel memory. */
        __try {
            if ((ULONG_PTR)f.pixels < (ULONG_PTR)MmUserProbeAddress)
                ProbeForRead((PVOID)f.pixels, (SIZE_T)f.pitch * a->screen.height, 1);
            status = YgPresent(&a->screen, &f, !a->validImage, YgVisible(a)) ?
                     STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
            KeMemoryBarrier();
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            status = GetExceptionCode();
        }
        a->validImage = NT_SUCCESS(status);
    }
    YgUnlock(a);
    return status;
}

static NTSTATUS SystemEnable(PVOID context, D3DDDI_VIDEO_PRESENT_TARGET_ID target,
                             PDXGKARG_SYSTEM_DISPLAY_ENABLE_FLAGS flags,
                             UINT *w, UINT *h, D3DDDIFORMAT *format)
{
    UNREFERENCED_PARAMETER(flags);
    YG_ADAPTER *a = context;
    if (target && target != D3DDDI_ID_UNINITIALIZED) return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET;
    if (InterlockedCompareExchange(&a->console, 1, 0)) return STATUS_DEVICE_NOT_READY;
    *w = a->post.Width;
    *h = a->post.Height;
    *format = a->post.ColorFormat;
    InterlockedExchange(&a->console, 0);
    return STATUS_SUCCESS;
}
static VOID SystemWrite(PVOID context, PVOID src, UINT w, UINT h, UINT pitch, UINT x, UINT y)
{
    YG_ADAPTER *a = context;
    if (InterlockedCompareExchange(&a->console, 1, 0)) return;
    YgSystemWrite(&a->screen, src, w, h, pitch, x, y);
    KeMemoryBarrier();
    InterlockedExchange(&a->console, 0);
}

/* No legacy video requests, GPU IRQ ownership or hardware cursor. */
static NTSTATUS IoRequest(PVOID c, ULONG id, PVIDEO_REQUEST_PACKET packet)
{
    UNREFERENCED_PARAMETER(c); UNREFERENCED_PARAMETER(id); UNREFERENCED_PARAMETER(packet);
    return STATUS_NOT_SUPPORTED;
}
static BOOLEAN Interrupt(PVOID c, ULONG message)
{
    UNREFERENCED_PARAMETER(c); UNREFERENCED_PARAMETER(message);
    return FALSE;
}
static VOID Dpc(PVOID context)
{
    YG_ADAPTER *a = context;
    a->dx.DxgkCbNotifyDpc(a->dx.DeviceHandle);
}
static NTSTATUS APIENTRY Shape(HANDLE c, const DXGKARG_SETPOINTERSHAPE *p)
{
    UNREFERENCED_PARAMETER(c); UNREFERENCED_PARAMETER(p);
    return STATUS_NOT_SUPPORTED;
}
static NTSTATUS APIENTRY Position(HANDLE c, const DXGKARG_SETPOINTERPOSITION *p)
{
    UNREFERENCED_PARAMETER(c); UNREFERENCED_PARAMETER(p);
    return STATUS_NOT_SUPPORTED;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING registry)
{
    KMDDOD_INITIALIZATION_DATA d = {0};
    d.Version = DXGKDDI_INTERFACE_VERSION;
    d.DxgkDdiAddDevice = Add;
    d.DxgkDdiStartDevice = Start;
    d.DxgkDdiStopDevice = Stop;
    d.DxgkDdiRemoveDevice = Remove;
    d.DxgkDdiResetDevice = Reset;
    d.DxgkDdiUnload = Unload;
    d.DxgkDdiDispatchIoRequest = IoRequest;
    d.DxgkDdiInterruptRoutine = Interrupt;
    d.DxgkDdiDpcRoutine = Dpc;
    d.DxgkDdiQueryChildRelations = Relations;
    d.DxgkDdiQueryChildStatus = ChildStatus;
    d.DxgkDdiQueryDeviceDescriptor = Descriptor;
    d.DxgkDdiQueryAdapterInfo = AdapterInfo;
    d.DxgkDdiSetPowerState = Power;
    d.DxgkDdiSetPointerPosition = Position;
    d.DxgkDdiSetPointerShape = Shape;
    d.DxgkDdiIsSupportedVidPn = YgSupported;
    d.DxgkDdiRecommendFunctionalVidPn = YgRecommend;
    d.DxgkDdiEnumVidPnCofuncModality = YgEnum;
    d.DxgkDdiCommitVidPn = YgCommit;
    d.DxgkDdiUpdateActiveVidPnPresentPath = YgUpdate;
    d.DxgkDdiRecommendMonitorModes = YgMonitor;
    d.DxgkDdiQueryVidPnHWCapability = YgCapabilities;
    d.DxgkDdiSetVidPnSourceVisibility = Visibility;
    d.DxgkDdiPresentDisplayOnly = Present;
    d.DxgkDdiStopDeviceAndReleasePostDisplayOwnership = Release;
    d.DxgkDdiSystemDisplayEnable = SystemEnable;
    d.DxgkDdiSystemDisplayWrite = SystemWrite;
    return DxgkInitializeDisplayOnlyDriver(driver, registry, &d);
}
