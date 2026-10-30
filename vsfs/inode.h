/**
 * @file inode.h
 * @brief The inode layer: on-disk format, inode records, block maps, file I/O and the allocator.
 *        You write inode_read, inode_write, inode_alloc, inode_free, inode_bmap, inode_pread and
 *        inode_pwrite in inode.c.
 */
#ifndef VSFS_INODE_H
#define VSFS_INODE_H

#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "vdisk.h"

#define VSFS_BLOCK_SIZE 4096         /**< bytes per block */
#define VSFS_MAGIC      0x56534653u  /**< "VSFS", in vsfs_super.magic */
#define VSFS_NDIRECT    12           /**< direct pointers per inode */
#define VSFS_ROOT_INUM  2            /**< the root directory's inode number */

/** The one disk every test formats, OSTEP chapter 40's example: 64 blocks (inode table 3-7, data
 *  8-63) and 80 inodes (0 and 1 reserved, 2 the root). */
#define VSFS_NBLOCKS 64
#define VSFS_NINODES 80

/** The superblock, block 0. Blocks 1 and 2 are the inode and data bitmaps. */
struct vsfs_super {
    uint32_t magic, nblocks, ninodes;
    uint32_t itable_start, itable_blocks;  /**< the inode table */
    uint32_t data_start,   data_blocks;    /**< the data blocks */
};

/** An inode: 256 bytes, 16 per inode-table block; inode i is record i % 16 of block
 *  itable_start + i / 16. */
struct vsfs_inode {
    uint16_t type;                  /**< 0 free, 1 regular file, 2 directory (the root only) */
    uint16_t pad;                   /**< always zero */
    uint32_t size;                  /**< bytes */
    uint32_t blocks;                /**< nonzero direct pointers */
    uint32_t direct[VSFS_NDIRECT];  /**< file blocks 0-11; 0 is a hole (reads as zeros) */
    uint8_t  reserved[196];         /**< always zero */
};

_Static_assert(sizeof(struct vsfs_inode) == 256, "an inode is 256 bytes");

/** The largest file size: 12 blocks of 4096 bytes. */
#define VSFS_MAX_FILE_SIZE ((uint64_t)VSFS_NDIRECT * VSFS_BLOCK_SIZE)

#define INODES_PER_BLOCK (VSFS_BLOCK_SIZE / sizeof(struct vsfs_inode))  /**< 16 */
#define ITABLE_BLOCKS    (VSFS_NINODES / INODES_PER_BLOCK)              /**< 5 */

/** @brief Computes the superblock for a disk of @p nblocks blocks with @p ninodes inodes.
 *  @return 0, or -EINVAL for an impossible geometry. */
static inline int vsfs_geometry(uint32_t nblocks, uint32_t ninodes, struct vsfs_super *sb)
{
    const uint32_t per_block = VSFS_BLOCK_SIZE / sizeof(struct vsfs_inode);
    const uint32_t bitmap_bits = VSFS_BLOCK_SIZE * 8;

    if (ninodes < per_block || ninodes > bitmap_bits || ninodes % per_block != 0) {
        return -EINVAL;
    }
    uint32_t itable_blocks = ninodes / per_block;
    uint32_t data_start = 3 + itable_blocks;
    if (nblocks < data_start + 1 || nblocks - data_start > bitmap_bits) {
        return -EINVAL;
    }

    sb->magic = VSFS_MAGIC;
    sb->nblocks = nblocks;
    sb->ninodes = ninodes;
    sb->itable_start = 3;
    sb->itable_blocks = itable_blocks;
    sb->data_start = data_start;
    sb->data_blocks = nblocks - data_start;
    return 0;
}

/** The allocator over the bitmaps (its functions are at the end of this header). */
typedef struct alloc alloc_t;

/** The inode layer of a mounted file system. */
typedef struct itable {
    vdisk_t *d;
    struct vsfs_super sb;
    alloc_t *a;
    /** blk_mu[b] guards inode-table block sb.itable_start + b: hold it across every read and
     *  write of that block. */
    pthread_mutex_t blk_mu[ITABLE_BLOCKS];
} itable_t;

