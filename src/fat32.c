/* fat32.c — Minimal FAT32 filesystem for RP2040 flash storage.
 *
 * Layout within the reserved flash region (PICO_9P_FLASH_OFFSET .. +SIZE):
 *   Flash sector 0  : Boot sector (512 B) + FAT1 (512 B) + FAT2 (512 B)
 *   Flash sector N  : Data cluster N+1 (cluster 2 = flash sector 1)
 *
 * Each cluster is 4 KiB = one RP2040 flash sector. Reads use XIP directly.
 * Writes erase + program the containing flash sector.
 *
 * The FAT is cached in SRAM (64 entries x 4 bytes = 256 B) and written back
 * to flash whenever it changes. Only 8.3 short filenames are supported
 * (no LFN). The volume is small (~256 KiB) so simplicity beats performance.
 */

#include <string.h>
#include <stdio.h>
#include <ctype.h>
#include "hardware/gpio.h"
#include "hardware/timer.h"
#include "hardware/flash.h"
#include "tusb.h"

#include "fat32.h"

#define FAT32_LED_PIN 25u

/* ------------------------------------------------------------------ */
/* Geometry constants                                                 */
/* ------------------------------------------------------------------ */

#define FAT32_BYTES_PER_SECTOR    512u
#define FAT32_RESERVED_SECTORS    1u
#define FAT32_NUM_FATS            2u
#define FAT32_FAT_SECTORS         1u
#define FAT32_MAX_LIST_ENTRIES    64u

/* FAT entry 0 = media descriptor, entry 1 = reserved/EOC marker */
#define FAT32_FAT_ENTRY_MEDIA   0xFFFFFFF8u
#define FAT32_FAT_ENTRY_RESERVED 0xFFFFFFFFu

/* ------------------------------------------------------------------ */
/* Volume configuration                                               */
/* ------------------------------------------------------------------ */

#ifndef PICO_9P_FLASH_OFFSET
#define PICO_9P_FLASH_OFFSET 0x00180000u
#endif
#ifndef PICO_9P_FLASH_SIZE
#define PICO_9P_FLASH_SIZE   0x00040000u
#endif

#define FAT32_VOLUME_SIZE PICO_9P_FLASH_SIZE

/* ------------------------------------------------------------------ */
/* Cached state                                                       */
/* ------------------------------------------------------------------ */

/* FAT table cached in SRAM. Entry i corresponds to cluster i. */
static uint32_t fat[FAT32_MAX_CLUSTERS + 2];   /* indices 0..64 */
static int fat_dirty = 0;

/* ------------------------------------------------------------------ */
/* Low-level flash I/O                                                */
/* ------------------------------------------------------------------ */

/* Convert a logical sector number (within the volume) to a flash offset. */
static uint32_t fat32_lsector_flash_off(int lsector)
{
    return PICO_9P_FLASH_OFFSET + (uint32_t)lsector * FAT32_SECTOR_SIZE;
}

/* Convert a cluster number to the flash sector index within the volume.
 * Cluster 2 -> flash sector 1, cluster 3 -> flash sector 2, etc. */
static int fat32_cluster_to_flash_sector(uint32_t cluster)
{
    return (int)cluster - 1;
}

/* Read a 512-byte logical sector from flash via XIP. */
static void fat32_read_lsector(int lsector, uint8_t *buf)
{
    uint32_t addr = XIP_BASE + fat32_lsector_flash_off(lsector);
    memcpy(buf, (const void *)(uintptr_t)addr, FAT32_SECTOR_SIZE);
}

/* Read a full 4 KiB cluster from flash via XIP. */
static void fat32_read_cluster(uint32_t cluster, uint8_t *buf)
{
    int sector = fat32_cluster_to_flash_sector(cluster);
    uint32_t addr = XIP_BASE + PICO_9P_FLASH_OFFSET +
                    (uint32_t)sector * FLASH_SECTOR_SIZE;
    memcpy(buf, (const void *)(uintptr_t)addr, FAT32_CLUSTER_SIZE);
}

/* Pump tud_task() before and after flash erase/program.
 * flash_range_erase()/program() disable interrupts for ~100ms/~1ms,
 * starving the TinyUSB ISR. We pump tud_task() aggressively before the
 * erase (to flush pending USB transfers before interrupts go off) and
 * after the program (to catch up on USB events missed while interrupts
 * were disabled). */
