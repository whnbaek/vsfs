/**
 * @file syscalls.h
 * @brief The file-system calls the test applications make. Thread-safe; on failure a call returns
 *        -1 and sets errno, also to ENXIO while nothing is mounted, ENOMEM, or EIO for a module
 *        result outside its contract (fs.h). One descriptor table serves all threads.
 */
#ifndef SYSCALLS_H
#define SYSCALLS_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/** @name fs_open() flags: one access mode, optionally with FS_CREAT
 *  @{ */
#define FS_RDONLY 0         /**< read only */
#define FS_WRONLY 1         /**< write only */
#define FS_RDWR   2         /**< read and write */
#define FS_CREAT  0x100     /**< create the file if the name is absent */
/** @} */

/** @name fs_lseek() whence
 *  @{ */
#define FS_SEEK_SET 0       /**< from the start of the file */
#define FS_SEEK_CUR 1       /**< from the current offset */
#define FS_SEEK_END 2       /**< from the end of the file */
/** @} */

#define FS_NAME_MAX 27                    /**< the longest name in bytes, without the NUL */
#define FS_MAX_FILE_SIZE 49152LL          /**< the largest file: 12 blocks of 4096 bytes */
#define VSFS_IO_MAX (1 << 20)             /**< the most bytes one read or write moves */
#define FS_OPEN_MAX 64                    /**< descriptors in the process */

/** What fs_fstat() reports about an open file. */
struct fs_stat {
    uint32_t ino;       /**< the inode number */
    uint64_t size;      /**< the size in bytes */
    uint32_t nblocks;   /**< data blocks */
};

/** @brief Opens a file by name; the new descriptor's offset is 0.
 *  @param flags  FS_RDONLY, FS_WRONLY or FS_RDWR, optionally | FS_CREAT.
 *  @return The lowest descriptor not open. On failure -1 with errno: EINVAL for other flags or a
 *          name that is empty, ".", ".." or contains '/'; ENAMETOOLONG for a name longer than
 *          FS_NAME_MAX; ENOENT when absent without FS_CREAT; ENOSPC when it must create the name
 *          and no inode is free; EMFILE when FS_OPEN_MAX descriptors are open; EFAULT when
 *          @p name is NULL. */
int fs_open(const char *name, int flags);

/** @brief Closes a descriptor; the file is closed once no call through it is in progress.
 *  @return 0, or -1 with errno EBADF when @p fd is not open. */
int fs_close(int fd);

/** @brief Reads at the descriptor's offset and advances it; holes read as zeros.
 *  @return The count read, 0 at or past the end. On failure -1 with errno: EBADF when @p fd is
 *          not open or is FS_WRONLY; EINVAL when @p n > VSFS_IO_MAX. */
ssize_t fs_read(int fd, void *buf, size_t n);

/** @brief Writes at the descriptor's offset and advances it.
 *  @return @p n, or fewer when the disk fills or the write reaches FS_MAX_FILE_SIZE. On failure -1
 *          with errno: EBADF when @p fd is not open or is FS_RDONLY; EINVAL when @p n >
 *          VSFS_IO_MAX; ENOSPC when the disk is full; EFBIG when @p n > 0 and the write starts at
 *          or past FS_MAX_FILE_SIZE. */
ssize_t fs_write(int fd, const void *buf, size_t n);

/** @brief fs_read() at @p off, neither using nor moving the descriptor's offset.
 *  @return As fs_read(), and -1 with errno EINVAL when @p off < 0. */
ssize_t fs_pread(int fd, void *buf, size_t n, off_t off);

/** @brief fs_write() at @p off, neither using nor moving the descriptor's offset.
 *  @return As fs_write(), and -1 with errno EINVAL when @p off < 0. */
ssize_t fs_pwrite(int fd, const void *buf, size_t n, off_t off);

/** @brief Sets the descriptor's offset to @p off past the start, the offset or the end (@p whence).
 *  @return The new offset. On failure -1 with errno: EBADF when @p fd is not open; EINVAL for
 *          another @p whence, or a result below 0 or above FS_MAX_FILE_SIZE. */
off_t fs_lseek(int fd, off_t off, int whence);

/** @brief Reports the inode number, size and blocks of an open file.
 *  @return 0. On failure -1 with errno: EBADF when @p fd is not open; EFAULT when @p st is NULL. */
int fs_fstat(int fd, struct fs_stat *st);

/** @brief Removes a name. Its file stays usable through the descriptors open on it and is freed
 *  when the last of them is closed, or at once when none is.
 *  @return 0. On failure -1 with errno: ENOENT when absent; EINVAL, ENAMETOOLONG or EFAULT as for
 *          fs_open(). */
int fs_unlink(const char *name);

/** @brief Gets the next name of the directory: start with *@p cursor 0, call until it returns 0.
 *  Each name that exists, in the same slot, for the whole listing is returned exactly once.
 *  @param[out] name  Room for FS_NAME_MAX + 1 bytes; receives the name, NUL-terminated.
 *  @return 1 with a name, 0 at the end. On failure -1 with errno EFAULT when @p cursor or @p name
 *          is NULL; EIO when vsfs_readdir broke its contract (a result above 1, a write past
 *          @p name, or, with a name, no NUL in it or a cursor that did not advance or exceeds the
 *          number of slots). */
int fs_readdir(uint32_t *cursor, char *name);

#endif
