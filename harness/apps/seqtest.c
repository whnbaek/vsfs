/*
 * seqtest CASE [flags]: one single-threaded case per behaviour. A case has a run phase and may
 * have setup and verify phases. A case checks with CHECK and its relatives; the first failed check
 * records the failure and ends the phase.
 */
#include <errno.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "inode.h"
#include "app.h"
#include "appio.h"
#include "syscalls.h"

static jmp_buf case_env;

static void check_fail(const char *file, int line, const char *what, int err)
{
    if (err != 0) {
        app_fail("%s:%d: %s (errno %d: %s)", file, line, what, err, strerror(err));
    } else {
        app_fail("%s:%d: %s", file, line, what);
    }
    longjmp(case_env, 1);
}

static void check_value_fail(const char *file, int line, const char *expr, long long got, long long want)
{
    app_fail("%s:%d: %s is %lld, expected %lld", file, line, expr, got, want);
    longjmp(case_env, 1);
}

/* The end of a listing: fs_readdir returned r, which must be 0. */
static void listing_end(const char *file, int line, int r)
{
    if (r != 0) {
        app_fail("%s:%d: fs_readdir returned %d (errno %d: %s)%s", file, line, r, errno,
                 strerror(errno),
                 errno == EIO ? "; EIO: vsfs_readdir broke its contract (how: stderr in the log)"
                              : "");
        longjmp(case_env, 1);
    }
}

