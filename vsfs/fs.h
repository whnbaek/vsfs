/**
 * @file fs.h
 * @brief The fs layer: the file-system API, its state and the directory-entry format. You write
 *        vsfs_open, vsfs_close, vsfs_read, vsfs_write, vsfs_stat, vsfs_readdir and vsfs_unlink in
 *        fs.c; many threads call them at once.
 */
#ifndef VSFS_FS_H
#define VSFS_FS_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "inode.h"
#include "vdisk.h"

#define VSFS_NAME_MAX 27  /**< the longest name, in bytes, without the NUL */

/** A directory entry: 32 bytes, 128 per block. A create takes an empty slot when there is one, so
 *  the root directory never needs a second block. */
struct vsfs_dirent {
    uint32_t inum;                     /**< 0 for an empty slot */
    char     name[VSFS_NAME_MAX + 1];  /**< padded with NULs (see name_key()) */
};

_Static_assert(sizeof(struct vsfs_dirent) == 32, "a directory entry is 32 bytes");
_Static_assert(VSFS_NINODES - VSFS_ROOT_INUM - 1 <= VSFS_BLOCK_SIZE / sizeof(struct vsfs_dirent),
               "the root directory fits in one block");

/** A mounted file system. Each rwlock is held exclusive to change what it guards, shared to read
 *  it. Lock order: dir, then ref_mu, then the inode layer's locks. A file's rw goes before the
 *  inode layer's locks; never wait for it while holding dir or ref_mu, nor hold two files' rw. */
typedef struct vsfs {
    vdisk_t *d;
    struct vsfs_super sb;
    itable_t *it;                       /**< the inode layer */
    pthread_rwlock_t dir;               /**< guards the root directory */
    pthread_rwlock_t rw[VSFS_NINODES];  /**< rw[i] guards file i */
    pthread_mutex_t ref_mu;             /**< guards refs and unlinked */
    unsigned refs[VSFS_NINODES];        /**< refs[i]: opens of file i not yet closed */
    int unlinked[VSFS_NINODES];         /**< unlinked[i]: file i has no name and is still open */
} vsfs_t;

/** What vsfs_stat() reports. */
struct vsfs_stat {
    uint32_t ino;
    uint16_t type;    /**< 1 regular file, 2 directory */
    uint64_t size;
    uint32_t blocks;  /**< data blocks */
};

/** @brief Formats the disk: superblock, bitmaps, empty inode table and root. (Provided)
 *  @return 0, or -EINVAL for a bad geometry. */
int vsfs_format(vdisk_t *d, uint32_t ninodes);

/** @brief Mounts a formatted disk and frees every file no entry names (left open and unlinked when
 *  a process ended). (Provided)
 *  @return 0, -EINVAL for a bad superblock, or -ENOMEM. */
int vsfs_mount(vdisk_t *d, vsfs_t **out);

/** @brief Frees the in-core state; no call may be in progress. (Provided)
 *  @return 0. */
int vsfs_unmount(vsfs_t *fs);

/** @brief Looks up @p name, creates it if it is absent and @p create is nonzero, and takes a
 *  reference on the file. (Yours)
 *  Lookup, create and taking the reference are one atomic step under dir (shared for an open
 *  without @p create, exclusive when it takes an inode and adds the name), and unlink is atomic
 *  with respect to it: opens racing to create one name get one file.
 *  @param[out] ino  The file's inode number.
 *  @return -ENAMETOOLONG or -EINVAL (bad name, see name_key(); checked first); else 0; -ENOENT
 *          (absent, @p create 0); -ENOSPC (must create, no free inode). */
int vsfs_open(vsfs_t *fs, const char *name, int create, uint32_t *ino);

/** @brief Drops one reference on file @p ino; the last one of an unlinked file frees it with
 *  inode_free(). (Yours)
 *  @return 0. */
int vsfs_close(vsfs_t *fs, uint32_t ino);

/** @brief Reads min(@p n, size - @p off) bytes of file @p ino at @p off, atomically, under
 *  rw[@p ino] shared. (Yours)
 *  @return The number of bytes read; 0 at or past the end. */
ssize_t vsfs_read(vsfs_t *fs, uint32_t ino, void *buf, size_t n, uint64_t off);

/** @brief Writes @p n bytes to file @p ino at @p off, atomically, as inode_pwrite(), under
 *  rw[@p ino] exclusive. (Yours)
 *  @return As inode_pwrite(). */
ssize_t vsfs_write(vsfs_t *fs, uint32_t ino, const void *buf, size_t n, uint64_t off);

/** @brief Reports file @p ino, or the root, from its record, under rw[@p ino] shared (dir shared
 *  for the root). (Yours)
 *  For a file, the caller holds a reference on it, as for vsfs_read() and vsfs_write().
 *  @return 0. */
int vsfs_stat(vsfs_t *fs, uint32_t ino, struct vsfs_stat *st);

/** @brief Gets the name in the first nonempty slot at or after slot *@p cursor, as the directory is
 *  at the call, in one step under dir shared. (Yours)
 *  @param[in,out] cursor  0 to start; set to the slot after the name's.
 *  @param[out] name       VSFS_NAME_MAX + 1 bytes: the name, NUL-terminated.
 *  @return 1 with a name; 0 when no slot at or after *@p cursor holds one. */
int vsfs_readdir(vsfs_t *fs, uint32_t *cursor, char *name);

/** @brief Removes @p name from the root directory, in one step under dir exclusive: inode_free()
 *  frees its file now if it has no reference, else the file is marked unlinked and the last
 *  vsfs_close() frees it. (Yours)
 *  @return -ENAMETOOLONG or -EINVAL (bad name, see name_key(); checked first); else 0; -ENOENT
 *          (absent). */
int vsfs_unlink(vsfs_t *fs, const char *name);

/** @brief Checks @p name and copies it into @p key padded with NULs. (Provided)
 *  A name is 1-27 bytes, not "." or "..", no '/'; two names are equal when their keys are (memcmp).
 *  @return 0, -ENAMETOOLONG or -EINVAL. */
int name_key(const char *name, char key[VSFS_NAME_MAX + 1]);

#endif