static void fat32_flash_sync(void)
{
    tud_task();
    tud_task();
    tud_task();
}

/* After one or more flash erase/program cycles, the USB stack has been
 * starved of interrupts for a cumulative ~100ms+. Pump tud_task()
 * repeatedly to let it process pending USB events and recover before
 * returning to the caller. */
static void fat32_usb_recover(void)
{
    for (int i = 0; i < 200; i++)
        tud_task();
}

/* Write a 512-byte logical sector to flash. Uses read-modify-write on the
 * containing 4 KiB flash sector since erase is sector-granular. */
static void fat32_write_lsector(int lsector, const uint8_t *buf)
{
    uint32_t lsector_off = (uint32_t)lsector * FAT32_SECTOR_SIZE;
    uint32_t flash_sector_off = lsector_off & ~(FLASH_SECTOR_SIZE - 1);
    uint32_t addr = PICO_9P_FLASH_OFFSET + flash_sector_off;
    int off_in_sector = (int)(lsector_off % FLASH_SECTOR_SIZE);

    static uint8_t secbuf[FLASH_SECTOR_SIZE];
    memcpy(secbuf, (const void *)(uintptr_t)(XIP_BASE + addr), FLASH_SECTOR_SIZE);
    memcpy(secbuf + off_in_sector, buf, FAT32_SECTOR_SIZE);

    fat32_flash_sync();
    flash_range_erase(addr, FLASH_SECTOR_SIZE);
    fat32_flash_sync();
    flash_range_program(addr, secbuf, FLASH_SECTOR_SIZE);
    fat32_flash_sync();
}

/* Write a full 4 KiB cluster directly (no read-modify-write needed). */
static void fat32_write_cluster(uint32_t cluster, const uint8_t *buf)
{
    int sector = fat32_cluster_to_flash_sector(cluster);
    uint32_t addr = PICO_9P_FLASH_OFFSET + (uint32_t)sector * FLASH_SECTOR_SIZE;
    fat32_flash_sync();
    flash_range_erase(addr, FLASH_SECTOR_SIZE);
    fat32_flash_sync();
    flash_range_program(addr, buf, FLASH_SECTOR_SIZE);
    fat32_flash_sync();
}

/* ------------------------------------------------------------------ */
/* FAT access                                                         */
/* ------------------------------------------------------------------ */

static uint32_t fat32_fat_read(uint32_t cluster)
{
    if (cluster > FAT32_MAX_CLUSTERS + 1)
        return FAT32_CLUSTER_FREE;
    return fat[cluster];
}

static void fat32_fat_write(uint32_t cluster, uint32_t value)
{
    if (cluster > FAT32_MAX_CLUSTERS + 1)
        return;
    fat[cluster] = value;
    fat_dirty = 1;
}

static int fat32_flush_fat(void)
{
    if (!fat_dirty)
        return 0;

    /* Read the existing metadata sector so we preserve the boot sector
     * (and anything else in sector 0) while only updating the FAT copies. */
    static uint8_t meta[FLASH_SECTOR_SIZE];
    fat32_read_lsector(0, meta);

    /* FAT1 at offset 512, FAT2 at offset 1024 within the metadata sector */
    memcpy(meta + FAT32_SECTOR_SIZE, fat, sizeof(fat));
    memcpy(meta + 2 * FAT32_SECTOR_SIZE, fat, sizeof(fat));

    uint32_t addr = PICO_9P_FLASH_OFFSET + FAT32_META_FLASH_SECTOR * FLASH_SECTOR_SIZE;
    fat32_flash_sync();
    flash_range_erase(addr, FLASH_SECTOR_SIZE);
    fat32_flash_sync();
    flash_range_program(addr, meta, FLASH_SECTOR_SIZE);
    fat32_flash_sync();

    /* Let the USB stack recover from the interrupt starvation during
     * the flash erase/program cycle. */
    fat32_usb_recover();

    fat_dirty = 0;
    return 0;
}

/* Find the first free cluster (value == 0). Returns cluster number or 0. */
static uint32_t fat32_alloc_cluster(void)
{
    /* Clusters start at 2. Scan for first free entry. */
    for (uint32_t c = FAT32_FIRST_CLUSTER; c <= FAT32_MAX_CLUSTERS; c++) {
        if (fat[c] == FAT32_CLUSTER_FREE)
            return c;
    }
    return 0; /* no free clusters */
}

