// SPDX-License-Identifier: MIT
// Bounded single-attempt flight recorder. Only the writer thread calls the
// filesystem while Dxgkrnl is active. No blocking, allocation or formatting
// in power, submission, ISR, DPC or MMIO callbacks. No wrapped slots.
#include <ntifs.h>
#include <ntstrsafe.h>
#include "ym_trace.h"

typedef struct {
    LARGE_INTEGER utc;
    PCSTR stage;
    NTSTATUS status;
    ULONG a,b,c,irql;
    volatile LONG ready;
} YM_RECORD;
static YM_RECORD records[YM_TRACE_SLOTS];
static volatile LONG count, hotCount, dropped, stopping, enabled;
static KEVENT wake;
static HANDLE writer, file;
static PDRIVER_OBJECT owner;
static LONG next;

static void log_error(NTSTATUS status, ULONG point)
{
    DbgPrintEx(DPFLTR_IHVVIDEO_ID,DPFLTR_ERROR_LEVEL,"YunluoMali: diagnostic %lu status %08lx\n",point,(ULONG)status);
    PIO_ERROR_LOG_PACKET p=IoAllocateErrorLogEntry(owner,sizeof(IO_ERROR_LOG_PACKET));
    if (p) {
        RtlZeroMemory(p,sizeof(*p));
        p->ErrorCode=IO_ERR_DRIVER_ERROR;
        p->FinalStatus=status;
        p->UniqueErrorValue=0x02720000u | point;
        p->DumpDataSize=sizeof(ULONG);
        p->DumpData[0]=(ULONG)status;
        IoWriteErrorLogEntry(p);
    }
}

VOID YmTrace(PCSTR label, NTSTATUS status, ULONG a, ULONG b, ULONG c, BOOLEAN hot)
{
    if (!enabled) return;
    if (hot && NT_SUCCESS(status) && InterlockedIncrement(&hotCount)>YM_TRACE_HOT) return;
    LONG index=InterlockedIncrement(&count)-1;
    if ((ULONG)index>=YM_TRACE_SLOTS) { InterlockedIncrement(&dropped); return; }
    YM_RECORD *r=&records[index];
    KeQuerySystemTime(&r->utc);
    r->stage=label; r->status=status; r->a=a; r->b=b; r->c=c;
    r->irql=KeGetCurrentIrql();
    InterlockedExchange(&r->ready,1);
    if (r->irql<=DISPATCH_LEVEL) KeSetEvent(&wake,IO_NO_INCREMENT,FALSE);
}

static NTSTATUS flush_records(void)
{
    CHAR buf[3072];
    ULONG used=0;
    LONG idx=next;
    while (idx<YM_TRACE_SLOTS && sizeof(buf)-used>=192 &&
           InterlockedCompareExchange(&records[idx].ready,1,1)) {
        const YM_RECORD *r=&records[idx];
        TIME_FIELDS t;
        LARGE_INTEGER utc=r->utc;
        RtlTimeToTimeFields(&utc,&t);
        NTSTATUS st=RtlStringCbPrintfA(buf+used,sizeof(buf)-used,
            "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ #%04ld irql=%u %-36s status=%08lX a=%08lX b=%08lX c=%08lX\r\n",
            t.Year,t.Month,t.Day,t.Hour,t.Minute,t.Second,t.Milliseconds,idx+1,(unsigned)r->irql,
            r->stage,(ULONG)r->status,r->a,r->b,r->c);
        if (!NT_SUCCESS(st)) return st;
        used+=(ULONG)strlen(buf+used); ++idx;
    }
    if (!used) return STATUS_SUCCESS;
    IO_STATUS_BLOCK io;
    NTSTATUS st=ZwWriteFile(file,NULL,NULL,NULL,&io,buf,used,NULL,NULL);
    if (!NT_SUCCESS(st)) return st;
    if (io.Information!=used) return STATUS_DEVICE_DATA_ERROR;
    next=idx;
    return STATUS_SUCCESS;
}

