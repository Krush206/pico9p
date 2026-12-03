/* 9psrv.c — minimal 9P file server for the RP2040, served over USB CDC.
 *
 * Tree:
 *   /                 directory
 *   /dev/             directory
 *   /dev/gpio0..gpio29  read => "0"/"1", write "0"/"1" to drive the pin
 *   /flash/           directory
 *   /flash/<name>     file stored in the reserved flash region (XIP-readable)
 *
 * The flash store is deliberately simple: one 4 KiB block per file, a small
 * directory kept (master copy in SRAM, persisted to sector 0 of the reserved
 * region). Reads are served straight from XIP; writes erase + program the
 * block sector.
 */

#include <string.h>
#include <stdio.h>
#include "hardware/gpio.h"
#include "hardware/flash.h"
#include "hardware/timer.h"
#include "tusb.h"

#include "c9/proto.h"
#include "fat32.h"
#include "9psrv.h"

#ifndef PICO_9P_FLASH_OFFSET
#define PICO_9P_FLASH_OFFSET 0x00180000u   /* last 256 KiB of a 2 MiB device */
#endif
#ifndef PICO_9P_FLASH_SIZE
#define PICO_9P_FLASH_SIZE   0x00040000u
#endif

#define FLASH_BLOCK 4096u            /* one flash sector per file */
#define LED_PIN 25u                  /* onboard LED for debug */

static Srv srv_storage;

static SrvNode *
node_alloc(Srv *srv, const char *name, uint64_t qid, uint32_t mode,
           int isdir, int isgpio, int gpio_num, uint32_t start_cluster, uint64_t parent)
{
    if (srv->nnodes >= SRV_MAX_NODES)
        return NULL;
    SrvNode *n = &srv->nodes[srv->nnodes++];
    memset(n, 0, sizeof(*n));
    snprintf(n->name, sizeof(n->name), "%s", name);
    n->qid = qid;
    n->mode = mode;
    n->isdir = isdir;
    n->isgpio = isgpio;
    n->gpio_num = gpio_num;
    n->start_cluster = start_cluster;
    n->parent = parent;
    return n;
}

static SrvNode *
node_find_child(Srv *srv, SrvNode *cur, const char *name)
{
    for (int i = 0; i < srv->nnodes; i++) {
        SrvNode *c = &srv->nodes[i];
        if (c->parent != cur->qid)
            continue;
        if (strcmp(c->name, name) == 0)
            return c;
    }
    return NULL;
}

static SrvNode *
node_by_qid(Srv *srv, uint64_t qid)
{
    for (int i = 0; i < srv->nnodes; i++)
        if (srv->nodes[i].qid == qid)
            return &srv->nodes[i];
    return NULL;
}

/* ------------------------------------------------------------------ */
/* fid table                                                          */
/* ------------------------------------------------------------------ */

static SrvFid *
fid_lookup(Srv *srv, uint32_t fid)
{
    if (fid >= SRV_MAX_FIDS || !srv->fids[fid].used)
        return NULL;
    return &srv->fids[fid];
}

static void
fid_bind(Srv *srv, uint32_t fid, SrvNode *node)
{
    if (fid >= SRV_MAX_FIDS)
        return;
    srv->fids[fid].used = 1;
    srv->fids[fid].qid = node ? node->qid : SRV_QID_ROOT;
    srv->fids[fid].node = node;
}

static void
fid_release(Srv *srv, uint32_t fid)
{
    if (fid < SRV_MAX_FIDS)
        srv->fids[fid].used = 0;
}

/* ------------------------------------------------------------------ */
/* GPIO                                                               */
/* ------------------------------------------------------------------ */

/* Track GPIO output state so reads return the last written value.
 * gpio_get() on an output pin reads the pad input, not the output latch,
 * so we track written state in software. */
static bool gpio_output_state[30];
static bool gpio_has_output[30];

int
srv_gpio_read(uint8_t num)
{
    if (num < 30 && gpio_has_output[num])
        return gpio_output_state[num] ? 1 : 0;
    return gpio_get(num);
}

