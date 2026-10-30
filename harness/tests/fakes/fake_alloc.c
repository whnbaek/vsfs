#include "fake_alloc.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FIRST_INUM 3

struct alloc {
    vdisk_t *d;
};

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static int have_state;
static struct vsfs_super geo;
static uint32_t next_blk, next_inum, nlive, limit = UINT32_MAX;
static uint8_t *blk_live;     /* by absolute block number */
static uint8_t *inum_live;

static void die(const char *what, uint32_t n)
{
    fprintf(stderr, "fake_alloc: %s %u\n", what, n);
    abort();
}

/* Caller holds mu. */
static void reset(const struct vsfs_super *sb)
{
    free(blk_live);
    free(inum_live);
    geo = *sb;
    blk_live = calloc(sb->nblocks, 1);
    inum_live = calloc(sb->ninodes, 1);
    if (!blk_live || !inum_live) {
        fprintf(stderr, "fake_alloc: out of memory\n");
        abort();
    }
    next_blk = sb->data_start;
    next_inum = FIRST_INUM;
    nlive = 0;
    have_state = 1;
}

int alloc_format(vdisk_t *d, const struct vsfs_super *sb)
{
    if (sb->nblocks > vdisk_nblocks(d)) {
        return -EINVAL;
    }
    pthread_mutex_lock(&mu);
    reset(sb);
    pthread_mutex_unlock(&mu);
    return 0;
}

int alloc_init(vdisk_t *d, const struct vsfs_super *sb, alloc_t **out)
{
    alloc_t *a = calloc(1, sizeof *a);

    if (!a) {
        return -ENOMEM;
    }
    a->d = d;
    pthread_mutex_lock(&mu);
    if (!have_state) {
        reset(sb);
    }
    pthread_mutex_unlock(&mu);
    *out = a;
    return 0;
}

void alloc_destroy(alloc_t *a)
{
    free(a);
}

int alloc_inode(alloc_t *a, uint32_t *inum)
{
    int rc = -ENOSPC;

    (void)a;
    pthread_mutex_lock(&mu);
    if (next_inum < geo.ninodes) {
        *inum = next_inum++;
        inum_live[*inum] = 1;
        rc = 0;
    }
    pthread_mutex_unlock(&mu);
    return rc;
}

void alloc_free_inode(alloc_t *a, uint32_t inum)
{
    struct vsfs_inode blk[VDISK_BLOCK_SIZE / sizeof(struct vsfs_inode)], zero;
    const uint32_t per = VDISK_BLOCK_SIZE / sizeof(struct vsfs_inode);

    pthread_mutex_lock(&mu);
    if (inum >= geo.ninodes || !inum_live[inum]) {
        die("alloc_free_inode of an inode not handed out:", inum);
    }
    vdisk_read(a->d, geo.itable_start + inum / per, blk);
    memset(&zero, 0, sizeof zero);
    if (memcmp(&blk[inum % per], &zero, sizeof zero) != 0) {
        die("alloc_free_inode of an inode whose record is not all zero on disk:", inum);
    }
    inum_live[inum] = 0;
    pthread_mutex_unlock(&mu);
}

int alloc_block(alloc_t *a, uint32_t *blk)
{
    static const uint8_t zero[VDISK_BLOCK_SIZE];
    uint32_t b = 0;
    int rc = -ENOSPC;

    pthread_mutex_lock(&mu);
    if (nlive < limit && next_blk < geo.nblocks) {
        b = next_blk++;
        blk_live[b] = 1;
        ++nlive;
        rc = 0;
    }
    pthread_mutex_unlock(&mu);
    if (rc != 0) {
        return rc;
    }
    vdisk_write(a->d, b, zero);
    *blk = b;
    return 0;
}

void alloc_free_block(alloc_t *a, uint32_t blk)
{
    struct vsfs_inode tab[VDISK_BLOCK_SIZE / sizeof(struct vsfs_inode)];
    const uint32_t per = VDISK_BLOCK_SIZE / sizeof(struct vsfs_inode);

    pthread_mutex_lock(&mu);
    if (blk >= geo.nblocks || !blk_live[blk]) {
        die("alloc_free_block of a block not handed out:", blk);
    }
    for (uint32_t b = 0; b < geo.itable_blocks; ++b) {
        vdisk_read(a->d, geo.itable_start + b, tab);
        for (uint32_t i = 0; i < per; ++i) {
            for (int k = 0; k < VSFS_NDIRECT; ++k) {
                if (tab[i].direct[k] == blk) {
                    fprintf(stderr, "fake_alloc: alloc_free_block of block %u, which the record of "
                            "inode %u on disk still points to\n", blk, b * per + i);
                    abort();
                }
            }
        }
    }
    blk_live[blk] = 0;
    --nlive;
    pthread_mutex_unlock(&mu);
}

void fake_alloc_set_limit(uint32_t nblocks)
{
    pthread_mutex_lock(&mu);
    limit = nblocks;
    pthread_mutex_unlock(&mu);
}

int fake_alloc_is_live(uint32_t blk)
{
    pthread_mutex_lock(&mu);
    int live = have_state && blk < geo.nblocks && blk_live[blk];
    pthread_mutex_unlock(&mu);
    return live;
}

uint32_t fake_alloc_live_count(void)
{
    pthread_mutex_lock(&mu);
    uint32_t n = nlive;
    pthread_mutex_unlock(&mu);
    return n;
}

int fake_alloc_inode_is_live(uint32_t inum)
{
    pthread_mutex_lock(&mu);
    int live = have_state && inum < geo.ninodes && inum_live[inum];
    pthread_mutex_unlock(&mu);
    return live;
}

uint32_t fake_alloc_next_block(void)
{
    pthread_mutex_lock(&mu);
    uint32_t b = next_blk;
    pthread_mutex_unlock(&mu);
    return b;
}
