/* Independent MT6789 ACPI Storport miniport. No Microsoft driver binary patch.
 * Firmware owns PHY, rails, clocks and link establishment. This driver owns
 * all OS UTP rings and data buffers. It never maps clock/PHY registers or
 * changes UFS gear, parent, frequency, refclk, regulator or reset registers.
 */
#include <ntddk.h>
#include <storport.h>
#include "ufs_wire.h"
#include "yu_trace.h"
#include "yu_cow.h"
#include "yu_gpt.h"
#include "mtk_gpt_compat.h"

#define YU_MMIO_BASE 0x11270000u
#define YU_MMIO_SIZE 0x2300u
#define R_VERSION 0x08u
#define R_IS 0x20u
#define R_IE 0x24u
#define R_HCS 0x30u
#define R_HCE 0x34u
#define R_UECPA 0x38u
#define R_UIC_CMD 0x90u
#define R_UIC_ARG1 0x94u
#define R_UIC_ARG2 0x98u
#define R_UIC_ARG3 0x9cu
#define R_TRLLO 0x50u
#define R_TRLHI 0x54u
#define R_TRLDB 0x58u
#define R_TRLCLR 0x5cu
#define R_TRLRSR 0x60u
#define R_TMRLO 0x70u
#define R_TMRHI 0x74u
#define R_TMRDB 0x78u
#define R_TMRCLR 0x7cu
#define R_TMRRSR 0x80u
#define IS_COMPLETE 1u
#define IS_TM_COMPLETE (1u<<9)
#define IS_FATAL ((1u<<11)|(1u<<16)|(1u<<17)|(1u<<18))
#define IE_MASK (IS_COMPLETE|IS_FATAL)
#define IS_UIC_COMPLETE 0x400u

C_ASSERT(sizeof(YU_TRD)==32);
C_ASSERT(sizeof(YU_PRD)==16);
C_ASSERT(sizeof(YU_TASK)==80);

typedef struct YU_LUN_VIEW {
    ULONGLONG lastLba;
    ULONG blockBytes;
    BOOLEAN geometryReady, gptStarted, gptDone;
    YU_GPT_VIEW gpt;
    MTK_GPT_COMPAT mtkGpt;
} YU_LUN_VIEW;
typedef enum YU_ACTIVE_KIND {
    YuActiveSrb=0, YuActiveCapacity16, YuActiveCapacity10, YuActiveGptRead
} YU_ACTIVE_KIND;
typedef struct YU_RW {
    ULONGLONG lba;
    ULONG blocks;
    BOOLEAN write;
} YU_RW;

typedef struct YU_ADAPTER {
    PUCHAR mmio, dma, dmaAllocation;
    ULONG dmaAddress;
    PSCSI_REQUEST_BLOCK active;
    UCHAR tag;
    BOOLEAN online, ownsQueues, linkRecovered;
    ULONG lastInterrupt, lastOcs, lastHcs, lastFailure, hciVersion, initFlagReads;
    YU_TRACE_CONTEXT trace;
    PVOID policyArena;
    PUCHAR gptStorage;
    YU_COW cow;
    YU_LUN_VIEW lunView[8];
    YU_ACTIVE_KIND activeKind;
    ULONG internalBytes;
} YU_ADAPTER;
static void trace_first_failure(YU_ADAPTER *a,ULONG reason);
static BOOLEAN start_io(PVOID extension,PSCSI_REQUEST_BLOCK srb);

/* These unique error values identify the exact failing callback condition in
 * standard Storport error records. They do not infer a cause from Code10. */
#define FAIL_RESOURCE 0x55460101u
#define FAIL_MAPPING 0x55460102u
#define FAIL_ALLOCATE 0x55460103u
#define FAIL_DMA_ADDRESS 0x55460104u
#define FAIL_DMA_LENGTH 0x55460105u
#define FAIL_DMA_BOUNDARY 0x55460106u
#define FAIL_HCE 0x55460201u
#define FAIL_DEVICE_PRESENT 0x55460202u
#define FAIL_OLD_DOORBELL 0x55460203u
#define FAIL_LIST_STOP 0x55460204u
#define FAIL_LIST_READY 0x55460205u
#define FAIL_NOP_TIMEOUT 0x55460206u
#define FAIL_NOP_OCS 0x55460207u
#define FAIL_NOP_RESPONSE 0x55460208u
#define FAIL_UIC_NOT_READY 0x55460501u
#define FAIL_LINK_UIC_TIMEOUT 0x55460502u
#define FAIL_LINK_UIC_RESULT 0x55460503u
#define FAIL_LINK_NO_DEVICE 0x55460504u
#define FAIL_INIT_QUERY_TIMEOUT 0x55460505u
#define FAIL_INIT_QUERY_OCS 0x55460506u
#define FAIL_INIT_QUERY_RESPONSE 0x55460507u
#define FAIL_DEVICE_INIT_BUSY 0x55460508u
#define FAIL_UIC_STALE_COMPLETION 0x55460601u
#define FAIL_UIC_ARGS_READBACK 0x55460602u
#define FAIL_STARTUP_FATAL_INTERRUPT 0x55460603u
#define FAIL_AHIT_NOT_PAUSED 0x55460701u
#define FAIL_MTK_LINK_LOST 0x55460702u
#define FAIL_AH8_IDLE_TIMEOUT 0x55460703u
#define FAIL_AH8_EXIT_TIMEOUT 0x55460704u
#define FAIL_MTK_LINK_STATE 0x55460705u
#define FAIL_POLICY_ALLOCATE 0x55460801u

static ULONG find_failure(YU_ADAPTER *a,ULONG reason,ULONG result)
{
    a->lastFailure=reason;
    trace_first_failure(a,reason);
    StorPortLogError(a,NULL,0,0,0,SP_INTERNAL_ADAPTER_ERROR,reason);
    return result;
}
static BOOLEAN hardware_failure(YU_ADAPTER *a,ULONG reason)
{
    a->lastFailure=reason;
    trace_first_failure(a,reason);
    return FALSE;
}

