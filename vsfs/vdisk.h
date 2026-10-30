/**
 * @file vdisk.h
 * @brief The disk: whole-block reads and writes of 4096 bytes, in memory.
 *
 * The disk has no cache and no locks. Two requests to one block in flight together, either a
 * write, are a violation: the disk counts them (the tests check the count) but does not stop them,
 * so keep them apart with your locks. To change part of a block, read it, change your copy and
 * write it back, all under the lock that guards that block: blk_mu for an inode-table block; for a
 * file's data block, the rw[] (or dir, for the root) that the fs layer holds.
 */
#ifndef VDISK_H
#define VDISK_H

#include <stdint.h>

#define VDISK_BLOCK_SIZE 4096  /**< bytes in a block */

typedef struct vdisk vdisk_t;

/** @brief The number of blocks; valid block numbers are 0 to vdisk_nblocks(d) - 1. */
uint32_t vdisk_nblocks(const vdisk_t *d);

/** @brief Copies block @p blk into @p buf (VDISK_BLOCK_SIZE bytes). */
void vdisk_read(vdisk_t *d, uint32_t blk, void *buf);

/** @brief Replaces block @p blk with the VDISK_BLOCK_SIZE bytes at @p buf; on disk on return. */
void vdisk_write(vdisk_t *d, uint32_t blk, const void *buf);

#endif
