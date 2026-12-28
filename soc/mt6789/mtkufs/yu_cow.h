/* Boot-lifetime RAM sector overlay. The caller owns one nonpaged arena,
 * allocated at PASSIVE_LEVEL. Runtime methods do not allocate, wait or touch
 * media. Storport's existing half-duplex/one-request serialization protects
 * this context. Never reinitialize it for a bus reset or adapter restart.
 *
 * 512-byte sparse slots support both real 512-byte and 4096-byte logical
 * blocks. An acknowledged slot is never evicted. A complete write is checked
 * for capacity before any existing data is changed; exhaustion is an error,
 * never permission to fall through to a physical UFS write.
 */
#pragma once

#define YU_COW_SECTOR_BYTES 512u
#define YU_COW_DEFAULT_DATA_BYTES (64u * 1024u * 1024u)
#define YU_COW_MAX_DATA_BYTES (512u * 1024u * 1024u)

typedef enum YU_COW_RESULT {
    YuCowSuccess = 0,
    YuCowNotReady = 1,
    YuCowInvalid = 2,
    YuCowFull = 3
} YU_COW_RESULT;

typedef struct YU_COW_SLOT {
    unsigned long long sector;
    unsigned int next; /* slot index plus one; zero terminates a chain */
    unsigned int lun;
} YU_COW_SLOT;

typedef struct YU_COW {
    void *arena;
    YU_COW_SLOT *slots;
    unsigned int *buckets;
    unsigned char *data;
    unsigned int capacity;
    unsigned int bucketCount;
    unsigned int count;
    unsigned int ready;
} YU_COW;

static __inline unsigned int yu_cow_bucket_count(unsigned int capacity)
{
    unsigned int count=1;
    while(count<capacity) count<<=1;
    return count;
}

/* Zero means an invalid payload size. Default64MiB uses 69,730,304 bytes
 * including 2MiB of slot metadata and 512KiB of hash buckets. */
static __inline unsigned int yu_cow_arena_bytes(unsigned int payloadBytes)
{
    unsigned int capacity,buckets;
    if(!payloadBytes || payloadBytes>YU_COW_MAX_DATA_BYTES ||
       (payloadBytes&(YU_COW_SECTOR_BYTES-1u))) return 0;
    capacity=payloadBytes/YU_COW_SECTOR_BYTES;
    buckets=yu_cow_bucket_count(capacity);
    return payloadBytes+capacity*(unsigned int)sizeof(YU_COW_SLOT)+
           buckets*(unsigned int)sizeof(unsigned int);
}

static __inline YU_COW_RESULT yu_cow_init(YU_COW *cow,void *arena,
                                        unsigned int payloadBytes)
{
    unsigned int i,total;
    if(!cow || !arena) return YuCowNotReady;
    total=yu_cow_arena_bytes(payloadBytes);
    if(!total) return YuCowInvalid;
    /* Repeating initialization on the same arena must not discard a
     * successful write. Different memory cannot replace a live overlay. */
    if(cow->ready) return cow->arena==arena &&
                         cow->capacity==payloadBytes/YU_COW_SECTOR_BYTES ?
                         YuCowSuccess : YuCowInvalid;
    cow->arena=arena;
    cow->capacity=payloadBytes/YU_COW_SECTOR_BYTES;
    cow->bucketCount=yu_cow_bucket_count(cow->capacity);
    cow->slots=(YU_COW_SLOT *)arena;
    cow->buckets=(unsigned int *)((unsigned char *)arena+
                    cow->capacity*(unsigned int)sizeof(YU_COW_SLOT));
    cow->data=(unsigned char *)(cow->buckets+cow->bucketCount);
    for(i=0;i<cow->bucketCount;i++) cow->buckets[i]=0;
    cow->count=0;
    cow->ready=1;
    return YuCowSuccess;
}

static __inline int yu_cow_valid_range(unsigned int lun,
                                      unsigned long long byteOffset,
                                      unsigned int bytes)
{
    return lun<8u && (!bytes ||
           byteOffset<=~0ULL-(unsigned long long)(bytes-1u));
}

static __inline unsigned int yu_cow_hash(const YU_COW *cow,unsigned int lun,
                                         unsigned long long sector)
{
    unsigned long long mixed=sector^(sector>>23);
    mixed^=(unsigned long long)(lun+1u)*0x9e3779b185ebca87ULL;
    mixed*=0xc2b2ae3d27d4eb4fULL;
    mixed^=mixed>>32;
    return (unsigned int)mixed&(cow->bucketCount-1u);
}

/* Returns slot index plus one, allowing sector0 and LUN0 as ordinary keys. */
static __inline unsigned int yu_cow_find(const YU_COW *cow,unsigned int lun,
                                         unsigned long long sector)
{
    unsigned int current=cow->buckets[yu_cow_hash(cow,lun,sector)];
    while(current) {
        const YU_COW_SLOT *slot=&cow->slots[current-1u];
        if(slot->sector==sector && slot->lun==lun) return current;
        current=slot->next;
    }
    return 0;
}

