/*
 * The kernel's role behind syscalls.h and fsctl.h, in three parts: the descriptor table and open files of
 * the VFS, the system-call entry points of syscalls.h, and the mount and test controls of fsctl.h.
 */
#include "syscalls.h"
#include "fsctl.h"

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vdisk_ctl.h"
#include "fs.h"

/*
 * The bookkeeping locks of the layer around the module (the descriptor table, the armed gates)
 * order that layer's own data, not module calls. Under TSan a bookkeeping section therefore neither
 * creates happens-before edges nor records its accesses. The layer orders module calls only through
 * an open file's offset lock and through book_release/book_acquire pairs, which provide the
 * orderings a program gets from its kernel: an open before every use of the descriptor it returns,
 * and every use before the close that frees the open-file entry. The mount before every call and
 * every call before the unmount are the program's own ordering of its threads (their creation and
 * join). Like any release/acquire edge, each pair also orders everything the releasing thread did
 * before it, so a descriptor used on another thread than the one that opened it carries that
 * thread's earlier calls along.
 *
 * Data that a section modifies is accessed by other threads only inside sections of the same lock.
 * The fields of an open-file entry that are set before it is published and never change are read
 * outside sections, after the reader has acquired the publication. A section never calls module
 * code.
 */

#if defined(__SANITIZE_THREAD__)
#define BOOK_TSAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define BOOK_TSAN 1
#endif
#endif

#ifdef BOOK_TSAN
void AnnotateIgnoreSyncBegin(const char *file, int line);
void AnnotateIgnoreSyncEnd(const char *file, int line);
void AnnotateIgnoreReadsBegin(const char *file, int line);
void AnnotateIgnoreReadsEnd(const char *file, int line);
void AnnotateIgnoreWritesBegin(const char *file, int line);
void AnnotateIgnoreWritesEnd(const char *file, int line);
void AnnotateHappensBefore(const char *file, int line, const volatile void *addr);
void AnnotateHappensAfter(const char *file, int line, const volatile void *addr);

#define book_begin() (AnnotateIgnoreSyncBegin(__FILE__, __LINE__), \
                      AnnotateIgnoreReadsBegin(__FILE__, __LINE__), \
                      AnnotateIgnoreWritesBegin(__FILE__, __LINE__))
#define book_end() (AnnotateIgnoreWritesEnd(__FILE__, __LINE__), \
                    AnnotateIgnoreReadsEnd(__FILE__, __LINE__), \
                    AnnotateIgnoreSyncEnd(__FILE__, __LINE__))
/* Everything the calling thread did so far happens before whatever follows a book_acquire(addr). */
#define book_release(addr) AnnotateHappensBefore(__FILE__, __LINE__, (addr))
#define book_acquire(addr) AnnotateHappensAfter(__FILE__, __LINE__, (addr))
#else
#define book_begin() ((void)0)
#define book_end() ((void)0)
#define book_release(addr) ((void)(addr))
#define book_acquire(addr) ((void)(addr))
#endif

#define book_lock(m) (book_begin(), pthread_mutex_lock(m))
#define book_unlock(m) (pthread_mutex_unlock(m), book_end())

/*
 * The VFS role over one mounted vsfs_t: the process's descriptor table and an open-file entry
 * (inode number, access mode, offset) per open. Calls return a negative errno on failure, with the
 * errors syscalls.h documents (-ENXIO while the layer is detached).
 *
 * Every call may run concurrently with any other, except vfs_init. No lock of this layer is held
 * across a module call, except an open-file entry's offset lock, held across the module call of a
 * read, write or lseek that uses the offset (as Linux holds f_pos_lock); separate opens of one file
 * therefore reach the module concurrently. An entry stays referenced while a call uses it, so it is
 * freed, and its open closed with vsfs_close, after every call made through it.
 */

#define FD_BITS_ALL (~(uint64_t)0)

_Static_assert(FS_OPEN_MAX == 64, "the process's descriptors are one 64-bit mask");
_Static_assert(FS_NAME_MAX == VSFS_NAME_MAX, "syscalls.h and the module agree on the longest name");
_Static_assert(FS_MAX_FILE_SIZE == VSFS_MAX_FILE_SIZE, "syscalls.h and the module agree on the largest file");