/* errno is reported only when the condition's own calls set it. */
#define CHECK(cond) \
    do { errno = 0; if (!(cond)) { check_fail(__FILE__, __LINE__, #cond, errno); } } while (0)
#define CHECK_EQ(expr, want) \
    do { long long g_ = (long long)(expr); long long w_ = (long long)(want); \
         if (g_ != w_) { check_value_fail(__FILE__, __LINE__, #expr, g_, w_); } } while (0)
/* expr must return -1 with errno e. */
#define CHECK_ERR(expr, e) \
    do { errno = 0; long long r_ = (long long)(expr); int e_ = errno; \
         if (r_ != -1) { \
             app_fail("%s:%d: %s returned %lld, expected -1 with %s", __FILE__, __LINE__, \
                      #expr, r_, #e); \
             longjmp(case_env, 1); \
         } \
         if (e_ != (e)) { \
             app_fail("%s:%d: %s failed with errno %d (%s), expected %s", __FILE__, __LINE__, \
                      #expr, e_, strerror(e_), #e); \
             longjmp(case_env, 1); \
         } } while (0)

#define MAXF ((long long)FS_MAX_FILE_SIZE)
#define BLK 4096

static unsigned char pat_byte(uint64_t key, uint64_t off)
{
    uint64_t s = key * 0x9e3779b97f4a7c15ull ^ (off >> 3);
    return (unsigned char)(app_rand(&s) >> (8 * (off & 7)));
}

static void fill_pat(void *buf, size_t n, uint64_t key, uint64_t off)
{
    unsigned char *p = buf;
    for (size_t i = 0; i < n; i++) {
        p[i] = pat_byte(key, off + i);
    }
}

/* The latest blocks stay reachable from here: a failed check jumps past the case's free() calls,
 * and a leak checker would report the blocks it skips as the module's leak. */
static void *recent_blocks[8];
static unsigned nrecent_blocks;

static void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    CHECK(p != NULL);
    recent_blocks[nrecent_blocks++ % (sizeof recent_blocks / sizeof recent_blocks[0])] = p;
    return p;
}

static int open_ok(const char *name, int flags)
{
    int fd = fs_open(name, flags);
    if (fd < 0) {
        app_fail("%s:%d: fs_open(\"%s\", 0x%x) failed (errno %d: %s)", __FILE__, __LINE__, name, flags,
                 errno, strerror(errno)), longjmp(case_env, 1);
    }
    return fd;
}

static struct fs_stat stat_ok(int fd)
{
    struct fs_stat st;
    CHECK(fs_fstat(fd, &st) == 0);
    return st;
}

/* Writes n bytes of the pattern (key, off ..) at off, in requests of at most VSFS_IO_MAX. */
static void pwrite_pat(int fd, uint64_t key, uint64_t off, size_t n)
{
    size_t chunk = n < (size_t)VSFS_IO_MAX ? n : (size_t)VSFS_IO_MAX;
    unsigned char *buf = xmalloc(chunk);
    for (size_t done = 0; done < n;) {
        size_t m = n - done < chunk ? n - done : chunk;
        fill_pat(buf, m, key, off + done);
        ssize_t r = fs_pwrite(fd, buf, m, (off_t)(off + done));
        if (r != (ssize_t)m) {
            check_value_fail(__FILE__, __LINE__, "fs_pwrite", r, (long long)m);
        }
        done += m;
    }
    free(buf);
}

/* Reads [off, off + n) and requires every byte to equal the pattern (key, absolute offset), or zero
 * when key is 0. */
static void expect_pat(int fd, uint64_t key, uint64_t off, size_t n)
{
    size_t chunk = n < 65536 ? n : 65536;
    unsigned char *buf = xmalloc(chunk);
    for (size_t done = 0; done < n;) {
        size_t m = n - done < chunk ? n - done : chunk;
        ssize_t r = fs_pread(fd, buf, m, (off_t)(off + done));
        if (r != (ssize_t)m) {
            check_value_fail(__FILE__, __LINE__, "fs_pread", r, (long long)m);
        }
        for (size_t i = 0; i < m; i++) {
            unsigned char want = key ? pat_byte(key, off + done + i) : 0;
            if (buf[i] != want) {
                app_fail("%s:%d: byte %llu of the file is 0x%02x, expected 0x%02x", __FILE__, __LINE__,
                         (unsigned long long)(off + done + i), buf[i], want);
                longjmp(case_env, 1);
            }
        }
        done += m;
    }
    free(buf);
}

static void expect_zero(int fd, uint64_t off, size_t n)
{
    expect_pat(fd, 0, off, n);
}

static void expect_bytes(int fd, const void *want, size_t n, off_t off)
{
    unsigned char *buf = xmalloc(n);
    CHECK_EQ(fs_pread(fd, buf, n, off), (long long)n);
    CHECK(memcmp(buf, want, n) == 0);
    free(buf);
}

static void expect_size(int fd, uint64_t size, uint32_t nblocks)
{
    struct fs_stat st;
    CHECK(app_fstat(fd, &st) == 0);
    CHECK_EQ(st.size, size);
    if (st.ino != 0) {
        CHECK_EQ(st.nblocks, nblocks);
    }
}

#define MAX_NAMES 128
struct names {
    unsigned n;
    char name[MAX_NAMES][FS_NAME_MAX + 1];
};

static void list_names(struct names *out)
{
    uint32_t cursor = 0;
    char name[FS_NAME_MAX + 1];
    int r;
    out->n = 0;
    while ((r = fs_readdir(&cursor, name)) == 1) {
        CHECK(out->n < MAX_NAMES);
        memcpy(out->name[out->n++], name, sizeof name);
    }
    listing_end(__FILE__, __LINE__, r);
}

static int has_name(const struct names *l, const char *name)
{
    for (unsigned i = 0; i < l->n; i++) {
        if (strcmp(l->name[i], name) == 0) {
            return 1;
        }
    }
    return 0;
}

/* The directory holds exactly the n names given, each once. */
static void expect_names(unsigned n, const char *const *want)
{
    struct names l;
    list_names(&l);
    CHECK_EQ(l.n, n);
    for (unsigned i = 0; i < n; i++) {
        CHECK(has_name(&l, want[i]));
    }
    for (unsigned i = 0; i < l.n; i++) {
        for (unsigned j = i + 1; j < l.n; j++) {
            CHECK(strcmp(l.name[i], l.name[j]) != 0);
        }
    }
}

static void expect_absent(const char *name)
{
    CHECK_ERR(fs_open(name, FS_RDONLY), ENOENT);
}

/* The superblock of the disk every case runs on. */
static struct vsfs_super disk_layout(void)
{
    struct vsfs_super sb;
    CHECK(vsfs_geometry(VSFS_NBLOCKS, VSFS_NINODES, &sb) == 0);
    return sb;
}

/* Data blocks free on a fresh disk once the root directory holds its one block. */
static uint32_t free_data_blocks(void)
{
    return disk_layout().data_blocks - 1;
}

/* Inodes a file can have: all but 0, 1 and the root's. */
static int file_inodes(void)
{
    return (int)disk_layout().ninodes - VSFS_ROOT_INUM - 1;
}

/* ------------------------------------------------------------------------------------------- */

static void c_open_create(const struct app_opts *o)
{
    (void)o;
    int a = open_ok("a", FS_RDWR | FS_CREAT);
    CHECK_EQ(a, 0);
    int b = open_ok("b", FS_WRONLY | FS_CREAT);
    CHECK_EQ(b, 1);
    struct fs_stat st = stat_ok(a);
    CHECK(st.ino > VSFS_ROOT_INUM);
    CHECK_EQ(st.size, 0);
    CHECK_EQ(st.nblocks, 0);
    CHECK(stat_ok(b).ino != st.ino);
    CHECK_EQ(fs_close(a), 0);
    int c = open_ok("c", FS_RDWR | FS_CREAT);
    CHECK_EQ(c, 0);
    CHECK_EQ(fs_write(c, "hello", 5), 5);
    CHECK_EQ(fs_close(c), 0);
    /* Opening an existing name with FS_CREAT opens it as it is. */
    int again = open_ok("c", FS_RDWR | FS_CREAT);
    expect_size(again, 5, 1);
    char buf[8];
    CHECK_EQ(fs_read(again, buf, sizeof buf), 5);
    CHECK(memcmp(buf, "hello", 5) == 0);
    CHECK_EQ(fs_read(again, buf, sizeof buf), 0);
    int plain = open_ok("c", FS_RDONLY);
    CHECK_EQ(stat_ok(plain).ino, stat_ok(again).ino);
    CHECK_EQ(fs_read(plain, buf, 5), 5);
    char longest[FS_NAME_MAX + 1];
    memset(longest, 'n', FS_NAME_MAX);
    longest[FS_NAME_MAX] = '\0';
    open_ok(longest, FS_WRONLY | FS_CREAT);
    const char *want[] = {"a", "b", "c", longest};
    expect_names(4, want);
}

static void c_open_noent(const struct app_opts *o)
{
    (void)o;
    CHECK_ERR(fs_open("nosuch", FS_RDONLY), ENOENT);
    CHECK_ERR(fs_open("nosuch", FS_WRONLY), ENOENT);
    CHECK_ERR(fs_open("nosuch", FS_RDWR), ENOENT);
    CHECK_ERR(fs_unlink("nosuch"), ENOENT);
    expect_names(0, NULL);
    int fd = open_ok("here", FS_RDWR | FS_CREAT);
    CHECK_EQ(fd, 0);
    CHECK_ERR(fs_open("there", FS_RDONLY), ENOENT);
    CHECK_ERR(fs_open("her", FS_RDONLY), ENOENT);
    CHECK_ERR(fs_open("heree", FS_RDWR), ENOENT);
    CHECK_EQ(open_ok("here", FS_RDONLY), 1);
    const char *want[] = {"here"};
    expect_names(1, want);
    CHECK_EQ(fs_close(fd), 0);
    CHECK_ERR(fs_open("there", FS_WRONLY), ENOENT);
    expect_names(1, want);
}

static void c_names(const struct app_opts *o)
{
    (void)o;
    char n27[FS_NAME_MAX + 1], n28[FS_NAME_MAX + 2];
    memset(n27, 'a', FS_NAME_MAX);
    n27[FS_NAME_MAX] = '\0';
    memset(n28, 'b', FS_NAME_MAX + 1);
    n28[FS_NAME_MAX + 1] = '\0';

    CHECK_EQ(fs_close(open_ok(n27, FS_RDWR | FS_CREAT)), 0);
    /* Names that differ only in their last byte are two files. */
    char n27b[FS_NAME_MAX + 1];
    memcpy(n27b, n27, sizeof n27b);
    n27b[FS_NAME_MAX - 1] = 'b';
    int fb = open_ok(n27b, FS_RDWR | FS_CREAT);
    CHECK_EQ(fs_write(fb, "b", 1), 1);
    CHECK_EQ(fs_close(fb), 0);
    fb = open_ok(n27, FS_RDONLY);
    expect_size(fb, 0, 0);
    CHECK_EQ(fs_close(fb), 0);
    CHECK_EQ(fs_unlink(n27b), 0);
    CHECK_ERR(fs_open(n28, FS_RDWR | FS_CREAT), ENAMETOOLONG);
    CHECK_ERR(fs_open(n28, FS_RDONLY), ENAMETOOLONG);
    CHECK_ERR(fs_open("", FS_RDWR | FS_CREAT), EINVAL);
    CHECK_ERR(fs_open(".", FS_RDWR | FS_CREAT), EINVAL);
    CHECK_ERR(fs_open("..", FS_RDWR | FS_CREAT), EINVAL);
    CHECK_ERR(fs_open("a/b", FS_RDWR | FS_CREAT), EINVAL);
    CHECK_ERR(fs_open("/a", FS_RDWR | FS_CREAT), EINVAL);
    CHECK_ERR(fs_open("a/", FS_RDONLY), EINVAL);
    CHECK_ERR(fs_open("/", FS_RDONLY), EINVAL);
    CHECK_ERR(fs_open(NULL, FS_RDONLY), EFAULT);
    CHECK_ERR(fs_open("x", 3 | FS_CREAT), EINVAL);
    CHECK_ERR(fs_open("x", FS_RDWR | 0x200), EINVAL);
    CHECK_ERR(fs_open("x", FS_RDWR | 0x1000), EINVAL);
    CHECK_ERR(fs_open("x", FS_RDWR | 0x80), EINVAL);
    expect_absent("x");
    CHECK_ERR(fs_unlink(n28), ENAMETOOLONG);
    CHECK_ERR(fs_unlink(""), EINVAL);
    CHECK_ERR(fs_unlink(".."), EINVAL);
    CHECK_ERR(fs_unlink("a/b"), EINVAL);
    CHECK_ERR(fs_unlink(NULL), EFAULT);

    const char *odd[] = {"with space", " ", "\xe4\xbd\xa0\xe5\xa5\xbd", "\xff\x80", "tab\there", "...", ".a", "a."};
    enum { NODD = sizeof odd / sizeof odd[0] };
    for (unsigned i = 0; i < NODD; i++) {
        int fd = open_ok(odd[i], FS_RDWR | FS_CREAT);
        CHECK_EQ(fs_write(fd, odd[i], 1), 1);
        CHECK_EQ(fs_close(fd), 0);
    }
    const char *want[1 + NODD];
    want[0] = n27;
    for (unsigned i = 0; i < NODD; i++) {
        want[1 + i] = odd[i];
    }
    expect_names(1 + NODD, want);
    for (unsigned i = 0; i < NODD; i++) {
        int fd = open_ok(odd[i], FS_RDONLY);
        expect_bytes(fd, odd[i], 1, 0);
        CHECK_EQ(fs_close(fd), 0);
        CHECK_EQ(fs_unlink(odd[i]), 0);
    }
    CHECK_EQ(fs_unlink(n27), 0);
    CHECK_ERR(fs_unlink(n27), ENOENT);
    expect_names(0, NULL);
}

/* An unlinked file stays usable through its descriptors and keeps its blocks until the last of
 * them is closed. */
static void c_unlink_while_open(const struct app_opts *o)
{
    (void)o;
    int fd = open_ok("w", FS_RDWR | FS_CREAT);
    pwrite_pat(fd, 161, 0, (size_t)MAXF);
    int ro = open_ok("w", FS_RDONLY);
    CHECK_EQ(fs_unlink("w"), 0);
    expect_absent("w");
    expect_names(0, NULL);
    expect_pat(ro, 161, 0, (size_t)MAXF);
    pwrite_pat(fd, 162, 100, 50);
    expect_pat(ro, 162, 100, 50);
    expect_size(ro, MAXF, VSFS_NDIRECT);
    int other = open_ok("w", FS_RDWR | FS_CREAT);
    CHECK(stat_ok(other).ino != stat_ok(fd).ino);
    expect_size(other, 0, 0);
    CHECK_EQ(fs_close(other), 0);
    CHECK_EQ(fs_unlink("w"), 0);

    uint32_t left = free_data_blocks() - VSFS_NDIRECT;
    for (unsigned k = 0; left > 0; k++) {
        uint32_t n = left < VSFS_NDIRECT ? left : VSFS_NDIRECT;
        char name[16];
        snprintf(name, sizeof name, "f%u", k);
        int f = open_ok(name, FS_RDWR | FS_CREAT);
        pwrite_pat(f, 170 + k, 0, (size_t)n * BLK);
        CHECK_EQ(fs_close(f), 0);
        left -= n;
    }
    int e = open_ok("e", FS_RDWR | FS_CREAT);
    CHECK_ERR(fs_write(e, "x", 1), ENOSPC);
    CHECK_EQ(fs_close(fd), 0);
    CHECK_ERR(fs_write(e, "x", 1), ENOSPC);
    expect_pat(ro, 161, 0, 100);
    CHECK_EQ(fs_close(ro), 0);
    pwrite_pat(e, 163, 0, (size_t)MAXF);
    expect_size(e, MAXF, VSFS_NDIRECT);
}

static void c_rw_offsets(const struct app_opts *o)
{
    (void)o;
    enum { SIZE = 40000 + 777 };
    unsigned char *model = calloc(SIZE, 1);
    unsigned char *buf = xmalloc(SIZE);
    CHECK(model != NULL);
    static const struct { off_t off; size_t n; int seek; } w[] = {
        {0, 10, 0}, {4095, 2, 1}, {4096, 4096, 0}, {40000, 777, 1}, {8190, 5, 0}, {12288, 1, 1},
    };
    int fd = open_ok("f", FS_RDWR | FS_CREAT);
    for (unsigned i = 0; i < sizeof w / sizeof w[0]; i++) {
        fill_pat(buf, w[i].n, 50 + i, 0);
        memcpy(model + w[i].off, buf, w[i].n);
        if (w[i].seek) {
            CHECK_EQ(fs_lseek(fd, w[i].off, FS_SEEK_SET), w[i].off);
            CHECK_EQ(fs_write(fd, buf, w[i].n), (long long)w[i].n);
            CHECK_EQ(fs_lseek(fd, 0, FS_SEEK_CUR), w[i].off + (off_t)w[i].n);
        } else {
            CHECK_EQ(fs_pwrite(fd, buf, w[i].n, w[i].off), (long long)w[i].n);
        }
    }
    expect_size(fd, SIZE, 5);
    expect_bytes(fd, model, SIZE, 0);
    CHECK_EQ(fs_lseek(fd, 0, FS_SEEK_SET), 0);
    size_t got = 0;
    while (got < SIZE) {
        size_t want = SIZE - got < 3001 ? SIZE - got : 3001;
        ssize_t r = fs_read(fd, buf + got, want);
        CHECK_EQ(r, (long long)want);
        got += (size_t)r;
    }
    CHECK(memcmp(buf, model, SIZE) == 0);
    CHECK_EQ(fs_read(fd, buf, 10), 0);
    free(model);
    free(buf);
}

static void c_rw_edge(const struct app_opts *o)
{
    (void)o;
    char buf[64] = "0123456789";
    int fd = open_ok("e", FS_RDWR | FS_CREAT);
    CHECK_EQ(fs_write(fd, buf, 0), 0);
    CHECK_EQ(fs_read(fd, buf, 0), 0);
    CHECK_EQ(fs_pwrite(fd, buf, 0, 100), 0);
    CHECK_EQ(fs_pread(fd, buf, 0, 0), 0);
    expect_size(fd, 0, 0);
    CHECK_EQ(fs_write(fd, buf, 10), 10);
    CHECK_EQ(fs_read(fd, buf, 10), 0);
    CHECK_EQ(fs_pread(fd, buf, 10, 10), 0);
    CHECK_EQ(fs_pread(fd, buf, 10, 5000), 0);
    CHECK_EQ(fs_pread(fd, buf, 10, 5), 5);
    CHECK_EQ(fs_pread(fd, buf, 10, 9), 1);

    CHECK_ERR(fs_pwrite(fd, buf, 1, -1), EINVAL);
    CHECK_ERR(fs_pread(fd, buf, 1, -1), EINVAL);
    CHECK_ERR(fs_pwrite(fd, buf, 1, MAXF), EFBIG);
    CHECK_ERR(fs_pwrite(fd, buf, 1, MAXF + 5000), EFBIG);
    CHECK_ERR(fs_pwrite(fd, buf, 1, ((off_t)1 << 32) + 5), EFBIG);
    CHECK_EQ(fs_pread(fd, buf, 10, ((off_t)1 << 32) + 5), 0);
    CHECK_EQ(fs_pwrite(fd, buf, 0, MAXF), 0);
    CHECK_EQ(fs_pwrite(fd, buf, 0, MAXF + 5000), 0);
    CHECK_EQ(fs_lseek(fd, MAXF, FS_SEEK_SET), MAXF);
    CHECK_ERR(fs_write(fd, buf, 1), EFBIG);
    expect_size(fd, 10, 1);

    unsigned char *big = xmalloc((size_t)VSFS_IO_MAX + 1);
    CHECK_ERR(fs_write(fd, big, (size_t)VSFS_IO_MAX + 1), EINVAL);
    CHECK_ERR(fs_read(fd, big, (size_t)VSFS_IO_MAX + 1), EINVAL);
    CHECK_ERR(fs_pwrite(fd, big, (size_t)VSFS_IO_MAX + 1, 0), EINVAL);
    CHECK_ERR(fs_pread(fd, big, (size_t)VSFS_IO_MAX + 1, 0), EINVAL);
    CHECK_ERR(fs_write(fd, big, (size_t)1 << 40), EINVAL);
    free(big);
}

static void c_holes(const struct app_opts *o)
{
    (void)o;
    int fd = open_ok("h", FS_RDWR | FS_CREAT);
    const off_t at = 10 * BLK;
    pwrite_pat(fd, 61, (uint64_t)at, 100);
    expect_size(fd, (uint64_t)at + 100, 1);
    expect_zero(fd, 0, (size_t)at);
    expect_pat(fd, 61, (uint64_t)at, 100);
    char buf[16];
    CHECK_EQ(fs_pread(fd, buf, 16, at + 100), 0);
    CHECK_EQ(fs_pread(fd, buf, 16, at - 8), 16);
    pwrite_pat(fd, 62, 0, 10);
    expect_size(fd, (uint64_t)at + 100, 2);
    expect_pat(fd, 62, 0, 10);
    expect_zero(fd, 10, (size_t)at - 10);
    expect_pat(fd, 61, (uint64_t)at, 100);
    /* A write that spans a hole and a mapped block fills the hole. */
    pwrite_pat(fd, 63, 9 * BLK + 100, BLK);
    expect_size(fd, (uint64_t)at + 100, 3);
    expect_zero(fd, 10, 9 * BLK + 90);
    expect_pat(fd, 63, 9 * BLK + 100, BLK);
    CHECK_EQ(fs_close(fd), 0);
    fd = open_ok("h", FS_RDONLY);
    expect_size(fd, (uint64_t)at + 100, 3);
    expect_pat(fd, 62, 0, 10);
}

/* The largest file: 12 blocks, the last of them mapped by the last direct pointer. */
static void c_max_file(const struct app_opts *o)
{
    (void)o;
    unsigned char buf[100] = {0};
    int fd = open_ok("max", FS_RDWR | FS_CREAT);
    pwrite_pat(fd, 101, MAXF - 100, 100);
    expect_size(fd, MAXF, 1);
    CHECK_EQ(fs_lseek(fd, 0, FS_SEEK_CUR), 0);
    expect_pat(fd, 101, MAXF - 100, 100);
    expect_zero(fd, 0, MAXF - 100);
    CHECK_EQ(fs_pread(fd, buf, 64, MAXF - 4), 4);
    CHECK_EQ(fs_pread(fd, buf, 64, MAXF), 0);
    CHECK_ERR(fs_pwrite(fd, buf, 1, MAXF), EFBIG);
    CHECK_ERR(fs_pwrite(fd, buf, 100, MAXF + 5000), EFBIG);
    CHECK_EQ(fs_lseek(fd, 0, FS_SEEK_END), MAXF);
    CHECK_ERR(fs_write(fd, buf, 1), EFBIG);
    /* A write that crosses the limit is short and leaves the file ending at the limit. */
    CHECK_EQ(fs_pwrite(fd, buf, 64, MAXF - 10), 10);
    CHECK_EQ(fs_pwrite(fd, buf, 1, MAXF - 1), 1);
    expect_size(fd, MAXF, 1);

    /* One write of more than the largest file fills every block and stops at the limit. */
    int full = open_ok("full", FS_RDWR | FS_CREAT);
    unsigned char *big = xmalloc((size_t)MAXF + BLK);
    fill_pat(big, (size_t)MAXF + BLK, 102, 0);
    CHECK_EQ(fs_write(full, big, (size_t)MAXF + BLK), MAXF);
    free(big);
    CHECK_EQ(fs_lseek(full, 0, FS_SEEK_CUR), MAXF);
    CHECK_ERR(fs_write(full, buf, 1), EFBIG);
    expect_size(full, MAXF, VSFS_NDIRECT);
    CHECK_EQ(fs_close(full), 0);
    full = open_ok("full", FS_RDONLY);
    expect_size(full, MAXF, VSFS_NDIRECT);
    expect_pat(full, 102, 0, MAXF);
}

/*
 * The data blocks the block ENOSPC case leaves free for its one file. Filler files of at most 12
 * blocks take every other data block but the root directory's.
 */
#define ENOSPC_CAP 7

static void fill_all_but_cap(void)
{
    uint32_t left = free_data_blocks();
    for (unsigned k = 0; left > ENOSPC_CAP; k++) {
        uint32_t n = left - ENOSPC_CAP < VSFS_NDIRECT ? left - ENOSPC_CAP : VSFS_NDIRECT;
        char name[16];
        snprintf(name, sizeof name, "filler%u", k);
        int fd = open_ok(name, FS_RDWR | FS_CREAT);
        pwrite_pat(fd, 146 + k, 0, (size_t)n * BLK);
        expect_size(fd, (uint64_t)n * BLK, n);
        CHECK_EQ(fs_close(fd), 0);
        left -= n;
    }
}

static void c_enospc_blocks(const struct app_opts *o)
{
    (void)o;
    const int cap = ENOSPC_CAP;
    const long long off = (cap - 3LL) * BLK;
    unsigned char blk[BLK];
    fill_all_but_cap();
    int fd = open_ok("big", FS_RDWR | FS_CREAT);
    pwrite_pat(fd, 141, 0, (size_t)off);
    expect_size(fd, (uint64_t)off, (uint32_t)cap - 3);

    /* A multi-block write that runs out of space midway is short, and the size follows it. */
    unsigned char *big = xmalloc(5 * BLK);
    fill_pat(big, 5 * BLK, 141, (uint64_t)off);
    CHECK_EQ(fs_lseek(fd, off, FS_SEEK_SET), off);
    CHECK_EQ(fs_write(fd, big, 5 * BLK), 3 * BLK);
    free(big);
    CHECK_EQ(fs_lseek(fd, 0, FS_SEEK_CUR), (long long)cap * BLK);
    expect_size(fd, (uint64_t)cap * BLK, (uint32_t)cap);
    expect_pat(fd, 141, 0, (size_t)cap * BLK);

    /* Nothing more fits: no write that needs a block changes anything. */
    CHECK_ERR(fs_write(fd, blk, BLK), ENOSPC);
    CHECK_ERR(fs_write(fd, blk, 1), ENOSPC);
    CHECK_ERR(fs_pwrite(fd, blk, 10, (cap + 2LL) * BLK), ENOSPC);
    expect_size(fd, (uint64_t)cap * BLK, (uint32_t)cap);
    expect_pat(fd, 141, 0, (size_t)cap * BLK);

    /* Blocks a file already has are still writable. */
    pwrite_pat(fd, 142, 100, (size_t)cap * BLK - 200);
    expect_pat(fd, 141, 0, 100);
    expect_pat(fd, 142, 100, (size_t)cap * BLK - 200);
    expect_pat(fd, 141, (uint64_t)cap * BLK - 100, 100);

    /* A file can still be created, but not given a block. */
    int e = open_ok("empty", FS_RDWR | FS_CREAT);
    CHECK_ERR(fs_write(e, blk, 1), ENOSPC);
    expect_size(e, 0, 0);
    CHECK_EQ(fs_pread(e, blk, 10, 0), 0);
}

/* Every inode but 0, 1 and the root's holds a file; f3 stays open throughout. */
static void c_enospc_inodes(const struct app_opts *o)
{
    (void)o;
    const int nfree = file_inodes();
    int f3 = -1;
    char (*names)[16] = xmalloc((size_t)nfree * sizeof *names);
    const char **want = xmalloc((size_t)nfree * sizeof *want);
    for (int i = 0; i < nfree; i++) {
        snprintf(names[i], sizeof names[i], "f%d", i);
        int fd = open_ok(names[i], FS_RDWR | FS_CREAT);
        if (i == 3) {
            f3 = fd;
        } else {
            CHECK_EQ(fs_close(fd), 0);
        }
        want[i] = names[i];
    }
    CHECK_ERR(fs_open("extra", FS_RDWR | FS_CREAT), ENOSPC);
    CHECK_ERR(fs_open("extra", FS_RDONLY | FS_CREAT), ENOSPC);
    expect_absent("extra");
    /* An existing name needs no new inode. */
    CHECK_EQ(fs_close(open_ok("f4", FS_RDWR | FS_CREAT)), 0);
    CHECK_EQ(fs_close(open_ok("f3", FS_RDONLY)), 0);
    expect_names((unsigned)nfree, want);
    CHECK_EQ(fs_write(f3, "still works", 11), 11);
    int again = open_ok("f3", FS_RDONLY | FS_CREAT);
    expect_bytes(again, "still works", 11, 0);
    expect_size(again, 11, 1);
    CHECK_ERR(fs_open("more", FS_WRONLY | FS_CREAT), ENOSPC);
    expect_names((unsigned)nfree, want);
    /* An unlinked file's inode is free again. */
    CHECK_EQ(fs_unlink("f5"), 0);
    CHECK_EQ(fs_close(open_ok("more", FS_WRONLY | FS_CREAT)), 0);
    CHECK_ERR(fs_open("extra", FS_RDWR | FS_CREAT), ENOSPC);
    want[5] = "more";
    expect_names((unsigned)nfree, want);
    /* An unlink of the name in the last slot removes that entry only. */
    CHECK_EQ(fs_unlink(names[nfree - 1]), 0);
    expect_absent(names[nfree - 1]);
    expect_names((unsigned)nfree - 1, want);
    /* A listing that ends in a long run of empty slots. */
    for (int i = nfree - 2; i >= 40; i--) {
        CHECK_EQ(fs_unlink(names[i]), 0);
    }
    expect_names(40, want);
    free(names);
    free(want);
}

static void c_unlink_basic(const struct app_opts *o)
{
    (void)o;
    const char *want[] = {"keep"};
    int fd = open_ok("u", FS_RDWR | FS_CREAT);
    pwrite_pat(fd, 111, 0, 5000);
    expect_size(fd, 5000, 2);
    CHECK_EQ(fs_close(fd), 0);
    CHECK_EQ(fs_close(open_ok("keep", FS_WRONLY | FS_CREAT)), 0);
    CHECK_EQ(fs_unlink("u"), 0);
    expect_absent("u");
    CHECK_ERR(fs_unlink("u"), ENOENT);
    expect_names(1, want);
    /* A new file is empty, whether or not it reuses the number of a freed one. */
    fd = open_ok("u", FS_RDWR | FS_CREAT);
    expect_size(fd, 0, 0);
    char c;
    CHECK_EQ(fs_pread(fd, &c, 1, 0), 0);
    CHECK_EQ(fs_close(fd), 0);
    CHECK_EQ(fs_unlink("u"), 0);

    /* Each round fills the disk and unlinks what it wrote: every round has the whole disk. */
    for (unsigned round = 0; round < 2; round++) {
        uint32_t left = free_data_blocks();
        unsigned k = 0;
        char name[16];
        for (; left > 0; k++) {
            uint32_t n = left < VSFS_NDIRECT ? left : VSFS_NDIRECT;
            snprintf(name, sizeof name, "big%u", k);
            fd = open_ok(name, FS_RDWR | FS_CREAT);
            pwrite_pat(fd, 112 + round * 8 + k, 0, (size_t)n * BLK);
            expect_size(fd, (uint64_t)n * BLK, n);
            CHECK_EQ(fs_close(fd), 0);
            left -= n;
        }
        fd = open_ok("over", FS_RDWR | FS_CREAT);
        CHECK_ERR(fs_write(fd, "x", 1), ENOSPC);
        CHECK_EQ(fs_close(fd), 0);
        CHECK_EQ(fs_unlink("over"), 0);
        while (k-- > 0) {
            snprintf(name, sizeof name, "big%u", k);
            CHECK_EQ(fs_unlink(name), 0);
        }
        expect_names(1, want);
    }

    /* More files than there are inodes or directory slots, one after another. */
    for (int i = 0; i < 2 * file_inodes(); i++) {
        char name[16];
        snprintf(name, sizeof name, "n%d", i);
        CHECK_EQ(fs_close(open_ok(name, FS_RDWR | FS_CREAT)), 0);
        CHECK_EQ(fs_unlink(name), 0);
    }
    expect_names(1, want);

    /* With every name unlinked, the directory must still pass the checker. */
    CHECK_EQ(fs_close(open_ok("z", FS_WRONLY | FS_CREAT)), 0);
    CHECK_EQ(fs_unlink("keep"), 0);
    CHECK_EQ(fs_unlink("z"), 0);
    expect_names(0, want);
}

static void c_readdir_basic(const struct app_opts *o)
{
    (void)o;
    uint32_t cursor = 0;
    char name[FS_NAME_MAX + 1];
    CHECK_EQ(fs_readdir(&cursor, name), 0);
    CHECK_EQ(fs_readdir(&cursor, name), 0);
    enum { N = 40, LATE = 10 };
    static char names[N + LATE][16];
    const char *want[N + LATE];
    for (int i = 0; i < N; i++) {
        snprintf(names[i], sizeof names[i], "file%03d", i);
        CHECK_EQ(fs_close(open_ok(names[i], FS_WRONLY | FS_CREAT)), 0);
        want[i] = names[i];
    }
    expect_names(N, want);

    /* A name present when the listing starts comes back exactly once, whatever is created meanwhile. */
    static char seen[N + LATE][FS_NAME_MAX + 1];
    unsigned nseen = 0;
    cursor = 0;
    for (int i = 0; i < 5; i++) {
        CHECK_EQ(fs_readdir(&cursor, seen[nseen]), 1);
        nseen++;
    }
    for (int i = 0; i < LATE; i++) {
        snprintf(names[N + i], sizeof names[N + i], "late%02d", i);
        CHECK_EQ(fs_close(open_ok(names[N + i], FS_WRONLY | FS_CREAT)), 0);
        want[N + i] = names[N + i];
    }
    int r;
    while ((r = fs_readdir(&cursor, name)) == 1) {
        CHECK(nseen < N + LATE);
        memcpy(seen[nseen++], name, sizeof name);
    }
    listing_end(__FILE__, __LINE__, r);
    for (int i = 0; i < N + LATE; i++) {
        unsigned count = 0;
        for (unsigned k = 0; k < nseen; k++) {
            count += strcmp(seen[k], names[i]) == 0;
        }
        if (i < N) {
            CHECK_EQ(count, 1);
        } else {
            CHECK(count <= 1);
        }
    }
    expect_names(N + LATE, want);
    cursor = 0;
    CHECK_ERR(fs_readdir(NULL, name), EFAULT);
    CHECK_ERR(fs_readdir(&cursor, NULL), EFAULT);
}

static void c_stat_basic(const struct app_opts *o)
{
    (void)o;
    int a = open_ok("a", FS_RDWR | FS_CREAT);
    int b = open_ok("b", FS_RDWR | FS_CREAT);
    struct fs_stat sa = stat_ok(a), sb = stat_ok(b);
    CHECK(sa.ino > VSFS_ROOT_INUM && sb.ino > VSFS_ROOT_INUM);
    CHECK(sa.ino != sb.ino);
    CHECK_EQ(sa.size, 0);
    CHECK_EQ(sa.nblocks, 0);
    int a2 = open_ok("a", FS_RDONLY);
    CHECK_EQ(stat_ok(a2).ino, sa.ino);
    CHECK_EQ(fs_write(a, "x", 1), 1);
    expect_size(a, 1, 1);
    expect_size(a2, 1, 1);
    expect_size(b, 0, 0);
    pwrite_pat(a, 131, 0, BLK + 1);
    expect_size(a, BLK + 1, 2);
    pwrite_pat(a, 131, 0, 12 * BLK);
    expect_size(a, 12 * BLK, 12);
    pwrite_pat(b, 132, 5 * BLK + 7, 10);
    expect_size(b, 5 * BLK + 17, 1);
    CHECK_EQ(stat_ok(b).ino, sb.ino);
    CHECK_ERR(fs_fstat(a, NULL), EFAULT);
    CHECK_EQ(fs_close(a2), 0);
    CHECK_ERR(fs_fstat(a2, &sa), EBADF);
}

static void c_errors_badf(const struct app_opts *o)
{
    (void)o;
    char buf[8] = "abcdefg";
    int w = open_ok("f", FS_RDWR | FS_CREAT);
    CHECK_EQ(fs_write(w, buf, 4), 4);
    int ro = open_ok("f", FS_RDONLY);
    int wo = open_ok("f", FS_WRONLY);
    CHECK_ERR(fs_write(ro, buf, 1), EBADF);
    CHECK_ERR(fs_pwrite(ro, buf, 1, 0), EBADF);
    CHECK_ERR(fs_read(wo, buf, 1), EBADF);
    CHECK_ERR(fs_pread(wo, buf, 1, 0), EBADF);
    expect_size(ro, 4, 1);

    int dead = open_ok("f", FS_RDWR);
    CHECK_EQ(fs_close(dead), 0);
    struct fs_stat st;
    CHECK_ERR(fs_close(dead), EBADF);
    CHECK_ERR(fs_read(dead, buf, 1), EBADF);
    CHECK_ERR(fs_write(dead, buf, 1), EBADF);
    CHECK_ERR(fs_pread(dead, buf, 1, 0), EBADF);
    CHECK_ERR(fs_pwrite(dead, buf, 1, 0), EBADF);
    CHECK_ERR(fs_lseek(dead, 0, FS_SEEK_SET), EBADF);
    CHECK_ERR(fs_fstat(dead, &st), EBADF);
    CHECK_ERR(fs_close(-1), EBADF);
    CHECK_ERR(fs_read(-1, buf, 1), EBADF);
    CHECK_ERR(fs_close(FS_OPEN_MAX), EBADF);
    CHECK_ERR(fs_close(100000), EBADF);
    CHECK_EQ(open_ok("f", FS_RDONLY), dead);

    for (int i = 4; i < FS_OPEN_MAX; i++) {
        CHECK_EQ(open_ok("f", FS_RDONLY), i);
    }
    CHECK_ERR(fs_open("f", FS_RDONLY), EMFILE);
    CHECK_ERR(fs_open("new", FS_RDWR | FS_CREAT), EMFILE);
    CHECK_EQ(fs_close(7), 0);
    expect_absent("new");
    CHECK_EQ(open_ok("new", FS_RDWR | FS_CREAT), 7);
}

static void c_seek(const struct app_opts *o)
{
    (void)o;
    int fd = open_ok("s", FS_RDWR | FS_CREAT);
    CHECK_EQ(fs_lseek(fd, 0, FS_SEEK_END), 0);
    CHECK_EQ(fs_lseek(fd, 0, FS_SEEK_CUR), 0);
    pwrite_pat(fd, 151, 0, 100);
    CHECK_EQ(fs_lseek(fd, 0, FS_SEEK_CUR), 0);
    CHECK_EQ(fs_lseek(fd, 10, FS_SEEK_SET), 10);
    CHECK_EQ(fs_lseek(fd, 5, FS_SEEK_CUR), 15);
    CHECK_EQ(fs_lseek(fd, -20, FS_SEEK_END), 80);
    unsigned char buf[40];
    CHECK_EQ(fs_read(fd, buf, sizeof buf), 20);
    CHECK_EQ(fs_lseek(fd, 0, FS_SEEK_CUR), 100);
    CHECK_ERR(fs_lseek(fd, -101, FS_SEEK_END), EINVAL);
    CHECK_ERR(fs_lseek(fd, -1, FS_SEEK_SET), EINVAL);
    CHECK_ERR(fs_lseek(fd, -101, FS_SEEK_CUR), EINVAL);
    CHECK_ERR(fs_lseek(fd, 0, 7), EINVAL);
    CHECK_ERR(fs_lseek(fd, MAXF + 1, FS_SEEK_SET), EINVAL);
    CHECK_EQ(fs_lseek(fd, 0, FS_SEEK_CUR), 100);

    CHECK_EQ(fs_lseek(fd, 10000, FS_SEEK_SET), 10000);
    CHECK_EQ(fs_read(fd, buf, sizeof buf), 0);
    CHECK_EQ(fs_write(fd, "end", 3), 3);
    expect_size(fd, 10003, 2);
    expect_pat(fd, 151, 0, 100);
    expect_zero(fd, 100, 9900);
    CHECK_EQ(fs_lseek(fd, 0, FS_SEEK_END), 10003);

    /* Each open has its own offset; pread and pwrite neither use nor move it. */
    int other = open_ok("s", FS_RDONLY);
    CHECK_EQ(fs_lseek(other, 0, FS_SEEK_CUR), 0);
    CHECK_EQ(fs_pread(other, buf, 10, 50), 10);
    CHECK_EQ(fs_lseek(other, 0, FS_SEEK_CUR), 0);
    CHECK_EQ(fs_pwrite(fd, "XY", 2, 0), 2);
    CHECK_EQ(fs_lseek(fd, 0, FS_SEEK_CUR), 10003);
    CHECK_EQ(fs_read(other, buf, 2), 2);
    CHECK(memcmp(buf, "XY", 2) == 0);
    CHECK_EQ(fs_lseek(other, 0, FS_SEEK_CUR), 2);
    CHECK_EQ(fs_lseek(fd, MAXF, FS_SEEK_SET), MAXF);
    CHECK_ERR(fs_lseek(fd, 1, FS_SEEK_CUR), EINVAL);
}

/* Cases over several mounts: setup, run and verify are separate mounts, and only the disk passes from
 * one to the next. */
static const char *const persist_final[] = {"a.dat", "b.dat", "c.dat", "d.dat"};

static void persist_setup(const struct app_opts *o)
{
    (void)o;
    int a = open_ok("a.dat", FS_RDWR | FS_CREAT);
    pwrite_pat(a, 171, 0, 100);
    int b = open_ok("b.dat", FS_RDWR | FS_CREAT);
    pwrite_pat(b, 172, 0, 5 * BLK + 17);
    int c = open_ok("c.dat", FS_RDWR | FS_CREAT);
    pwrite_pat(c, 173, 0, 1000);
    pwrite_pat(c, 173, 40000, 5000);
    CHECK_EQ(fs_close(a), 0);
    CHECK_EQ(fs_close(b), 0);
    CHECK_EQ(fs_close(c), 0);
}

static void persist_run(const struct app_opts *o)
{
    (void)o;
    int b = open_ok("b.dat", FS_RDWR);
    expect_pat(b, 172, 0, 5 * BLK + 17);
    pwrite_pat(b, 175, 2 * BLK, 100);
    CHECK_EQ(fs_close(b), 0);
    int a = open_ok("a.dat", FS_WRONLY | FS_CREAT);
    CHECK_EQ(fs_lseek(a, 0, FS_SEEK_END), 100);
    unsigned char tail[20];
    fill_pat(tail, sizeof tail, 171, 100);
    CHECK_EQ(fs_write(a, tail, sizeof tail), (long long)sizeof tail);
    CHECK_EQ(fs_close(a), 0);
    int c = open_ok("c.dat", FS_RDWR);
    pwrite_pat(c, 176, 20000, 10);
    CHECK_EQ(fs_close(c), 0);
    int d = open_ok("d.dat", FS_RDWR | FS_CREAT);
    pwrite_pat(d, 174, 0, BLK + 1);
    CHECK_EQ(fs_close(d), 0);
}

static void persist_verify(const struct app_opts *o)
{
    (void)o;
    expect_names(4, persist_final);
    int a = open_ok("a.dat", FS_RDONLY);
    expect_size(a, 120, 1);
    expect_pat(a, 171, 0, 120);
    int b = open_ok("b.dat", FS_RDONLY);
    expect_size(b, 5 * BLK + 17, 6);
    expect_pat(b, 172, 0, 2 * BLK);
    expect_pat(b, 175, 2 * BLK, 100);
    expect_pat(b, 172, 2 * BLK + 100, 3 * BLK + 17 - 100);
    int c = open_ok("c.dat", FS_RDONLY);
    expect_size(c, 45000, 4);
    expect_pat(c, 173, 0, 1000);
    expect_zero(c, 1000, 19000);
    expect_pat(c, 176, 20000, 10);
    expect_zero(c, 20010, 40000 - 20010);
    expect_pat(c, 173, 40000, 5000);
    int d = open_ok("d.dat", FS_RDONLY);
    expect_size(d, BLK + 1, 2);
    expect_pat(d, 174, 0, BLK + 1);
    CHECK_ERR(fs_open("e.dat", FS_RDONLY), ENOENT);
}

typedef void (*case_fn)(const struct app_opts *);

static const struct {
    const char *name;
    case_fn setup, run, verify;
} cases[] = {
    {"open_create", NULL, c_open_create, NULL},
    {"open_noent", NULL, c_open_noent, NULL},
    {"names", NULL, c_names, NULL},
    {"unlink_basic", NULL, c_unlink_basic, NULL},
    {"unlink_while_open", NULL, c_unlink_while_open, NULL},
    {"rw_offsets", NULL, c_rw_offsets, NULL},
    {"rw_edge", NULL, c_rw_edge, NULL},
    {"holes", NULL, c_holes, NULL},
    {"max_file", NULL, c_max_file, NULL},
    {"enospc_blocks", NULL, c_enospc_blocks, NULL},
    {"enospc_inodes", NULL, c_enospc_inodes, NULL},
    {"readdir_basic", NULL, c_readdir_basic, NULL},
    {"stat_basic", NULL, c_stat_basic, NULL},
    {"errors_badf", NULL, c_errors_badf, NULL},
    {"persist_remount", persist_setup, persist_run, persist_verify},
    {"seek", NULL, c_seek, NULL},
};

/* The case phases chose; each phase runs its function of that case. */
static unsigned chosen;

static void run_case(case_fn fn, const struct app_opts *o)
{
    if (setjmp(case_env) == 0) {
        fn(o);
    }
}

static void phase_setup(const struct app_opts *o)
{
    run_case(cases[chosen].setup, o);
}

static void phase_run(const struct app_opts *o)
{
    run_case(cases[chosen].run, o);
}

static void phase_verify(const struct app_opts *o)
{
    run_case(cases[chosen].verify, o);
}

static int phases(const struct app_opts *o, struct app_phases *p)
{
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        if (strcmp(cases[i].name, o->case_name) != 0) {
            continue;
        }
        chosen = i;
        p->setup = cases[i].setup ? phase_setup : NULL;
        p->run = phase_run;
        p->verify = cases[i].verify ? phase_verify : NULL;
        return 0;
    }
    fprintf(stderr, "seqtest: unknown case %s\ncases:", o->case_name);
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        fprintf(stderr, " %s", cases[i].name);
    }
    fputc('\n', stderr);
    return -1;
}

int main(int argc, char **argv)
{
    return app_main("seqtest", argc, argv, 1, phases);
}
