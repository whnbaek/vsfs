/**
 * @file fsck.h
 * @brief The checker behind vsfs-fsck, also linked into every test program: checks a disk against
 *        the on-disk rules from the raw format of inode.h and fs.h, never calling module code.
 */
#ifndef FSCK_H
#define FSCK_H

#include <stdio.h>

#include "vdisk.h"

/** The most error messages a report keeps; later errors are only counted. */
#define FSCK_MAX_REPORTED 20

/** What fsck_check() found. */
struct fsck_report {
    int clean;                              /**< 1 when no error was found, else 0 */
    unsigned long nerrors;                  /**< errors found, reported or not */
    unsigned nreported;                     /**< messages in errors, at most FSCK_MAX_REPORTED */
    char errors[FSCK_MAX_REPORTED][160];    /**< the first nreported errors, NUL-terminated and
                                                 cut to 159 bytes */
    unsigned long files, used_blocks, used_inodes;  /**< inodes of type 1 (regular files); bits set
                                                         in the data bitmap; bits set in the inode
                                                         bitmap, reserved inodes 0 and 1 and the
                                                         root included */
};

/**
 * @brief Checks the file system on a disk and reports every error it finds.
 *
 * Checks the superblock (magic, a geometry vsfs_geometry() would produce, no more blocks than the
 * disk has), both bitmaps against the inodes and the blocks they hold, every inode record (type,
 * size, blocks, zero padding), every block pointer (in the data region, held by one inode only,
 * below the size), the zero bytes past the end of each file, and the root directory (entry inode
 * numbers, names, duplicates, each regular file named exactly once). The disk is only read.
 *
 * @param d       The disk. No request may be in flight.
 * @param[out] r  Receives the report; all of it is overwritten.
 * @return 0 when it checked (r->clean tells the verdict), or 2 when the superblock is unusable or
 *         memory ran out; r->clean is then 0 and r->errors[0] holds the reason.
 *
 * @note Its reads count in the calling process's disk statistics. They are serial and in range, so
 *       they never count a violation.
 */
int fsck_check(vdisk_t *d, struct fsck_report *r);

/**
 * @brief Prints a report as one line of JSON.
 *
 * Writes `{"clean":B,"errors":[...],"files":N,"used_blocks":N,"used_inodes":N}` and a newline,
 * where errors holds the reported messages (at most FSCK_MAX_REPORTED) as JSON strings, with
 * quotes, backslashes, control characters and bytes outside ASCII escaped.
 *
 * @param r  The report.
 * @param f  The stream to write to.
 */
void fsck_print_json(const struct fsck_report *r, FILE *f);

#endif