void
srv_gpio_write(uint8_t num, int val)
{
    gpio_set_dir(num, GPIO_OUT);
    gpio_put(num, val ? 1 : 0);
    if (num < 30) {
        gpio_output_state[num] = val ? true : false;
        gpio_has_output[num] = true;
    }
}

/* Restore a GPIO pin to its pre-flash-operation state so that LED
 * activity indication during flash reads/writes does not permanently
 * alter the user's explicit GPIO setting. */
static void
srv_gpio_led_restore(uint8_t num, bool saved_state, bool saved_has_output)
{
    if (saved_has_output) {
        gpio_put(num, saved_state ? 1 : 0);
        gpio_output_state[num] = saved_state;
        gpio_has_output[num] = true;
    } else {
        gpio_set_dir(num, GPIO_IN);
        gpio_output_state[num] = false;
        gpio_has_output[num] = false;
    }
}

/* ------------------------------------------------------------------ */
/* 9P request dispatch                                                */
/* ------------------------------------------------------------------ */

/* Walk path[0..n-1] starting from `cur`. On success returns the final node
 * and fills qids[0..nqid) with the qid of each element walked. */
static SrvNode *
resolve_walk(Srv *srv, SrvNode *cur, const char *path[], int n,
             C9qid qids[], int *nqid)
{
    *nqid = 0;
    for (int i = 0; i < n; i++) {
        SrvNode *child = node_find_child(srv, cur, path[i]);
        if (!child)
            return NULL;
        qids[*nqid] = (C9qid){ .path = child->qid,
                               .type = child->isdir ? C9qtdir : C9qtfile,
                               .version = 0 };
        (*nqid)++;
        cur = child;
    }
    return cur;
}

static int
srv_respond_version(C9ctx *c, C9t *t)
{
    return s9version(c, t->tag);
}

static int
srv_respond_attach(C9ctx *c, C9t *t)
{
    static const C9qid rootqid = { .type = C9qtdir, .version = 0, .path = SRV_QID_ROOT };
    return s9attach(c, t->tag, &rootqid);
}

static int
srv_respond_walk(C9ctx *c, C9t *t, Srv *srv)
{
    /* count path elements (wname is NULL-terminated per proto.h) */
    int n = 0;
    while (n < C9maxpathel && t->walk.wname[n] != NULL)
        n++;
    SrvNode *cur = node_by_qid(srv, SRV_QID_ROOT);
    C9qid qids[C9maxpathel];
    int nqid = 0;
    SrvNode *end = resolve_walk(srv, cur, (const char **)t->walk.wname, n, qids, &nqid);
    if (!end && n > 0)
        return s9error(c, t->tag, "no such file or directory");
    if (!end)
        end = node_by_qid(srv, SRV_QID_ROOT);
    /* bind newfid -> walked node */
    fid_bind(srv, t->walk.newfid, end);
    C9qid *qidptrs[C9maxpathel] = { NULL };
    for (int i = 0; i < nqid; i++)
        qidptrs[i] = &qids[i];
    return s9walk(c, t->tag, qidptrs);
}

static int
srv_respond_open(C9ctx *c, C9t *t, Srv *srv)
{
    SrvFid *f = fid_lookup(srv, t->fid);
    if (!f || !f->node)
        return s9error(c, t->tag, "no such file or directory");
    C9qid q = { .type = f->node->isdir ? C9qtdir : C9qtfile,
                .version = 0, .path = f->node->qid };
    int ret = s9open(c, t->tag, &q, 4096);
    /* If OTRUNC mode is set (0x10), truncate the file to 0 size */
    if (t->open.mode & 0x10 && !f->node->isdir) {
        if (f->node->start_cluster != 0) {
            fat32_truncate(f->node->start_cluster, 0);
        }
    }
    return ret;
}

