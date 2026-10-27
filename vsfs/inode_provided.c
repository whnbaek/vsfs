#include "inode.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

int inode_format(vdisk_t *d, const struct vsfs_super *sb)
{
    struct vsfs_inode blk[INODES_PER_BLOCK];
    int rc = alloc_format(d, sb);

    if (rc != 0) {
        return rc;
    }
    for (uint32_t b = 0; b < sb->itable_blocks; ++b) {
        memset(blk, 0, sizeof blk);
        if (b == VSFS_ROOT_INUM / INODES_PER_BLOCK) {
            blk[VSFS_ROOT_INUM % INODES_PER_BLOCK].type = 2;
        }
        vdisk_write(d, sb->itable_start + b, blk);
    }
    return 0;
}

int inode_init(vdisk_t *d, const struct vsfs_super *sb, itable_t **out)
{
    if (sb->ninodes > VSFS_NINODES) {
        return -EINVAL;
    }
    itable_t *it = calloc(1, sizeof *it);
    if (!it) {
        return -ENOMEM;
    }
    int rc = alloc_init(d, sb, &it->a);
    if (rc != 0) {
        free(it);
        return rc;
    }
    it->d = d;
    it->sb = *sb;
    for (uint32_t b = 0; b < ITABLE_BLOCKS; ++b) {
        pthread_mutex_init(&it->blk_mu[b], NULL);
    }
    *out = it;
    return 0;
}

void inode_destroy(itable_t *it)
{
    if (!it) {
        return;
    }
    alloc_destroy(it->a);
    for (uint32_t b = 0; b < ITABLE_BLOCKS; ++b) {
        pthread_mutex_destroy(&it->blk_mu[b]);
    }
    free(it);
}

/* The allocator. Its functions are weak so that a unit test can link a fake in their place. */

#define INODE_BITMAP_BLK 1
#define DATA_BITMAP_BLK  2
#define FIRST_FREE_INUM  3

/*
 * Each bitmap has its own mutex, held across the whole read-modify-write of its block, so no two
 * requests to a bitmap block are ever in flight together.
 */
struct bitmap {
    pthread_mutex_t mu;
    uint32_t blk;
    uint32_t nbits;
};

struct alloc {
    vdisk_t *d;
    struct vsfs_super sb;
    struct bitmap ibm, dbm;
};

static int  get_bit(const uint8_t *bm, uint32_t i) { return (bm[i / 8] >> (i % 8)) & 1; }
static void set_bit(uint8_t *bm, uint32_t i)       { bm[i / 8] |= (uint8_t)(1u << (i % 8)); }
static void clr_bit(uint8_t *bm, uint32_t i)       { bm[i / 8] &= (uint8_t)~(1u << (i % 8)); }

/* Sets the lowest clear bit in [lo, nbits). */
static int bitmap_take(vdisk_t *d, struct bitmap *b, uint32_t lo, uint32_t *bit)
{
    uint8_t buf[VSFS_BLOCK_SIZE];
    int rc = -ENOSPC;

    pthread_mutex_lock(&b->mu);
    vdisk_read(d, b->blk, buf);
    for (uint32_t i = lo; i < b->nbits; ++i) {
        if (!get_bit(buf, i)) {
            set_bit(buf, i);
            vdisk_write(d, b->blk, buf);
            *bit = i;
            rc = 0;
            break;
        }
    }
    pthread_mutex_unlock(&b->mu);
    return rc;
}

static void bitmap_put(vdisk_t *d, struct bitmap *b, uint32_t bit)
{
    uint8_t buf[VSFS_BLOCK_SIZE];

    if (bit >= b->nbits) {
        return;
    }
    pthread_mutex_lock(&b->mu);
    vdisk_read(d, b->blk, buf);
    if (get_bit(buf, bit)) {
        clr_bit(buf, bit);
        vdisk_write(d, b->blk, buf);
    }
    pthread_mutex_unlock(&b->mu);
}

__attribute__((weak)) int alloc_format(vdisk_t *d, const struct vsfs_super *sb)
{
    uint8_t buf[VSFS_BLOCK_SIZE];

    if (sb->nblocks > vdisk_nblocks(d)) {
        return -EINVAL;
    }
    memset(buf, 0, sizeof buf);
    vdisk_write(d, DATA_BITMAP_BLK, buf);
    for (uint32_t i = 0; i < FIRST_FREE_INUM; ++i) {
        set_bit(buf, i);
    }
    vdisk_write(d, INODE_BITMAP_BLK, buf);
    return 0;
}

__attribute__((weak)) int alloc_init(vdisk_t *d, const struct vsfs_super *sb, alloc_t **out)
{
    alloc_t *a = calloc(1, sizeof *a);

    if (!a) {
        return -ENOMEM;
    }
    a->d = d;
    a->sb = *sb;
    a->ibm.blk = INODE_BITMAP_BLK;
    a->ibm.nbits = sb->ninodes;
    a->dbm.blk = DATA_BITMAP_BLK;
    a->dbm.nbits = sb->data_blocks;
    pthread_mutex_init(&a->ibm.mu, NULL);
    pthread_mutex_init(&a->dbm.mu, NULL);
    *out = a;
    return 0;
}

__attribute__((weak)) void alloc_destroy(alloc_t *a)
{
    if (!a) {
        return;
    }
    pthread_mutex_destroy(&a->ibm.mu);
    pthread_mutex_destroy(&a->dbm.mu);
    free(a);
}

__attribute__((weak)) int alloc_inode(alloc_t *a, uint32_t *inum)
{
    return bitmap_take(a->d, &a->ibm, FIRST_FREE_INUM, inum);
}

__attribute__((weak)) void alloc_free_inode(alloc_t *a, uint32_t inum)
{
    if (inum < FIRST_FREE_INUM) {
        return;
    }
    bitmap_put(a->d, &a->ibm, inum);
}

__attribute__((weak)) int alloc_block(alloc_t *a, uint32_t *blk)
{
    uint8_t zero[VSFS_BLOCK_SIZE];
    uint32_t bit;
    int rc = bitmap_take(a->d, &a->dbm, 0, &bit);

    if (rc != 0) {
        return rc;
    }
    *blk = a->sb.data_start + bit;
    memset(zero, 0, sizeof zero);
    vdisk_write(a->d, *blk, zero);
    return 0;
}

__attribute__((weak)) void alloc_free_block(alloc_t *a, uint32_t blk)
{
    if (blk < a->sb.data_start) {
        return;
    }
    bitmap_put(a->d, &a->dbm, blk - a->sb.data_start);
}
