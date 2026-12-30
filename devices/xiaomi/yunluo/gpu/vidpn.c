#include "driver.h"

/* A single native mode. Hardware panel timings were not handed to us, so use
 * the DOD unspecified frequencies instead of inventing DSI clocks. */
static void Signal(const YG_SCREEN *s, D3DKMDT_VIDEO_SIGNAL_INFO *v)
{
    RtlZeroMemory(v, sizeof(*v));
    v->VideoStandard = D3DKMDT_VSS_OTHER;
    v->ActiveSize = (D3DKMDT_2DREGION){ s->width, s->height };
    v->TotalSize = v->ActiveSize;
    v->VSyncFreq.Numerator = v->VSyncFreq.Denominator = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    v->HSyncFreq = v->VSyncFreq;
    v->PixelRate = D3DKMDT_FREQUENCY_NOTSPECIFIED;
    v->ScanLineOrdering = D3DDDI_VSSLO_PROGRESSIVE;
}

NTSTATUS APIENTRY YgMonitor(HANDLE context, const DXGKARG_RECOMMENDMONITORMODES *q)
{
    YG_ADAPTER *a = context;
    const DXGK_MONITORSOURCEMODESET_INTERFACE *ops = q->pMonitorSourceModeSetInterface;
    D3DKMDT_HMONITORSOURCEMODESET set = q->hMonitorSourceModeSet;
    D3DKMDT_MONITOR_SOURCE_MODE *m;
    if (q->VideoPresentTargetId) return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET;
    YgLock(a);
    NTSTATUS rc = STATUS_DEVICE_NOT_READY;
    if (a->screen.front) {
        rc = ops->pfnCreateNewModeInfo(set, &m);
        if (NT_SUCCESS(rc)) {
            Signal(&a->screen, &m->VideoSignalInfo);
            m->ColorBasis = D3DKMDT_CB_SRGB;
            m->ColorCoeffDynamicRanges = (D3DKMDT_COLOR_COEFF_DYNAMIC_RANGES){8, 8, 8, 0};
            m->Origin = D3DKMDT_MCO_DRIVER;
            m->Preference = D3DKMDT_MP_PREFERRED;
            rc = ops->pfnAddMode(set, m);
            if (!NT_SUCCESS(rc)) {
                ops->pfnReleaseModeInfo(set, m);
                if (rc == STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET) rc = STATUS_SUCCESS;
            }
        }
    }
    YgUnlock(a);
    return rc;
}

static BOOLEAN PathOK(const D3DKMDT_VIDPN_PRESENT_PATH *p, BOOLEAN partial)
{
    const D3DKMDT_VIDPN_PRESENT_PATH_TRANSFORMATION *t = &p->ContentTransformation;
    return !p->VidPnSourceId && !p->VidPnTargetId &&
           (t->Scaling == D3DKMDT_VPPS_IDENTITY || t->Scaling == D3DKMDT_VPPS_CENTERED ||
            t->Scaling == D3DKMDT_VPPS_NOTSPECIFIED || (partial && t->Scaling == D3DKMDT_VPPS_UNPINNED)) &&
           (t->Rotation == D3DKMDT_VPPR_IDENTITY || t->Rotation == D3DKMDT_VPPR_NOTSPECIFIED ||
            (partial && t->Rotation == D3DKMDT_VPPR_UNPINNED)) &&
           (p->VidPnTargetColorBasis == D3DKMDT_CB_SRGB ||
            p->VidPnTargetColorBasis == D3DKMDT_CB_UNINITIALIZED) &&
           (p->GammaRamp.Type == D3DDDI_GAMMARAMP_DEFAULT ||
            (partial && p->GammaRamp.Type == D3DDDI_GAMMARAMP_UNINITIALIZED));
}

static BOOLEAN Native(const YG_SCREEN *s, D3DKMDT_2DREGION size)
{
    return size.cx == s->width && size.cy == s->height;
}

typedef struct {
    D3DKMDT_HVIDPN handle;
    const DXGK_VIDPN_INTERFACE *ops;
    const YG_SCREEN *screen;
} YG_VIDPN;

/* Acquired modes belong to their set. New modes transfer to the set on Add;
 * new sets transfer to VidPn on Assign. All other paths release explicitly. */