static int
srv_respond_read(C9ctx *c, C9t *t, Srv *srv)
{
    (void)srv;
    SrvFid *f = fid_lookup(srv, t->fid);
    if (!f || !f->node)
        return s9error(c, t->tag, "no such file or directory");
    SrvNode *n = f->node;
    uint8_t buf[4096];
    uint32_t count = t->read.size;
    if (count > sizeof buf)
        count = sizeof buf;
    int nr = 0;

    if (n->isdir) {
        static C9stat stbuf[SRV_MAX_NODES];
        static C9stat *st[SRV_MAX_NODES];
        static char gpio_names[SRV_MAX_NODES][16];
        int num = 0;
        uint64_t roff = t->read.offset;

        if (roff > 0)
            return s9read(c, t->tag, buf, 0);

        if (n->qid == SRV_QID_ROOT) {
            const char *names[] = { "dev", "flash", NULL };
            for (int i = 0; names[i] && num < SRV_MAX_NODES; i++) {
                memset(&stbuf[num], 0, sizeof(stbuf[num]));
                stbuf[num].name = (char *)names[i];
                stbuf[num].qid.path = SRV_QID_ROOT;
                stbuf[num].qid.version = 0;
                stbuf[num].qid.type = C9qtdir;
                stbuf[num].size = 0;
                stbuf[num].mode = C9permdir | 0755;
                stbuf[num].atime = 0;
                stbuf[num].mtime = 0;
                stbuf[num].uid = (char *)"glenda";
                stbuf[num].gid = (char *)"glenda";
                stbuf[num].muid = (char *)"glenda";
                st[num] = &stbuf[num];
                num++;
            }
        } else if (n->qid == SRV_QID_DEV) {
            for (int i = 0; i < 30 && num < SRV_MAX_NODES; i++) {
                memset(&stbuf[num], 0, sizeof(stbuf[num]));
                snprintf(gpio_names[num], sizeof(gpio_names[num]), "gpio%d", i);
                stbuf[num].name = gpio_names[num];
                stbuf[num].qid.path = SRV_QID_GPIO_BASE + i;
                stbuf[num].qid.version = 0;
                stbuf[num].qid.type = C9qtfile;
                stbuf[num].size = 0;
                stbuf[num].mode = 0664;
                stbuf[num].atime = 0;
                stbuf[num].mtime = 0;
                stbuf[num].uid = (char *)"glenda";
                stbuf[num].gid = (char *)"glenda";
                stbuf[num].muid = (char *)"glenda";
                st[num] = &stbuf[num];
                num++;
            }
        } else if (n->qid == SRV_QID_FLASH) {
            for (int i = 0; i < srv->nnodes && num < SRV_MAX_NODES; i++) {
                SrvNode *child = &srv->nodes[i];
                if (child->parent != SRV_QID_FLASH)
                    continue;
                /* Skip FAT-stored files that have been removed (start_cluster == 0),
                 * but keep virtual files like ctl that don't live in FAT. */
                if (child->start_cluster == 0 && child->qid >= SRV_QID_FLASH_BASE)
                    continue;
                memset(&stbuf[num], 0, sizeof(stbuf[num]));
                stbuf[num].name = child->name;
                stbuf[num].qid.path = child->qid;
                stbuf[num].qid.version = 0;
                stbuf[num].qid.type = child->isdir ? C9qtdir : C9qtfile;
                stbuf[num].size = child->isdir ? 0 : child->length;
                stbuf[num].mode = 0664;
                stbuf[num].atime = 0;
                stbuf[num].mtime = 0;
                stbuf[num].uid = (char *)"glenda";
                stbuf[num].gid = (char *)"glenda";
                stbuf[num].muid = (char *)"glenda";
                st[num] = &stbuf[num];
                num++;
            }
        } else if (n->qid == SRV_QID_DATA) {
            for (int i = 0; i < srv->nnodes && num < SRV_MAX_NODES; i++) {
                SrvNode *child = &srv->nodes[i];
                if (child->parent != SRV_QID_DATA || child->isdir)
                    continue;
                if (child->start_cluster == 0)
                    continue; /* removed file */
                memset(&stbuf[num], 0, sizeof(stbuf[num]));
                stbuf[num].name = child->name;
                stbuf[num].qid.path = child->qid;
                stbuf[num].qid.version = 0;
                stbuf[num].qid.type = C9qtfile;
                stbuf[num].size = child->length;
                stbuf[num].mode = 0664;
                stbuf[num].atime = 0;
                stbuf[num].mtime = 0;
                stbuf[num].uid = (char *)"glenda";
                stbuf[num].gid = (char *)"glenda";
                stbuf[num].muid = (char *)"glenda";
                st[num] = &stbuf[num];
                num++;
            }
        }

        return s9readdir(c, t->tag, st, &num, &roff, t->read.size);
    }
    if (n->isgpio) {
        char v[2] = { srv_gpio_read(n->gpio_num) ? '1' : '0', '\n' };
        if (t->read.offset >= 2)
            return s9read(c, t->tag, buf, 0);
        uint32_t avail = 2 - t->read.offset;
        if (count > avail)
            count = avail;
        memcpy(buf, v + t->read.offset, count);
        return s9read(c, t->tag, buf, count);
    }
    if (n->start_cluster != 0) {
        /* Save gpio25 state so LED activity doesn't alter user GPIO setting */
        bool led_state = gpio_output_state[LED_PIN];
        bool led_has_output = gpio_has_output[LED_PIN];

        srv_gpio_write(LED_PIN, 1); /* LED on: flash activity */
        uint32_t fsize = fat32_filesize(n->start_cluster);
        uint32_t nread = 0;
        if (t->read.offset >= fsize) {
            srv_gpio_write(LED_PIN, 0); /* LED off */
            srv_gpio_led_restore(LED_PIN, led_state, led_has_output);
            return s9read(c, t->tag, buf, 0);
        }
        uint32_t avail = fsize - (uint32_t)t->read.offset;
        if (count > avail)
            count = avail;
        nr = fat32_read(n->start_cluster, t->read.offset, buf, count);
        srv_gpio_write(LED_PIN, 0); /* LED off */
        srv_gpio_led_restore(LED_PIN, led_state, led_has_output);
        if (nr < 0)
            return s9error(c, t->tag, "read error");
        nread = (uint32_t)nr;
        return s9read(c, t->tag, buf, nread);
    }
    if (n->qid == SRV_QID_CTL) {
        uint32_t free = fat32_count_free_clusters();
        uint32_t total = FAT32_MAX_CLUSTERS - FAT32_FIRST_CLUSTER + 1u;
        uint32_t used = total - free;
        int len = snprintf((char *)buf, sizeof(buf), "formatted=1 used=%lu/%lu\n",
                           (unsigned long)used, (unsigned long)total);
        if (len < 0)
            return s9read(c, t->tag, buf, 0);
        if (t->read.offset >= (uint64_t)len)
            return s9read(c, t->tag, buf, 0);
        uint32_t avail = (uint32_t)len - (uint32_t)t->read.offset;
        if (count > avail)
            count = avail;
        return s9read(c, t->tag, buf + (size_t)t->read.offset, count);
    }
    return s9read(c, t->tag, buf, 0);
}

