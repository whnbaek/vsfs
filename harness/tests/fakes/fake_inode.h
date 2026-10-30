/**
 * @file fake_inode.h
 * @brief A stand-in for inode.h in the fs layer's unit test, plus latency knobs and a free count.
 *
 * test_fs links vsfs/fs.c and vsfs/fs_provided.c over this fake instead of the inode layer: records
 * and file bytes live in memory and the disk is never touched. Each record call is atomic;
 * inode_pread() and inode_pwrite() are atomic per file block only, as the real layer is, so the fs
 * layer's own locks are what make a read or write of several blocks atomic. No mutex is held
 * between calls or between blocks. inode_alloc() hands out the lowest free number from 3 and
 * inode_free() makes the inode free again with empty contents; blocks never run out, and a
 * record's pointers, which inode_bmap() reports, are nonzero numbers that name no real block. A
 * call naming a free inode (inode_read() excepted) or a number outside 2 .. ninodes - 1 aborts the
 * process. The state is process-wide: inode_format() resets it and it survives inode_destroy() and
 * inode_init().
 */
#ifndef VSFS_FAKE_INODE_H
#define VSFS_FAKE_INODE_H

#include <stdint.h>

#include "inode.h"

/** @brief Makes inode_alloc(), inode_free() and each file block of inode_pread() and
 *         inode_pwrite() take @p us microseconds after its effect, with no mutex held (0, the
 *         start value: none). */
void fake_inode_set_latency_us(unsigned us);

/** @brief Makes the next inode_free() wait @p us more microseconds after its effect, with no mutex
 *         held, so its number is free again while the call is still running (0: none). */
void fake_inode_set_free_delay_us(unsigned us);

/** @brief Counts the inode_free() calls on inode @p inum since the state was last reset.
 *  @return The count; 0 for a number out of range. */
uint32_t fake_inode_free_calls(uint32_t inum);

#endif
