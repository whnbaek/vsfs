/**
 * @file fs.c
 * @brief Your part of the fs layer. fs.h specifies every function here.
 */
#include "fs.h"

#include <errno.h>

/**
 * @brief Looks up @p name, creates it if it is absent and @p create is set, and takes a reference.
 * @see fs.h for what it must do and return.
 */
int vsfs_open(vsfs_t *fs, const char *name, int create, uint32_t *ino)
{
    /* TODO */
    return -ENOSYS;
}

/**
 * @brief Drops one reference on file @p ino; the last one of an unlinked file frees it.
 * @see fs.h for what it must do and return.
 */
int vsfs_close(vsfs_t *fs, uint32_t ino)
{
    /* TODO */
    return -ENOSYS;
}

/**
 * @brief Reads up to @p n bytes of file @p ino at byte @p off.
 * @see fs.h for what it must do and return.
 */
ssize_t vsfs_read(vsfs_t *fs, uint32_t ino, void *buf, size_t n, uint64_t off)
{
    /* TODO */
    return -ENOSYS;
}

/**
 * @brief Writes @p n bytes to file @p ino at byte @p off.
 * @see fs.h for what it must do and return.
 */
ssize_t vsfs_write(vsfs_t *fs, uint32_t ino, const void *buf, size_t n, uint64_t off)
{
    /* TODO */
    return -ENOSYS;
}

/**
 * @brief Reports the type, size and data blocks of file @p ino, or of the root.
 * @see fs.h for what it must do and return.
 */
int vsfs_stat(vsfs_t *fs, uint32_t ino, struct vsfs_stat *st)
{
    /* TODO */
    return -ENOSYS;
}

/**
 * @brief Gets the next name of the root directory at or after slot *@p cursor.
 * @see fs.h for what it must do and return.
 */
int vsfs_readdir(vsfs_t *fs, uint32_t *cursor, char *name)
{
    /* TODO */
    return -ENOSYS;
}

/**
 * @brief Removes @p name and frees its file now, or at its last close if it is open.
 * @see fs.h for what it must do and return.
 */
int vsfs_unlink(vsfs_t *fs, const char *name)
{
    /* TODO */
    return -ENOSYS;
}
