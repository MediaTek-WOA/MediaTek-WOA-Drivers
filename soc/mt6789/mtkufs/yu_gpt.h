/* Volatile Windows GPT view. No allocation, controller or media writes.
 * The caller supplies nonpaged storage at PASSIVE_LEVEL, asynchronously
 * reads real primary/backup metadata, and applies this view after data COW.
 * Headers and complete entry arrays are validated before any bytes change.
 */
#pragma once

#define YU_GPT_MAX_BLOCK_BYTES 4096u
#define YU_GPT_MAX_TABLE_BYTES (64u * 1024u)
#define YU_GPT_STORAGE_BYTES (2u * (YU_GPT_MAX_BLOCK_BYTES + YU_GPT_MAX_TABLE_BYTES))
#define YU_GPT_HIDDEN 0x4000000000000000ULL
#define YU_GPT_NO_DRIVE_LETTER 0x8000000000000000ULL

typedef struct YU_GPT_SIDE {
    unsigned char *header, *table;
    unsigned long long headerLba, tableLba;
    unsigned int headerBytes, tableBytes, tableBlocks, entryCount, entryBytes;
    unsigned int sourceArrayCrc, headerValid, valid;
} YU_GPT_SIDE;

typedef struct YU_GPT_VIEW {
    YU_GPT_SIDE side[2];
    unsigned long long lastLba;
    unsigned int blockBytes, stage, unsupported, mirror;
} YU_GPT_VIEW;

/* stage 1: primary header; 2: primary table; 3: backup header;
 * 4: backup table; 5: finished. A CRC-valid unsupported table sets
 * unsupported=1, which the driver must report instead of silently exposing
 * partitions contrary to the selected policy. Invalid/non-GPT is pass-through.
 */
