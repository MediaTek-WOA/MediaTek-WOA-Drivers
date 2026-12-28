/* UFSHCI 2.x legacy queue and UFS command/response wire layout.
 * Checked against the project's unmodified Mu_Basecore UfsHci.h/Ufs.h.
 * CPU-visible UTRD/PRDT fields are little endian; UPIU fields are big endian.
 */
#pragma once
#define YU_MAX_TRANSFER (256u * 1024u)
#define YU_COMMAND_OFFSET 0x400u
#define YU_TASK_OFFSET 0x800u
#define YU_DATA_OFFSET 0x1000u
#define YU_DMA_BYTES (YU_DATA_OFFSET + YU_MAX_TRANSFER)
#define YU_DMA_ALIGNMENT 1024u
#define YU_DMA_ALLOC_BYTES (YU_DMA_BYTES + YU_DMA_ALIGNMENT - 1u)

typedef struct YU_TRD {
    unsigned int header, reserved1, ocs, reserved2;
    unsigned int commandLo, commandHi;
    unsigned short responseLength, responseOffset, prdLength, prdOffset;
} YU_TRD;
typedef struct YU_PRD {
    unsigned int addressLo, addressHi, reserved, byteCount;
} YU_PRD;
typedef struct YU_COMMAND {
    unsigned char request[128];
    unsigned char response[128];
    YU_PRD prd;
} YU_COMMAND;
typedef struct YU_TASK {
    unsigned int header, reserved1, ocs, reserved2;
    unsigned char request[32], response[32];
} YU_TASK;

static unsigned int yu_hci_version(unsigned int raw)
{
    /* UFSHCI 1.x used major at bits16..31 and minor at bits8..15.
     * Since 2.x the register uses major<<8 | minor<<4 directly. */
    if(raw&0x00010000u)
        return (((raw>>16)&0xffffu)<<8)|(((raw>>8)&0xffu)<<4);
    return raw;
}

static void yu_be32_store(unsigned char *p, unsigned int v)
{
    p[0]=(unsigned char)(v>>24); p[1]=(unsigned char)(v>>16);
    p[2]=(unsigned char)(v>>8); p[3]=(unsigned char)v;
}
static unsigned int yu_be32_load(const unsigned char *p)
{
    return ((unsigned int)p[0]<<24)|((unsigned int)p[1]<<16)|
           ((unsigned int)p[2]<<8)|p[3];
}
static void yu_zero(void *p, unsigned int size)
{
    unsigned char *b=(unsigned char *)p;
    while (size--) *b++=0;
}
static void yu_command(YU_TRD *trd, YU_COMMAND *cmd,
                       unsigned int commandAddress, unsigned int dataAddress,
                       unsigned char lun, unsigned char tag,
                       const unsigned char *cdb, unsigned int cdbLength,
                       unsigned int bytes, unsigned int direction)
{
    unsigned int n;
    yu_zero(trd,sizeof(*trd)); yu_zero(cmd,sizeof(*cmd));
    trd->header=(1u<<28)|(1u<<24)|(direction<<25);
    trd->ocs=15; trd->commandLo=commandAddress;
    trd->responseOffset=128/4; trd->responseLength=128/4;
    trd->prdOffset=256/4; trd->prdLength=(unsigned short)(bytes != 0);
    cmd->request[0]=1; cmd->request[1]=(unsigned char)(direction==2 ? 0x40 : direction==1 ? 0x20 : 0);
    cmd->request[2]=lun; cmd->request[3]=tag;
    yu_be32_store(cmd->request+12,bytes);
    for (n=0;n<cdbLength;n++) cmd->request[16+n]=cdb[n];
    if (bytes) { cmd->prd.addressLo=dataAddress; cmd->prd.byteCount=bytes-1; }
}
