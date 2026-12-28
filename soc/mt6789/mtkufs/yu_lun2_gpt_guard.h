/* SPDX-License-Identifier: BSD-2-Clause
 * LUN2 GPT write guard for Windows partition management on yunluo (MT6789).
 *
 * Allows Windows / DiskGenius to create, resize, and persist partitions on
 * LUN2 (for example splitting userdata for Windows ESP/OS partitions), while
 * blocking the exact GPT corruptions observed on yunluo:
 *   1. Moving primary PartitionEntryLBA away from LBA 2 (e.g. to empty LBA 30/31).
 *   2. Raising FirstUsableLBA above 8 (which orphans misc at LBA 8..1031).
 *   3. Shrinking NumberOfPartitionEntries below 71 or changing entry size != 128.
 *   4. Writing a GPT header with an invalid signature or header CRC32.
 *   5. Dropping or overwriting entry 0 (misc, LBA 8..1031).
 *
 * No allocation, no locks, safe at DISPATCH_LEVEL in StartIo.
 */
#ifndef YU_LUN2_GPT_GUARD_H
#define YU_LUN2_GPT_GUARD_H

static unsigned int yu_g_le32(const unsigned char *p)
{
    return (unsigned int)p[0] | ((unsigned int)p[1] << 8) |
           ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
}

static unsigned long long yu_g_le64(const unsigned char *p)
{
    return (unsigned long long)yu_g_le32(p) | ((unsigned long long)yu_g_le32(p + 4) << 32);
}

static unsigned int yu_g_crc32(const unsigned char *data, unsigned int bytes,
                               unsigned int zeroOffset, unsigned int zeroBytes)
{
    unsigned int crc = 0xffffffffu, i, bit;
    for (i = 0; i < bytes; i++) {
        unsigned int byte = (i >= zeroOffset && i - zeroOffset < zeroBytes) ? 0u : data[i];
        crc ^= byte;
        for (bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

static int yu_g_check_header(const unsigned char *h, unsigned int blockBytes, int isPrimary)
{
    static const unsigned char sig[8] = {'E','F','I',' ','P','A','R','T'};
    unsigned int i, hdrSize, hdrCrc, numParts, entrySize;
    unsigned long long curLba, firstUsable, lastUsable, partLba, tableBlocks;

    for (i = 0; i < 8; i++) {
        if (h[i] != sig[i]) return 0;
    }
    if (yu_g_le32(h + 8) != 0x00010000u) return 0;
    hdrSize = yu_g_le32(h + 12);
    if (hdrSize < 92u || hdrSize > blockBytes) return 0;
    if (yu_g_le32(h + 20) != 0u) return 0;
    hdrCrc = yu_g_le32(h + 16);
    if (yu_g_crc32(h, hdrSize, 16u, 4u) != hdrCrc) return 0;

    curLba      = yu_g_le64(h + 24);
    firstUsable = yu_g_le64(h + 40);
    lastUsable  = yu_g_le64(h + 48);
    partLba     = yu_g_le64(h + 72);
    numParts    = yu_g_le32(h + 80);
    entrySize   = yu_g_le32(h + 84);

    if (entrySize != 128u || numParts < 71u) return 0;
    if (firstUsable < 2ULL || firstUsable > 8ULL || firstUsable >= lastUsable) return 0;

    tableBlocks = ((unsigned long long)numParts * entrySize + blockBytes - 1u) / blockBytes;
    if (isPrimary) {
        if (curLba != 1ULL) return 0;
        if (partLba != 2ULL) return 0;
    } else {
        if (curLba <= lastUsable) return 0;
        if (partLba <= lastUsable || partLba + tableBlocks > curLba) return 0;
    }
    return 1;
}

static int yu_g_check_entry0_misc(const unsigned char *e)
{
    static const unsigned char name[4] = {'m','i','s','c'};
    unsigned int i;
    unsigned long long first, last;

    first = yu_g_le64(e + 32);
    last  = yu_g_le64(e + 40);
    if (first != 8ULL || last != 1031ULL) return 0;
    for (i = 0; i < 4; i++) {
        if (e[56 + 2 * i] != name[i] || e[57 + 2 * i] != 0) return 0;
    }
    return (e[56 + 8] == 0 && e[56 + 9] == 0);
}

/* Returns 1 to allow the write to reach physical LUN2, 0 to reject it. */
static int yu_lun2_gpt_write_allow(const unsigned char *data, unsigned int bytes,
                                   unsigned long long firstLba, unsigned int blocks,
                                   unsigned int blockBytes, unsigned long long lastLba)
{
    unsigned long long endLba;
    unsigned long long off;

    if (!data || !blocks || blockBytes != 4096u) return 1;
    if (bytes < (unsigned long long)blocks * blockBytes) return 0;
    endLba = firstLba + blocks;

    /* Primary GPT header at LBA 1 */
    if (firstLba <= 1ULL && endLba > 1ULL) {
        off = (1ULL - firstLba) * blockBytes;
        if (!yu_g_check_header(data + off, blockBytes, 1)) return 0;
    }
    /* Primary GPT entry 0 (misc) at start of LBA 2 */
    if (firstLba <= 2ULL && endLba > 2ULL) {
        off = (2ULL - firstLba) * blockBytes;
        if (!yu_g_check_entry0_misc(data + off)) return 0;
    }
    /* Backup GPT header and entry 0 when geometry is known */
    if (lastLba > 10ULL) {
        unsigned long long bakHdr = lastLba;
        unsigned long long bakArr = lastLba - 4ULL; /* standard 128*128 / 4096 = 4 blocks */
        if (firstLba <= bakHdr && endLba > bakHdr) {
            off = (bakHdr - firstLba) * blockBytes;
            if (!yu_g_check_header(data + off, blockBytes, 0)) return 0;
        }
        if (firstLba <= bakArr && endLba > bakArr) {
            off = (bakArr - firstLba) * blockBytes;
            if (!yu_g_check_entry0_misc(data + off)) return 0;
        }
    }
    return 1;
}

#endif /* YU_LUN2_GPT_GUARD_H */
