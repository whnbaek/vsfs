/**
 * @file appio.h
 * @brief Helpers over syscalls.h for the test programs: whole reads, stamp checks, directory lists.
 *
 * Header-only helpers for the test programs in harness/apps/ that read files back or list the root
 * directory. They call syscalls.h and stamp.h only. Module code never uses them.
 */
#ifndef APPIO_H
#define APPIO_H

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "syscalls.h"
#include "stamp.h"

/**
 * @brief Reads @p n bytes at @p off with as many fs_pread() calls as it takes.
 *
 * Each fs_pread() moves at most VSFS_IO_MAX bytes; reading stops early only when one returns 0, at
 * the end of the file. The descriptor's offset is neither used nor moved.
 *
 * @param fd        A descriptor open for reading.
 * @param[out] buf  Receives the bytes; room for @p n bytes.
 * @param n         The number of bytes to read.
 * @param off       The file offset of the first byte; at least 0.
 * @return The number of bytes read, less than @p n only when the file ends first, or -1 with errno
 *         set by the failed fs_pread() (what was read before it is in @p buf but not counted).
 */
static inline ssize_t pread_full(int fd, void *buf, size_t n, off_t off)
{
    size_t done = 0;
    while (done < n) {
        size_t want = n - done < (size_t)VSFS_IO_MAX ? n - done : (size_t)VSFS_IO_MAX;
        ssize_t r = fs_pread(fd, (char *)buf + done, want, off + (off_t)done);
        if (r < 0) {
            return -1;
        }
        if (r == 0) {
            break;
        }
        done += (size_t)r;
    }
    return (ssize_t)done;
}

/**
 * @brief Compares bytes read back with their expected image and describes the first difference.
 *
 * Compares @p got and @p want in STAMP_UNIT-byte units from the start (the last unit may be
 * shorter) and stops at the first unit that differs. That unit is described by what it holds: a
 * valid stamp, with all its fields; all zeros; or anything else, "corrupt" (a shorter last unit
 * that differs is always "corrupt"). The byte offset in the description counts from the start of
 * @p got.
 *
 * @param got       The bytes read.
 * @param want      The expected bytes, typically made with stamp_fill().
 * @param n         The number of bytes to compare.
 * @param[out] why  Receives the description when the bytes differ; untouched otherwise.
 * @param whysz     The size of @p why in bytes; the description is cut to fit.
 * @return 0 when the @p n bytes are equal, or -1 when they differ.
 */
static inline int stamp_diff(const void *got, const void *want, size_t n, char *why, size_t whysz)
{
    const unsigned char *g = got, *w = want;
    for (size_t off = 0; off < n; off += STAMP_UNIT) {
        size_t len = n - off < STAMP_UNIT ? n - off : STAMP_UNIT;
        if (memcmp(g + off, w + off, len) == 0) {
            continue;
        }
        struct stamp s;
        int k = len == STAMP_UNIT ? stamp_check(g + off, &s) : -1;
        if (k == 1) {
            snprintf(why, whysz,
                     "the unit at byte %zu is a stamp of writer %u seq %u tag %u unit %u of %u at pos %llu, "
                     "not the expected one",
                     off, s.writer, s.seq, s.tag, s.unit, s.nunits, (unsigned long long)s.pos);
        } else if (k == 0) {
            snprintf(why, whysz, "the unit at byte %zu is all zero", off);
        } else {
            snprintf(why, whysz, "the unit at byte %zu is corrupt", off);
        }
        return -1;
    }
    return 0;
}

/** A listing of the root directory, made by dir_list() and freed by dir_free(). */
struct dirlist {
    char (*names)[FS_NAME_MAX + 1];  /**< n NUL-terminated names on the heap; NULL when empty */
    size_t n;                        /**< the number of names */
};

/**
 * @brief Frees a listing and leaves it empty (names NULL, n 0).
 *
 * @param[in,out] d  The listing; an empty one is fine, so a second call does nothing.
 */
static inline void dir_free(struct dirlist *d)
{
    free(d->names);
    d->names = NULL;
    d->n = 0;
}

/**
 * @brief Lists the root directory into a newly allocated array.
 *
 * Calls fs_readdir() from cursor 0 until it returns 0 and keeps every name it returns, in its
 * order. A name created during the listing may or may not be in it (the fs_readdir()
 * contract).
 *
 * @param[out] d  Receives the listing. What it held is overwritten, not freed, so pass an empty or
 *                freed listing. Free the result with dir_free(), even when it has no names.
 * @return 0, or -1 with errno set: ENOMEM, or the error of the failed fs_readdir(). On failure @p d
 *         is empty.
 */
static inline int dir_list(struct dirlist *d)
{
    uint32_t cursor = 0;
    size_t cap = 64;
    char name[FS_NAME_MAX + 1];
    int r;
    d->n = 0;
    d->names = malloc(cap * sizeof *d->names);
    if (!d->names) {
        errno = ENOMEM;
        return -1;
    }
    while ((r = fs_readdir(&cursor, name)) == 1) {
        if (d->n == cap) {
            void *bigger = realloc(d->names, 2 * cap * sizeof *d->names);
            if (!bigger) {
                dir_free(d);
                errno = ENOMEM;
                return -1;
            }
            d->names = bigger;
            cap *= 2;
        }
        memcpy(d->names[d->n++], name, sizeof name);
    }
    if (r < 0) {
        int e = errno;
        dir_free(d);
        errno = e;
        return -1;
    }
    return 0;
}

/**
 * @brief qsort() comparator for the names of a struct dirlist.
 *
 * @param a  A name.
 * @param b  A name.
 * @return Less than, equal to or greater than 0, as strcmp() of the two names.
 */
static inline int dir_cmp(const void *a, const void *b)
{
    return strcmp(a, b);
}

/**
 * @brief Sorts a listing and finds a name that appears twice.
 *
 * @param[in,out] d  The listing; on return its names are in strcmp() order.
 * @return The index in the sorted listing (1 or more) of the first name equal to the one before
 *         it, or -1 when every name is distinct.
 */
static inline long dir_find_dup(struct dirlist *d)
{
    qsort(d->names, d->n, sizeof *d->names, dir_cmp);
    for (size_t i = 1; i < d->n; i++) {
        if (strcmp(d->names[i - 1], d->names[i]) == 0) {
            return (long)i;
        }
    }
    return -1;
}

/**
 * @brief fs_fstat() that still reports the size when fs_fstat() is not implemented.
 *
 * Programs that read the size only to check a file's content use this, so one function not yet
 * written does not fail every program. Where fs_fstat() fails with ENOSYS, the size is counted by
 * reading to the end of the file and @p st->ino and @p st->nblocks are 0 (no file has inode 0).
 *
 * @return 0, or -1 with errno set as by fs_fstat() (or fs_pread() on the fallback).
 */
static inline int app_fstat(int fd, struct fs_stat *st)
{
    unsigned char buf[4096];
    uint64_t size = 0;
    ssize_t r;

    if (fs_fstat(fd, st) == 0) {
        return 0;
    }
    if (errno != ENOSYS) {
        return -1;
    }
    memset(st, 0, sizeof *st);
    while ((r = fs_pread(fd, buf, sizeof buf, (off_t)size)) > 0) {
        size += (uint64_t)r;
    }
    if (r < 0) {
        return -1;
    }
    st->size = size;
    return 0;
}

#endif
