#ifndef _9PSRV_H
#define _9PSRV_H

#include <stdint.h>

struct C9ctx;
struct C9t;

/* ---------------------------------------------------------------
 * A tiny 9P file tree served by the RP2040.
 *
 * Tree:
 *   /                 directory
 *   /dev/             directory
 *   /dev/gpio0 .. gpio29   read=>"0"/"1", write "0"/"1" sets the pin
 *   /flash/           directory
 *   /flash/data/      directory holding FAT32 file data files
 *   /flash/<name>     file stored in the reserved flash region
 *   /flash/data/<name> file stored in the reserved flash region
 * --------------------------------------------------------------- */

#define SRV_QID_ROOT     0
#define SRV_QID_DEV      1
#define SRV_QID_FLASH    2
#define SRV_QID_GPIO_BASE  10   /* gpioN => 10+N */
#define SRV_QID_DATA    100    /* /flash/data directory */
#define SRV_QID_CTL     101    /* /flash/ctl file */
#define SRV_QID_FLASH_BASE 200 /* flash files => 200+index */

#define SRV_MAX_NODES  128
#define SRV_MAX_FIDS   16
#define SRV_FLASH_NAME_MAX 32

#include "fat32.h"

/* A node in the 9P tree. */
typedef struct SrvNode SrvNode;
struct SrvNode
{
    char     name[SRV_FLASH_NAME_MAX];
    uint64_t qid;        /* unique qid.path */
    uint64_t parent;     /* parent node qid (for path resolution) */
    uint32_t mode;       /* C9perm* / C9permdir */
    uint64_t length;     /* file size in bytes */
    int      isdir;
    int      isgpio;     /* dev/gpioN device */
    int      gpio_num;   /* if isgpio */
    uint32_t start_cluster; /* if flash file: FAT32 starting cluster, 0 if none */
};

/* Fid state: which node a fid is attached to. */
typedef struct
{
    int    used;
    uint64_t qid;     /* node qid the fid refers to */
    SrvNode *node;
} SrvFid;

/* Server-wide state. */
typedef struct
{
    SrvNode nodes[SRV_MAX_NODES];
    int     nnodes;
    int     base_nnodes; /* node count before flash-file enumeration (for re-enumeration after format) */
    SrvFid  fids[SRV_MAX_FIDS];
    uint32_t msize;
} Srv;

extern void srv_init(Srv *srv);
extern void srv_t(C9ctx *c, C9t *t, Srv *srv);

/* GPIO access */
extern int srv_gpio_read(uint8_t num);
extern void srv_gpio_write(uint8_t num, int val);

#endif