/*
 * An open file. ino, accmode and pos_mu are set before the entry is published in the descriptor
 * table and never change; every user acquires `published` after finding the entry, and releases
 * `released` before dropping its reference, which the last user acquires before freeing the entry.
 */
struct ofile {
    uint32_t ino;
    int accmode;                /* FS_RDONLY, FS_WRONLY or FS_RDWR */
    unsigned refs;              /* the descriptor plus each call in progress; under mu */
    pthread_mutex_t pos_mu;
    uint64_t pos;               /* under pos_mu */
    char published, released;   /* addresses of the book_release/book_acquire pairs */
};

/* NULL while detached; changes only in vfs_init. */
static vsfs_t *vfs_fs;

/* The descriptor table. */
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t used;                   /* under mu: bit i set while descriptor i is reserved or open */
static struct ofile *files[FS_OPEN_MAX];    /* under mu: non-NULL once descriptor i is open */

/*
 * Attaches the layer to the mounted fs, or detaches it (fs NULL) once no descriptor is open. Runs
 * while no other call of this layer is in progress, ordered with the threads that make calls.
 */
static void vfs_init(vsfs_t *fs)
{
    vfs_fs = fs;
}

/* Takes a reference on the entry of descriptor fd: 0, -ENXIO while detached, or -EBADF. */
static int fget(int fd, struct ofile **out)
{
    struct ofile *f = NULL;

    if (!vfs_fs) {
        return -ENXIO;
    }
    if (fd < 0 || fd >= FS_OPEN_MAX) {
        return -EBADF;
    }
    book_lock(&mu);
    if ((f = files[fd]) != NULL) {
        f->refs++;
    }
    book_unlock(&mu);
    if (!f) {
        return -EBADF;
    }
    book_acquire(&f->published);
    *out = f;
    return 0;
}

/* Drops one reference; the last one closes the open in the module and frees the entry. */
static void fput(struct ofile *f)
{
    unsigned left;

    book_release(&f->released);
    book_lock(&mu);
    left = --f->refs;
    book_unlock(&mu);
    if (left) {
        return;
    }
    book_acquire(&f->released);
    vsfs_close(vfs_fs, f->ino);
    pthread_mutex_destroy(&f->pos_mu);
    free(f);
}

static int vfs_close_all(void)
{
    struct ofile *open[FS_OPEN_MAX];
    int n = 0;

    /* Only open descriptors: one an open in progress has reserved stays with that open. */
    book_lock(&mu);
    for (int i = 0; i < FS_OPEN_MAX; i++) {
        if ((open[i] = files[i]) != NULL) {
            files[i] = NULL;
            used &= ~((uint64_t)1 << i);
        }
    }
    book_unlock(&mu);
    for (int i = 0; i < FS_OPEN_MAX; i++) {
        if (open[i]) {
            book_acquire(&open[i]->published);
            fput(open[i]);
            n++;
        }
    }
    return n;
}

/* A module return outside [error, n] breaks the module contract; the caller sees EIO. */
static ssize_t count_ok(ssize_t r, size_t n)
{
    return r > (ssize_t)n ? -EIO : r;
}

static int vfs_open(const char *name, int flags)
{
    const int known = FS_RDONLY | FS_WRONLY | FS_RDWR | FS_CREAT;
    int acc = flags & 3, fd, r;
    struct ofile *f;

    if (!vfs_fs) {
        return -ENXIO;
    }
    if ((flags & ~known) || acc == 3) {
        return -EINVAL;
    }
    if ((f = calloc(1, sizeof *f)) == NULL) {
        return -ENOMEM;
    }

    /* As in Linux: the descriptor first (EMFILE), then the name. */
    book_lock(&mu);
    if (used == FD_BITS_ALL) {
        fd = -1;
    } else {
        fd = __builtin_ctzll(~used);
        used |= (uint64_t)1 << fd;
    }
    book_unlock(&mu);
    if (fd < 0) {
        free(f);
        return -EMFILE;
    }

    r = vsfs_open(vfs_fs, name, (flags & FS_CREAT) != 0, &f->ino);
    if (r > 0 || (r == 0 && (f->ino <= VSFS_ROOT_INUM || f->ino >= vfs_fs->sb.ninodes))) {
        r = -EIO;
    }
    if (r != 0) {
        book_lock(&mu);
        used &= ~((uint64_t)1 << fd);
        book_unlock(&mu);
        free(f);
        return r;
    }

    f->accmode = acc;
    pthread_mutex_init(&f->pos_mu, NULL);
    book_release(&f->published);
    book_lock(&mu);
    f->refs = 1;
    files[fd] = f;
    book_unlock(&mu);
    return fd;
}