static int
srv_respond_write(C9ctx *c, C9t *t, Srv *srv)
{
    (void)srv;
    SrvFid *f = fid_lookup(srv, t->fid);
    if (!f || !f->node)
        return s9error(c, t->tag, "no such file or directory");
    SrvNode *n = f->node;
    if (n->isgpio) {
        if (t->write.size < 1)
            return 0;
        int val = (t->write.data[0] == '1');
        srv_gpio_write(n->gpio_num, val);
        return s9write(c, t->tag, t->write.size);
    }
    if (n->start_cluster != 0) {
        /* Save gpio25 state so LED activity doesn't alter user GPIO setting */
        bool led_state = gpio_output_state[LED_PIN];
        bool led_has_output = gpio_has_output[LED_PIN];

        srv_gpio_write(LED_PIN, 1); /* LED on: flash activity */
        int nw = fat32_write(n->start_cluster, t->write.offset,
                             t->write.data, t->write.size);
        srv_gpio_write(LED_PIN, 0); /* LED off */
        srv_gpio_led_restore(LED_PIN, led_state, led_has_output);
        if (nw < 0)
            return s9error(c, t->tag, "write error");
        return s9write(c, t->tag, (uint32_t)nw);
    }
    if (n->qid == SRV_QID_CTL) {
        if (t->write.size > 0) {
            if (strncmp((const char *)t->write.data, "format", 6) == 0) {
                fat32_format();
                /* flash_range_erase()/program() disable interrupts for
                 * ~100ms, which can starve the USB stack and cause the
                 * host to disconnect. If that happened, report an error
                 * so s9proc() propagates it and the main loop re-enumerates
                 * TinyUSB. */
                if (!tud_connected())
                    return s9error(c, t->tag, "usb disconnected");
                /* Re-enumerate the flash file tree after format so the
                 * srv node tree matches the (now empty) FAT volume. */
                srv->nnodes = srv->base_nnodes;
                char names[SRV_MAX_NODES][32];
                int nn = 0;
                fat32_list(names, &nn);
                for (int i = 0; i < nn; i++) {
                    uint32_t cluster = 0, size = 0;
                    if (fat32_lookup(names[i], &cluster, &size) < 0)
                        continue;
                    node_alloc(srv, names[i], SRV_QID_FLASH_BASE + i,
                               0664, 0, 0, -1, cluster, SRV_QID_DATA);
                }
            } else if (strncmp((const char *)t->write.data, "usage", 5) == 0) {
                /* usage is reported via read; nothing to do here */
            }
        }
        return s9write(c, t->tag, t->write.size);
    }
    return s9write(c, t->tag, 0);
}

