#pragma once
#include "scanout.h"

/* One firmware-owned output, one native primary. No Mali or MMSYS register
 * accesses, interrupts, D3D allocations or power/clock programming. */
typedef struct {
    KMUTEX lock;
    DXGKRNL_INTERFACE dx;
    DXGK_DISPLAY_INFORMATION post;
    YG_SCREEN screen;
    BOOLEAN adapterOn, panelOn, visible, active, validImage;
    volatile LONG console; /* -1 closed, 0 available, 1 executing a crash DDI */
} YG_ADAPTER;

static inline void YgLock(YG_ADAPTER *a)
{
    KeWaitForSingleObject(&a->lock, Executive, KernelMode, FALSE, NULL);
}
static inline void YgUnlock(YG_ADAPTER *a)
{
    KeReleaseMutex(&a->lock, FALSE);
}
static inline BOOLEAN YgVisible(const YG_ADAPTER *a)
{
    return a->adapterOn && a->panelOn && a->visible && a->active;
}
void YgTransition(YG_ADAPTER *a, BOOLEAN wasVisible);

DXGKDDI_ISSUPPORTEDVIDPN YgSupported;
DXGKDDI_RECOMMENDFUNCTIONALVIDPN YgRecommend;
DXGKDDI_ENUMVIDPNCOFUNCMODALITY YgEnum;
DXGKDDI_COMMITVIDPN YgCommit;
DXGKDDI_UPDATEACTIVEVIDPNPRESENTPATH YgUpdate;
DXGKDDI_RECOMMENDMONITORMODES YgMonitor;
DXGKDDI_QUERYVIDPNHWCAPABILITY YgCapabilities;
