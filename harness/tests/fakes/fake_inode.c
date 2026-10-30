#include "fake_inode.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define BS         VSFS_BLOCK_SIZE
#define FIRST_INUM 3

/* data holds VSFS_MAX_FILE_SIZE bytes once written; rec.direct is the block map. */
struct finode {
    struct vsfs_inode rec;
    uint8_t *data;
    uint32_t frees;
};

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static int have_state;
static struct vsfs_super geo;
static struct finode *tab;
static unsigned latency_us;
static unsigned free_delay_us;

static void sleep_us(unsigned us)
{
    if (us) {
        struct timespec ts = {(time_t)(us / 1000000), (long)(us % 1000000) * 1000};
        nanosleep(&ts, NULL);
    }
}

static void wait_latency(void)
{
    pthread_mutex_lock(&mu);
    unsigned us = latency_us;
    pthread_mutex_unlock(&mu);
    sleep_us(us);
}

static void die(const char *call, uint32_t inum, const char *why)
{
    fprintf(stderr, "fake_inode: %s on inode %u, %s\n", call, inum, why);
    abort();
}

static void check_super(const char *call, const struct vsfs_super *sb)
{
    struct vsfs_super want;

    if (vsfs_geometry(sb->nblocks, sb->ninodes, &want) != 0 ||
        memcmp(&want, sb, sizeof want) != 0) {
        fprintf(stderr, "fake_inode: %s with a superblock vsfs_geometry would not produce\n", call);
        abort();
    }
}

/* Caller holds mu; sb passed check_super. */
static void reset(const struct vsfs_super *sb)
{
    if (tab) {
        for (uint32_t i = 0; i < geo.ninodes; ++i) {
            free(tab[i].data);
        }
        free(tab);
    }
    geo = *sb;
    tab = calloc(sb->ninodes, sizeof *tab);
    if (!tab) {
        fprintf(stderr, "fake_inode: out of memory\n");
        abort();
    }
    tab[VSFS_ROOT_INUM].rec.type = 2;
    have_state = 1;
}

/* Caller holds mu. */
static struct finode *get(const char *call, uint32_t inum, int may_be_free)
{
    if (!have_state || inum < VSFS_ROOT_INUM || inum >= geo.ninodes) {
        die(call, inum, "which is not an inode number");
    }
    if (!may_be_free && tab[inum].rec.type == 0) {
        die(call, inum, "which is free");
    }
    return &tab[inum];
}

/* Caller holds mu. A mapped block gets a nonzero number that names no real disk block; blocks
 * counts the nonzero pointers, as in a record on disk. */
static void map(struct finode *f, uint32_t inum, uint32_t fb)
{
    if (f->rec.direct[fb] == 0) {
        f->rec.direct[fb] = UINT32_MAX - (inum * VSFS_NDIRECT + fb);
        f->rec.blocks++;
    }
}

int inode_format(vdisk_t *d, const struct vsfs_super *sb)
{
    check_super("inode_format", sb);
    if (sb->nblocks > vdisk_nblocks(d)) {
        return -EINVAL;
    }
    pthread_mutex_lock(&mu);
    reset(sb);
    pthread_mutex_unlock(&mu);
    return 0;
}

int inode_init(vdisk_t *d, const struct vsfs_super *sb, itable_t **out)
{
    check_super("inode_init", sb);
    itable_t *it = calloc(1, sizeof *it);

    if (!it) {
        return -ENOMEM;
    }
    it->d = d;
    pthread_mutex_lock(&mu);
    if (!have_state || memcmp(&geo, sb, sizeof geo) != 0) {
        reset(sb);
    }
    pthread_mutex_unlock(&mu);
    *out = it;
    return 0;
}

void inode_destroy(itable_t *it)
{
    free(it);
}

int inode_alloc(itable_t *it, uint16_t type, uint32_t *inum)
{
    int rc = -ENOSPC;

    (void)it;
    pthread_mutex_lock(&mu);
    for (uint32_t i = FIRST_INUM; i < geo.ninodes; ++i) {
        if (tab[i].rec.type == 0) {
            tab[i].rec.type = type;
            *inum = i;
            rc = 0;
            break;
        }
    }
    pthread_mutex_unlock(&mu);
    wait_latency();
    return rc;
}

