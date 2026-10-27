#include "fs.h"

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "inode.h"

#define BS  VSFS_BLOCK_SIZE
#define DPB (VSFS_BLOCK_SIZE / sizeof(struct vsfs_dirent))

int name_key(const char *name, char key[VSFS_NAME_MAX + 1])
{
    size_t len = strnlen(name, VSFS_NAME_MAX + 1);

    if (len > VSFS_NAME_MAX) {
        return -ENAMETOOLONG;
    }
    if (len == 0 || strchr(name, '/') || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        return -EINVAL;
    }
    memset(key, 0, VSFS_NAME_MAX + 1);
    memcpy(key, name, len);
    return 0;
}

int vsfs_format(vdisk_t *d, uint32_t ninodes)
{
    struct vsfs_super sb;
    uint8_t blk[BS];
    int rc = vsfs_geometry(vdisk_nblocks(d), ninodes, &sb);

    if (rc != 0) {
        return rc;
    }
    if ((rc = inode_format(d, &sb)) != 0) {
        return rc;
    }
    memset(blk, 0, sizeof blk);
    memcpy(blk, &sb, sizeof sb);
    vdisk_write(d, 0, blk);
    return 0;
}

/* Frees every regular file that no entry names: a process ended while it held it open and unlinked.
 * A record that cannot be read is left alone. */
static void reclaim(vsfs_t *fs)
{
    struct vsfs_dirent ents[DPB];
    uint8_t named[VSFS_NINODES] = {0};
    ssize_t got = inode_pread(fs->it, VSFS_ROOT_INUM, ents, sizeof ents, 0);

    if (got < 0) {
        return;
    }
    for (size_t k = 0; k < (size_t)got / sizeof ents[0]; ++k) {
        if (ents[k].inum < VSFS_NINODES) {
            named[ents[k].inum] = 1;
        }
    }
    for (uint32_t i = VSFS_ROOT_INUM + 1; i < fs->sb.ninodes; ++i) {
        struct vsfs_inode r;

        memset(&r, 0, sizeof r);
        if (!named[i] && inode_read(fs->it, i, &r) == 0 && r.type == 1) {
            inode_free(fs->it, i);
        }
    }
}

int vsfs_mount(vdisk_t *d, vsfs_t **out)
{
    uint8_t blk[BS];
    struct vsfs_super sb, want;

    vdisk_read(d, 0, blk);
    memcpy(&sb, blk, sizeof sb);
    if (sb.magic != VSFS_MAGIC || vsfs_geometry(sb.nblocks, sb.ninodes, &want) != 0 ||
        memcmp(&sb, &want, sizeof sb) != 0 || sb.nblocks > vdisk_nblocks(d) ||
        sb.ninodes > VSFS_NINODES) {
        return -EINVAL;
    }

    vsfs_t *fs = calloc(1, sizeof *fs);
    if (!fs) {
        return -ENOMEM;
    }
    fs->d = d;
    fs->sb = sb;
    int rc = inode_init(d, &sb, &fs->it);
    if (rc != 0) {
        free(fs);
        return rc;
    }
    pthread_rwlock_init(&fs->dir, NULL);
    for (uint32_t i = 0; i < VSFS_NINODES; ++i) {
        pthread_rwlock_init(&fs->rw[i], NULL);
    }
    pthread_mutex_init(&fs->ref_mu, NULL);
    reclaim(fs);
    *out = fs;
    return 0;
}

int vsfs_unmount(vsfs_t *fs)
{
    for (uint32_t i = 0; i < VSFS_NINODES; ++i) {
        pthread_rwlock_destroy(&fs->rw[i]);
    }
    pthread_rwlock_destroy(&fs->dir);
    pthread_mutex_destroy(&fs->ref_mu);
    inode_destroy(fs->it);
    free(fs);
    return 0;
}