/** @brief Zeroes the inode table, formats the bitmaps and writes the root inode. (Provided)
 *  @return 0, or the error of alloc_format(). */
int inode_format(vdisk_t *d, const struct vsfs_super *sb);

/** @brief Creates the inode layer of a mounted disk, with its allocator. (Provided)
 *  @return 0, -EINVAL or -ENOMEM. */
int inode_init(vdisk_t *d, const struct vsfs_super *sb, itable_t **out);

/** @brief Frees the inode layer and its allocator. (Provided) */
void inode_destroy(itable_t *it);

/** @brief Reads inode @p inum's record from the disk, under its block's blk_mu. (Yours)
 *  @return 0. */
int inode_read(itable_t *it, uint32_t inum, struct vsfs_inode *out);

/** @brief Replaces inode @p inum's record; read, change and write its block under blk_mu. (Yours)
 *  @return 0. */
int inode_write(itable_t *it, uint32_t inum, const struct vsfs_inode *in);

/** @brief Takes a number from alloc_inode() and writes, with inode_write(), a fresh record of
 *  @p type, all else 0. (Yours)
 *  @return 0, or -ENOSPC when no inode is free. */
int inode_alloc(itable_t *it, uint16_t type, uint32_t *inum);

/** @brief Reads inode @p inum's record, writes an all-zero record, then frees each data block the
 *  old record named with alloc_free_block() and the number with alloc_free_inode(). (Yours)
 *  @return 0. */
int inode_free(itable_t *it, uint32_t inum);

/** @brief Maps file block @p fblock to its disk block, filling a hole when @p alloc. (Yours)
 *  A filled hole gets a block from alloc_block() and counts in blocks; the size never changes.
 *  @param[out] blk  The disk block, or 0 for a hole (only when @p alloc is 0).
 *  @return 0; -ENOSPC when a block was needed and none is free; -EFBIG when
 *          @p fblock >= VSFS_NDIRECT. */
int inode_bmap(itable_t *it, uint32_t inum, uint32_t fblock, int alloc, uint32_t *blk);

/** @brief Reads min(@p n, size - @p off) bytes at @p off; holes read as zeros. (Yours)
 *  @return The number of bytes read; 0 at or past the end. */
ssize_t inode_pread(itable_t *it, uint32_t inum, void *buf, size_t n, uint64_t off);

/** @brief Writes @p n bytes at @p off and raises the size to the end written. (Yours)
 *  @return 0 when @p n is 0, whatever @p off; -EFBIG when @p off >= VSFS_MAX_FILE_SIZE; -ENOSPC
 *          when nothing fit; else the count written, short when the disk or VSFS_MAX_FILE_SIZE cut
 *          it off (then exactly [@p off, @p off + count) changed). A return <= 0 changes
 *          nothing. */
ssize_t inode_pwrite(itable_t *it, uint32_t inum, const void *buf, size_t n, uint64_t off);

/* The allocator, at the end of inode_provided.c. Its calls may run concurrently. */

/** @brief Writes fresh bitmaps (inodes 0-2 used). (Provided)
 *  @return 0, or -EINVAL when the disk is too small. */
int alloc_format(vdisk_t *d, const struct vsfs_super *sb);

/** @brief Creates an allocator over the bitmaps of a formatted disk. (Provided)
 *  @return 0, or -ENOMEM. */
int alloc_init(vdisk_t *d, const struct vsfs_super *sb, alloc_t **out);

/** @brief Frees the allocator; the bitmaps stay on disk. (Provided) */
void alloc_destroy(alloc_t *a);

/** @brief Takes the lowest free inode number (3 or more). (Provided)
 *  @return 0, or -ENOSPC. */
int alloc_inode(alloc_t *a, uint32_t *inum);

/** @brief Frees inode number @p inum; its record must already be all zero. (Provided) */
void alloc_free_inode(alloc_t *a, uint32_t inum);

/** @brief Takes the lowest free data block and fills it with zeros. (Provided)
 *  @return 0, or -ENOSPC. */
int alloc_block(alloc_t *a, uint32_t *blk);

/** @brief Frees data block @p blk; no record may point to it any more. (Provided) */
void alloc_free_block(alloc_t *a, uint32_t blk);

#endif