static int vfs_close(int fd)
{
    struct ofile *f = NULL;

    if (!vfs_fs) {
        return -ENXIO;
    }
    if (fd < 0 || fd >= FS_OPEN_MAX) {
        return -EBADF;
    }
    book_lock(&mu);
    if ((f = files[fd]) != NULL) {
        files[fd] = NULL;
        used &= ~((uint64_t)1 << fd);
    }
    book_unlock(&mu);
    if (!f) {
        return -EBADF;
    }
    book_acquire(&f->published);
    fput(f);
    return 0;
}

static ssize_t vfs_read(int fd, void *buf, size_t n)
{
    struct ofile *f;
    ssize_t r;

    if ((r = fget(fd, &f)) != 0) {
        return r;
    }
    if (f->accmode == FS_WRONLY) {
        r = -EBADF;
    } else if (n > VSFS_IO_MAX) {
        r = -EINVAL;
    } else {
        pthread_mutex_lock(&f->pos_mu);
        r = count_ok(vsfs_read(vfs_fs, f->ino, buf, n, f->pos), n);
        if (r > 0) {
            f->pos += (uint64_t)r;
        }
        pthread_mutex_unlock(&f->pos_mu);
    }
    fput(f);
    return r;
}

static ssize_t vfs_write(int fd, const void *buf, size_t n)
{
    struct ofile *f;
    ssize_t r;

    if ((r = fget(fd, &f)) != 0) {
        return r;
    }
    if (f->accmode == FS_RDONLY) {
        r = -EBADF;
    } else if (n > VSFS_IO_MAX) {
        r = -EINVAL;
    } else {
        pthread_mutex_lock(&f->pos_mu);
        r = count_ok(vsfs_write(vfs_fs, f->ino, buf, n, f->pos), n);
        if (r > 0) {
            f->pos += (uint64_t)r;
        }
        pthread_mutex_unlock(&f->pos_mu);
    }
    fput(f);
    return r;
}

static ssize_t vfs_pread(int fd, void *buf, size_t n, int64_t off)
{
    struct ofile *f;
    ssize_t r;

    if ((r = fget(fd, &f)) != 0) {
        return r;
    }
    if (f->accmode == FS_WRONLY) {
        r = -EBADF;
    } else if (n > VSFS_IO_MAX || off < 0) {
        r = -EINVAL;
    } else {
        r = count_ok(vsfs_read(vfs_fs, f->ino, buf, n, (uint64_t)off), n);
    }
    fput(f);
    return r;
}

static ssize_t vfs_pwrite(int fd, const void *buf, size_t n, int64_t off)
{
    struct ofile *f;
    ssize_t r;

    if ((r = fget(fd, &f)) != 0) {
        return r;
    }
    if (f->accmode == FS_RDONLY) {
        r = -EBADF;
    } else if (n > VSFS_IO_MAX || off < 0) {
        r = -EINVAL;
    } else {
        r = count_ok(vsfs_write(vfs_fs, f->ino, buf, n, (uint64_t)off), n);
    }
    fput(f);
    return r;
}