/* Pure copy avoids relying on a pageable CRT implementation at DIRQL. */
static __inline void yu_cow_copy(unsigned char *destination,
                                 const unsigned char *source,
                                 unsigned int bytes)
{
    unsigned int i;
    for(i=0;i<bytes;i++) destination[i]=source[i];
}

static __inline YU_COW_RESULT yu_cow_store(YU_COW *cow,unsigned int lun,
                                          unsigned long long byteOffset,
                                          const unsigned char *source,
                                          unsigned int bytes,int zero)
{
    unsigned int i,sectors,missing=0;
    unsigned long long first;
    if(!cow || !cow->ready) return YuCowNotReady;
    if(!yu_cow_valid_range(lun,byteOffset,bytes) ||
       (byteOffset&(YU_COW_SECTOR_BYTES-1u)) ||
       (bytes&(YU_COW_SECTOR_BYTES-1u)) || (!zero && bytes && !source))
        return YuCowInvalid;
    if(!bytes) return YuCowSuccess;
    first=byteOffset/ YU_COW_SECTOR_BYTES;
    sectors=bytes/YU_COW_SECTOR_BYTES;
    /* This pass has no side effects: a write overlapping old/new sectors
     * cannot partly replace old bytes when the remaining slots run out. */
    for(i=0;i<sectors;i++) if(!yu_cow_find(cow,lun,first+i)) missing++;
    if(missing>cow->capacity-cow->count) return YuCowFull;
    for(i=0;i<sectors;i++) {
        unsigned int index=yu_cow_find(cow,lun,first+i);
        unsigned char *destination;
        if(!index) {
            unsigned int bucket=yu_cow_hash(cow,lun,first+i);
            YU_COW_SLOT *slot=&cow->slots[cow->count];
            slot->sector=first+i; slot->lun=lun;
            slot->next=cow->buckets[bucket];
            index=++cow->count;
            cow->buckets[bucket]=index;
        }
        destination=cow->data+(index-1u)*YU_COW_SECTOR_BYTES;
        if(zero) {
            unsigned int n;
            for(n=0;n<YU_COW_SECTOR_BYTES;n++) destination[n]=0;
        } else yu_cow_copy(destination,source+i*YU_COW_SECTOR_BYTES,
                          YU_COW_SECTOR_BYTES);
    }
    return YuCowSuccess;
}

static __inline YU_COW_RESULT yu_cow_write(YU_COW *cow,unsigned int lun,
                                          unsigned long long byteOffset,
                                          const unsigned char *source,
                                          unsigned int bytes)
{
    return yu_cow_store(cow,lun,byteOffset,source,bytes,0);
}

static __inline YU_COW_RESULT yu_cow_zero(YU_COW *cow,unsigned int lun,
                                         unsigned long long byteOffset,
                                         unsigned int bytes)
{
    return yu_cow_store(cow,lun,byteOffset,0,bytes,1);
}

/* A read can be serviced entirely from RAM only if every intersected slot
 * exists. Otherwise the caller reads media and then merges covered bytes. */
static __inline int yu_cow_covers(const YU_COW *cow,unsigned int lun,
                                 unsigned long long byteOffset,
                                 unsigned int bytes)
{
    unsigned long long first,last,sector;
    if(!cow || !cow->ready || !yu_cow_valid_range(lun,byteOffset,bytes)) return 0;
    if(!bytes) return 1;
    first=byteOffset/YU_COW_SECTOR_BYTES;
    last=(byteOffset+(unsigned long long)bytes-1u)/YU_COW_SECTOR_BYTES;
    for(sector=first;sector<=last;sector++)
        if(!yu_cow_find(cow,lun,sector)) return 0;
    return 1;
}

/* Merge permits partial sector reads and leaves untouched bytes from the
 * caller's original media buffer intact. It never modifies the arena. */
static __inline void yu_cow_merge(const YU_COW *cow,unsigned int lun,
                                  unsigned long long byteOffset,
                                  unsigned char *destination,
                                  unsigned int bytes)
{
    unsigned int consumed=0;
    if(!cow || !cow->ready || !destination ||
       !yu_cow_valid_range(lun,byteOffset,bytes)) return;
    while(consumed<bytes) {
        unsigned long long position=byteOffset+consumed;
        unsigned int inside=(unsigned int)(position&(YU_COW_SECTOR_BYTES-1u));
        unsigned int take=YU_COW_SECTOR_BYTES-inside;
        unsigned int index=yu_cow_find(cow,lun,position/YU_COW_SECTOR_BYTES);
        if(take>bytes-consumed) take=bytes-consumed;
        if(index) yu_cow_copy(destination+consumed,
                             cow->data+(index-1u)*YU_COW_SECTOR_BYTES+inside,take);
        consumed+=take;
    }
}