int inode_free(itable_t *it, uint32_t inum)
{
    (void)it;
    pthread_mutex_lock(&mu);
    struct finode *f = get("inode_free", inum, 0);
    free(f->data);
    memset(&f->rec, 0, sizeof f->rec);
    f->data = NULL;
    f->frees++;
    unsigned delay = free_delay_us;
    free_delay_us = 0;
    pthread_mutex_unlock(&mu);
    wait_latency();
    sleep_us(delay);
    return 0;
}

int inode_read(itable_t *it, uint32_t inum, struct vsfs_inode *out)
{
    (void)it;
    pthread_mutex_lock(&mu);
    *out = get("inode_read", inum, 1)->rec;
    pthread_mutex_unlock(&mu);
    return 0;
}

int inode_write(itable_t *it, uint32_t inum, const struct vsfs_inode *in)
{
    (void)it;
    pthread_mutex_lock(&mu);
    get("inode_write", inum, 0)->rec = *in;
    pthread_mutex_unlock(&mu);
    return 0;
}

int inode_bmap(itable_t *it, uint32_t inum, uint32_t fblock, int alloc, uint32_t *blk)
{
    int rc = 0;

    (void)it;
    pthread_mutex_lock(&mu);
    struct finode *f = get("inode_bmap", inum, 0);
    if (fblock >= VSFS_NDIRECT) {
        rc = -EFBIG;
    } else {
        if (alloc) {
            map(f, inum, fblock);
        }
        *blk = f->rec.direct[fblock];
    }
    pthread_mutex_unlock(&mu);
    return rc;
}

ssize_t inode_pread(itable_t *it, uint32_t inum, void *buf, size_t n, uint64_t off)
{
    size_t done = 0;

    (void)it;
    pthread_mutex_lock(&mu);
    uint32_t size = get("inode_pread", inum, 0)->rec.size;
    pthread_mutex_unlock(&mu);
    if (off >= size) {
        return 0;
    }
    if (n > size - off) {
        n = (size_t)(size - off);
    }
    while (done < n) {
        uint64_t pos = off + done;
        size_t len = BS - (size_t)(pos % BS);
        if (len > n - done) {
            len = n - done;
        }
        pthread_mutex_lock(&mu);
        struct finode *f = get("inode_pread", inum, 0);
        if (f->data) {
            memcpy((uint8_t *)buf + done, f->data + pos, len);
        } else {
            memset((uint8_t *)buf + done, 0, len);
        }
        pthread_mutex_unlock(&mu);
        wait_latency();
        done += len;
    }
    return (ssize_t)done;
}

ssize_t inode_pwrite(itable_t *it, uint32_t inum, const void *buf, size_t n, uint64_t off)
{
    size_t done = 0;

    (void)it;
    pthread_mutex_lock(&mu);
    get("inode_pwrite", inum, 0);
    pthread_mutex_unlock(&mu);
    if (n == 0) {
        return 0;
    }
    if (off >= VSFS_MAX_FILE_SIZE) {
        return -EFBIG;
    }
    if (n > VSFS_MAX_FILE_SIZE - off) {
        n = (size_t)(VSFS_MAX_FILE_SIZE - off);
    }
    while (done < n) {
        uint64_t pos = off + done;
        size_t len = BS - (size_t)(pos % BS);
        if (len > n - done) {
            len = n - done;
        }
        pthread_mutex_lock(&mu);
        struct finode *f = get("inode_pwrite", inum, 0);
        if (!f->data && !(f->data = calloc(1, VSFS_MAX_FILE_SIZE))) {
            fprintf(stderr, "fake_inode: out of memory\n");
            abort();
        }
        memcpy(f->data + pos, (const uint8_t *)buf + done, len);
        map(f, inum, (uint32_t)(pos / BS));
        if (pos + len > f->rec.size) {
            f->rec.size = (uint32_t)(pos + len);
        }
        pthread_mutex_unlock(&mu);
        wait_latency();
        done += len;
    }
    return (ssize_t)done;
}

void fake_inode_set_latency_us(unsigned us)
{
    pthread_mutex_lock(&mu);
    latency_us = us;
    pthread_mutex_unlock(&mu);
}

void fake_inode_set_free_delay_us(unsigned us)
{
    pthread_mutex_lock(&mu);
    free_delay_us = us;
    pthread_mutex_unlock(&mu);
}

uint32_t fake_inode_free_calls(uint32_t inum)
{
    pthread_mutex_lock(&mu);
    uint32_t n = have_state && inum < geo.ninodes ? tab[inum].frees : 0;
    pthread_mutex_unlock(&mu);
    return n;
}