static unsigned int yu_gpt_le32(const unsigned char *p)
{
    return (unsigned int)p[0]|((unsigned int)p[1]<<8)|
           ((unsigned int)p[2]<<16)|((unsigned int)p[3]<<24);
}
static unsigned long long yu_gpt_le64(const unsigned char *p)
{
    return (unsigned long long)yu_gpt_le32(p)|((unsigned long long)yu_gpt_le32(p+4)<<32);
}
static void yu_gpt_put32(unsigned char *p,unsigned int value)
{
    p[0]=(unsigned char)value; p[1]=(unsigned char)(value>>8);
    p[2]=(unsigned char)(value>>16); p[3]=(unsigned char)(value>>24);
}
static void yu_gpt_put64(unsigned char *p,unsigned long long value)
{
    yu_gpt_put32(p,(unsigned int)value); yu_gpt_put32(p+4,(unsigned int)(value>>32));
}
static void yu_gpt_copy(unsigned char *destination,const unsigned char *source,unsigned int bytes)
{
    while(bytes--) *destination++=*source++;
}
static int yu_gpt_equal(const unsigned char *a,const unsigned char *b,unsigned int bytes)
{
    while(bytes--) if(*a++!=*b++) return 0;
    return 1;
}
static unsigned int yu_gpt_crc(const unsigned char *data,unsigned int bytes,unsigned int zeroOffset,unsigned int zeroBytes)
{
    unsigned int crc=0xffffffffu,i,bit;
    for(i=0;i<bytes;i++) {
        unsigned int byte=(i>=zeroOffset && i-zeroOffset<zeroBytes)?0u:data[i];
        crc^=byte;
        for(bit=0;bit<8;bit++) crc=(crc>>1)^(0xedb88320u&(0u-(crc&1u)));
    }
    return ~crc;
}
static int yu_gpt_userdata(const unsigned char *entry)
{
    static const unsigned char name[8]={'u','s','e','r','d','a','t','a'};
    unsigned int i;
    for(i=0;i<8;i++) if(entry[56+2*i]!=name[i] || entry[57+2*i]) return 0;
    return entry[72]==0 && entry[73]==0;
}
static void yu_gpt_policy(YU_GPT_SIDE *side)
{
    unsigned int i,n;
    for(i=0;i<side->entryCount;i++) {
        unsigned char *entry=side->table+i*side->entryBytes;
        unsigned long long attributes;
        unsigned int used=0;
        for(n=0;n<16;n++) used|=entry[n];
        if(!used) continue; /* unused entries remain byte-for-byte unused */
        attributes=yu_gpt_le64(entry+48);
        if(yu_gpt_userdata(entry)) attributes&=~(YU_GPT_HIDDEN|YU_GPT_NO_DRIVE_LETTER);
        else attributes|=YU_GPT_HIDDEN|YU_GPT_NO_DRIVE_LETTER;
        yu_gpt_put64(entry+48,attributes);
    }
}
static void yu_gpt_refresh(YU_GPT_SIDE *side)
{
    if(!side->valid) return;
    yu_gpt_policy(side);
    yu_gpt_put32(side->header+88,yu_gpt_crc(side->table,side->tableBytes,0,0));
    yu_gpt_put32(side->header+16,yu_gpt_crc(side->header,side->headerBytes,16,4));
}
static int yu_gpt_configure(YU_GPT_VIEW *view,unsigned char *storage,unsigned int blockBytes,unsigned long long lastLba)
{
    unsigned int i;
    unsigned char *zero=(unsigned char *)view;
    for(i=0;i<(unsigned int)sizeof(*view);i++) zero[i]=0;
    if(!storage || blockBytes<512 || blockBytes>YU_GPT_MAX_BLOCK_BYTES ||
       (blockBytes&(blockBytes-1u)) || lastLba<5 ||
       lastLba>(~0ULL/blockBytes)-1ULL) return 0;
    view->blockBytes=blockBytes; view->lastLba=lastLba; view->stage=1;
    for(i=0;i<2;i++) {
        view->side[i].header=storage+i*(YU_GPT_MAX_BLOCK_BYTES+YU_GPT_MAX_TABLE_BYTES);
        view->side[i].table=view->side[i].header+YU_GPT_MAX_BLOCK_BYTES;
        view->side[i].headerLba=i?lastLba:1ULL;
    }
    return 1;
}
static int yu_gpt_parse_header(YU_GPT_VIEW *view,YU_GPT_SIDE *side)
{
    static const unsigned char signature[8]={'E','F','I',' ','P','A','R','T'};
    const unsigned char *h=side->header;
    unsigned long long first,last,tableBytes64;
    unsigned int blocks;
    if(!yu_gpt_equal(h,signature,8) || yu_gpt_le32(h+8)!=0x00010000u) return 0;
    side->headerBytes=yu_gpt_le32(h+12);
    if(side->headerBytes<92 || side->headerBytes>view->blockBytes || yu_gpt_le32(h+20)) return 0;
    if(yu_gpt_crc(h,side->headerBytes,16,4)!=yu_gpt_le32(h+16)) return 0;
    if(yu_gpt_le64(h+24)!=side->headerLba ||
       yu_gpt_le64(h+32)!=(side->headerLba==1?view->lastLba:1ULL)) return 0;
    first=yu_gpt_le64(h+40); last=yu_gpt_le64(h+48);
    if(first>last || first<2 || last>=view->lastLba) return 0;
    side->tableLba=yu_gpt_le64(h+72);
    side->entryCount=yu_gpt_le32(h+80); side->entryBytes=yu_gpt_le32(h+84);
    if(!side->entryCount || side->entryBytes<128 ||
       (side->entryBytes&(side->entryBytes-1u))) return 0;
    tableBytes64=(unsigned long long)side->entryCount*side->entryBytes;
    if(tableBytes64>YU_GPT_MAX_TABLE_BYTES) { view->unsupported=1; return 0; }
    side->tableBytes=(unsigned int)tableBytes64;
    blocks=(side->tableBytes+view->blockBytes-1u)/view->blockBytes;
    side->tableBlocks=blocks;
    if(side->tableLba<2 || side->tableLba>view->lastLba ||
       blocks>view->lastLba-side->tableLba ||
       (side->tableLba<=last && side->tableLba+blocks>first) ||
       (side->tableLba<=side->headerLba && side->tableLba+blocks>side->headerLba)) return 0;
    side->sourceArrayCrc=yu_gpt_le32(h+88);
    side->headerValid=1;
    return 1;
}
static int yu_gpt_next_read(const YU_GPT_VIEW *view,unsigned long long *lba,unsigned int *blocks)
{
    const YU_GPT_SIDE *side;
    if(view->stage<1 || view->stage>4 || view->unsupported) return 0;
    side=&view->side[view->stage>=3?1:0];
    if(view->stage==1 || view->stage==3) { *lba=side->headerLba; *blocks=1; }
    else { *lba=side->tableLba; *blocks=side->tableBlocks; }
    return 1;
}
static void yu_gpt_supply(YU_GPT_VIEW *view,const unsigned char *data,unsigned int bytes,int readSucceeded)
{
    YU_GPT_SIDE *side;
    unsigned int tableStage,expected;
    if(view->stage<1 || view->stage>4 || view->unsupported) return;
    side=&view->side[view->stage>=3?1:0];
    tableStage=(view->stage==2 || view->stage==4);
    expected=tableStage?side->tableBlocks*view->blockBytes:view->blockBytes;
    if(readSucceeded && data && bytes==expected) {
        yu_gpt_copy(tableStage?side->table:side->header,data,bytes);
        if(tableStage) {
            if(yu_gpt_crc(side->table,side->tableBytes,0,0)==side->sourceArrayCrc) {
                side->valid=1; yu_gpt_refresh(side);
            }
        } else if(yu_gpt_parse_header(view,side)) { view->stage++; return; }
    }
    view->stage=view->stage<=2?3:5;
    if(view->stage==5 && view->side[0].valid && view->side[1].valid &&
       view->side[0].tableBytes==view->side[1].tableBytes &&
       view->side[0].entryBytes==view->side[1].entryBytes &&
       yu_gpt_equal(view->side[0].header+40,view->side[1].header+40,32) &&
       yu_gpt_equal(view->side[0].table,view->side[1].table,view->side[0].tableBytes)) view->mirror=1;
}
static int yu_gpt_overlap(unsigned long long offset,unsigned int bytes,unsigned long long start,unsigned long long regionBytes)
{
    if(!bytes || !regionBytes) return 0;
    /* Subtractions avoid overflowing offset+bytes or start+regionBytes. */
    if(offset>=start) return offset-start<regionBytes;
    return start-offset<bytes;
}
static void yu_gpt_transfer(unsigned long long offset,unsigned char *data,unsigned int bytes,
                            unsigned long long regionStart,unsigned char *region,unsigned int regionBytes,int toRegion)
{
    unsigned long long delta;
    unsigned int dataOffset=0,regionOffset=0,count;
    if(!yu_gpt_overlap(offset,bytes,regionStart,regionBytes)) return;
    if(offset>=regionStart) { delta=offset-regionStart; regionOffset=(unsigned int)delta; }
    else { delta=regionStart-offset; dataOffset=(unsigned int)delta; }
    count=bytes-dataOffset;
    if(count>regionBytes-regionOffset) count=regionBytes-regionOffset;
    if(toRegion) yu_gpt_copy(region+regionOffset,data+dataOffset,count);
    else yu_gpt_copy(data+dataOffset,region+regionOffset,count);
}
static int yu_gpt_metadata_overlap(const YU_GPT_VIEW *view,unsigned long long offset,unsigned int bytes)
{
    unsigned int i,any=0;
    for(i=0;i<2;i++) {
        const YU_GPT_SIDE *side=&view->side[i];
        if(!side->valid) continue;
        any=1;
        if(yu_gpt_overlap(offset,bytes,side->headerLba*view->blockBytes,view->blockBytes) ||
           yu_gpt_overlap(offset,bytes,side->tableLba*view->blockBytes,
                          (unsigned long long)side->tableBlocks*view->blockBytes)) return 1;
    }
    /* Keep writes to the protective MBR volatile with the discovered GPT. */
    return any && yu_gpt_overlap(offset,bytes,0,view->blockBytes);
}
static void yu_gpt_patch_read(const YU_GPT_VIEW *view,unsigned long long offset,unsigned char *data,unsigned int bytes)
{
    unsigned int i;
    for(i=0;i<2;i++) {
        const YU_GPT_SIDE *side=&view->side[i];
        if(!side->valid) continue;
        yu_gpt_transfer(offset,data,bytes,side->headerLba*view->blockBytes,
                        side->header,view->blockBytes,0);
        yu_gpt_transfer(offset,data,bytes,side->tableLba*view->blockBytes,
                        side->table,side->tableBlocks*view->blockBytes,0);
    }
}
static unsigned char yu_gpt_candidate_byte(const unsigned char *current,unsigned int index,
                                            unsigned long long headerOffset,unsigned long long offset,
                                            const unsigned char *data,unsigned int bytes)
{
    unsigned long long position=headerOffset+index;
    if(position>=offset && position-offset<bytes) return data[(unsigned int)(position-offset)];
    return current[index];
}
static unsigned long long yu_gpt_candidate64(const unsigned char *current,unsigned int index,
                                             unsigned long long headerOffset,unsigned long long offset,
                                             const unsigned char *data,unsigned int bytes)
{
    unsigned long long value=0; unsigned int i;
    for(i=0;i<8;i++) value|=(unsigned long long)yu_gpt_candidate_byte(current,index+i,headerOffset,offset,data,bytes)<<(i*8);
    return value;
}
static int yu_gpt_can_write(const YU_GPT_VIEW *view,unsigned long long offset,const unsigned char *data,unsigned int bytes)
{
    unsigned int i,n;
    if(bytes && !data) return 0;
    for(i=0;i<2;i++) {
        const YU_GPT_SIDE *side=&view->side[i];
        unsigned long long start=side->headerLba*view->blockBytes,first,last;
        if(!side->valid || !yu_gpt_overlap(offset,bytes,start,view->blockBytes)) continue;
        for(n=0;n<92;n++) {
            /* Header layout stays within discovered cached ranges. CRCs,
             * usable limits and disk GUID remain writable in the RAM view. */
            if((n>=16 && n<20) || (n>=40 && n<72) || n>=88) continue;
            if(yu_gpt_candidate_byte(side->header,n,start,offset,data,bytes)!=side->header[n]) return 0;
        }
        first=yu_gpt_candidate64(side->header,40,start,offset,data,bytes);
        last=yu_gpt_candidate64(side->header,48,start,offset,data,bytes);
        if(first>last || first<2 || last>=view->lastLba) return 0;
        for(n=0;n<2;n++) if(view->side[n].valid) {
            const YU_GPT_SIDE *other=&view->side[n];
            if(other->tableLba<=last && other->tableLba+other->tableBlocks>first) return 0;
        }
    }
    return 1;
}
static int yu_gpt_write(YU_GPT_VIEW *view,unsigned long long offset,const unsigned char *data,unsigned int bytes)
{
    unsigned int i,tableTouched=0,headerTouched=0;
    if(!yu_gpt_can_write(view,offset,data,bytes)) return 0;
    for(i=0;i<2;i++) {
        YU_GPT_SIDE *side=&view->side[i];
        if(!side->valid) continue;
        if(yu_gpt_overlap(offset,bytes,side->headerLba*view->blockBytes,view->blockBytes)) headerTouched|=1u<<i;
        if(yu_gpt_overlap(offset,bytes,side->tableLba*view->blockBytes,
                          (unsigned long long)side->tableBlocks*view->blockBytes)) tableTouched|=1u<<i;
        yu_gpt_transfer(offset,(unsigned char *)data,bytes,side->headerLba*view->blockBytes,
                        side->header,view->blockBytes,1);
        yu_gpt_transfer(offset,(unsigned char *)data,bytes,side->tableLba*view->blockBytes,
                        side->table,side->tableBlocks*view->blockBytes,1);
    }
    /* Ordinary data and the protective MBR have no CRC work. */
    if(!tableTouched && !headerTouched) return 1;
    if(view->mirror && tableTouched && tableTouched!=3) {
        i=tableTouched==1?0:1;
        yu_gpt_policy(&view->side[i]);
        yu_gpt_copy(view->side[1u-i].table,view->side[i].table,view->side[i].tableBytes);
    }
    if(view->mirror && headerTouched && headerTouched!=3) {
        i=headerTouched==1?0:1;
        yu_gpt_copy(view->side[1u-i].header+40,view->side[i].header+40,32);
    }
    for(i=0;i<2;i++) yu_gpt_refresh(&view->side[i]);
    /* A single request can span both copies on unusually small synthetic
     * media. Retain independently written bytes instead of choosing a copy
     * and losing acknowledged input. Each copy still has its own valid CRC. */
    if(view->mirror && (tableTouched==3 || headerTouched==3) &&
       (!yu_gpt_equal(view->side[0].table,view->side[1].table,view->side[0].tableBytes) ||
        !yu_gpt_equal(view->side[0].header+40,view->side[1].header+40,32))) view->mirror=0;
    return 1;
}