static int64_t vfs_lseek(int fd, int64_t off, int whence)
{
    const uint64_t max = (uint64_t)FS_MAX_FILE_SIZE;
    struct vsfs_stat st;
    uint64_t base = 0;
    struct ofile *f;
    int64_t r;

    if ((r = fget(fd, &f)) != 0) {
        return r;
    }
    pthread_mutex_lock(&f->pos_mu);
    switch (whence) {
    case FS_SEEK_SET:
        break;
    case FS_SEEK_CUR:
        base = f->pos;
        break;
    case FS_SEEK_END:
        memset(&st, 0, sizeof st);
        if ((r = vsfs_stat(vfs_fs, f->ino, &st)) > 0) {
            r = -EIO;
        }
        if (r == 0) {
            base = st.size;
        }
        break;
    default:
        r = -EINVAL;
    }
    /* The new offset base + off must lie in [0, max], as Linux bounds it by the largest file. */
    if (r == 0 && (base > max || (off < 0 && (uint64_t)-(off + 1) >= base) ||
                   (off > 0 && (uint64_t)off > max - base))) {
        r = -EINVAL;
    }
    if (r == 0) {
        f->pos = off < 0 ? base - (uint64_t)-(off + 1) - 1 : base + (uint64_t)off;
        r = (int64_t)f->pos;
    }
    pthread_mutex_unlock(&f->pos_mu);
    fput(f);
    return r;
}

static int vfs_fstat(int fd, struct vsfs_stat *st)
{
    struct ofile *f;
    int r;

    if ((r = fget(fd, &f)) != 0) {
        return r;
    }
    memset(st, 0, sizeof *st);
    if ((r = vsfs_stat(vfs_fs, f->ino, st)) > 0) {
        r = -EIO;
    }
    fput(f);
    return r;
}

static int vfs_unlink(const char *name)
{
    int r;

    if (!vfs_fs) {
        return -ENXIO;
    }
    r = vsfs_unlink(vfs_fs, name);
    return r > 0 ? -EIO : r;
}

/* A result with a name moves the cursor forward, to at most one block's slots, so every listing
 * ends. The module gets VSFS_NAME_MAX + 1 nonzero bytes for the name, so a missing NUL shows, and
 * the byte after them must stay as it was. */
static int vfs_readdir(uint32_t *cursor, char *name)
{
    const uint32_t slots = VSFS_BLOCK_SIZE / sizeof(struct vsfs_dirent);
    const char guard = 0x5A;
    char buf[VSFS_NAME_MAX + 2];
    uint32_t from = *cursor;
    int r;

    if (!vfs_fs) {
        return -ENXIO;
    }
    memset(buf, guard, sizeof buf);
    r = vsfs_readdir(vfs_fs, cursor, buf);
    const char *why = NULL;
    if (r > 1) {
        why = "it returned more than 1";
    } else if (buf[VSFS_NAME_MAX + 1] != guard) {
        why = "it wrote past the name's VSFS_NAME_MAX + 1 bytes";
    } else if (r == 1 && !memchr(buf, '\0', VSFS_NAME_MAX + 1)) {
        why = "the name has no NUL within VSFS_NAME_MAX + 1 bytes";
    } else if (r == 1 && (*cursor <= from || *cursor > slots)) {
        why = "the cursor did not move past the slot it started at, or went past the last slot";
    }
    if (why) {
        fprintf(stderr, "vsfs_readdir broke its contract (EIO): %s\n", why);
        r = -EIO;
    }
    memcpy(name, buf, VSFS_NAME_MAX + 1);
    return r;
}

/* The entry points of syscalls.h: argument checks, and -1 with errno in place of a negative errno. */

/* Like a path of PATH_MAX bytes or more in Linux, a longer name never reaches the file system. */
#define NAME_ARG_MAX 4095

/* A result of the VFS role: a negative errno becomes -1 with errno set. */
static long long ret(long long r)
{
    if (r >= 0) {
        return r;
    }
    errno = (int)-r;
    return -1;
}

static int name_ok(const char *name)
{
    if (!name) {
        errno = EFAULT;
        return 0;
    }
    if (strnlen(name, NAME_ARG_MAX + 1) > NAME_ARG_MAX) {
        errno = ENAMETOOLONG;
        return 0;
    }
    return 1;
}

static int size_ok(size_t n)
{
    if (n <= VSFS_IO_MAX) {
        return 1;
    }
    errno = EINVAL;
    return 0;
}