/* Follow the cluster chain from `start`, return the cluster at `cluster_index`
 * (0-based). Returns 0 if the chain is shorter. */
static uint32_t fat32_follow_chain(uint32_t start, uint32_t cluster_index)
{
    uint32_t cur = start;
    for (uint32_t i = 0; i < cluster_index; i++) {
        uint32_t next = fat32_fat_read(cur);
        if (next >= FAT32_CLUSTER_EOC || next == FAT32_CLUSTER_FREE)
            return 0;
        cur = next;
    }
    return cur;
}

/* Append a cluster to the end of the chain starting at `start`.
 * Returns the new cluster number or 0 on failure. */
static uint32_t fat32_append_cluster(uint32_t start)
{
    uint32_t newcl = fat32_alloc_cluster();
    if (newcl == 0)
        return 0;

    /* Find the last cluster in the chain */
    uint32_t cur = start;
    uint32_t next;
    while ((next = fat32_fat_read(cur)) < FAT32_CLUSTER_EOC)
        cur = next;

    fat32_fat_write(cur, newcl);
    fat32_fat_write(newcl, FAT32_CLUSTER_EOC);
    return newcl;
}

/* Free all clusters in the chain starting at `start`. */
static void fat32_free_chain(uint32_t start)
{
    uint32_t cur = start;
    while (cur >= FAT32_FIRST_CLUSTER && cur < FAT32_CLUSTER_EOC) {
        uint32_t next = fat32_fat_read(cur);
        fat32_fat_write(cur, FAT32_CLUSTER_FREE);
        cur = next;
    }
}

/* ------------------------------------------------------------------ */
/* Boot sector                                                        */
/* ------------------------------------------------------------------ */

static void fat32_build_boot(uint8_t *bs)
{
    memset(bs, 0, FAT32_SECTOR_SIZE);

    /* Jump instruction */
    bs[0] = 0xEB;
    bs[1] = 0x58;
    bs[2] = 0x90;

    /* OEM name */
    memcpy(bs + 3, "mkfsfat ", 8);

    /* BIOS Parameter Block */
    uint16_t bps = FAT32_BYTES_PER_SECTOR;
    uint8_t  spc = FAT32_SECTORS_PER_CLUSTER;
    uint16_t rsvd = FAT32_RESERVED_SECTORS;
    uint8_t  nfat = FAT32_NUM_FATS;
    uint32_t tot32 = FAT32_VOLUME_SIZE / FAT32_SECTOR_SIZE;
    uint32_t fat32_size = FAT32_FAT_SECTORS;

    memcpy(bs + 11, &bps, 2);
    bs[13] = spc;
    memcpy(bs + 14, &rsvd, 2);
    bs[16] = nfat;
    /* root entries = 0 (FAT32) */
    /* tot16 = 0 */
    bs[21] = 0xF8; /* media */
    /* fat16 = 0 */
    /* spt = 0, heads = 0 */
    /* hidden = 0 */
    memcpy(bs + 32, &tot32, 4);
    memcpy(bs + 36, &fat32_size, 4);
    /* flags = 0, version = 0 */
    uint32_t rootcl = FAT32_FIRST_CLUSTER;
    memcpy(bs + 44, &rootcl, 4);
    uint16_t fsinfo = 1;
    memcpy(bs + 48, &fsinfo, 2);
    /* backup boot = 0 */
    /* reserved 12 bytes = 0 */
    bs[64] = 0x80; /* drive number */
    bs[66] = 0x29; /* extended boot signature */
    uint32_t volid = 0x12345678u;
    memcpy(bs + 67, &volid, 4);
    memcpy(bs + 71, "PICO9P    ", 11); /* volume label */
    memcpy(bs + 82, "FAT32   ", 8); /* filesystem type */
    /* boot code (420 bytes) = 0 */

    /* Boot signature */
    bs[510] = 0x55;
    bs[511] = 0xAA;
}

/* ------------------------------------------------------------------ */
/* Directory entry helpers                                            */
/* ------------------------------------------------------------------ */

