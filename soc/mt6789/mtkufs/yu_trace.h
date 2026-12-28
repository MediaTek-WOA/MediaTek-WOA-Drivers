/* Startup evidence uses only official Storport APIs. DriverEntry remains
 * RAM-only until first legitimate PASSIVE adapter callback can persist it.
 * No registry call at DIRQL; failed trace writes never alter realUFS results.
 */
#pragma once
#include <intrin.h>
#pragma intrinsic(_InterlockedIncrement)
#pragma intrinsic(_InterlockedCompareExchange)
#define YU_TRACE_MAGIC 0x59555234u
#define YU_STAGE_DRIVER_ENTRY 1u
#define YU_STAGE_STORPORT_REGISTRATION_RETURN 2u
#define YU_STAGE_FIND_ENTER 3u
#define YU_STAGE_FIND_RETURN 4u
#define YU_STAGE_HW_INITIALIZE_OBSERVED 5u
#define YU_STAGE_PASSIVE_ENTER 6u
#define YU_STAGE_FIRST_FAILURE 7u
#define YU_STAGE_BEFORE_TEARDOWN 8u
#define YU_STAGE_AFTER_TEARDOWN 9u
#define YU_STAGE_PASSIVE_RETURN 10u

typedef struct YU_TRACE_RECORD {
    ULONG magic,size,schema,stage,result,firstFailure,sequence,adapterId,attempt;
    ULONG timeLow,timeHigh,irql,hwInitializeSeen,passiveRegistrationResult,passiveSeen;
    ULONG registersValid,hce,hcs,is,ie,trlDoorbell,tmDoorbell,trlRunStop,tmRunStop;
    ULONG ocs,ocsValid,hciVersion,dmaAddress,dmaBytes,configBus,configRanges,configFlags;
    ULONG previousRegistryWriteStatus,registrationReturnAvailable;
} YU_TRACE_RECORD;
typedef struct YU_TRACE_CONTEXT {
    ULONG adapterId,attempt,sequence,firstFailure,configBus,configRanges,configFlags;
    ULONG hwInitializeSeen,passiveRegistrationResult,passiveSeen,persistAllowed;
    ULONG registryWriteStatus,entryPersisted,registrationPersisted;
    YU_TRACE_RECORD first,hwInitialize;
    ULONG deferred,journalCount,journalDropped,firstJournaled;
    struct { YU_TRACE_RECORD record; const CHAR *label; } journal[96];
} YU_TRACE_CONTEXT;
C_ASSERT(sizeof(YU_TRACE_RECORD)==34*sizeof(ULONG));
static YU_TRACE_RECORD mYuEntryRecord,mYuRegistrationRecord;
static LONG mYuAdapterCounter;
static ULONG mYuEntryCaptured,mYuRegistrationCaptured;
static CHAR mYuRunName[32];

static void yu_ascii_append(CHAR *out,SIZE_T cap,const CHAR *text)
{
    SIZE_T n=0; while(n<cap && out[n]) n++;
    while(*text && n+1<cap) out[n++]=*text++;
    if(n<cap) out[n]=0;
}
static void yu_ascii_hex(CHAR *out,SIZE_T cap,ULONG value)
{
    CHAR text[9]; ULONG i;
    for(i=0;i<8;i++) text[i]="0123456789ABCDEF"[(value>>(28-i*4))&15];
    text[8]=0; yu_ascii_append(out,cap,text);
}
static ULONG yu_trace_irql(PVOID extension)
{
    KIRQL irql=0; ULONG status;
    status=StorPortExtendedFunction(ExtFunctionGetCurrentIrql,extension,&irql);
    return status==STOR_STATUS_SUCCESS?(ULONG)irql:0xffffffffu;
}
static void yu_trace_base(YU_TRACE_RECORD *record,ULONG stage,ULONG result,ULONG irql)
{
    LARGE_INTEGER time;
    RtlZeroMemory(record,sizeof(*record));
    StorPortQuerySystemTime(&time);
    record->magic=YU_TRACE_MAGIC; record->size=sizeof(*record); record->schema=1;
    record->stage=stage; record->result=result; record->irql=irql;
    record->timeLow=time.LowPart; record->timeHigh=(ULONG)time.HighPart;
    record->registrationReturnAvailable=mYuRegistrationCaptured;
}
static void yu_trace_driver_begin(void)
{
    yu_trace_base(&mYuEntryRecord,YU_STAGE_DRIVER_ENTRY,0,PASSIVE_LEVEL);
    mYuEntryRecord.configFlags=15;
    mYuEntryCaptured=1; mYuRegistrationCaptured=0; mYuRunName[0]=0;
    yu_ascii_append(mYuRunName,sizeof(mYuRunName),"Run-");
    yu_ascii_hex(mYuRunName,sizeof(mYuRunName),mYuEntryRecord.timeHigh);
    yu_ascii_hex(mYuRunName,sizeof(mYuRunName),mYuEntryRecord.timeLow);
}
static void yu_trace_driver_return(ULONG registrationResult)
{
    yu_trace_base(&mYuRegistrationRecord,YU_STAGE_STORPORT_REGISTRATION_RETURN,registrationResult,PASSIVE_LEVEL);
    mYuRegistrationCaptured=1;
    mYuRegistrationRecord.registrationReturnAvailable=1;
}
static void yu_trace_attempt(YU_TRACE_CONTEXT *context)
{
    if(!context->adapterId) context->adapterId=(ULONG)InterlockedIncrement(&mYuAdapterCounter);
    context->attempt++; context->sequence=0; context->firstFailure=0;
    context->hwInitializeSeen=0; context->passiveSeen=0; context->passiveRegistrationResult=0;
    context->registryWriteStatus=STOR_STATUS_SUCCESS; context->persistAllowed=1;
    context->deferred=0; context->journalCount=0; context->journalDropped=0; context->firstJournaled=0;
}
/* Called only inside knownPASSIVE FindAdapter/passive-init scopes. The
 * registered buffer also satisfies actual stockRegistryWrite range policy.
 * No legacywrite mirror. Every sequence value name is new; no oldrun reset.
 */
