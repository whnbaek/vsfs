/**
 * @file fsctl.h
 * @brief The test frame's control of the file system behind syscalls.h: mount, unmount, latency,
 *        statistics and gates. On failure a call returns -1 and sets errno. Every call but
 *        fsctl_mount() and fsctl_unmount() may run concurrently with syscalls.h calls.
 */
#ifndef FSCTL_H
#define FSCTL_H

#include <stdint.h>

#include "vdisk_ctl.h"

/**
 * @brief Mounts a disk with vsfs_mount() and gives it the latency set by fsctl_set_latency_us().
 *
 * Runs while no other call of syscalls.h or of this header is in progress, ordered with every
 * thread that makes calls (for example, before creating them).
 *
 * @param d  The disk; it must outlive the mount, and no other process mounts it meanwhile.
 * @return 0. On failure -1, nothing is mounted, and errno is EBUSY when a disk is already mounted,
 *         and otherwise the errno of the failed vsfs_mount() (EIO for a result outside its
 *         contract).
 */
int fsctl_mount(vdisk_t *d);

/**
 * @brief Releases every armed gate, closes every open descriptor, and unmounts with vsfs_unmount().
 *
 * Runs like fsctl_mount() (for example, after joining the threads). Nothing is mounted afterwards,
 * whatever vsfs_unmount() returned.
 *
 * @return 0. On failure -1 with errno ENXIO when nothing is mounted, and otherwise the errno of the
 *         failed vsfs_unmount() (EIO for a result outside its contract).
 */
int fsctl_unmount(void);

/**
 * @brief Sets the disk's request latency: at once on the mounted disk, and on every later mount.
 *
 * @param us  Microseconds per request (vdisk_set_latency_us()); it starts at 0.
 *
 * @note Not concurrently with itself.
 */
void fsctl_set_latency_us(unsigned us);

/**
 * @brief Closes every open descriptor, as fs_close() would.
 *
 * @return The number of descriptors closed.
 */
int fsctl_close_all(void);

/**
 * @brief Reads the disk's request counts.
 *
 * @param[out] out  The mounted disk's counts; while nothing is mounted, those of the latest disk at
 *                  its unmount or failed mount (zeros before the first fsctl_mount()).
 */
void fsctl_stats(struct vdisk_stats *out);

/**
 * @brief Arms a gate on the block that holds one block of a file.
 *
 * The next disk request on that block stalls inside the disk until fsctl_gate_release(). While it
 * runs, nothing may modify the root directory, the file, or the other inodes sharing their
 * inode-table blocks: arm before starting the threads that race.
 *
 * @param name    The file's name.
 * @param fblock  The file block.
 * @return The gate id. On failure -1 with errno: ENXIO when nothing is mounted, or when that file
 *         block is a hole or past the end of the file; ENOENT when the name is absent; EINVAL for
 *         @p fblock past the largest file or a bad name; ENAMETOOLONG for a name longer than
 *         FS_NAME_MAX; EFAULT when @p name is NULL; EIO when the superblock or a block pointer on
 *         the way is not valid; ENOSPC when all VDISK_MAX_GATES gates are armed.
 */
int fsctl_gate_arm(const char *name, uint32_t fblock);

/**
 * @brief Arms a gate on the lowest free data block, the one alloc_block() hands out next: the
 *        request it stalls is the zero fill of that block. The same precondition holds, for the
 *        data bitmap too.
 * @return The gate id. On failure -1 with errno: ENXIO when nothing is mounted; EIO when the
 *         superblock is not valid; ENOSPC when no data block is free or all VDISK_MAX_GATES gates
 *         are armed.
 */
int fsctl_gate_arm_next_block(void);

/**
 * @brief Waits until a request has stalled at a gate.
 *
 * @param gate        A gate id from fsctl_gate_arm().
 * @param timeout_ms  How long to wait.
 * @return 0 once a request has stalled there (it may already have been released). On failure -1
 *         with errno: ENXIO when nothing is mounted; ETIMEDOUT when none did within @p timeout_ms;
 *         EINVAL when the gate is not armed (never armed, disarmed, or its request already went
 *         through).
 */
int fsctl_gate_wait_stalled(int gate, unsigned timeout_ms);

/**
 * @brief Releases a gate: the stalled request continues, or the gate is disarmed if none stalled.
 *
 * The id is free again once the request has gone through.
 *
 * @param gate  A gate id from fsctl_gate_arm().
 * @return 0. On failure -1 with errno: ENXIO when nothing is mounted; EINVAL when @p gate is not a
 *         gate id.
 */
int fsctl_gate_release(int gate);

#endif