/* Convert a C filename to an 8.3 directory entry name. Returns 0 on success. */
static int fat32_name_to_83(const char *fname, char name83[11])
{
    size_t len = strlen(fname);
    if (len == 0 || len > 12)
        return -1;

    memset(name83, ' ', 11);

    const char *dot = strchr(fname, '.');
    size_t name_len = dot ? (size_t)(dot - fname) : len;
    size_t ext_len = dot ? len - name_len - 1 : 0;

    if (name_len > 8 || ext_len > 3)
        return -1;

    for (size_t i = 0; i < name_len; i++)
        name83[i] = (char)toupper((unsigned char)fname[i]);
    if (dot) {
        for (size_t i = 0; i < ext_len; i++)
            name83[8 + i] = (char)toupper((unsigned char)dot[1 + i]);
    }
    return 0;
}

/* Convert 8.3 name to C string. Returns length written (excluding null). */
int
fat32_name_cstr(const char name[11], char *out, int outsz)
{
    int i, j = 0;
    for (i = 0; i < 8 && j < outsz - 1; i++) {
        if (name[i] != ' ')
            out[j++] = name[i];
    }
    if (name[8] != ' ' && j < outsz - 1) {
        out[j++] = '.';
        for (i = 8; i < 11 && j < outsz - 1; i++) {
            if (name[i] != ' ')
                out[j++] = name[i];
        }
    }
    out[j] = '\0';
    return j;
}

/* Canonicalize a filename: convert to uppercase 8.3 then back to a C string,
 * so the srv node name matches what FAT stores. Returns length written
 * (excluding null), or -1 on error. */
int fat32_name_canonical(const char *fname, char *out, int outsz)
{
    char name83[11];
    if (fat32_name_to_83(fname, name83) < 0)
        return -1;
    return fat32_name_cstr(name83, out, outsz);
}

/* Find a directory entry by 8.3 name in root directory cluster.
 * Returns entry index or -1. */
static int fat32_find_entry(const char name83[11],
                            FatDirEnt *out_ent, uint32_t *out_offset)
{
    uint8_t buf[FAT32_CLUSTER_SIZE];
    fat32_read_cluster(FAT32_FIRST_CLUSTER, buf);

    for (int i = 0; i < FAT32_ENTRIES_PER_CLUSTER; i++) {
        FatDirEnt *ent = (FatDirEnt *)(buf + i * sizeof(FatDirEnt));
        if (ent->name[0] == 0x00)      /* end of directory */
            break;
        if (ent->name[0] == 0xE5)      /* deleted entry */
            continue;
        if (ent->attr & FAT32_ATTR_LFN) /* skip LFN entries */
            continue;
        if (memcmp(ent->name, name83, 11) == 0) {
            if (out_ent)
                memcpy(out_ent, ent, sizeof(*ent));
            if (out_offset)
                *out_offset = (uint32_t)(i * sizeof(FatDirEnt));
            return i;
        }
    }
    return -1;
}

