/**
 * @file inode.c
 * @brief Your part of the inode layer. inode.h specifies every function here.
 */
#include "inode.h"

#include <errno.h>

/**
 * @brief Reads the record of inode @p inum from the inode table.
 * @see inode.h for what it must do and return.
 */
int inode_read(itable_t *it, uint32_t inum, struct vsfs_inode *out)
{
    /* TODO */
    return -ENOSYS;
}

/**
 * @brief Writes @p in as the record of inode @p inum.
 * @see inode.h for what it must do and return.
 */
int inode_write(itable_t *it, uint32_t inum, const struct vsfs_inode *in)
{
    /* TODO */
    return -ENOSYS;
}

/**
 * @brief Takes a free inode number and writes a fresh record of @p type for it.
 * @see inode.h for what it must do and return.
 */
int inode_alloc(itable_t *it, uint16_t type, uint32_t *inum)
{
    /* TODO */
    return -ENOSYS;
}

/**
 * @brief Frees inode @p inum, its data blocks and its number.
 * @see inode.h for what it must do and return.
 */
int inode_free(itable_t *it, uint32_t inum)
{
    /* TODO */
    return -ENOSYS;
}

/**
 * @brief Maps file block @p fblock of inode @p inum to its disk block, filling a hole if @p alloc.
 * @see inode.h for what it must do and return.
 */
int inode_bmap(itable_t *it, uint32_t inum, uint32_t fblock, int alloc, uint32_t *blk)
{
    /* TODO */
    return -ENOSYS;
}

/**
 * @brief Reads up to @p n bytes of inode @p inum at byte @p off.
 * @see inode.h for what it must do and return.
 */
ssize_t inode_pread(itable_t *it, uint32_t inum, void *buf, size_t n, uint64_t off)
{
    /* TODO */
    return -ENOSYS;
}

/**
 * @brief Writes @p n bytes to inode @p inum at byte @p off, allocating blocks as needed.
 * @see inode.h for what it must do and return.
 */
ssize_t inode_pwrite(itable_t *it, uint32_t inum, const void *buf, size_t n, uint64_t off)
{
    /* TODO */
    return -ENOSYS;
}
