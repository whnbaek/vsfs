/**
 * @file fake_alloc.h
 * @brief The fake allocator of the inode layer's unit test, and calls to inspect it.
 *
 * test_inode links vsfs/inode.c and vsfs/inode_provided.c over this fake instead of the allocator
 * at the end of inode_provided.c. It keeps no bitmap on disk: it hands out data blocks from
 * data_start up and inodes from 3 up, never one number twice. Its disk requests are the zero fill
 * alloc_block() writes and the inode-table reads of the frees: alloc_free_inode() checks that the
 * record is already all zero, alloc_free_block() that no record on disk points to the block.
 * Freeing a number that is not handed out, an inode whose record is not zero, or a block a record
 * still points to aborts the process. Each call holds one mutex for its own duration only. The
 * state is process-wide: alloc_format() resets it, the first alloc_init() creates it, and it
 * survives alloc_destroy() the way on-disk bitmaps would.
 */
#ifndef VSFS_FAKE_ALLOC_H
#define VSFS_FAKE_ALLOC_H

#include <stdint.h>

#include "inode.h"

/** @brief Makes alloc_block() return -ENOSPC while @p nblocks blocks are handed out and not freed
 *         (UINT32_MAX, the start value: no cap). alloc_format() keeps the cap. */
void fake_alloc_set_limit(uint32_t nblocks);

/** @brief Tells whether alloc_block() handed out block @p blk since the last reset and it is not
 *         freed.
 *  @return 1 or 0. */
int fake_alloc_is_live(uint32_t blk);

/** @brief Counts the blocks handed out since the last reset and not freed.
 *  @return The count. */
uint32_t fake_alloc_live_count(void);

/** @brief Tells whether alloc_inode() handed out inode @p inum since the last reset and it is not
 *         freed.
 *  @return 1 or 0. */
int fake_alloc_inode_is_live(uint32_t inum);

/** @brief The data block the next alloc_block() hands out when it succeeds; a test can arm a disk
 *         gate on it to stall that call in its zero fill. */
uint32_t fake_alloc_next_block(void);

#endif