static NTSTATUS CheckSource(const YG_VIDPN *v, BOOLEAN *pinned)
{
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *ops;
    D3DKMDT_HVIDPNSOURCEMODESET set;
    const D3DKMDT_VIDPN_SOURCE_MODE *m = NULL;
    NTSTATUS rc = v->ops->pfnAcquireSourceModeSet(v->handle, 0, &set, &ops);
    if (!NT_SUCCESS(rc)) return rc;
    rc = ops->pfnAcquirePinnedModeInfo(set, &m);
    if (rc == STATUS_GRAPHICS_MODE_NOT_PINNED) rc = STATUS_SUCCESS;
    if (NT_SUCCESS(rc) && m) {
        const D3DKMDT_GRAPHICS_RENDERING_FORMAT *g = &m->Format.Graphics;
        if (m->Type != D3DKMDT_RMT_GRAPHICS || !Native(v->screen, g->PrimSurfSize) ||
            !Native(v->screen, g->VisibleRegionSize) || g->PixelFormat != D3DDDIFMT_A8R8G8B8 ||
            g->Stride < v->screen->width * 4 || g->Stride > YG_MAX_PITCH || (g->Stride & 3) ||
            g->PixelValueAccessMode != D3DKMDT_PVAM_DIRECT ||
            (g->ColorBasis != D3DKMDT_CB_SCRGB && g->ColorBasis != D3DKMDT_CB_UNINITIALIZED))
            rc = STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE;
        *pinned = TRUE;
        ops->pfnReleaseModeInfo(set, m);
    }
    v->ops->pfnReleaseSourceModeSet(v->handle, set);
    return rc;
}

static NTSTATUS CheckTarget(const YG_VIDPN *v, BOOLEAN *pinned)
{
    const DXGK_VIDPNTARGETMODESET_INTERFACE *ops;
    D3DKMDT_HVIDPNTARGETMODESET set;
    const D3DKMDT_VIDPN_TARGET_MODE *m = NULL;
    NTSTATUS rc = v->ops->pfnAcquireTargetModeSet(v->handle, 0, &set, &ops);
    if (!NT_SUCCESS(rc)) return rc;
    rc = ops->pfnAcquirePinnedModeInfo(set, &m);
    if (rc == STATUS_GRAPHICS_MODE_NOT_PINNED) rc = STATUS_SUCCESS;
    if (NT_SUCCESS(rc) && m) {
        if (!Native(v->screen, m->VideoSignalInfo.ActiveSize) ||
            m->VideoSignalInfo.ScanLineOrdering != D3DDDI_VSSLO_PROGRESSIVE)
            rc = STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET_MODE;
        *pinned = TRUE;
        ops->pfnReleaseModeInfo(set, m);
    }
    v->ops->pfnReleaseTargetModeSet(v->handle, set);
    return rc;
}

static NTSTATUS NewSource(const YG_VIDPN *v)
{
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *ops;
    D3DKMDT_HVIDPNSOURCEMODESET set;
    D3DKMDT_VIDPN_SOURCE_MODE *m;
    NTSTATUS rc = v->ops->pfnCreateNewSourceModeSet(v->handle, 0, &set, &ops);
    if (!NT_SUCCESS(rc)) return rc;
    rc = ops->pfnCreateNewModeInfo(set, &m);
    if (NT_SUCCESS(rc)) {
        m->Type = D3DKMDT_RMT_GRAPHICS;
        D3DKMDT_GRAPHICS_RENDERING_FORMAT *g = &m->Format.Graphics;
        g->PrimSurfSize = (D3DKMDT_2DREGION){v->screen->width, v->screen->height};
        g->VisibleRegionSize = g->PrimSurfSize;
        g->Stride = v->screen->pitch;
        g->PixelFormat = D3DDDIFMT_A8R8G8B8;
        g->ColorBasis = D3DKMDT_CB_SCRGB;
        g->PixelValueAccessMode = D3DKMDT_PVAM_DIRECT;
        rc = ops->pfnAddMode(set, m);
        if (!NT_SUCCESS(rc)) ops->pfnReleaseModeInfo(set, m);
        else rc = v->ops->pfnAssignSourceModeSet(v->handle, 0, set);
    }
    if (!NT_SUCCESS(rc)) v->ops->pfnReleaseSourceModeSet(v->handle, set);
    return rc;
}