int fs_open(const char *name, int flags)
{
    return name_ok(name) ? (int)ret(vfs_open(name, flags)) : -1;
}

int fs_close(int fd)
{
    return (int)ret(vfs_close(fd));
}

ssize_t fs_read(int fd, void *buf, size_t n)
{
    return size_ok(n) ? (ssize_t)ret(vfs_read(fd, buf, n)) : -1;
}

ssize_t fs_write(int fd, const void *buf, size_t n)
{
    return size_ok(n) ? (ssize_t)ret(vfs_write(fd, buf, n)) : -1;
}

ssize_t fs_pread(int fd, void *buf, size_t n, off_t off)
{
    return size_ok(n) ? (ssize_t)ret(vfs_pread(fd, buf, n, off)) : -1;
}

ssize_t fs_pwrite(int fd, const void *buf, size_t n, off_t off)
{
    return size_ok(n) ? (ssize_t)ret(vfs_pwrite(fd, buf, n, off)) : -1;
}

off_t fs_lseek(int fd, off_t off, int whence)
{
    return (off_t)ret(vfs_lseek(fd, off, whence));
}

int fs_fstat(int fd, struct fs_stat *st)
{
    struct vsfs_stat vs;

    if (!st) {
        errno = EFAULT;
        return -1;
    }
    if (ret(vfs_fstat(fd, &vs)) < 0) {
        return -1;
    }
    st->ino = vs.ino;
    st->size = vs.size;
    st->nblocks = vs.blocks;
    return 0;
}

int fs_unlink(const char *name)
{
    return name_ok(name) ? (int)ret(vfs_unlink(name)) : -1;
}

/* On failure neither *cursor nor name changes. */
int fs_readdir(uint32_t *cursor, char *name)
{
    char got[VSFS_NAME_MAX + 1];
    uint32_t at;
    int r;

    if (!cursor || !name) {
        errno = EFAULT;
        return -1;
    }
    at = *cursor;
    if ((r = (int)ret(vfs_readdir(&at, got))) < 0) {
        return -1;
    }
    if (r == 1) {
        memcpy(name, got, strlen(got) + 1);
    }
    *cursor = at;
    return r;
}

/* fsctl.h: the mount and the test controls. */

_Static_assert(VDISK_MAX_GATES <= 32, "the armed gates are one 32-bit mask");

/*
 * The mount. Only fsctl_mount and fsctl_unmount change it, while no other call is in progress, so
 * the other calls read it without synchronization of their own.
 */
static struct {
    vdisk_t *disk;              /* NULL while nothing is mounted */
    vsfs_t *fs;
    struct vdisk_stats last;    /* the latest disk's, at its unmount or failed mount */
} mnt;

static unsigned latency_us;     /* given to every disk fsctl_mount mounts */

static pthread_mutex_t gates_mu = PTHREAD_MUTEX_INITIALIZER;
static uint32_t gates_armed;    /* bit i: gate i armed here and not released */

/* A negative errno becomes -1 with errno set. */
static int ctl_ret(int64_t r)
{
    if (r >= 0) {
        return (int)r;
    }
    errno = (int)-r;
    return -1;
}

/* A module result: 0, or -1 with errno set (EIO for a positive result). */
static int module_ret(int r)
{
    return ctl_ret(r > 0 ? -EIO : r);
}

/*
 * Gate arming reads raw on-disk records that module calls on other threads may have written. Its
 * precondition keeps those records unchanged while it runs, but the caller need not order the calls
 * that wrote them before it by synchronization a race detector sees, so these reads are not
 * recorded.
 */
static void peek(uint32_t blk, void *buf)
{
#ifdef BOOK_TSAN
    AnnotateIgnoreReadsBegin(__FILE__, __LINE__);
#endif
    vdisk_read(mnt.disk, blk, buf);
#ifdef BOOK_TSAN
    AnnotateIgnoreReadsEnd(__FILE__, __LINE__);
#endif
}

static int in_data(const struct vsfs_super *sb, uint32_t blk)
{
    return blk >= sb->data_start && blk < sb->nblocks;
}