static int
srv_respond_stat(C9ctx *c, C9t *t, Srv *srv)
{
    (void)srv;
    SrvFid *f = fid_lookup(srv, t->fid);
    if (!f || !f->node)
        return s9error(c, t->tag, "no such file or directory");
    SrvNode *n = f->node;
    static C9stat st;
    memset(&st, 0, sizeof st);
    st.qid.type = n->isdir ? C9qtdir : C9qtfile;
    st.qid.path = n->qid;
    st.qid.version = 0;
    st.mode = n->mode;
    if (n->start_cluster != 0)
        st.size = fat32_filesize(n->start_cluster);
    else
        st.size = n->isdir ? 0 : n->length;
    st.name = n->name;
    st.uid = (char *)"glenda";
    st.gid = (char *)"glenda";
    st.muid = (char *)"glenda";
    st.atime = 0;
    st.mtime = 0;
    return s9stat(c, t->tag, &st);
}

static int
srv_respond_clunk(C9ctx *c, C9t *t, Srv *srv)
{
    (void)srv;
    fid_release(srv, t->fid);
    return s9clunk(c, t->tag);
}

static int
srv_respond_remove(C9ctx *c, C9t *t, Srv *srv)
{
    (void)srv;
    SrvFid *f = fid_lookup(srv, t->fid);
    if (!f || !f->node || f->node->parent != SRV_QID_DATA)
        return s9error(c, t->tag, "no such file or directory");
    if (f->node->start_cluster != 0) {
        fat32_remove(f->node->name);
        f->node->start_cluster = 0; /* mark as removed in srv tree */
    }
    return s9remove(c, t->tag);
}

static int
srv_respond_create(C9ctx *c, C9t *t, Srv *srv)
{
    SrvFid *f = fid_lookup(srv, t->fid);
    if (!f || !f->node)
        return s9error(c, t->tag, "no such file or directory");
    /* Only allow creation under /flash/data/ */
    if (f->node->qid != SRV_QID_DATA)
        return s9error(c, t->tag, "no such file or directory");

    int cluster = fat32_create(t->create.name);
    if (cluster < 0)
        return s9error(c, t->tag, "create failed");

    /* Canonicalize the name to uppercase 8.3 so the srv node name matches
     * what FAT stores. Without this, created files show in original case
     * until reboot, when srv_init() re-enumerates from FAT (uppercase). */
    char cname[SRV_FLASH_NAME_MAX];
    if (fat32_name_canonical(t->create.name, cname, sizeof(cname)) < 0)
        return s9error(c, t->tag, "create failed");

    /* Assign qid relative to base_nnodes so it stays consistent with
     * directory listing (which uses actual node qids). */
    uint64_t qid = SRV_QID_FLASH_BASE + (uint64_t)(srv->nnodes - srv->base_nnodes);
    SrvNode *n = node_alloc(srv, cname, qid, 0664, 0, 0, -1,
                            (uint32_t)cluster, SRV_QID_DATA);
    if (!n)
        return s9error(c, t->tag, "out of nodes");

    fid_bind(srv, t->fid, n);

    C9qid q = { .type = C9qtfile, .version = 0, .path = qid };
    return s9create(c, t->tag, &q, 4096);
}

