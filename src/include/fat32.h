#ifndef _FAT32_H
#define _FAT32_H

#include <stdint.h>
#include <stddef.h>

/* ------------------------------------------------------------------ */
/* FAT32 geometry                                                     */
/* ------------------------------------------------------------------ */

#define FAT32_SECTOR_SIZE         512u
#define FAT32_CLUSTER_SIZE        4096u      /* one RP2040 flash sector */
#define FAT32_SECTORS_PER_CLUSTER 8u
#define FAT32_FIRST_CLUSTER       2u
#define FAT32_MAX_CLUSTERS        63u        /* clusters 2..64 */

/* Flash layout within the reserved region:
 *   Flash sector 0  : Boot sector + FAT1 + FAT2 (metadata)
 *   Flash sector N  : Data cluster (cluster = N + 1)
 */

#define FAT32_META_FLASH_SECTOR   0u
#define FAT32_FIRST_DATA_SECTOR   1u

/* Cluster values in the FAT */
#define FAT32_CLUSTER_FREE  0x00000000u
#define FAT32_CLUSTER_RESERVED 0x0FFFFFF0u
#define FAT32_CLUSTER_BAD   0x0FFFFFF7u
#define FAT32_CLUSTER_EOC   0x0FFFFFFFu    /* end of chain */

/* Directory entry attributes */
#define FAT32_ATTR_READONLY  0x01u
#define FAT32_ATTR_HIDDEN    0x02u
#define FAT32_ATTR_SYSTEM    0x04u
#define FAT32_ATTR_VOLUME    0x08u
#define FAT32_ATTR_DIR       0x10u
#define FAT32_ATTR_ARCHIVE   0x20u
#define FAT32_ATTR_LFN       0x0Fu

/* Directory entry (32 bytes, packed) */
typedef struct {
    char     name[11];       /* 8.3 name, space-padded */
    uint8_t  attr;           /* attribute flags */
    uint8_t  nt_res;
    uint8_t  crt_time_tenth;
    uint16_t crt_time;
    uint16_t crt_date;
    uint16_t lst_acc_date;
    uint16_t fst_clus_hi;
    uint16_t wrt_time;
    uint16_t wrt_date;
    uint16_t fst_clus_lo;
    uint32_t file_size;
} __attribute__((packed)) FatDirEnt;

#define FAT32_ENTRIES_PER_CLUSTER (FAT32_CLUSTER_SIZE / sizeof(FatDirEnt))  /* 128 */

/* File handle for sequential access */
typedef struct {
    uint32_t start_cluster;   /* first cluster of the file */
    uint32_t cur_cluster;     /* current cluster in chain */
    uint64_t offset;          /* current read/write offset */
    uint32_t file_size;       /* total file size */
    int      eof;             /* reached end of file */
    int      dirty;           /* file metadata needs flushing */
} FatFile;

/* ------------------------------------------------------------------ */
/* Public API                                                         */
/* ------------------------------------------------------------------ */

/* Mount the FAT32 volume. Formats it if no valid boot sector is found. */
int fat32_init(void);

/* Format the reserved flash region as a FAT32 volume. */
int fat32_format(void);

/* Look up a file in the root directory. Returns starting cluster on
 * success (>= 2), negative on error. */
int fat32_lookup(const char *name, uint32_t *start_cluster, uint32_t *size);

/* Create a new empty file in the root directory. Returns starting
 * cluster on success, negative on error. */
int fat32_create(const char *name);

/* Remove a file from the root directory and free its clusters. */
int fat32_remove(const char *name);

/* List files in the root directory. names[][32] buffer, *n = count. */
int fat32_list(char names[][32], int *n);

/* Read from a file identified by its starting cluster. Returns bytes read. */
int fat32_read(uint32_t start_cluster, uint64_t off, uint8_t *buf, uint32_t count);

/* Write to a file identified by its starting cluster. Returns bytes written. */
int fat32_write(uint32_t start_cluster, uint64_t off, const uint8_t *buf, uint32_t count);

/* Get file size from starting cluster. */
uint32_t fat32_filesize(uint32_t start_cluster);

/* Convert a FAT32 8.3 name to a null-terminated C string (strips trailing
 * spaces, inserts '.' before extension if present). Returns length. */
int fat32_name_cstr(const char name[11], char *out, int outsz);

/* Canonicalize a filename: convert to 8.3 uppercase then back to a C string.
 * Returns length written (excluding null), or -1 on error. */
int fat32_name_canonical(const char *fname, char *out, int outsz);

/* Truncate a file to a specified size. */
int fat32_truncate(uint32_t start_cluster, uint32_t new_size);

/* Count free clusters in the FAT. Returns the number of free clusters. */
uint32_t fat32_count_free_clusters(void);

#endif /* _FAT32_H */