/* Find first free directory entry slot in root directory. Returns index or -1. */
static int fat32_free_entry_slot(uint32_t *out_offset)
{
    uint8_t buf[FAT32_CLUSTER_SIZE];
    fat32_read_cluster(FAT32_FIRST_CLUSTER, buf);

    for (int i = 0; i < FAT32_ENTRIES_PER_CLUSTER; i++) {
        FatDirEnt *ent = (FatDirEnt *)(buf + i * sizeof(FatDirEnt));
        if (ent->name[0] == 0x00 || ent->name[0] == 0xE5) {
            if (out_offset)
                *out_offset = (uint32_t)(i * sizeof(FatDirEnt));
            return i;
        }
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* Volume initialization / format                                     */
/* ------------------------------------------------------------------ */

int
fat32_format(void)
{
    printf("fat32_format: formatting\n");
    /* Build the metadata sector: boot + FAT1 + FAT2 */
    static uint8_t meta[FLASH_SECTOR_SIZE];
    memset(meta, 0, sizeof(meta));

    fat32_build_boot(meta);

    /* Initialize FAT in SRAM */
    memset(fat, 0, sizeof(fat));
    fat[0] = FAT32_FAT_ENTRY_MEDIA;
    fat[1] = FAT32_FAT_ENTRY_RESERVED;
    fat[FAT32_FIRST_CLUSTER] = FAT32_CLUSTER_EOC; /* root dir cluster */
    for (uint32_t c = FAT32_FIRST_CLUSTER + 1; c <= FAT32_MAX_CLUSTERS; c++)
        fat[c] = FAT32_CLUSTER_FREE;

    /* Copy FAT into metadata sector */
    memcpy(meta + FAT32_SECTOR_SIZE, fat, sizeof(fat));
    memcpy(meta + 2 * FAT32_SECTOR_SIZE, fat, sizeof(fat));

    /* Write metadata sector to flash */
    uint32_t addr = PICO_9P_FLASH_OFFSET + FAT32_META_FLASH_SECTOR * FLASH_SECTOR_SIZE;
    fat32_flash_sync();
    flash_range_erase(addr, FLASH_SECTOR_SIZE);
    fat32_flash_sync();
    flash_range_program(addr, meta, FLASH_SECTOR_SIZE);
    fat32_flash_sync();

    /* Build root directory cluster (cluster 2) */
    static uint8_t rootdir[FAT32_CLUSTER_SIZE];
    memset(rootdir, 0, sizeof(rootdir));

    FatDirEnt *ent = (FatDirEnt *)rootdir;

    /* Volume label entry */
    memset(ent->name, ' ', 11);
    memcpy(ent->name, "PICO9P    ", 11);
    ent->attr = FAT32_ATTR_VOLUME;
    ent->file_size = 0;
    ent++;

    /* "." directory (self) */
    memset(ent->name, ' ', 11);
    memcpy(ent->name, ".          ", 11);
    ent->attr = FAT32_ATTR_DIR;
    uint32_t rootcl = FAT32_FIRST_CLUSTER;
    ent->fst_clus_lo = (uint16_t)(rootcl & 0xFFFF);
    ent->fst_clus_hi = (uint16_t)((rootcl >> 16) & 0xFFFF);
    ent->file_size = 0;
    ent++;

    /* ".." directory (parent = self for root) */
    memset(ent->name, ' ', 11);
    memcpy(ent->name, "..         ", 11);
    ent->attr = FAT32_ATTR_DIR;
    ent->fst_clus_lo = (uint16_t)(rootcl & 0xFFFF);
    ent->fst_clus_hi = (uint16_t)((rootcl >> 16) & 0xFFFF);
    ent->file_size = 0;

    /* Erase + program cluster 2 (flash sector 1) */
    fat32_flash_sync();
    fat32_write_cluster(FAT32_FIRST_CLUSTER, rootdir);
    fat32_flash_sync();

    /* Let the USB stack recover from the cumulative interrupt starvation
     * during the two flash erase/program cycles. */
    fat32_usb_recover();

    fat_dirty = 0; /* FAT already written above */
    printf("fat32_format: done\n");
    return 0;
}

int
fat32_init(void)
{
    uint8_t bs[FAT32_SECTOR_SIZE];
    fat32_read_lsector(0, bs);

    /* Check for valid FAT32 boot sector */
    if (bs[510] != 0x55 || bs[511] != 0xAA) {
        /* Not formatted: format it */
        return fat32_format();
    }

    /* Verify it says FAT32 */
    if (memcmp(bs + 82, "FAT32", 5) != 0) {
        return fat32_format();
    }

    /* Load FAT from flash sector 0 (offset 512 within sector) */
    uint32_t addr = XIP_BASE + PICO_9P_FLASH_OFFSET +
                    FAT32_META_FLASH_SECTOR * FLASH_SECTOR_SIZE +
                    FAT32_SECTOR_SIZE;
    memcpy(fat, (const void *)(uintptr_t)addr, sizeof(fat));
    fat_dirty = 0;

    return 0;
}

/* ------------------------------------------------------------------ */
/* File operations                                                    */
/* ------------------------------------------------------------------ */

int
fat32_lookup(const char *name, uint32_t *start_cluster, uint32_t *size)
{
    char name83[11];
    if (fat32_name_to_83(name, name83) < 0)
        return -1;

    FatDirEnt ent;
    uint32_t off;
    if (fat32_find_entry(name83, &ent, &off) < 0)
        return -1;

    uint32_t cl = ((uint32_t)ent.fst_clus_hi << 16) | ent.fst_clus_lo;
    if (start_cluster)
        *start_cluster = cl;
    if (size)
        *size = ent.file_size;
    return (int)cl;
}

int
fat32_create(const char *name)
{
    printf("fat32_create: '%s'\n", name);
    char name83[11];
    if (fat32_name_to_83(name, name83) < 0) {
        printf("fat32_create: name_to_83 failed\n");
        return -1;
    }
    printf("fat32_create: name83=%.*s\n", 11, name83);

    /* File must not already exist */
    if (fat32_lookup(name, NULL, NULL) >= 0) {
        printf("fat32_create: file already exists\n");
        return -1;
    }
    printf("fat32_create: file does not exist, good\n");

    /* Find a free directory entry slot in the root directory */
    uint32_t offset;
    if (fat32_free_entry_slot(&offset) < 0) {
        printf("fat32_create: no free directory entry slot\n");
        return -1;
    }
    printf("fat32_create: free entry at offset %u\n", offset);

    /* Allocate a cluster for the file */
    uint32_t cluster = fat32_alloc_cluster();
    if (cluster == 0) {
        printf("fat32_create: no free clusters\n");
        return -1;
    }
    printf("fat32_create: allocated cluster %u\n", cluster);
    fat32_fat_write(cluster, FAT32_CLUSTER_EOC);

    /* Write the directory entry */
    uint8_t buf[FAT32_CLUSTER_SIZE];
    fat32_read_cluster(FAT32_FIRST_CLUSTER, buf);

    FatDirEnt *ent = (FatDirEnt *)(buf + offset);
    memset(ent, 0, sizeof(*ent));
    memcpy(ent->name, name83, 11);
    ent->attr = FAT32_ATTR_ARCHIVE;
    ent->fst_clus_lo = (uint16_t)(cluster & 0xFFFF);
    ent->fst_clus_hi = (uint16_t)((cluster >> 16) & 0xFFFF);
    ent->file_size = 0;

    fat32_write_cluster(FAT32_FIRST_CLUSTER, buf);

    fat32_flush_fat();
    printf("fat32_create: returning cluster %u\n", cluster);
    return (int)cluster;
}

int
fat32_remove(const char *name)
{
    char name83[11];
    if (fat32_name_to_83(name, name83) < 0)
        return -1;

    uint32_t start_cluster, size;
    if (fat32_lookup(name, &start_cluster, &size) < 0)
        return -1;

    /* Free the cluster chain */
    fat32_free_chain(start_cluster);

    /* Mark directory entry as deleted */
    uint8_t buf[FAT32_CLUSTER_SIZE];
    fat32_read_cluster(FAT32_FIRST_CLUSTER, buf);
    for (int i = 0; i < FAT32_ENTRIES_PER_CLUSTER; i++) {
        FatDirEnt *ent = (FatDirEnt *)(buf + i * sizeof(FatDirEnt));
        if (ent->name[0] == 0x00)
            break;
        if (ent->name[0] == 0xE5)
            continue;
        if (ent->attr & FAT32_ATTR_LFN)
            continue;
        if (memcmp(ent->name, name83, 11) == 0) {
            ent->name[0] = 0xE5;
            fat32_write_cluster(FAT32_FIRST_CLUSTER, buf);
            break;
        }
    }

    fat32_flush_fat();
    return 0;
}

int
fat32_list(char names[][32], int *n)
{
    int count = 0;
    uint8_t buf[FAT32_CLUSTER_SIZE];
    fat32_read_cluster(FAT32_FIRST_CLUSTER, buf);

    for (int i = 0; i < FAT32_ENTRIES_PER_CLUSTER && count < FAT32_MAX_LIST_ENTRIES; i++) {
        FatDirEnt *ent = (FatDirEnt *)(buf + i * sizeof(FatDirEnt));
        if (ent->name[0] == 0x00)
            break;
        if (ent->name[0] == 0xE5)
            continue;
        if (ent->attr & FAT32_ATTR_VOLUME)
            continue;
        if (ent->attr & FAT32_ATTR_LFN)
            continue;
        if (ent->name[0] == '.') /* skip "." and ".." */
            continue;
        if (fat32_name_cstr(ent->name, names[count], 32) > 0)
            count++;
    }

    *n = count;
    return 0;
}

uint32_t
fat32_filesize(uint32_t start_cluster)
{
    /* Prefer the authoritative size stored in the directory entry. */
    uint8_t buf[FAT32_CLUSTER_SIZE];
    fat32_read_cluster(FAT32_FIRST_CLUSTER, buf);

    for (int i = 0; i < FAT32_ENTRIES_PER_CLUSTER; i++) {
        FatDirEnt *ent = (FatDirEnt *)(buf + i * sizeof(FatDirEnt));
        if (ent->name[0] == 0x00)
            break;
        if (ent->name[0] == 0xE5)
            continue;
        if (ent->attr & FAT32_ATTR_LFN)
            continue;
        if (ent->attr & FAT32_ATTR_VOLUME)
            continue;
        uint32_t cl = ((uint32_t)ent->fst_clus_hi << 16) | ent->fst_clus_lo;
        if (cl == start_cluster)
            return ent->file_size;
    }

    /* Fallback: walk the chain (reports allocated size). */
    uint32_t cl = start_cluster;
    uint32_t size = 0;
    while (cl >= FAT32_FIRST_CLUSTER && cl < FAT32_CLUSTER_EOC) {
        size += FAT32_CLUSTER_SIZE;
        uint32_t next = fat32_fat_read(cl);
        if (next >= FAT32_CLUSTER_EOC)
            break;
        cl = next;
    }
    return size;
}

/* ------------------------------------------------------------------ */
/* Sequential file I/O                                                */
/* ------------------------------------------------------------------ */

int
fat32_read(uint32_t start_cluster, uint64_t off, uint8_t *buf, uint32_t count)
{
    if (start_cluster < FAT32_FIRST_CLUSTER)
        return -1;

    uint32_t cluster = start_cluster;
    uint32_t cluster_index = (uint32_t)(off / FAT32_CLUSTER_SIZE);
    uint32_t cluster_off = (uint32_t)(off % FAT32_CLUSTER_SIZE);

    /* Advance to the right cluster */
    for (uint32_t i = 0; i < cluster_index; i++) {
        uint32_t next = fat32_fat_read(cluster);
        if (next >= FAT32_CLUSTER_EOC || next == FAT32_CLUSTER_FREE)
            break;
        cluster = next;
    }

    uint32_t total_read = 0;
    while (total_read < count) {
        if (cluster < FAT32_FIRST_CLUSTER || cluster >= FAT32_CLUSTER_EOC)
            break;

        uint8_t cbuf[FAT32_CLUSTER_SIZE];
        fat32_read_cluster(cluster, cbuf);

        uint32_t avail = FAT32_CLUSTER_SIZE - cluster_off;
        if (avail > count - total_read)
            avail = count - total_read;

        memcpy(buf + total_read, cbuf + cluster_off, avail);
        total_read += avail;

        uint32_t next = fat32_fat_read(cluster);
        if (next >= FAT32_CLUSTER_EOC || next == FAT32_CLUSTER_FREE)
            break;
        cluster = next;
        cluster_off = 0;
    }

    return (int)total_read;
}

int
fat32_write(uint32_t start_cluster, uint64_t off, const uint8_t *buf, uint32_t count)
{
    if (start_cluster < FAT32_FIRST_CLUSTER || count == 0)
        return -1;

    uint32_t cluster = start_cluster;
    uint32_t cluster_index = (uint32_t)(off / FAT32_CLUSTER_SIZE);
    uint32_t cluster_off = (uint32_t)(off % FAT32_CLUSTER_SIZE);

    /* Advance to the right cluster, allocating as needed */
    uint32_t prev = 0;
    for (uint32_t i = 0; i < cluster_index; i++) {
        uint32_t next = fat32_fat_read(cluster);
        if (next >= FAT32_CLUSTER_EOC || next == FAT32_CLUSTER_FREE) {
            /* Allocate new cluster */
            uint32_t newcl = fat32_alloc_cluster();
            if (newcl == 0)
                break;
            fat32_fat_write(cluster, newcl);
            fat32_fat_write(newcl, FAT32_CLUSTER_EOC);
            next = newcl;
        }
        prev = cluster;
        cluster = next;
    }

    uint32_t total_written = 0;
    while (total_written < count) {
        if (cluster < FAT32_FIRST_CLUSTER || cluster >= FAT32_CLUSTER_EOC) {
            /* Allocate a new cluster */
            uint32_t newcl = fat32_alloc_cluster();
            if (newcl == 0)
                break;
            fat32_fat_write(prev == 0 ? start_cluster : prev, newcl);
            fat32_fat_write(newcl, FAT32_CLUSTER_EOC);
            cluster = newcl;
            cluster_off = 0;
        }

        uint8_t cbuf[FAT32_CLUSTER_SIZE];
        /* Read existing cluster if doing a partial write */
        if (cluster_off != 0 || count - total_written < FAT32_CLUSTER_SIZE) {
            fat32_read_cluster(cluster, cbuf);
        } else {
            memset(cbuf, 0, sizeof(cbuf));
        }

        uint32_t space = FAT32_CLUSTER_SIZE - cluster_off;
        uint32_t to_write = count - total_written;
        if (to_write > space)
            to_write = space;

        memcpy(cbuf + cluster_off, buf + total_written, to_write);
        fat32_write_cluster(cluster, cbuf);

        total_written += to_write;
        prev = cluster;
        uint32_t next = fat32_fat_read(cluster);
        cluster = next;
        cluster_off = 0;
    }

    /* Update the directory entry's file_size if the file grew. */
    if (total_written > 0) {
        uint32_t new_size = (uint32_t)(off + total_written);
        uint8_t dbuf[FAT32_CLUSTER_SIZE];
        fat32_read_cluster(FAT32_FIRST_CLUSTER, dbuf);
        for (int i = 0; i < FAT32_ENTRIES_PER_CLUSTER; i++) {
            FatDirEnt *ent = (FatDirEnt *)(dbuf + i * sizeof(FatDirEnt));
            if (ent->name[0] == 0x00)
                break;
            if (ent->name[0] == 0xE5)
                continue;
            if (ent->attr & FAT32_ATTR_LFN)
                continue;
            if (ent->attr & FAT32_ATTR_VOLUME)
                continue;
            uint32_t cl = ((uint32_t)ent->fst_clus_hi << 16) | ent->fst_clus_lo;
            if (cl == start_cluster && ent->file_size < new_size) {
                ent->file_size = new_size;
                fat32_write_cluster(FAT32_FIRST_CLUSTER, dbuf);
                break;
            }
        }
    }

    fat32_flush_fat();
    return (int)total_written;
}
/*-----------------------------------------------------------------*/
/* Truncate a file to a specified size                             */
/*-----------------------------------------------------------------*/
int
fat32_truncate(uint32_t start_cluster, uint32_t new_size)
{
    int cluster = start_cluster;
    uint32_t total_clusters = 0;

    /* Free all clusters in the chain */
    while (cluster >= FAT32_FIRST_CLUSTER && cluster < FAT32_CLUSTER_EOC) {
        uint32_t next = fat32_fat_read(cluster);
        fat32_fat_write(cluster, FAT32_CLUSTER_FREE);
        cluster = next;
        total_clusters++;
    }

    /* Update the directory entry's file_size */
    uint8_t dbuf[FAT32_CLUSTER_SIZE];
    fat32_read_cluster(FAT32_FIRST_CLUSTER, dbuf);
    for (int i = 0; i < FAT32_ENTRIES_PER_CLUSTER; i++) {
        FatDirEnt *ent = (FatDirEnt *)(dbuf + i * sizeof(FatDirEnt));
        if (ent->name[0] == 0x00)
            break;
        if (ent->name[0] == 0xE5)
            continue;
        if (ent->attr & FAT32_ATTR_LFN)
            continue;
        if (ent->attr & FAT32_ATTR_VOLUME)
            continue;
        uint32_t cl = ((uint32_t)ent->fst_clus_hi << 16) | ent->fst_clus_lo;
        if (cl == start_cluster) {
            ent->file_size = new_size;
            fat32_write_cluster(FAT32_FIRST_CLUSTER, dbuf);
            break;
        }
    }

    fat32_flush_fat();
    return 0;
}

uint32_t
fat32_count_free_clusters(void)
{
    uint32_t free = 0;
    for (uint32_t c = FAT32_FIRST_CLUSTER; c <= FAT32_MAX_CLUSTERS; c++) {
        if (fat[c] == FAT32_CLUSTER_FREE)
            free++;
    }
    return free;
}