static int
srv_respond_flush(C9ctx *c, C9t *t, Srv *srv)
{
    (void)c; (void)t; (void)srv;
    return s9flush(c, t->tag);
}

static int
srv_respond_auth(C9ctx *c, C9t *t, Srv *srv)
{
    (void)c; (void)t; (void)srv;
    static const C9qid aqid = { .type = C9qtauth, .version = 0, .path = 0 };
    return s9auth(c, t->tag, &aqid);
}

void
srv_init(Srv *srv)
{
    memset(srv, 0, sizeof(*srv));
    fat32_init();

    /* onboard LED (debug) */
    gpio_init(LED_PIN);
    gpio_set_dir(LED_PIN, GPIO_OUT);
    gpio_put(LED_PIN, 0);

    /* root */
    node_alloc(srv, "/", SRV_QID_ROOT, C9permdir | 0755, 1, 0, -1, 0, 0);
    /* dev */
    node_alloc(srv, "dev", SRV_QID_DEV, C9permdir | 0755, 1, 0, -1, 0, SRV_QID_ROOT);
    /* flash */
    node_alloc(srv, "flash", SRV_QID_FLASH, C9permdir | 0755, 1, 0, -1, 0, SRV_QID_ROOT);
    /* gpio0..gpio29 */
    for (int i = 0; i < 30; i++) {
        char name[16];
        snprintf(name, sizeof name, "gpio%d", i);
        gpio_init(i);
        gpio_set_dir(i, GPIO_IN);
        gpio_pull_down(i);
        node_alloc(srv, name, SRV_QID_GPIO_BASE + i, 0664, 0, 1, i, 0, SRV_QID_DEV);
    }

    /* LED pin: keep as output for flash activity indication */
    gpio_set_dir(LED_PIN, GPIO_OUT);
    gpio_put(LED_PIN, 0);

    /* /flash/data directory */
    node_alloc(srv, "data", SRV_QID_DATA, C9permdir | 0755, 1, 0, -1, 0, SRV_QID_FLASH);
    /* /flash/ctl file */
    node_alloc(srv, "ctl", SRV_QID_CTL, 0664, 0, 0, -1, 0, SRV_QID_FLASH);

    /* Save base node count (everything above) so we can re-enumerate
     * flash files after a format without losing the base tree. */
    srv->base_nnodes = srv->nnodes;

    /* fid 0 is used by the 9P create protocol; ensure it's permanently bound */
    srv->fids[0].used = 1;
    srv->fids[0].qid = SRV_QID_FLASH;
    srv->fids[0].node = &srv->nodes[2];

    /* flash files discovered from the FAT32 volume */
    char names[SRV_MAX_NODES][32];
    int nn = 0;
    fat32_list(names, &nn);
    for (int i = 0; i < nn; i++) {
        uint32_t cluster = 0, size = 0;
        if (fat32_lookup(names[i], &cluster, &size) < 0)
            continue;
        node_alloc(srv, names[i], SRV_QID_FLASH_BASE + i,
                   0664, 0, 0, -1, cluster, SRV_QID_DATA);
    }
}

void
srv_t(C9ctx *c, C9t *t, Srv *srv)
{
    switch (t->type) {
    case Tversion:   srv_respond_version(c, t); break;
    case Tattach:    srv_respond_attach(c, t); break;
    case Twalk:      srv_respond_walk(c, t, srv); break;
    case Topen:      srv_respond_open(c, t, srv); break;
    case Tread:      srv_respond_read(c, t, srv); break;
    case Twrite:     srv_respond_write(c, t, srv); break;
    case Tstat:      srv_respond_stat(c, t, srv); break;
    case Tclunk:     srv_respond_clunk(c, t, srv); break;
    case Tremove:    srv_respond_remove(c, t, srv); break;
    case Tflush:     srv_respond_flush(c, t, srv); break;
    case Tauth:      srv_respond_auth(c, t, srv); break;
    case Tcreate:    srv_respond_create(c, t, srv); break;
    default:         s9error(c, t->tag, "unsupported"); break;
    }
}