static NTSTATUS NewTarget(const YG_VIDPN *v)
{
    const DXGK_VIDPNTARGETMODESET_INTERFACE *ops;
    D3DKMDT_HVIDPNTARGETMODESET set;
    D3DKMDT_VIDPN_TARGET_MODE *m;
    NTSTATUS rc = v->ops->pfnCreateNewTargetModeSet(v->handle, 0, &set, &ops);
    if (!NT_SUCCESS(rc)) return rc;
    rc = ops->pfnCreateNewModeInfo(set, &m);
    if (NT_SUCCESS(rc)) {
        Signal(v->screen, &m->VideoSignalInfo);
        m->Preference = D3DKMDT_MP_PREFERRED;
        rc = ops->pfnAddMode(set, m);
        if (!NT_SUCCESS(rc)) ops->pfnReleaseModeInfo(set, m);
        else rc = v->ops->pfnAssignTargetModeSet(v->handle, 0, set);
    }
    if (!NT_SUCCESS(rc)) v->ops->pfnReleaseTargetModeSet(v->handle, set);
    return rc;
}

/* Called with the adapter serialized. A zero-path VidPn is a valid disable. */
static NTSTATUS Inspect(YG_ADAPTER *a, D3DKMDT_HVIDPN handle,
                        const DXGKARG_ENUMVIDPNCOFUNCMODALITY *enumerate,
                        BOOLEAN commit, BOOLEAN *active)
{
    if (!a->screen.front) return STATUS_DEVICE_NOT_READY;
    if (!handle) return STATUS_GRAPHICS_INVALID_VIDPN;
    YG_VIDPN v = { handle, NULL, &a->screen };
    D3DKMDT_HVIDPNTOPOLOGY topology;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *ops;
    const D3DKMDT_VIDPN_PRESENT_PATH *path = NULL;
    SIZE_T count;
    NTSTATUS rc = a->dx.DxgkCbQueryVidPnInterface(handle, DXGK_VIDPN_INTERFACE_VERSION_V1, &v.ops);
    if (!NT_SUCCESS(rc)) return rc;
    rc = v.ops->pfnGetTopology(handle, &topology, &ops);
    if (!NT_SUCCESS(rc)) return rc;
    rc = ops->pfnGetNumPaths(topology, &count);
    if (!NT_SUCCESS(rc) || !count) return rc;
    if (count != 1) return STATUS_GRAPHICS_INVALID_VIDPN_TOPOLOGY;
    rc = ops->pfnAcquireFirstPathInfo(topology, &path);
    if (!NT_SUCCESS(rc)) return rc;
    if (!path) return STATUS_GRAPHICS_INVALID_VIDPN_TOPOLOGY;
    D3DKMDT_VIDPN_PRESENT_PATH copy = *path;
    ops->pfnReleasePathInfo(topology, path);
    if (!PathOK(&copy, !commit)) return STATUS_GRAPHICS_INVALID_VIDPN_PRESENT_PATH;
    BOOLEAN source = FALSE, target = FALSE;
    rc = CheckSource(&v, &source);
    if (!NT_SUCCESS(rc)) return rc;
    rc = CheckTarget(&v, &target);
    if (!NT_SUCCESS(rc)) return rc;
    if (commit && (!source || !target)) return STATUS_GRAPHICS_VIDPN_MODALITY_NOT_SUPPORTED;
    *active = TRUE;
    if (!enumerate) return STATUS_SUCCESS;
    D3DKMDT_ENUMCOFUNCMODALITY_PIVOT_TYPE pivot = enumerate->EnumPivotType;
    if (!source && pivot != D3DKMDT_EPT_VIDPNSOURCE) {
        rc = NewSource(&v);
        if (!NT_SUCCESS(rc)) return rc;
    }
    if (!target && pivot != D3DKMDT_EPT_VIDPNTARGET) {
        rc = NewTarget(&v);
        if (!NT_SUCCESS(rc)) return rc;
    }
    D3DKMDT_VIDPN_PRESENT_PATH_TRANSFORMATION *t = &copy.ContentTransformation;
    BOOLEAN update = FALSE;
    if (t->Scaling == D3DKMDT_VPPS_UNPINNED && pivot != D3DKMDT_EPT_SCALING) {
        RtlZeroMemory(&t->ScalingSupport, sizeof(t->ScalingSupport));
        t->ScalingSupport.Identity = 1;
        update = TRUE;
    }
    if (t->Rotation == D3DKMDT_VPPR_UNPINNED && pivot != D3DKMDT_EPT_ROTATION) {
        RtlZeroMemory(&t->RotationSupport, sizeof(t->RotationSupport));
        t->RotationSupport.Identity = 1;
        update = TRUE;
    }
    return update ? ops->pfnUpdatePathSupportInfo(topology, &copy) : STATUS_SUCCESS;
}