static VOID trace_worker(PVOID arg)
{
    UNREFERENCED_PARAMETER(arg);
    LARGE_INTEGER delay={.QuadPart=-2500000}; // DIRQL entries cannot signal wake.
    for (;;) {
        LONG before=next;
        NTSTATUS status=flush_records();
        if (!NT_SUCCESS(status)) { log_error(status,6); break; }
        if (next!=before) continue;
        if (InterlockedCompareExchange(&stopping,0,0)) {
            if (next<YM_TRACE_SLOTS && InterlockedCompareExchange(&records[next].ready,1,1)) continue;
            break;
        }
        KeWaitForSingleObject(&wake,Executive,KernelMode,FALSE,&delay);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

NTSTATUS YmTraceStart(PDRIVER_OBJECT driver)
{
    owner=driver;
    UNICODE_STRING path;
    RtlInitUnicodeString(&path,L"\\SystemRoot" YM_TRACE_FILE);
    OBJECT_ATTRIBUTES attr;
    IO_STATUS_BLOCK io;
    InitializeObjectAttributes(&attr,&path,OBJ_KERNEL_HANDLE|OBJ_CASE_INSENSITIVE,NULL,NULL);
    /* Best-effort boot-time trace: never gate driver initialization on a lease
     * or fail DriverEntry if the log file cannot be opened during early boot. */
    NTSTATUS st=ZwCreateFile(&file,FILE_APPEND_DATA|FILE_READ_ATTRIBUTES|SYNCHRONIZE,&attr,&io,
         NULL,FILE_ATTRIBUTE_NORMAL,FILE_SHARE_READ,FILE_OPEN_IF,
         FILE_OPEN_REPARSE_POINT|FILE_NON_DIRECTORY_FILE|FILE_WRITE_THROUGH|FILE_SYNCHRONOUS_IO_NONALERT,
         NULL,0);
    if (!NT_SUCCESS(st)) {
        file=NULL;
        return STATUS_SUCCESS;
    }
    FILE_STANDARD_INFORMATION size;
    FILE_BASIC_INFORMATION basic;
    st=ZwQueryInformationFile(file,&io,&size,sizeof(size),FileStandardInformation);
    if (NT_SUCCESS(st)) st=ZwQueryInformationFile(file,&io,&basic,sizeof(basic),FileBasicInformation);
    if (!NT_SUCCESS(st) || size.NumberOfLinks!=1 || size.EndOfFile.QuadPart<0 ||
        size.EndOfFile.QuadPart>YM_TRACE_MAX_FILE-192*YM_TRACE_SLOTS ||
        (basic.FileAttributes&FILE_ATTRIBUTE_REPARSE_POINT)) {
        ZwClose(file); file=NULL;
        return STATUS_SUCCESS;
    }
    KeInitializeEvent(&wake,SynchronizationEvent,FALSE);
    InterlockedExchange(&enabled,1);
    YLOG("Trace.BootLoad",STATUS_SUCCESS,0x0303,0,0);
    st=flush_records();
    if (NT_SUCCESS(st)) {
        InitializeObjectAttributes(&attr,NULL,OBJ_KERNEL_HANDLE,NULL,NULL);
        st=PsCreateSystemThread(&writer,SYNCHRONIZE,&attr,NULL,NULL,trace_worker,NULL);
    }
    if (!NT_SUCCESS(st)) {
        log_error(st,3); InterlockedExchange(&enabled,0); ZwClose(file); file=NULL;
    }
    return STATUS_SUCCESS;
}
VOID YmTraceEnd(void)
{
    if (!writer) return;
    YLOG("Trace.Close",STATUS_SUCCESS,count,hotCount,dropped);
    InterlockedExchange(&enabled,0);
    InterlockedExchange(&stopping,1);
    KeSetEvent(&wake,IO_NO_INCREMENT,FALSE);
    ZwWaitForSingleObject(writer,FALSE,NULL);
    ZwClose(writer); writer=NULL;
    ZwClose(file); file=NULL;
}