static void yu_trace_write_record(PVOID extension,YU_TRACE_CONTEXT *context,const YU_TRACE_RECORD *source,const CHAR *label)
{
    CHAR valueName[144]={0}; YU_TRACE_RECORD record=*source;
    ULONG size=sizeof(record); PUCHAR buffer;
    if(!context->persistAllowed) return;
    record.previousRegistryWriteStatus=context->registryWriteStatus;
    yu_ascii_append(valueName,sizeof(valueName),"R4_");
    yu_ascii_append(valueName,sizeof(valueName),mYuRunName);
    yu_ascii_append(valueName,sizeof(valueName),"_A"); yu_ascii_hex(valueName,sizeof(valueName),context->adapterId);
    yu_ascii_append(valueName,sizeof(valueName),"_F"); yu_ascii_hex(valueName,sizeof(valueName),context->attempt);
    yu_ascii_append(valueName,sizeof(valueName),"_S"); yu_ascii_hex(valueName,sizeof(valueName),record.sequence);
    yu_ascii_append(valueName,sizeof(valueName),"_"); yu_ascii_append(valueName,sizeof(valueName),label);
    buffer=StorPortAllocateRegistryBuffer(extension,&size);
    if(!buffer) { context->registryWriteStatus=STOR_STATUS_INSUFFICIENT_RESOURCES; return; }
    if(size<sizeof(record)) { StorPortFreeRegistryBuffer(extension,buffer); context->registryWriteStatus=STOR_STATUS_BUFFER_TOO_SMALL; return; }
    RtlCopyMemory(buffer,&record,sizeof(record));
    context->registryWriteStatus=StorPortRegistryWriteAdapterKey(extension,(PUCHAR)"YunluoR4Trace",(PUCHAR)valueName,REG_BINARY,buffer,sizeof(record));
    StorPortFreeRegistryBuffer(extension,buffer);
}
/* Critical initialization records are captured in bounded adapter RAM.
 * Sequence and timestamp describe capture, not the later registry flush.
 * Labels are static strings in the driver image; no allocation is needed. */
static void yu_trace_persist(PVOID extension,YU_TRACE_CONTEXT *context,const YU_TRACE_RECORD *source,const CHAR *label)
{
    YU_TRACE_RECORD record=*source;
    if(!context->persistAllowed) return;
    record.sequence=++context->sequence; record.adapterId=context->adapterId; record.attempt=context->attempt;
    record.registrationReturnAvailable=mYuRegistrationCaptured;
    if(context->deferred) {
        ULONG index=context->journalCount;
        if(index>=RTL_NUMBER_OF(context->journal)) { context->journalDropped++; return; }
        context->journal[index].record=record; context->journal[index].label=label;
        context->journalCount=index+1;
        if(record.stage==YU_STAGE_FIRST_FAILURE) context->firstJournaled=1;
        return;
    }
    yu_trace_write_record(extension,context,&record,label);
}
static void yu_trace_defer_begin(YU_TRACE_CONTEXT *context)
{
    context->journalCount=0; context->journalDropped=0; context->firstJournaled=0; context->deferred=1;
}
/* Only the legitimate PASSIVE initialization scope calls this after the
 * NOP/Query outcome and any teardown snapshots. It never runs at DIRQL. */
static void yu_trace_flush(PVOID extension,YU_TRACE_CONTEXT *context)
{
    ULONG index;
    context->deferred=0;
    for(index=0;index<context->journalCount;index++)
        yu_trace_write_record(extension,context,&context->journal[index].record,context->journal[index].label);
    if(context->journalDropped) {
        YU_TRACE_RECORD overflow;
        if(context->firstFailure && !context->firstJournaled)
            yu_trace_persist(extension,context,&context->first,"FirstFailureRetainedOutsideFullJournal");
        yu_trace_base(&overflow,35,context->journalDropped,PASSIVE_LEVEL);
        overflow.firstFailure=context->firstFailure;
        yu_trace_persist(extension,context,&overflow,"RamJournalOverflow");
    }
    context->journalCount=0;
}
static void yu_trace_entry_records(PVOID extension,YU_TRACE_CONTEXT *context)
{
    if(mYuEntryCaptured && !context->entryPersisted) { yu_trace_persist(extension,context,&mYuEntryRecord,"DriverEntryCaptured"); context->entryPersisted=1; }
    if(mYuRegistrationCaptured && !context->registrationPersisted) { yu_trace_persist(extension,context,&mYuRegistrationRecord,"StorPortRegistrationReturnCaptured"); context->registrationPersisted=1; }
}