static int peek_inode(const struct vsfs_super *sb, uint32_t inum, struct vsfs_inode *out)
{
    const uint32_t per_block = VSFS_BLOCK_SIZE / sizeof *out;
    unsigned char b[VSFS_BLOCK_SIZE];

    if (inum >= sb->ninodes) {
        return -EIO;
    }
    peek(sb->itable_start + inum / per_block, b);
    memcpy(out, b + (inum % per_block) * sizeof *out, sizeof *out);
    return 0;
}

/* The disk block holding file block fb (below VSFS_NDIRECT) of ino, 0 for a hole. */
static int peek_bmap(const struct vsfs_super *sb, const struct vsfs_inode *ino, uint32_t fb, uint32_t *out)
{
    uint32_t blk = ino->direct[fb];

    if (blk != 0 && !in_data(sb, blk)) {
        return -EIO;
    }
    *out = blk;
    return 0;
}

/* Resolves file block fblock of name to its disk block from the raw on-disk records. */
static int gate_block(const char *name, uint32_t fblock, uint32_t *blk)
{
    const uint32_t per_block = VSFS_BLOCK_SIZE / sizeof(struct vsfs_dirent);
    unsigned char b[VSFS_BLOCK_SIZE];
    struct vsfs_super sb, want;
    struct vsfs_inode dir, ino;
    size_t len = strlen(name);
    uint64_t dir_blocks;
    int r;

    if (len > VSFS_NAME_MAX) {
        return -ENAMETOOLONG;
    }
    if (len == 0 || strchr(name, '/') || strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
        fblock >= VSFS_NDIRECT) {
        return -EINVAL;
    }
    peek(0, b);
    memcpy(&sb, b, sizeof sb);
    if (vsfs_geometry(sb.nblocks, sb.ninodes, &want) != 0 || memcmp(&sb, &want, sizeof sb) != 0 ||
        sb.nblocks > vdisk_nblocks(mnt.disk)) {
        return -EIO;
    }
    if ((r = peek_inode(&sb, VSFS_ROOT_INUM, &dir)) != 0) {
        return r;
    }
    dir_blocks = ((uint64_t)dir.size + VSFS_BLOCK_SIZE - 1) / VSFS_BLOCK_SIZE;
    if (dir_blocks > VSFS_NDIRECT) {
        return -EIO;
    }
    for (uint32_t i = 0; i < dir_blocks; i++) {
        uint32_t dblk;
        if ((r = peek_bmap(&sb, &dir, i, &dblk)) != 0) {
            return r;
        }
        if (dblk == 0) {
            continue;
        }
        peek(dblk, b);
        for (uint32_t k = 0; k < per_block; k++) {
            struct vsfs_dirent e;
            memcpy(&e, b + k * sizeof e, sizeof e);
            if (e.inum == 0 || memcmp(e.name, name, len) != 0 || e.name[len] != '\0') {
                continue;
            }
            if ((r = peek_inode(&sb, e.inum, &ino)) != 0 || (r = peek_bmap(&sb, &ino, fblock, blk)) != 0) {
                return r;
            }
            return *blk != 0 ? 0 : -ENXIO;
        }
    }
    return -ENOENT;
}

/* The lowest free data block in the raw on-disk bitmap: the block alloc_block() takes next. */
static int next_free_block(uint32_t *blk)
{
    unsigned char b[VSFS_BLOCK_SIZE];
    struct vsfs_super sb, want;

    peek(0, b);
    memcpy(&sb, b, sizeof sb);
    if (vsfs_geometry(sb.nblocks, sb.ninodes, &want) != 0 || memcmp(&sb, &want, sizeof sb) != 0 ||
        sb.nblocks > vdisk_nblocks(mnt.disk)) {
        return -EIO;
    }
    peek(2, b);
    for (uint32_t i = 0; i < sb.data_blocks; i++) {
        if (!((b[i / 8] >> (i % 8)) & 1)) {
            *blk = sb.data_start + i;
            return 0;
        }
    }
    return -ENOSPC;
}

