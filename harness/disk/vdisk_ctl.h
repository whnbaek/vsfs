/**
 * @file vdisk_ctl.h
 * @brief Creating, saving and instrumenting a disk: for the test programs, the tools and the tests.
 *
 * The file-system module never uses these calls (`make check-symbols` rejects them in vsfs/inode.c
 * and vsfs/fs.c). A disk lives in anonymous shared memory, so its blocks are shared with every
 * process forked after vdisk_create(); the latency, the statistics and the gates belong to the
 * process that sets or reads them.
 */
#ifndef VDISK_CTL_H
#define VDISK_CTL_H

#include <stdint.h>

#include "vdisk.h"

/**
 * @brief Creates a disk whose blocks are all zeros.
 *
 * @param nblocks   The number of blocks; at least 1.
 * @param[out] out  Receives the new disk.
 * @return 0, -EINVAL if @p nblocks is 0, or -ENOMEM.
 */
int vdisk_create(uint32_t nblocks, vdisk_t **out);

/**
 * @brief Creates a disk holding the blocks of an image file written by vdisk_save().
 *
 * @param path      The image file; its size must be a positive multiple of VDISK_BLOCK_SIZE.
 * @param[out] out  Receives the new disk.
 * @return 0, -EINVAL for a file of another size, or the negative errno of a failed open or read.
 */
int vdisk_load(const char *path, vdisk_t **out);

/**
 * @brief Writes every block of the disk to an image file.
 *
 * Creates or truncates @p path (mode 0600). Blocks of zeros are left as holes in the file, which
 * read as zeros.
 *
 * @param d     The disk. No request may be in flight.
 * @param path  The image file.
 * @return 0, or the negative errno of the failed open, write or truncate.
 */
int vdisk_save(vdisk_t *d, const char *path);

/**
 * @brief Frees the disk.
 *
 * @param d  The disk, or NULL (nothing happens). No request may be in flight.
 */
void vdisk_close(vdisk_t *d);

/**
 * @brief Sets how long each request of the calling process stays in flight.
 *
 * Every later vdisk_read() and vdisk_write() of this process waits @p us microseconds after it is
 * counted as in flight and before it copies the block, so that two conflicting requests overlap
 * long enough to be seen.
 *
 * @param d   The disk.
 * @param us  Microseconds per request; 0 (the start value) for none.
 */
void vdisk_set_latency_us(vdisk_t *d, unsigned us);

/** Request counts of one process, from vdisk_get_stats(). */
struct vdisk_stats {
    uint64_t reads;                /**< vdisk_read() calls */
    uint64_t writes;               /**< vdisk_write() calls */
    uint64_t violations;           /**< overlapping conflicting requests and out-of-range blocks */
    char     first_violation[96];  /**< the first violation, "block N: what", or "" if none */
};

/**
 * @brief Reads the request counts of the calling process.
 *
 * @param d         The disk.
 * @param[out] out  Receives the counts of this process since vdisk_create() or vdisk_load(); a
 *                  forked process starts from its parent's counts at the fork.
 */
void vdisk_get_stats(vdisk_t *d, struct vdisk_stats *out);

/** The number of gates a disk has; gate ids are 0 to VDISK_MAX_GATES - 1. */
#define VDISK_MAX_GATES 16

/**
 * @brief Arms a gate on a block: the next request on it stalls, already in flight, until released.
 *
 * Used by the progress tests to hold one request inside the disk while other threads must still
 * finish their own operations.
 *
 * @param d    The disk.
 * @param blk  The block number.
 * @return The gate id, -EINVAL for a block out of range, or -ENOSPC when all VDISK_MAX_GATES gates
 *         are armed.
 */
int vdisk_gate_arm(vdisk_t *d, uint32_t blk);

/**
 * @brief Waits until a request has stalled at a gate.
 *
 * @param d           The disk.
 * @param gate        A gate id from vdisk_gate_arm().
 * @param timeout_ms  How long to wait.
 * @return 0 once a request has stalled there (it may already have been released), -ETIMEDOUT if
 *         none did within @p timeout_ms, or -EINVAL if the gate is not armed.
 */
int vdisk_gate_wait_stalled(vdisk_t *d, int gate, unsigned timeout_ms);

/**
 * @brief Releases a gate.
 *
 * Lets the stalled request continue, or disarms the gate if no request has stalled; the id is free
 * again once the request has gone through. An id that is not a gate is ignored.
 *
 * @param d     The disk.
 * @param gate  A gate id from vdisk_gate_arm().
 */
void vdisk_gate_release(vdisk_t *d, int gate);

#endif