static ULONG read_reg(YU_ADAPTER *a, ULONG offset)
{
    return StorPortReadRegisterUlong(a,(PULONG)(a->mmio+offset));
}
static void write_reg(YU_ADAPTER *a, ULONG offset, ULONG value)
{
    StorPortWriteRegisterUlong(a,(PULONG)(a->mmio+offset),value);
}
static void trace_snapshot(YU_ADAPTER *a,ULONG stage,ULONG result,YU_TRACE_RECORD *record)
{
    yu_trace_base(record,stage,result,yu_trace_irql(a));
    record->firstFailure=a->trace.firstFailure;
    record->hwInitializeSeen=a->trace.hwInitializeSeen;
    record->passiveRegistrationResult=a->trace.passiveRegistrationResult;
    record->passiveSeen=a->trace.passiveSeen;
    record->dmaAddress=a->dmaAddress; record->dmaBytes=YU_DMA_BYTES;
    record->configBus=a->trace.configBus; record->configRanges=a->trace.configRanges;
    record->configFlags=a->trace.configFlags;
    if(a->mmio) {
        record->registersValid=1u|(a->ownsQueues?2u:0u)|(a->online?4u:0u);
        record->hce=read_reg(a,R_HCE); record->hcs=read_reg(a,R_HCS);
        record->is=read_reg(a,R_IS); record->ie=read_reg(a,R_IE);
        record->trlDoorbell=read_reg(a,R_TRLDB); record->tmDoorbell=read_reg(a,R_TMRDB);
        record->trlRunStop=read_reg(a,R_TRLRSR); record->tmRunStop=read_reg(a,R_TMRRSR);
        record->hciVersion=read_reg(a,R_VERSION);
    }
    if(a->dma && a->ownsQueues) {
        MemoryBarrier(); record->ocs=((YU_TRD *)a->dma)->ocs&0xff; record->ocsValid=1;
    }
}
static void trace_marker(YU_ADAPTER *a,ULONG stage,ULONG result,const CHAR *label)
{
    YU_TRACE_RECORD record;
    trace_snapshot(a,stage,result,&record);
    yu_trace_persist(a,&a->trace,&record,label);
}
static void trace_first_failure(YU_ADAPTER *a,ULONG reason)
{
    if(InterlockedCompareExchange((volatile LONG *)&a->trace.firstFailure,(LONG)reason,0)!=0) return;
    trace_snapshot(a,YU_STAGE_FIRST_FAILURE,reason,&a->trace.first);
    yu_trace_persist(a,&a->trace,&a->trace.first,"FirstFailure");
}
static BOOLEAN wait_reg(YU_ADAPTER *a, ULONG offset, ULONG mask, ULONG value, ULONG us)
{
    ULONG n;
    for(n=0;n<us;n+=10) {
        if((read_reg(a,offset)&mask)==value) return TRUE;
        StorPortStallExecution(10);
    }
    return FALSE;
}
#include "yu_mtk_ah8.h"
static BOOLEAN pause_auto_hibern8(YU_ADAPTER *a)
{
    YU_MTK_PAUSE_RECORD record;
    YU_MTK_PAUSE_RESULT result;
    trace_marker(a,30,read_reg(a,0x18u),"AHITBeforeOwnershipPause");
    result=yu_mtk_pause_ah8(a,&record);
    trace_marker(a,31,record.hwVersion,"MTKHardwareVersionObserved");
    trace_marker(a,32,record.probeBefore,"MTKProbeBeforeAHITPause");
    trace_marker(a,33,record.ahitAfter,"AHITPauseReadback");
    trace_marker(a,34,record.probeAfter,"MTKProbeAfterAHITPause");
    trace_marker(a,36,record.selectorAfter,"MTKDebugSelectorReadback");
    trace_marker(a,37,(ULONG)result,"AH8PauseOutcome");
    switch(result) {
    case YuMtkPauseUp:
    case YuMtkPauseNeedsLink:
        /* UP or truly-down is a physical observation, not online. The
         * subsequent live DP/UCRDY/list gates choose LINK or adoption,
         * and the real NOP/device-init response remains mandatory. */
        return TRUE;
    case YuMtkPauseLost: return hardware_failure(a,FAIL_MTK_LINK_LOST);
    case YuMtkPauseFatal: return hardware_failure(a,FAIL_STARTUP_FATAL_INTERRUPT);
    case YuMtkPauseHceOff: return hardware_failure(a,FAIL_HCE);
    case YuMtkPauseAhitNotPaused: return hardware_failure(a,FAIL_AHIT_NOT_PAUSED);
    case YuMtkPauseIdleTimeout: return hardware_failure(a,FAIL_AH8_IDLE_TIMEOUT);
    case YuMtkPauseExitTimeout: return hardware_failure(a,FAIL_AH8_EXIT_TIMEOUT);
    default: return hardware_failure(a,FAIL_MTK_LINK_STATE);
    }
}
static void complete(YU_ADAPTER *a, PSCSI_REQUEST_BLOCK srb, UCHAR status)
{
    srb->SrbStatus=status;
    StorPortNotification(RequestComplete,a,srb);
}
static void complete_good(YU_ADAPTER *a,PSCSI_REQUEST_BLOCK srb,ULONG bytes)
{
    srb->ScsiStatus=SCSISTAT_GOOD;
    srb->DataTransferLength=bytes;
    complete(a,srb,SRB_STATUS_SUCCESS);
}
static void complete_sense(YU_ADAPTER *a,PSCSI_REQUEST_BLOCK srb,UCHAR key,UCHAR asc,UCHAR ascq)
{
    UCHAR sense[18]={0};
    ULONG bytes=srb->SenseInfoBufferLength;
    UCHAR status=SRB_STATUS_ERROR;
    srb->DataTransferLength=0; srb->ScsiStatus=SCSISTAT_CHECK_CONDITION;
    sense[0]=0x70; sense[2]=key; sense[7]=10; sense[12]=asc; sense[13]=ascq;
    if(srb->SenseInfoBuffer && bytes) {
        if(bytes>sizeof(sense)) bytes=sizeof(sense);
        StorPortMoveMemory(srb->SenseInfoBuffer,sense,bytes);
        srb->SenseInfoBufferLength=(UCHAR)bytes;
        status|=SRB_STATUS_AUTOSENSE_VALID;
    }
    complete(a,srb,status);
}
static ULONGLONG be64_load(const UCHAR *p)
{
    return ((ULONGLONG)yu_be32_load(p)<<32)|yu_be32_load(p+4);
}
static void be64_store(UCHAR *p,ULONGLONG value)
{
    yu_be32_store(p,(ULONG)(value>>32)); yu_be32_store(p+4,(ULONG)value);
}
/* Return 0 for a different command, 1 for a decoded command, -1 for a
 * malformed read/write CDB. WRITE FUA/DPO flags do not escape RAM policy. */
static int decode_rw(const UCHAR *cdb,ULONG cdbBytes,YU_RW *rw)
{
    ULONG expected;
    yu_zero(rw,sizeof(*rw));
    if(!cdbBytes) return 0;
    switch(cdb[0]) {
    case 0x08: case 0x0a: expected=6; break;
    case 0x28: case 0x2a: expected=10; break;
    case 0xa8: case 0xaa: expected=12; break;
    case 0x88: case 0x8a: expected=16; break;
    default: return 0;
    }
    if(cdbBytes!=expected) return -1;
    rw->write=(cdb[0]==0x0a || cdb[0]==0x2a || cdb[0]==0xaa || cdb[0]==0x8a);
    if(expected==6) {
        rw->lba=((ULONG)(cdb[1]&0x1f)<<16)|((ULONG)cdb[2]<<8)|cdb[3];
        rw->blocks=cdb[4]?cdb[4]:256u;
    } else if(expected==10) {
        rw->lba=yu_be32_load(cdb+2); rw->blocks=((ULONG)cdb[7]<<8)|cdb[8];
    } else if(expected==12) {
        rw->lba=yu_be32_load(cdb+2); rw->blocks=yu_be32_load(cdb+6);
    } else {
        rw->lba=be64_load(cdb+2); rw->blocks=yu_be32_load(cdb+10);
    }
    return 1;
}
/* The final submission gate uses the actual CDB and transfer direction.
 * Unknown/vendor, ATA/security-out and every unimplemented media modifier
 * are never issued to protected LUN0/1, even when carrying no payload. */