static int64_t arm_block(uint32_t blk)
{
    int r;

    book_lock(&gates_mu);
    if ((r = vdisk_gate_arm(mnt.disk, blk)) >= 0) {
        gates_armed |= (uint32_t)1 << r;
    }
    book_unlock(&gates_mu);
    return r;
}

static int64_t gate_arm(const char *name, int64_t fblock)
{
    uint32_t blk;
    int r;

    if (fblock < 0 || fblock > UINT32_MAX) {
        return -EINVAL;
    }
    if ((r = gate_block(name, (uint32_t)fblock, &blk)) != 0) {
        return r;
    }
    return arm_block(blk);
}

static int64_t gate_wait(int64_t gate, int64_t timeout_ms)
{
    if (gate < 0 || gate >= VDISK_MAX_GATES || timeout_ms < 0 || timeout_ms > UINT_MAX) {
        return -EINVAL;
    }
    return vdisk_gate_wait_stalled(mnt.disk, (int)gate, (unsigned)timeout_ms);
}

static int64_t gate_release(int64_t gate)
{
    if (gate < 0 || gate >= VDISK_MAX_GATES) {
        return -EINVAL;
    }
    book_lock(&gates_mu);
    vdisk_gate_release(mnt.disk, (int)gate);
    gates_armed &= ~((uint32_t)1 << gate);
    book_unlock(&gates_mu);
    return 0;
}

/*
 * Releases every gate armed here, so that the closes and the vsfs_unmount that follow cannot stall
 * at a gate left armed.
 */
static void gates_release_all(void)
{
    book_lock(&gates_mu);
    for (int i = 0; i < VDISK_MAX_GATES; i++) {
        if (gates_armed & ((uint32_t)1 << i)) {
            vdisk_gate_release(mnt.disk, i);
        }
    }
    gates_armed = 0;
    book_unlock(&gates_mu);
}

int fsctl_mount(vdisk_t *d)
{
    vsfs_t *fs = NULL;
    int r;

    if (mnt.disk) {
        return ctl_ret(-EBUSY);
    }
    vdisk_set_latency_us(d, latency_us);
    if ((r = vsfs_mount(d, &fs)) != 0) {
        vdisk_get_stats(d, &mnt.last);
        return module_ret(r);
    }
    mnt.disk = d;
    mnt.fs = fs;
    vfs_init(fs);
    return 0;
}

int fsctl_unmount(void)
{
    int r;

    if (!mnt.disk) {
        return ctl_ret(-ENXIO);
    }
    gates_release_all();
    vfs_close_all();
    vfs_init(NULL);
    r = vsfs_unmount(mnt.fs);
    vdisk_get_stats(mnt.disk, &mnt.last);
    mnt.disk = NULL;
    mnt.fs = NULL;
    return module_ret(r);
}

void fsctl_set_latency_us(unsigned us)
{
    latency_us = us;
    if (mnt.disk) {
        vdisk_set_latency_us(mnt.disk, us);
    }
}

int fsctl_close_all(void)
{
    return vfs_close_all();
}

void fsctl_stats(struct vdisk_stats *out)
{
    if (mnt.disk) {
        vdisk_get_stats(mnt.disk, out);
    } else {
        *out = mnt.last;
    }
}

int fsctl_gate_arm(const char *name, uint32_t fblock)
{
    if (!name) {
        return ctl_ret(-EFAULT);
    }
    if (!mnt.disk) {
        return ctl_ret(-ENXIO);
    }
    return ctl_ret(gate_arm(name, fblock));
}

int fsctl_gate_arm_next_block(void)
{
    uint32_t blk;
    int r;

    if (!mnt.disk) {
        return ctl_ret(-ENXIO);
    }
    if ((r = next_free_block(&blk)) != 0) {
        return ctl_ret(r);
    }
    return ctl_ret(arm_block(blk));
}

int fsctl_gate_wait_stalled(int gate, unsigned timeout_ms)
{
    if (!mnt.disk) {
        return ctl_ret(-ENXIO);
    }
    return ctl_ret(gate_wait(gate, timeout_ms));
}

int fsctl_gate_release(int gate)
{
    if (!mnt.disk) {
        return ctl_ret(-ENXIO);
    }
    return ctl_ret(gate_release(gate));
}
