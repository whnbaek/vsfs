/**
 * @file test_disk.h
 * @brief Disk and superblock helpers for the unit tests; they abort on failure.
 *
 * Included by the unit tests harness/tests/test_inode.c and harness/tests/test_fs.c. Module code
 * never uses it.
 */
#ifndef VSFS_TEST_DISK_H
#define VSFS_TEST_DISK_H

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "vdisk_ctl.h"
#include "inode.h"

/**
 * @brief Creates a disk whose blocks are all zeros, or aborts.
 *
 * When vdisk_create() fails, prints `test_disk(NBLOCKS): RC` on stderr and calls abort().
 *
 * @param nblocks  The number of blocks; at least 1.
 * @return The new disk; vdisk_close() frees it.
 */
static inline vdisk_t *test_disk(uint32_t nblocks)
{
    vdisk_t *d = NULL;
    int rc = vdisk_create(nblocks, &d);

    if (rc != 0) {
        fprintf(stderr, "test_disk(%u): %d\n", nblocks, rc);
        abort();
    }
    return d;
}

/**
 * @brief Fills a superblock with vsfs_geometry(), or aborts.
 *
 * When vsfs_geometry() rejects the geometry, prints `test_geometry(NBLOCKS, NINODES): -EINVAL` on
 * stderr and calls abort().
 *
 * @param nblocks  The number of blocks of the disk.
 * @param ninodes  The number of inodes.
 * @param[out] sb  Receives the superblock.
 */
static inline void test_geometry(uint32_t nblocks, uint32_t ninodes, struct vsfs_super *sb)
{
    if (vsfs_geometry(nblocks, ninodes, sb) != 0) {
        fprintf(stderr, "test_geometry(%u, %u): -EINVAL\n", nblocks, ninodes);
        abort();
    }
}

#endif
