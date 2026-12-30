// SPDX-License-Identifier: MIT
// Included after the DDI declarations. Wrap the *outermost* callback so that
// early exits and failures during unwind cannot hide the original NTSTATUS.
#pragma once
static NTSTATUS APIENTRY YmAdd(IN_CONST_PDEVICE_OBJECT p, OUT_PPVOID ctx)
{
    YLOG("DDI.Add.enter",STATUS_PENDING,0,0,0);
    NTSTATUS s=MtkWddmDxgkAddDevice(p,ctx);
    YLOG("DDI.Add.exit",s,0,0,0);
    return s;
}
static NTSTATUS APIENTRY YmStart(IN_CONST_PVOID p, IN_PDXGK_START_INFO info,
    IN_PDXGKRNL_INTERFACE dx, OUT_PULONG sources, OUT_PULONG children)
{
    static volatile LONG bound;
    if (InterlockedCompareExchange(&bound,1,0)) {
        YLOG("DDI.Start.retryBlocked",STATUS_DEVICE_NOT_READY,0,0,0);
        return STATUS_DEVICE_NOT_READY;
    }
    YLOG("DDI.Start.enter",STATUS_PENDING,dx ? dx->Version : 0,
         info ? info->RequiredDmaQueueEntry : 0,info ? info->AdapterLuid.LowPart : 0);
    NTSTATUS s=MtkWddmDxgkStartDevice(p,info,dx,sources,children);
    YLOG("DDI.Start.exit",s,NT_SUCCESS(s) ? *sources : MAXULONG,
         NT_SUCCESS(s) ? *children : MAXULONG,g_DeviceContext.GpuId);
    return s;
}
static NTSTATUS APIENTRY YmStop(IN_CONST_PVOID p)
{
    YLOG("DDI.Stop.enter",STATUS_PENDING,g_DeviceContext.PowerSequenceStarted,0,0);
    NTSTATUS s=MtkWddmDxgkStopDevice(p);
    YLOG("DDI.Stop.exit",s,0,0,0);
    return s;
}
static NTSTATUS APIENTRY YmRemove(IN_CONST_PVOID p)
{
    YLOG("DDI.Remove.enter",STATUS_PENDING,0,0,0);
    NTSTATUS s=MtkWddmDxgkRemoveDevice(p);
    YLOG("DDI.Remove.exit",s,0,0,0);
    return s;
}
static NTSTATUS APIENTRY YmPower(IN_CONST_PVOID p, IN_ULONG uid,
    IN_DEVICE_POWER_STATE state, IN_POWER_ACTION action)
{
    YLOG("DDI.SetPower.enter",STATUS_PENDING,uid,state,action);
    NTSTATUS s=MtkWddmDxgkSetPowerState(p,uid,state,action);
    YLOG("DDI.SetPower.exit",s,uid,state,action);
    return s;
}
static NTSTATUS APIENTRY YmInterface(IN_CONST_PVOID p, IN_PQUERY_INTERFACE q)
{
    NTSTATUS s=MtkWddmDxgkQueryInterface(p,q);
    YHOT("DDI.QueryInterface",s,q && q->InterfaceType ? q->InterfaceType->Data1 : 0,
         q ? q->Version : 0,q ? q->Size : 0);
    return s;
}