NTSTATUS APIENTRY YgSupported(HANDLE context, DXGKARG_ISSUPPORTEDVIDPN *q)
{
    YG_ADAPTER *a = context;
    BOOLEAN active = FALSE;
    q->IsVidPnSupported = TRUE;
    if (!q->hDesiredVidPn) return STATUS_SUCCESS;
    YgLock(a);
    NTSTATUS rc = Inspect(a, q->hDesiredVidPn, NULL, FALSE, &active);
    YgUnlock(a);
    q->IsVidPnSupported = NT_SUCCESS(rc);
    if (rc == STATUS_GRAPHICS_INVALID_VIDPN_TOPOLOGY || rc == STATUS_GRAPHICS_INVALID_VIDPN_PRESENT_PATH ||
        rc == STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE_MODE || rc == STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_TARGET_MODE)
        return STATUS_SUCCESS;
    return rc;
}
NTSTATUS APIENTRY YgEnum(HANDLE context, const DXGKARG_ENUMVIDPNCOFUNCMODALITY *q)
{
    YG_ADAPTER *a = context;
    BOOLEAN active = FALSE;
    YgLock(a);
    NTSTATUS rc = Inspect(a, q->hConstrainingVidPn, q, FALSE, &active);
    YgUnlock(a);
    return rc;
}
NTSTATUS APIENTRY YgCommit(HANDLE context, const DXGKARG_COMMITVIDPN *q)
{
    if (q->AffectedVidPnSourceId && q->AffectedVidPnSourceId != D3DDDI_ID_ALL)
        return STATUS_GRAPHICS_INVALID_VIDEO_PRESENT_SOURCE;
    YG_ADAPTER *a = context;
    BOOLEAN active = FALSE;
    NTSTATUS rc = STATUS_SUCCESS;
    YgLock(a);
    if (!a->screen.front) rc = STATUS_DEVICE_NOT_READY;
    else if (!q->Flags.PathPoweredOff) rc = Inspect(a, q->hFunctionalVidPn, NULL, TRUE, &active);
    if (NT_SUCCESS(rc)) {
        BOOLEAN wasVisible = YgVisible(a);
        a->active = active;
        YgTransition(a, wasVisible);
        if (!active && !q->Flags.PathPoweredOff) a->validImage = FALSE;
    }
    YgUnlock(a);
    return rc;
}
NTSTATUS APIENTRY YgUpdate(HANDLE context, const DXGKARG_UPDATEACTIVEVIDPNPRESENTPATH *q)
{
    UNREFERENCED_PARAMETER(context);
    return PathOK(&q->VidPnPresentPathInfo, FALSE) ? STATUS_SUCCESS : STATUS_GRAPHICS_INVALID_VIDPN_PRESENT_PATH;
}
NTSTATUS APIENTRY YgRecommend(HANDLE context, const DXGKARG_RECOMMENDFUNCTIONALVIDPN *q)
{
    UNREFERENCED_PARAMETER(context); UNREFERENCED_PARAMETER(q);
    return STATUS_GRAPHICS_NO_RECOMMENDED_FUNCTIONAL_VIDPN;
}
NTSTATUS APIENTRY YgCapabilities(HANDLE context, DXGKARG_QUERYVIDPNHWCAPABILITY *q)
{
    UNREFERENCED_PARAMETER(context);
    if (q->SourceId || q->TargetId) return STATUS_GRAPHICS_INVALID_VIDPN_PRESENT_PATH;
    RtlZeroMemory(&q->VidPnHWCaps, sizeof(q->VidPnHWCaps));
    return STATUS_SUCCESS;
}