static BOOLEAN read_only_cdb(const UCHAR *cdb,ULONG cdbBytes,ULONG direction,ULONG bytes)
{
    ULONG expected=0;
    BOOLEAN noData=FALSE;
    if(!cdbBytes || direction==1) return FALSE;
    switch(cdb[0]) {
    case 0x00: expected=6; noData=TRUE; break; /* TEST UNIT READY */
    case 0x03: case 0x08: case 0x12: case 0x1a: case 0x1c: expected=6; break;
    case 0x25: case 0x28: case 0x37: case 0x3c: case 0x4d:
    case 0x5a: case 0x5e: expected=10; break;
    case 0x88: case 0x8c: expected=16; break;
    case 0xa0: case 0xa2: case 0xa8: case 0xb7: expected=12; break;
    case 0x9e:
        expected=16;
        if(cdbBytes!=16 || ((cdb[1]&0x1f)!=0x10 && (cdb[1]&0x1f)!=0x12)) return FALSE;
        break;
    case 0xa3:
        expected=12;
        if(cdbBytes!=12 || ((cdb[1]&0x1f)!=0x0a && (cdb[1]&0x1f)!=0x0c && (cdb[1]&0x1f)!=0x0d)) return FALSE;
        break;
    case 0x2f: expected=10; noData=TRUE; break;
    case 0x8f: expected=16; noData=TRUE; break;
    case 0xaf: expected=12; noData=TRUE; break;
    default: return FALSE;
    }
    if(cdbBytes!=expected) return FALSE;
    if(noData) {
        if(bytes || direction) return FALSE;
        if(cdb[0]!=0x00 && (cdb[1]&6)) return FALSE; /* VERIFY BYTCHK */
        return TRUE;
    }
    return bytes ? direction==2 : direction==0;
}
static BOOLEAN initialize_policy(YU_ADAPTER *a)
{
    ULONG cowBytes=yu_cow_arena_bytes(YU_COW_DEFAULT_DATA_BYTES),total;
    PVOID arena=NULL;
    if(a->cow.ready) return TRUE; /* bus reset/restart keeps acknowledged RAM */
    total=cowBytes+8u*YU_GPT_STORAGE_BYTES;
    if(!cowBytes || StorPortAllocatePool(a,total,0x38505559u,&arena)!=STOR_STATUS_SUCCESS || !arena)
        return hardware_failure(a,FAIL_POLICY_ALLOCATE);
    a->policyArena=arena; a->gptStorage=(PUCHAR)arena+cowBytes;
    if(yu_cow_init(&a->cow,arena,YU_COW_DEFAULT_DATA_BYTES)!=YuCowSuccess)
        return hardware_failure(a,FAIL_POLICY_ALLOCATE);
    yu_zero(a->lunView,sizeof(a->lunView));
    return TRUE;
}
static BOOLEAN record_capacity(YU_ADAPTER *a,UCHAR lun,const UCHAR *cdb,ULONG cdbBytes,const UCHAR *data,ULONG bytes)
{
    YU_LUN_VIEW *view=&a->lunView[lun];
    ULONGLONG last;
    ULONG block;
    if(cdbBytes==10 && cdb[0]==0x25 && bytes>=8 && !(cdb[8]&1) && !yu_be32_load(cdb+2)) {
        last=yu_be32_load(data); block=yu_be32_load(data+4);
        if(last==0xffffffffULL) return FALSE; /* READ CAPACITY16 is required */
    } else if(cdbBytes==16 && cdb[0]==0x9e && (cdb[1]&0x1f)==0x10 && bytes>=12 &&
              !(cdb[14]&1) && !be64_load(cdb+2)) {
        last=be64_load(data); block=yu_be32_load(data+8);
    } else return FALSE;
    if(block<512 || block>4096 || (block&(block-1u)) || last>(~0ULL/block)-1ULL) return FALSE;
    if(view->geometryReady && (view->blockBytes!=block || view->lastLba!=last)) return FALSE;
    view->blockBytes=block; view->lastLba=last; view->geometryReady=TRUE;
    return TRUE;
}
static BOOLEAN rw_range(const YU_LUN_VIEW *view,const YU_RW *rw,ULONG bytes,ULONGLONG *offset)
{
    ULONGLONG expected;
    if(!view->geometryReady || rw->lba>view->lastLba ||
       (rw->blocks && (ULONGLONG)rw->blocks-1ULL>view->lastLba-rw->lba)) return FALSE;
    expected=(ULONGLONG)rw->blocks*view->blockBytes;
    if(expected!=bytes || expected>YU_MAX_TRANSFER) return FALSE;
    *offset=rw->lba*view->blockBytes;
    return TRUE;
}
static void issue_internal_read(YU_ADAPTER *a,PSCSI_REQUEST_BLOCK srb,YU_ACTIVE_KIND kind,
                               const UCHAR *cdb,ULONG cdbBytes,ULONG bytes)
{
    YU_TRD *trd=(YU_TRD *)a->dma;
    YU_COMMAND *cmd=(YU_COMMAND *)(a->dma+YU_COMMAND_OFFSET);
    a->active=srb; a->activeKind=kind; a->internalBytes=bytes;
    yu_command(trd,cmd,a->dmaAddress+YU_COMMAND_OFFSET,a->dmaAddress+YU_DATA_OFFSET,
               srb->Lun,++a->tag,cdb,cdbBytes,bytes,2);
    if(a->hciVersion<=0x110u) trd->header&=0x0fffffffu;
    /* Internal geometry/GPT discovery has the same final read-only gate. */
    if(!read_only_cdb(cmd->request+16,cdbBytes,2,bytes)) {
        a->active=NULL; a->activeKind=YuActiveSrb;
        complete_sense(a,srb,5,0x24,0); return;
    }
    srb->SrbStatus=SRB_STATUS_PENDING;
    write_reg(a,R_TRLDB,1);
}
static void issue_capacity(YU_ADAPTER *a,PSCSI_REQUEST_BLOCK srb,BOOLEAN legacy)
{
    UCHAR cdb[16]={0};
    if(legacy) { cdb[0]=0x25; issue_internal_read(a,srb,YuActiveCapacity10,cdb,10,8); }
    else {
        cdb[0]=0x9e; cdb[1]=0x10; yu_be32_store(cdb+10,32);
        issue_internal_read(a,srb,YuActiveCapacity16,cdb,16,32);
    }
}
static void continue_discovery(YU_ADAPTER *a,PSCSI_REQUEST_BLOCK srb)
{
    YU_LUN_VIEW *view=&a->lunView[srb->Lun];
    ULONGLONG lba;
    unsigned int blocks;
    UCHAR cdb[16]={0};
    if(!view->geometryReady) { issue_capacity(a,srb,FALSE); return; }
    if(srb->Lun==2) {
        if(!view->gptStarted) {
            view->gptStarted=TRUE;
            if(!mtk_gpt_init(&view->mtkGpt,a->gptStorage+(ULONG)srb->Lun*YU_GPT_STORAGE_BYTES,
                             view->blockBytes,view->lastLba)) view->gptDone=TRUE;
        }
        if(!view->gptDone && mtk_gpt_next_read(&view->mtkGpt,&lba,&blocks)) {
            cdb[0]=0x88; be64_store(cdb+2,lba); yu_be32_store(cdb+10,blocks);
            issue_internal_read(a,srb,YuActiveGptRead,cdb,16,blocks*view->blockBytes); return;
        }
        view->gptDone=TRUE; a->active=NULL; a->activeKind=YuActiveSrb;
        start_io(a,srb); return;
    }
    if(!view->gptStarted) {
        view->gptStarted=TRUE;
        if(!yu_gpt_configure(&view->gpt,a->gptStorage+(ULONG)srb->Lun*YU_GPT_STORAGE_BYTES,
                             view->blockBytes,view->lastLba)) view->gptDone=TRUE;
    }
    if(!view->gptDone && yu_gpt_next_read(&view->gpt,&lba,&blocks)) {
        cdb[0]=0x88; be64_store(cdb+2,lba); yu_be32_store(cdb+10,blocks);
        issue_internal_read(a,srb,YuActiveGptRead,cdb,16,blocks*view->blockBytes); return;
    }
    view->gptDone=TRUE; a->active=NULL; a->activeKind=YuActiveSrb;
    if(view->gpt.unsupported) { complete_sense(a,srb,5,0x24,0); return; }
    start_io(a,srb);
}
static BOOLEAN retire_queues(YU_ADAPTER *a)
{
    if(!a->ownsQueues) return TRUE;
    write_reg(a,R_IE,0);
    write_reg(a,R_TRLRSR,0); write_reg(a,R_TMRRSR,0);
    /* Revoke a timed-out NOP before failed initialization lets Storport free
     * the common buffer. The active-low clear does not alter clocks or PHY.
     */
    if(read_reg(a,R_TRLDB)) write_reg(a,R_TRLCLR,0);
    if(read_reg(a,R_TMRDB)) write_reg(a,R_TMRCLR,0);
    if(!wait_reg(a,R_TRLRSR,1,0,10000) || !wait_reg(a,R_TMRRSR,1,0,10000) ||
       !wait_reg(a,R_TRLDB,0xffffffffu,0,10000) || !wait_reg(a,R_TMRDB,0xffffffffu,0,10000)) {
        /* Last resort only: disable HCI DMA. No link/clock reinitialization
         * is attempted afterward; another UEFI boot is needed for recovery.
         */
        write_reg(a,R_HCE,0);
        if(!wait_reg(a,R_HCE,1,0,10000)) return FALSE;
    }
    write_reg(a,R_IS,read_reg(a,R_IS));
    write_reg(a,R_TRLLO,0); write_reg(a,R_TRLHI,0);
    write_reg(a,R_TMRLO,0); write_reg(a,R_TMRHI,0);
    a->ownsQueues=FALSE;
    return TRUE;
}
static BOOLEAN recover_link(YU_ADAPTER *a)
{
    ULONG result,argument1,argument2,argument3,attempt;
    /* r5 target: LINK16 returned generic FAILURE1 with DP1. DP alone is
     * not UIC or transport success. Retain the failed command, then allow
     * the existing ring/NOP/Query path to verify the observed ready link.
     * Do not retrain a DP1 link. Only DP0 may receive up to three completed
     * command attempts. This is not stock Linux's HBA-reset retry. A timeout
     * is terminal: an uncompleted command cannot safely be overwritten.
     * Never issue HIBERN8/PHY/HCE/SMC/gear/clock recovery here. */
    trace_marker(a,11,read_reg(a,R_HCS),"LinkRecoveryRequired");
    for(attempt=1;attempt<=3;attempt++) {
        trace_marker(a,18,attempt,"UICLinkAttempt");
        if(!wait_reg(a,R_HCS,8,8,1000000)) return hardware_failure(a,FAIL_UIC_NOT_READY);
        trace_marker(a,19,read_reg(a,R_IS),"UICStatusBeforeClear");
        write_reg(a,R_IS,IS_UIC_COMPLETE);
        if(!wait_reg(a,R_IS,IS_UIC_COMPLETE,0,10000)) {
            trace_marker(a,20,read_reg(a,R_IS),"UICStatusClearFailed");
            return hardware_failure(a,FAIL_UIC_STALE_COMPLETION);
        }
        trace_marker(a,20,read_reg(a,R_IS),"UICStatusClearReadback");
        write_reg(a,R_UIC_ARG1,0); write_reg(a,R_UIC_ARG2,0); write_reg(a,R_UIC_ARG3,0);
        MemoryBarrier();
        argument1=read_reg(a,R_UIC_ARG1); argument2=read_reg(a,R_UIC_ARG2); argument3=read_reg(a,R_UIC_ARG3);
        trace_marker(a,21,argument1,"UICArg1ResetReadback");
        trace_marker(a,22,argument2,"UICArg2ResetReadback");
        trace_marker(a,23,argument3,"UICArg3ResetReadback");
        if(argument1 || argument2 || argument3) return hardware_failure(a,FAIL_UIC_ARGS_READBACK);
        trace_marker(a,12,0x16,"UICLinkStartupAboutToIssue");
        /* No trace persistence between this final freshness/readiness check
         * and command submission. All MMIO argument writes have read back. */
        if(read_reg(a,R_IS)&IS_UIC_COMPLETE) return hardware_failure(a,FAIL_UIC_STALE_COMPLETION);
        if(!(read_reg(a,R_HCS)&8)) return hardware_failure(a,FAIL_UIC_NOT_READY);
        write_reg(a,R_UIC_CMD,0x16);
        trace_marker(a,24,read_reg(a,R_UIC_CMD),"UICCommandReadback");
        if(!wait_reg(a,R_IS,IS_UIC_COMPLETE,IS_UIC_COMPLETE,5000000)) {
            trace_marker(a,13,read_reg(a,R_UIC_ARG2),"UICLinkStartupNoCompletion");
            return hardware_failure(a,FAIL_LINK_UIC_TIMEOUT);
        }
        MemoryBarrier();
        result=read_reg(a,R_UIC_ARG2);
        trace_marker(a,13,result,"UICLinkStartupResult");
        trace_marker(a,25,read_reg(a,R_UIC_ARG3),"UICCompletionArg3");
        if(!(result&0xff) && (read_reg(a,R_HCS)&1)) {
            write_reg(a,R_IS,IS_UIC_COMPLETE);
            if(!wait_reg(a,R_IS,IS_UIC_COMPLETE,0,10000)) return hardware_failure(a,FAIL_UIC_STALE_COMPLETION);
            trace_marker(a,26,read_reg(a,R_IS),"UICCompletionAcknowledged");
            /* Stock consumes the startup LINERESET indication by reading
             * UECPA only after successful LINK_STARTUP. */
            trace_marker(a,14,read_reg(a,R_UECPA),"LinkRecoveredUecpa");
            a->linkRecovered=TRUE;
            return TRUE;
        }
        if(result&0xff) trace_marker(a,27,result,"UICCommandFailedRawResult");
        if(read_reg(a,R_HCS)&1) {
            /* A real DP1/all-ready state can be tested through UTP without
             * claiming the failed UIC command succeeded. These are the
             * same physical gates as current-link adoption. NOP and the
             * SET/READ device-init handshake still must actually respond;
             * only initialize_hardware may subsequently mark online. */
            if(!(read_reg(a,R_HCE)&1)) return hardware_failure(a,FAIL_HCE);
            if(!wait_reg(a,R_HCS,0x0f,0x0f,10000)) return hardware_failure(a,FAIL_LIST_READY);
            if(read_reg(a,R_TRLDB) || read_reg(a,R_TMRDB)) return hardware_failure(a,FAIL_OLD_DOORBELL);
            if((read_reg(a,R_TRLRSR)&1) || (read_reg(a,R_TMRRSR)&1)) return hardware_failure(a,FAIL_LIST_STOP);
            write_reg(a,R_IS,IS_UIC_COMPLETE);
            if(!wait_reg(a,R_IS,IS_UIC_COMPLETE,0,10000)) return hardware_failure(a,FAIL_UIC_STALE_COMPLETION);
            trace_marker(a,26,read_reg(a,R_IS),"UICCompletionAcknowledged");
            trace_marker(a,28,read_reg(a,R_HCS),"ObservedLinkNeedsProtocolValidation");
            /* This flag requests SET_FLAG followed by READ_FLAG0; it does
             * not report UIC success or transport success. */
            a->linkRecovered=TRUE;
            return TRUE;
        }
        /* DP is still absent. Earlier completed attempts remain in stage13;
         * the last command error is preserved before teardown. */
        if(attempt==3) return hardware_failure(a,(result&0xff)?FAIL_LINK_UIC_RESULT:FAIL_LINK_NO_DEVICE);
        write_reg(a,R_IS,IS_UIC_COMPLETE);
        if(!wait_reg(a,R_IS,IS_UIC_COMPLETE,0,10000)) return hardware_failure(a,FAIL_UIC_STALE_COMPLETION);
        trace_marker(a,26,read_reg(a,R_IS),"UICCompletionAcknowledged");
    }
    return hardware_failure(a,FAIL_LINK_UIC_RESULT);
}
static BOOLEAN take_queues(YU_ADAPTER *a)
{
    /* Never reprogram a live firmware queue. EBS must drain and stop both.
     * HCE stays active. Recover a missing link using standard UIC only.
     */
    a->linkRecovered=FALSE;
    a->lastHcs=read_reg(a,R_HCS);
    if(!(read_reg(a,R_HCE)&1)) return hardware_failure(a,FAIL_HCE);
    write_reg(a,R_IE,0);
    if(read_reg(a,R_TRLDB) || read_reg(a,R_TMRDB)) return hardware_failure(a,FAIL_OLD_DOORBELL);
    write_reg(a,R_TRLRSR,0); write_reg(a,R_TMRRSR,0);
    if(!wait_reg(a,R_TRLRSR,1,0,10000) || !wait_reg(a,R_TMRRSR,1,0,10000)) return hardware_failure(a,FAIL_LIST_STOP);
    if(!pause_auto_hibern8(a)) return FALSE;
    if(!(read_reg(a,R_HCS)&1) && !recover_link(a)) return FALSE;
    if(!(read_reg(a,R_HCS)&1)) return hardware_failure(a,FAIL_DEVICE_PRESENT);
    a->lastInterrupt=read_reg(a,R_IS);
    if(a->lastInterrupt&IS_FATAL) {
        trace_marker(a,29,a->lastInterrupt,"StartupFatalInterrupt");
        return hardware_failure(a,FAIL_STARTUP_FATAL_INTERRUPT);
    }
    yu_zero(a->dma,YU_DMA_BYTES);
    write_reg(a,R_TRLLO,a->dmaAddress); write_reg(a,R_TRLHI,0);
    write_reg(a,R_TMRLO,a->dmaAddress+YU_TASK_OFFSET); write_reg(a,R_TMRHI,0);
    a->ownsQueues=TRUE;
    write_reg(a,R_IS,read_reg(a,R_IS));
    /* Match stock ufshcd_make_hba_operational and the clean yunluo XNU:
     * UTRL/UTMRL/UIC readiness must precede starting the request lists. */
    if(!wait_reg(a,R_HCS,0x0e,0x0e,10000)) return hardware_failure(a,FAIL_LIST_READY);
    write_reg(a,R_TMRRSR,1); write_reg(a,R_TRLRSR,1);
    if(!wait_reg(a,R_TMRRSR,1,1,10000) || !wait_reg(a,R_TRLRSR,1,1,10000)) return hardware_failure(a,FAIL_LIST_READY);
    return TRUE;
}
static BOOLEAN nop(YU_ADAPTER *a)
{
    YU_TRD *trd=(YU_TRD *)a->dma;
    YU_COMMAND *cmd=(YU_COMMAND *)(a->dma+YU_COMMAND_OFFSET);
    yu_command(trd,cmd,a->dmaAddress+YU_COMMAND_OFFSET,0,0,++a->tag,NULL,0,0,0);
    /* Legacy UFSHCI <=1.1 distinguishes device-management from SCSI.
     * Later HCI versions use UFS-storage type1 for either request. */
    if(a->hciVersion<=0x00000110u) trd->header=(trd->header&0x0fffffffu)|(2u<<28);
    cmd->request[0]=0; /* NOP OUT; NOP IN must report the same task tag. */
    write_reg(a,R_TRLDB,1);
    if(!wait_reg(a,R_TRLDB,1,0,1000000)) return hardware_failure(a,FAIL_NOP_TIMEOUT);
    /* Stock ARM64 ReadRegister supplies a pre-read DSB, not a post-read
     * acquire. Order device completion before Normal-NC descriptor reads. */
    MemoryBarrier();
    a->lastOcs=trd->ocs&0xff;
    a->lastInterrupt=read_reg(a,R_IS);
    if(a->lastInterrupt&IS_FATAL) {
        trace_marker(a,29,a->lastInterrupt,"StartupFatalInterrupt");
        return hardware_failure(a,FAIL_STARTUP_FATAL_INTERRUPT);
    }
    write_reg(a,R_IS,read_reg(a,R_IS));
    if(a->lastOcs!=0) return hardware_failure(a,FAIL_NOP_OCS);
    if((cmd->response[0]&0x3f)!=0x20 || cmd->response[3]!=a->tag) return hardware_failure(a,FAIL_NOP_RESPONSE);
    return TRUE;
}
static BOOLEAN query_device_init(YU_ADAPTER *a,BOOLEAN set,ULONG *flag)
{
    YU_TRD *trd=(YU_TRD *)a->dma;
    YU_COMMAND *cmd=(YU_COMMAND *)(a->dma+YU_COMMAND_OFFSET);
    UCHAR opcode=set?6:5;
    ULONG rawFlag;
    yu_command(trd,cmd,a->dmaAddress+YU_COMMAND_OFFSET,0,0,++a->tag,NULL,0,0,0);
    if(a->hciVersion<=0x110u) trd->header=(trd->header&0x0fffffffu)|(2u<<28);
    cmd->request[0]=0x16; cmd->request[5]=set?0x81:0x01;
    cmd->request[12]=opcode; cmd->request[13]=1; /* QUERY_FLAG_IDN_FDEVICEINIT */
    if(set || !a->initFlagReads) trace_marker(a,15,opcode,set?"DeviceInitSetFlagIssue":"DeviceInitReadFlagIssue");
    if(!set) a->initFlagReads++;
    write_reg(a,R_TRLDB,1);
    if(!wait_reg(a,R_TRLDB,1,0,1500000)) return hardware_failure(a,FAIL_INIT_QUERY_TIMEOUT);
    MemoryBarrier();
    a->lastOcs=trd->ocs&0xff;
    a->lastInterrupt=read_reg(a,R_IS);
    if(a->lastInterrupt&IS_FATAL) {
        trace_marker(a,29,a->lastInterrupt,"StartupFatalInterrupt");
        return hardware_failure(a,FAIL_STARTUP_FATAL_INTERRUPT);
    }
    if(a->lastOcs) return hardware_failure(a,FAIL_INIT_QUERY_OCS);
    rawFlag=yu_be32_load(cmd->response+20)&1u;
    if(set || a->initFlagReads==1 || !rawFlag || cmd->response[6])
        trace_marker(a,16,((ULONG)cmd->response[0]<<24)|((ULONG)cmd->response[6]<<16)|((ULONG)cmd->response[3]<<8)|rawFlag,
                     set?"DeviceInitSetFlagResponse":"DeviceInitReadFlagResponse");
    if((cmd->response[0]&0x3f)!=0x36 || cmd->response[3]!=a->tag || cmd->response[6] ||
       cmd->response[10] || cmd->response[11]) return hardware_failure(a,FAIL_INIT_QUERY_RESPONSE);
    /* Interpret the flag only after transport and response validation.
     * Do not require TSF echo or SET_FLAG response value1: stock doesn't. */
    *flag=rawFlag;
    write_reg(a,R_IS,read_reg(a,R_IS));
    return TRUE;
}
static BOOLEAN complete_device_init(YU_ADAPTER *a)
{
    ULONG flag=0; LARGE_INTEGER deadline,now;
    /* A recovered link follows stock NOP->SET_FLAG->READ_FLAG. An inherited
     * link only reads/polls the flag to prove firmware initialization is
     * complete, without reissuing SET_FLAG or disturbing the active link. */
    if(a->linkRecovered && !query_device_init(a,TRUE,&flag)) return FALSE;
    StorPortQuerySystemTime(&deadline); deadline.QuadPart+=15000000LL;
    for(;;) {
        if(!query_device_init(a,FALSE,&flag)) return FALSE;
        if(!flag) { trace_marker(a,17,0,"DeviceInitializationComplete"); return TRUE; }
        StorPortQuerySystemTime(&now);
        if(now.QuadPart>=deadline.QuadPart) return hardware_failure(a,FAIL_DEVICE_INIT_BUSY);
        StorPortStallExecution(1000);
    }
}
static ULONG find_adapter_body(PVOID extension,PVOID context,PVOID busInfo,
                          PCHAR arguments,PPORT_CONFIGURATION_INFORMATION c,PBOOLEAN again)
{
    YU_ADAPTER *a=(YU_ADAPTER *)extension;
    ULONG i,contiguous,alignmentOffset;
    STOR_PHYSICAL_ADDRESS physical;
    PACCESS_RANGE range=NULL;
    UNREFERENCED_PARAMETER(context); UNREFERENCED_PARAMETER(busInfo); UNREFERENCED_PARAMETER(arguments);
    *again=FALSE;
    for(i=0;i<c->NumberOfAccessRanges;i++) {
        PACCESS_RANGE r=&(*c->AccessRanges)[i];
        if(r->RangeInMemory && r->RangeStart.QuadPart==YU_MMIO_BASE && r->RangeLength>=YU_MMIO_SIZE) range=r;
    }
    if(!range) return find_failure(a,FAIL_RESOURCE,SP_RETURN_BAD_CONFIG);
    /* Follow the general Storport API contract: use the bus type supplied
     * in this PORT_CONFIGURATION_INFORMATION. A conditional vendor path
     * in a different miniport is not an ACPI-to-PNP translation contract. */
    a->mmio=StorPortGetDeviceBase(a,c->AdapterInterfaceType,c->SystemIoBusNumber,
                                 range->RangeStart,YU_MMIO_SIZE,FALSE);
    if(!a->mmio) return find_failure(a,FAIL_MAPPING,SP_RETURN_BAD_CONFIG);
    a->hciVersion=yu_hci_version(read_reg(a,R_VERSION));
    c->Master=TRUE; c->ScatterGather=TRUE;
    c->AlignmentMask=3; c->MaximumTransferLength=YU_MAX_TRANSFER;
    c->NumberOfPhysicalBreaks=YU_MAX_TRANSFER/PAGE_SIZE;
    c->NumberOfBuses=1; c->MaximumNumberOfTargets=1; c->MaximumNumberOfLogicalUnits=8;
    c->InitiatorBusId[0]=0xff;
    c->Dma64BitAddresses=0;
    c->SynchronizationModel=StorSynchronizeHalfDuplex;
    c->SrbType=SRB_TYPE_SCSI_REQUEST_BLOCK; c->AddressType=STORAGE_ADDRESS_TYPE_BTL8;
    c->MaxNumberOfIO=1; c->MaxIOsPerLun=1; c->InitialLunQueueDepth=1;
    /* Storport owns TaggedQueuing/MultipleRequestPerLu/AutoRequestSense,
     * Dma32BitAddresses, DMA-channel and interrupt configuration. Preserve
     * its mandatory capabilities; use the queue limits above for one slot. */
    /* This common buffer is physically contiguous and uncached. Bounce all
     * payloads here instead of exposing cached user pages to noncoherent DMA.
     */
    a->dmaAllocation=StorPortGetUncachedExtension(a,c,YU_DMA_ALLOC_BYTES);
    if(!a->dmaAllocation) return find_failure(a,FAIL_ALLOCATE,SP_RETURN_ERROR);
    contiguous=0;
    physical=StorPortGetPhysicalAddress(a,NULL,a->dmaAllocation,&contiguous);
    if(!physical.QuadPart || physical.HighPart) return find_failure(a,FAIL_DMA_ADDRESS,SP_RETURN_BAD_CONFIG);
    /* GetUncachedExtension does not promise the 1KiB alignment required by
     * UTRL/UTMRL. Allocate padding and align a subrange by its DMA address,
     * keeping the original pointer owned by Storport for eventual release. */
    alignmentOffset=(0u-physical.LowPart)&(YU_DMA_ALIGNMENT-1u);
    if(contiguous<alignmentOffset+YU_DMA_BYTES) return find_failure(a,FAIL_DMA_LENGTH,SP_RETURN_BAD_CONFIG);
    if(physical.LowPart>0xffffffffu-(alignmentOffset+YU_DMA_BYTES-1u)) return find_failure(a,FAIL_DMA_BOUNDARY,SP_RETURN_BAD_CONFIG);
    a->dma=a->dmaAllocation+alignmentOffset;
    a->dmaAddress=physical.LowPart+alignmentOffset;
    /* The stock Storport common-buffer path returns base+offset and the
     * remaining range size. Re-query the selected slice using that API. */
    contiguous=0;
    physical=StorPortGetPhysicalAddress(a,NULL,a->dma,&contiguous);
    if(physical.QuadPart!=a->dmaAddress) return find_failure(a,FAIL_DMA_ADDRESS,SP_RETURN_BAD_CONFIG);
    if(contiguous<YU_DMA_BYTES) return find_failure(a,FAIL_DMA_LENGTH,SP_RETURN_BAD_CONFIG);
    a->lastFailure=0;
    return SP_RETURN_FOUND;
}
static ULONG find_adapter(PVOID extension,PVOID context,PVOID busInfo,
                          PCHAR arguments,PPORT_CONFIGURATION_INFORMATION c,PBOOLEAN again)
{
    YU_ADAPTER *a=(YU_ADAPTER *)extension; ULONG result;
    yu_trace_attempt(&a->trace);
    a->trace.configBus=c->AdapterInterfaceType; a->trace.configRanges=c->NumberOfAccessRanges;
    a->trace.configFlags=(c->TaggedQueuing?1u:0u)|(c->AutoRequestSense?2u:0u)|
                         (c->MultipleRequestPerLu?4u:0u)|(c->NeedPhysicalAddresses?8u:0u);
    yu_trace_entry_records(a,&a->trace);
    trace_marker(a,YU_STAGE_FIND_ENTER,0,"FindAdapterEnter");
    result=find_adapter_body(extension,context,busInfo,arguments,c,again);
    trace_marker(a,YU_STAGE_FIND_RETURN,result,"FindAdapterReturn");
    a->trace.persistAllowed=0;
    return result;
}
static BOOLEAN initialize_hardware(PVOID extension)
{
    YU_ADAPTER *a=(YU_ADAPTER *)extension;
    a->lastFailure=0;
    a->initFlagReads=0;
    a->online=FALSE;
    a->online=take_queues(a) && nop(a) && complete_device_init(a);
    if(a->online) write_reg(a,R_IE,IE_MASK);
    else {
        BOOLEAN retired;
        trace_marker(a,YU_STAGE_BEFORE_TEARDOWN,a->lastFailure,"BeforeTeardown");
        retired=retire_queues(a);
        trace_marker(a,YU_STAGE_AFTER_TEARDOWN,retired,"AfterTeardown");
        if(!retired) {
        /* If an unresponsive HCI cannot revoke DMA, keep this adapter and
         * allocation resident, offline. Returning FALSE would release live
         * DMA memory. No disk or successful UFS initialization is reported.
         */
        StorPortLogError(a,NULL,0,0,0,SP_INTERNAL_ADAPTER_ERROR,0x55465301);
        return TRUE;
        }
    }
    if(!a->online) StorPortLogError(a,NULL,0,0,0,SP_INTERNAL_ADAPTER_ERROR,a->lastFailure);
    return a->online;
}
static BOOLEAN passive_initialize(PVOID extension)
{
    YU_ADAPTER *a=(YU_ADAPTER *)extension; BOOLEAN result;
    a->trace.persistAllowed=1; a->trace.passiveSeen++;
    yu_trace_defer_begin(&a->trace);
    yu_trace_entry_records(a,&a->trace);
    yu_trace_persist(a,&a->trace,&a->trace.hwInitialize,"HwInitializeObservedAtPassive");
    trace_marker(a,YU_STAGE_PASSIVE_ENTER,0,"PassiveInitializeEnter");
    result=initialize_hardware(a);
    /* Allocate the single bounded nonpaged RAM arena only at PASSIVE_LEVEL,
     * after the unchanged r7 link/NOP/device-init sequence. No request can
     * silently become a physical write if the selected policy cannot start. */
    if(result && a->online && !initialize_policy(a)) {
        a->online=FALSE; write_reg(a,R_IE,0);
        result=retire_queues(a) ? FALSE : TRUE;
    }
    trace_marker(a,YU_STAGE_PASSIVE_RETURN,result,"PassiveInitializeReturn");
    yu_trace_flush(a,&a->trace);
    a->trace.persistAllowed=0;
    return result;
}
static BOOLEAN initialize(PVOID extension)
{
    YU_ADAPTER *a=(YU_ADAPTER *)extension; BOOLEAN accepted;
    a->trace.hwInitializeSeen++;
    accepted=StorPortEnablePassiveInitialization(a,passive_initialize);
    a->trace.passiveRegistrationResult=accepted;
    trace_snapshot(a,YU_STAGE_HW_INITIALIZE_OBSERVED,accepted,&a->trace.hwInitialize);
    if(!accepted) {
        /* DIRQL: RAM plus existing event only, never a registry write.
         * If the passive callback is not accepted, durable proof is limited
         * to earlier Find/entry records; missing registry is not execution proof. */
        a->lastFailure=0x55460301u;
        trace_first_failure(a,a->lastFailure);
        StorPortLogError(a,NULL,0,0,0,SP_INTERNAL_ADAPTER_ERROR,a->lastFailure);
    }
    return accepted;
}
static BOOLEAN reset_lun(YU_ADAPTER *a,UCHAR lun)
{
    YU_TASK *tm=(YU_TASK *)(a->dma+YU_TASK_OFFSET);
    yu_zero(tm,sizeof(*tm)); tm->header=1u<<24; tm->ocs=15;
    tm->request[0]=4; tm->request[2]=lun; tm->request[3]=++a->tag;
    tm->request[5]=8; /* LOGICAL UNIT RESET task management function. */
    yu_be32_store(tm->request+12,lun);
    write_reg(a,R_TMRDB,1);
    if(!wait_reg(a,R_TMRDB,1,0,1000000)) return FALSE;
    write_reg(a,R_IS,IS_TM_COMPLETE);
    MemoryBarrier(); /* explicit consume contract; existing IS ack already supplies DSB */
    return (tm->ocs&0xff)==0 && (tm->response[0]&0x3f)==0x24 &&
           tm->response[2]==lun && tm->response[3]==a->tag && tm->response[6]==0 &&
           (yu_be32_load(tm->response+12)&0xff)==0;
}
static BOOLEAN reset_bus(PVOID extension,ULONG path)
{
    YU_ADAPTER *a=(YU_ADAPTER *)extension;
    PSCSI_REQUEST_BLOCK srb=a->active;
    BOOLEAN success;
    UNREFERENCED_PARAMETER(path);
    write_reg(a,R_IE,0);
    success= !srb || reset_lun(a,((YU_COMMAND *)(a->dma+YU_COMMAND_OFFSET))->request[2]);
    if(!success) { a->online=FALSE; return FALSE; }
    /* UTRLCLR/TMRLCLR clear bits are active low in UFSHCI 2.x. */
    write_reg(a,R_TRLCLR,~1u);
    success=wait_reg(a,R_TRLDB,1,0,10000);
    if(!success) { a->online=FALSE; return FALSE; }
    a->active=NULL;
    a->activeKind=YuActiveSrb;
    if(srb) complete(a,srb,SRB_STATUS_BUS_RESET);
    a->online=(read_reg(a,R_HCE)&1) && (read_reg(a,R_HCS)&1) && nop(a);
    write_reg(a,R_IS,read_reg(a,R_IS));
    if(a->online) write_reg(a,R_IE,IE_MASK);
    return a->online;
}
static BOOLEAN start_io(PVOID extension,PSCSI_REQUEST_BLOCK srb)
{
    YU_ADAPTER *a=(YU_ADAPTER *)extension;
    YU_TRD *trd=(YU_TRD *)a->dma;
    YU_COMMAND *cmd=(YU_COMMAND *)(a->dma+YU_COMMAND_OFFSET);
    ULONG direction=0;
    YU_RW rw={0};
    int decoded;
    ULONGLONG offset=0;
    YU_LUN_VIEW *view;
    BOOLEAN protectedLun=(srb->Lun<2);
    UCHAR flushCdb[10]={0x35,0,0,0,0,0,0,0,0,0};
    BOOLEAN flush=(srb->Function==SRB_FUNCTION_FLUSH || srb->Function==SRB_FUNCTION_SHUTDOWN);
    if(srb->Function!=SRB_FUNCTION_EXECUTE_SCSI && !flush) {
        complete(a,srb,SRB_STATUS_INVALID_REQUEST); return TRUE;
    }
    if(!a->online) { complete(a,srb,SRB_STATUS_NO_DEVICE); return TRUE; }
    if(srb->PathId || srb->TargetId || srb->Lun>=8) { complete(a,srb,SRB_STATUS_NO_DEVICE); return TRUE; }
    if(a->active) { complete(a,srb,SRB_STATUS_BUSY); return TRUE; }
    if(flush && protectedLun) {
        /* All acknowledged writes already live in the retained RAM arena.
         * No SYNCHRONIZE CACHE is sent to either protected physical LUN. */
        complete_good(a,srb,0); return TRUE;
    }
    if(!flush && (srb->CdbLength>16 || srb->DataTransferLength>YU_MAX_TRANSFER ||
       (srb->DataTransferLength && !srb->DataBuffer))) {
        complete(a,srb,SRB_STATUS_INVALID_REQUEST); return TRUE;
    }
    if(!flush && srb->DataTransferLength) {
        if(srb->Lun!=2 && (srb->SrbFlags&(SRB_FLAGS_DATA_IN|SRB_FLAGS_DATA_OUT))==
           (SRB_FLAGS_DATA_IN|SRB_FLAGS_DATA_OUT)) {
            complete_sense(a,srb,5,0x24,0); return TRUE;
        }
        if(srb->SrbFlags&SRB_FLAGS_DATA_IN) direction=2;
        else if(srb->SrbFlags&SRB_FLAGS_DATA_OUT) direction=1;
        else { complete(a,srb,SRB_STATUS_INVALID_REQUEST); return TRUE; }
    }
    view=&a->lunView[srb->Lun];
    /* LUN2: generic MTK GPT read/write compatibility. Discover GPT lazily on
     * first block I/O; normal data and standard GPT disks pass through. */
    if(!flush && srb->Lun==2) {
        YU_RW l2rw={0};
        if(decode_rw(srb->Cdb,srb->CdbLength,&l2rw)==1 && l2rw.blocks && !view->gptDone) {
            continue_discovery(a,srb); return TRUE;
        }
    }
    decoded=(flush || srb->Lun==2)?0:decode_rw(srb->Cdb,srb->CdbLength,&rw);
    if(decoded<0) { complete_sense(a,srb,5,0x24,0); return TRUE; }
    if(decoded==1) {
        if((srb->DataTransferLength && direction!=(rw.write?1u:2u)) ||
           (!rw.blocks && srb->DataTransferLength && protectedLun)) {
            complete_sense(a,srb,5,0x24,0); return TRUE;
        }
        if(rw.blocks && !view->gptDone) {
            /* First block I/O discovers the real capacity and complete GPT
             * copies before Windows sees a possibly unhidden first header. */
            continue_discovery(a,srb); return TRUE;
        }
        if(view->gpt.unsupported) { complete_sense(a,srb,5,0x24,0); return TRUE; }
        if(rw.blocks || protectedLun) {
            if(!rw.blocks && !srb->DataTransferLength) { complete_good(a,srb,0); return TRUE; }
            if(!rw_range(view,&rw,srb->DataTransferLength,&offset)) {
                complete_sense(a,srb,5,0x24,0); return TRUE;
            }
            if(rw.write && (protectedLun || yu_gpt_metadata_overlap(&view->gpt,offset,srb->DataTransferLength))) {
                YU_COW_RESULT stored;
                if(!yu_gpt_can_write(&view->gpt,offset,(const UCHAR *)srb->DataBuffer,srb->DataTransferLength)) {
                    complete_sense(a,srb,5,0x24,0); return TRUE;
                }
                stored=yu_cow_write(&a->cow,srb->Lun,offset,(const UCHAR *)srb->DataBuffer,srb->DataTransferLength);
                if(stored!=YuCowSuccess) {
                    /* Full RAM is a real resource failure, never eviction,
                     * dropped-success or permission to issue a media write. */
                    complete_sense(a,srb,stored==YuCowInvalid?5:4,stored==YuCowInvalid?0x24:0x55,
                                   stored==YuCowInvalid?0:3); return TRUE;
                }
                (void)yu_gpt_write(&view->gpt,offset,(const UCHAR *)srb->DataBuffer,srb->DataTransferLength);
                complete_good(a,srb,srb->DataTransferLength); return TRUE;
            }
            if(!rw.write && yu_cow_covers(&a->cow,srb->Lun,offset,srb->DataTransferLength)) {
                yu_cow_merge(&a->cow,srb->Lun,offset,(UCHAR *)srb->DataBuffer,srb->DataTransferLength);
                yu_gpt_patch_read(&view->gpt,offset,(UCHAR *)srb->DataBuffer,srb->DataTransferLength);
                complete_good(a,srb,srb->DataTransferLength); return TRUE;
            }
        }
    }
    if(!flush && protectedLun) {
        UCHAR opcode=srb->CdbLength?srb->Cdb[0]:0xff;
        if((opcode==0x35 && srb->CdbLength==10) || (opcode==0x91 && srb->CdbLength==16)) {
            if(srb->DataTransferLength) complete_sense(a,srb,5,0x24,0);
            else complete_good(a,srb,0);
            return TRUE;
        }
        /* Preserve harmless prevent/allow and start/stop requests in the RAM
         * view without spinning down the shared UFS link or flushing media. */
        if((opcode==0x1b || opcode==0x1e) && srb->CdbLength==6 && !srb->DataTransferLength) {
            complete_good(a,srb,0); return TRUE;
        }
        if(!read_only_cdb(srb->Cdb,srb->CdbLength,direction,srb->DataTransferLength)) {
            complete_sense(a,srb,5,0x20,0); return TRUE;
        }
    }
    if(flush) srb->DataTransferLength=0;
    yu_command(trd,cmd,a->dmaAddress+YU_COMMAND_OFFSET,a->dmaAddress+YU_DATA_OFFSET,
               (!flush && srb->Cdb[0]==0xa0) ? 0x81 : srb->Lun,
               ++a->tag,flush ? flushCdb : srb->Cdb,flush ? 10 : srb->CdbLength,
               srb->DataTransferLength,direction);
    if(a->hciVersion<=0x110u) trd->header&=0x0fffffffu; /* legacy SCSI CT0; modern CT1 */
    if(direction==1) {
        StorPortMoveMemory(a->dma+YU_DATA_OFFSET,srb->DataBuffer,srb->DataTransferLength);
        if(!flush && srb->Lun==2 && view->gptDone) {
            YU_RW l2rw={0};
            if(decode_rw(srb->Cdb,srb->CdbLength,&l2rw)==1 && l2rw.write)
                mtk_gpt_on_write(&view->mtkGpt,a->dma+YU_DATA_OFFSET,srb->DataTransferLength,l2rw.lba);
        }
    }
    /* Mandatory final wire-level defense: writes can never reach LUN0/1,
     * including a crafted read opcode with outbound transfer flags. */
    if(cmd->request[2]<2 && !read_only_cdb(cmd->request+16,flush?10:srb->CdbLength,direction,srb->DataTransferLength)) {
        complete_sense(a,srb,5,0x20,0); return TRUE;
    }
    a->active=srb; a->activeKind=YuActiveSrb; srb->SrbStatus=SRB_STATUS_PENDING;
    write_reg(a,R_TRLDB,1);
    return TRUE;
}
static BOOLEAN interrupt(PVOID extension)
{
    YU_ADAPTER *a=(YU_ADAPTER *)extension;
    ULONG is=read_reg(a,R_IS),ocs,residual,length;
    UCHAR status;
    PSCSI_REQUEST_BLOCK srb;
    YU_COMMAND *cmd=(YU_COMMAND *)(a->dma+YU_COMMAND_OFFSET);
    if(!(is&IE_MASK)) return FALSE;
    a->lastInterrupt=is;
    write_reg(a,R_IS,is&IE_MASK);
    if(is&IS_FATAL) {
        /* A fatal interrupt can occur while DMA is still running. Leave SRB
         * owned by the controller until Storport's reset/timeout path cancels
         * it. Never complete or reuse its descriptor while doorbell is set.
         */
        a->online=FALSE; write_reg(a,R_IE,0); return TRUE;
    }
    srb=a->active;
    if(!srb || (read_reg(a,R_TRLDB)&1)) return TRUE;
    MemoryBarrier(); /* make this descriptor-consume path locally ordered */
    ocs=((YU_TRD *)a->dma)->ocs&0xff; a->lastOcs=ocs;
    if(a->activeKind!=YuActiveSrb) {
        BOOLEAN valid=FALSE;
        length=0;
        if(ocs==0 && (cmd->response[0]&0x3f)==0x21 && cmd->response[2]==cmd->request[2] &&
           cmd->response[3]==a->tag && cmd->response[6]==0 && cmd->response[7]==SCSISTAT_GOOD &&
           !(cmd->response[1]&0x40)) {
            residual=(cmd->response[1]&0x20)?yu_be32_load(cmd->response+12):0;
            if(residual<=a->internalBytes) { length=a->internalBytes-residual; valid=TRUE; }
        }
        if(a->activeKind==YuActiveCapacity16 || a->activeKind==YuActiveCapacity10) {
            YU_ACTIVE_KIND kind=a->activeKind;
            if(valid && record_capacity(a,srb->Lun,cmd->request+16,kind==YuActiveCapacity16?16u:10u,
                                        a->dma+YU_DATA_OFFSET,length)) {
                continue_discovery(a,srb); return TRUE;
            }
            if(kind==YuActiveCapacity16) { issue_capacity(a,srb,TRUE); return TRUE; }
            a->active=NULL; a->activeKind=YuActiveSrb;
            complete_sense(a,srb,4,0x44,0); return TRUE;
        }
        if(srb->Lun==2) mtk_gpt_supply(&a->lunView[2].mtkGpt,a->dma+YU_DATA_OFFSET,length,valid);
        else yu_gpt_supply(&a->lunView[srb->Lun].gpt,a->dma+YU_DATA_OFFSET,length,valid);
        continue_discovery(a,srb); return TRUE;
    }
    length=srb->DataTransferLength;
    srb->DataTransferLength=0;
    status=SRB_STATUS_ERROR;
    if(ocs==0 && (cmd->response[0]&0x3f)==0x21 && cmd->response[2]==cmd->request[2] &&
       cmd->response[3]==a->tag && cmd->response[6]==0) {
        srb->ScsiStatus=cmd->response[7];
        residual=(cmd->response[1]&0x20) ? yu_be32_load(cmd->response+12) : 0;
        if(srb->ScsiStatus==SCSISTAT_GOOD && residual<=length && !(cmd->response[1]&0x40)) {
            length-=residual;
            if((srb->SrbFlags&SRB_FLAGS_DATA_IN) && length) {
                YU_RW rw={0};
                YU_LUN_VIEW *view=&a->lunView[srb->Lun];
                (void)record_capacity(a,srb->Lun,srb->Cdb,srb->CdbLength,a->dma+YU_DATA_OFFSET,length);
                if(srb->Lun!=2 && decode_rw(srb->Cdb,srb->CdbLength,&rw)==1 && !rw.write && view->geometryReady &&
                   rw.lba<=view->lastLba && length<=((ULONGLONG)rw.blocks*view->blockBytes)) {
                    ULONGLONG offset=rw.lba*view->blockBytes;
                    yu_cow_merge(&a->cow,srb->Lun,offset,a->dma+YU_DATA_OFFSET,length);
                    yu_gpt_patch_read(&view->gpt,offset,a->dma+YU_DATA_OFFSET,length);
                }
                if(srb->Lun==2 && view->gptDone && decode_rw(srb->Cdb,srb->CdbLength,&rw)==1 && !rw.write)
                    mtk_gpt_patch_read(&view->mtkGpt,a->dma+YU_DATA_OFFSET,length,rw.lba);
                StorPortMoveMemory(srb->DataBuffer,a->dma+YU_DATA_OFFSET,length);
            }
            srb->DataTransferLength=length;
            status=residual ? SRB_STATUS_DATA_OVERRUN : SRB_STATUS_SUCCESS;
        }
        if(srb->ScsiStatus==SCSISTAT_CHECK_CONDITION && srb->SenseInfoBuffer) {
            ULONG sense=((ULONG)cmd->response[32]<<8)|cmd->response[33];
            ULONG segment=((ULONG)cmd->response[10]<<8)|cmd->response[11];
            if(segment<2) sense=0;
            else if(sense>segment-2) sense=segment-2;
            if(sense>18) sense=18;
            if(sense>srb->SenseInfoBufferLength) sense=srb->SenseInfoBufferLength;
            StorPortMoveMemory(srb->SenseInfoBuffer,cmd->response+34,sense);
            srb->SenseInfoBufferLength=(UCHAR)sense;
            if(sense) status|=SRB_STATUS_AUTOSENSE_VALID;
        }
    }
    a->active=NULL;
    complete(a,srb,status);
    return TRUE;
}
static SCSI_ADAPTER_CONTROL_STATUS adapter_control(PVOID extension,SCSI_ADAPTER_CONTROL_TYPE type,PVOID parameters)
{
    YU_ADAPTER *a=(YU_ADAPTER *)extension;
    if(type==ScsiQuerySupportedControlTypes) {
        PSCSI_SUPPORTED_CONTROL_TYPE_LIST list=(PSCSI_SUPPORTED_CONTROL_TYPE_LIST)parameters;
        if(list->MaxControlType>ScsiStopAdapter) list->SupportedTypeList[ScsiStopAdapter]=TRUE;
        if(list->MaxControlType>ScsiRestartAdapter) list->SupportedTypeList[ScsiRestartAdapter]=TRUE;
        return ScsiAdapterControlSuccess;
    }
    if(type==ScsiStopAdapter) {
        if(a->active || read_reg(a,R_TRLDB) || read_reg(a,R_TMRDB)) return ScsiAdapterControlUnsuccessful;
        a->online=FALSE;
        return retire_queues(a) ? ScsiAdapterControlSuccess : ScsiAdapterControlUnsuccessful;
    }
    if(type==ScsiRestartAdapter) return initialize_hardware(a) ? ScsiAdapterControlSuccess : ScsiAdapterControlUnsuccessful;
    return ScsiAdapterControlUnsuccessful;
}
ULONG DriverEntry(PVOID driverObject,PVOID registryPath)
{
    HW_INITIALIZATION_DATA init;
    ULONG status;
    union { PHW_FIND_ADAPTER function; PVOID pointer; } find;
    yu_trace_driver_begin();
    yu_zero(&init,sizeof(init));
    init.HwInitializationDataSize=sizeof(init);
    init.AdapterInterfaceType=ACPIBus;
    /* WDK declares HwFindAdapter as PVOID for physical/virtual ABI sharing. */
    find.function=find_adapter;
    init.HwFindAdapter=find.pointer; init.HwInitialize=initialize;
    init.HwStartIo=start_io; init.HwInterrupt=interrupt; init.HwResetBus=reset_bus;
    init.HwAdapterControl=adapter_control;
    init.DeviceExtensionSize=sizeof(YU_ADAPTER);
    init.NumberOfAccessRanges=1; init.MapBuffers=STOR_MAP_ALL_BUFFERS_INCLUDING_READ_WRITE;
    init.NeedPhysicalAddresses=TRUE; init.AutoRequestSense=TRUE;
    init.TaggedQueuing=TRUE; init.MultipleRequestPerLu=TRUE;
    status=StorPortInitialize(driverObject,registryPath,&init,NULL);
    yu_trace_driver_return(status);
    return status;
}
