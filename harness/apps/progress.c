/*
 * progress CASE [flags]: progress and disk-contract cases, all in the run phase (the program has no
 * setup or verify).
 *
 * Gate cases create X (48 KB unless noted) and Y (8 KB), arm a gate on file block 5 of X and wait
 * until thread A's call on that block has stalled inside the disk. Thread B then runs its calls,
 * which must finish while A stays stalled:
 *   diff_file_read    A preads file block 5 of X; B preads all of Y
 *   diff_file_write   A pwrites file block 5 of X, which ends 100 bytes into that block, so the
 *                     write grows X; B creates Z, writes a block to it and closes it, then
 *                     unlinks Y (the unlink frees Y)
 *   diff_file_grow    as diff_file_write, but X ends at file block 5, so A's write takes a new
 *                     block, and the gate is on that block: A stalls in its zero fill
 *   diff_file_create  A preads file block 5 of X; B creates Z, writes a block to it and closes it,
 *                     then opens Y, unlinks it and closes it (the close frees Y)
 *   same_file_read    A preads file block 5 of X; B preads file block 0 of X
 * After the release A must finish too. Every wait is bounded by WAIT_MS, so a module in which B waits
 * for A's data I/O fails the case instead of hanging it. Once a bound leaves a worker inside its
 * call, that worker is never joined and the phase makes no further file-system call (the call in
 * progress may hold what any other needs): it ends with app_unjoined, within the bound.
 *
 * Contract cases run --threads threads, each on names of its own, --scale times:
 *   contract_inode_block  extending 64-byte pwrites, one file per thread created before the threads
 *                         start, after empty files that shift their inodes so that they share
 *                         inode-table blocks and straddle two of them, then one pwrite at
 *                         FS_MAX_FILE_SIZE (EFBIG)
 *   contract_create       a listing of the empty directory first, then a name of the longest
 *                         length created before the threads start and unlinked after they end; per
 *                         thread an open and an unlink of a name too long and of an invalid name,
 *                         an unlink of an absent name, and a file unlinked while open (a
 *                         zero-length pwrite and pread, a 64-byte write, then the close that frees
 *                         it), then per iteration an open of a fresh name without FS_CREAT
 *                         (ENOENT), its create, a 64-byte write, close and unlink (whose free runs
 *                         beside the other threads' writes), and an open of it again (ENOENT), then
 *                         a listing of the directory
 * They check every result here; the error paths run under the checkers too. Whether two requests to
 * one block were ever in flight together, at least one of them a write, is the violation count of
 * the run phase's statistics line.
 */
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "app.h"
#include "appio.h"
#include "fsctl.h"

#define BLK 4096
#define WAIT_MS 5000
#define X_SIZE (12 * BLK)
#define Y_SIZE (2 * BLK)
#define GATE_FBLOCK 5

enum { TAG_X = 1, TAG_Y, TAG_W, TAG_IB, TAG_CR };

/* Written before any worker starts and only read afterwards. */
static unsigned char xdata[X_SIZE], ydata[Y_SIZE], wdata[BLK];

/*
 * Guards every worker's done flag; cv (on CLOCK_MONOTONIC) is broadcast when a worker finishes. A
 * worker sets done after its last file-system call, so seeing it orders only what a join would.
 */
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv;

struct worker {
    const char *what;            /* the operation, for messages */
    int (*op)(struct worker *);  /* 0, or -1 after app_fail */
    int fd;
    unsigned char buf[Y_SIZE];
    pthread_t tid;
    int started;
    int seen;                    /* the main thread has seen done */
    int done;                    /* guarded by mu */
};

/* Stamped contents: writer w, seq, tag, unit positions as they land in the file. */
static void image(unsigned char *buf, size_t n, uint16_t w, uint32_t seq, uint32_t tag, uint64_t pos)
{
    stamp_fill(buf, (uint32_t)(n / STAMP_UNIT), w, seq, tag, pos);
}

static int check_read(const char *what, ssize_t got, const void *buf, const void *want, size_t n)
{
    char why[256];
    if (got < 0) {
        app_fail("%s failed: %s", what, strerror(errno));
        return -1;
    }
    if ((size_t)got != n) {
        app_fail("%s returned %zd bytes, expected %zu", what, got, n);
        return -1;
    }
    if (stamp_diff(buf, want, n, why, sizeof why) != 0) {
        app_fail("%s: %s", what, why);
        return -1;
    }
    return 0;
}

static int check_write(const char *what, ssize_t got, size_t n)
{
    if (got != (ssize_t)n) {
        app_fail("%s returned %zd (%s)", what, got, got < 0 ? strerror(errno) : "short");
        return -1;
    }
    return 0;
}

static int op_read_x5(struct worker *w)
{
    ssize_t got = fs_pread(w->fd, w->buf, BLK, (off_t)GATE_FBLOCK * BLK);
    return check_read(w->what, got, w->buf, xdata + GATE_FBLOCK * BLK, BLK);
}

static int op_write_x5(struct worker *w)
{
    ssize_t got = fs_pwrite(w->fd, xdata + GATE_FBLOCK * BLK, BLK, (off_t)GATE_FBLOCK * BLK);
    return check_write(w->what, got, BLK);
}

static int op_read_x0(struct worker *w)
{
    ssize_t got = fs_pread(w->fd, w->buf, BLK, 0);
    return check_read(w->what, got, w->buf, xdata, BLK);
}

static int op_read_y(struct worker *w)
{
    ssize_t got = fs_pread(w->fd, w->buf, Y_SIZE, 0);
    return check_read(w->what, got, w->buf, ydata, Y_SIZE);
}

/* Creates Z, writes one block to it and closes it. */
static int create_z(struct worker *w)
{
    int fd = fs_open("Z", FS_RDWR | FS_CREAT);
    if (fd < 0) {
        app_fail("%s: fs_open(\"Z\", FS_CREAT) failed: %s", w->what, strerror(errno));
        return -1;
    }
    ssize_t got = fs_write(fd, wdata, BLK);
    fs_close(fd);
    return check_write(w->what, got, BLK);
}

/* create_z, then an unlink of Y, which no one holds open: the unlink frees it. */
static int op_create_z_unlink_y(struct worker *w)
{
    if (create_z(w) != 0) {
        return -1;
    }
    if (fs_unlink("Y") != 0) {
        app_fail("%s: fs_unlink(\"Y\") failed: %s", w->what, strerror(errno));
        return -1;
    }
    return 0;
}

/* create_z, then an open, unlink and close of Y: the close frees it. */
static int op_create_z_drop_y(struct worker *w)
{
    if (create_z(w) != 0) {
        return -1;
    }
    int fd = fs_open("Y", FS_RDONLY);
    if (fd < 0) {
        app_fail("%s: fs_open(\"Y\") failed: %s", w->what, strerror(errno));
        return -1;
    }
    int r = fs_unlink("Y");
    int e = errno;
    fs_close(fd);
    if (r != 0) {
        app_fail("%s: fs_unlink(\"Y\") failed: %s", w->what, strerror(e));
        return -1;
    }
    return 0;
}

static void *worker_main(void *p)
{
    struct worker *w = p;
    w->op(w);
    pthread_mutex_lock(&mu);
    w->done = 1;
    pthread_cond_broadcast(&cv);
    pthread_mutex_unlock(&mu);
    return NULL;
}

static int start(struct worker *w)
{
    int r = pthread_create(&w->tid, NULL, worker_main, w);
    if (r != 0) {
        app_fail("cannot create a thread: %s", strerror(r));
        return -1;
    }
    w->started = 1;
    return 0;
}

/* Joins w if it was seen finished, else detaches it; closes its descriptor only when close_fd is set. */
static void settle(struct worker *w, int close_fd)
{
    if (w->started && w->seen) {
        pthread_join(w->tid, NULL);
    } else if (w->started) {
        pthread_detach(w->tid);
    }
    if (close_fd && w->fd >= 0) {
        fs_close(w->fd);
    }
}

/* Waits up to ms for w to finish; returns whether it has. */
static int wait_done(struct worker *w, unsigned ms)
{
    struct timespec dl;
    clock_gettime(CLOCK_MONOTONIC, &dl);
    dl.tv_sec += ms / 1000;
    dl.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (dl.tv_nsec >= 1000000000L) {
        dl.tv_sec++;
        dl.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&mu);
    while (!w->done) {
        if (pthread_cond_timedwait(&cv, &mu, &dl) == ETIMEDOUT) {
            break;
        }
    }
    w->seen = w->done;
    pthread_mutex_unlock(&mu);
    return w->seen;
}

static int make_file(const char *name, const void *data, size_t n)
{
    int fd = fs_open(name, FS_RDWR | FS_CREAT);
    if (fd < 0) {
        app_fail("fs_open(\"%s\", FS_CREAT) failed: %s", name, strerror(errno));
        return -1;
    }
    ssize_t got = fs_write(fd, data, n);
    fs_close(fd);
    if (got != (ssize_t)n) {
        app_fail("writing %zu bytes to %s returned %zd (%s)", n, name, got, got < 0 ? strerror(errno) : "short");
        return -1;
    }
    return 0;
}

static int open_ok(const char *name, int flags)
{
    int fd = fs_open(name, flags);
    if (fd < 0) {
        app_fail("fs_open(\"%s\") failed: %s", name, strerror(errno));
    }
    return fd;
}

/*
 * One gate case. A's call uses its descriptor of X, opened with aflags; B's uses its descriptor of
 * bfile, opened with bflags, or none when bfile is NULL. rule is the guarantee B's bounded finish
 * demonstrates.
 */
struct gate_spec {
    const char *awhat;
    int (*aop)(struct worker *);
    int aflags;
    const char *bwhat;
    int (*bop)(struct worker *);
    const char *bfile;
    int bflags;
    const char *rule;
    size_t xsize;                /* the size X is created with; 0 for X_SIZE */
    int grow;                    /* gate the block A's write takes, not file block 5 of X */
};

static void gate_case(const struct gate_spec *s)
{
    static struct worker a, b;
    int gate = -1, missed = 0, stuck;
    pthread_condattr_t ca;

    if (pthread_condattr_init(&ca) != 0 || pthread_condattr_setclock(&ca, CLOCK_MONOTONIC) != 0 ||
        pthread_cond_init(&cv, &ca) != 0) {
        app_fail("cannot initialise a condition variable");
        return;
    }
    pthread_condattr_destroy(&ca);
    image(xdata, X_SIZE, 0, 1, TAG_X, 0);
    image(ydata, Y_SIZE, 1, 1, TAG_Y, 0);
    image(wdata, BLK, 2, 1, TAG_W, 0);
    a = (struct worker){.what = s->awhat, .op = s->aop, .fd = -1};
    b = (struct worker){.what = s->bwhat, .op = s->bop, .fd = -1};
    if (make_file("X", xdata, s->xsize ? s->xsize : X_SIZE) != 0 ||
        make_file("Y", ydata, Y_SIZE) != 0) {
        return;
    }
    if ((a.fd = open_ok("X", s->aflags)) < 0 || (s->bfile && (b.fd = open_ok(s->bfile, s->bflags)) < 0)) {
        goto out;
    }

    gate = s->grow ? fsctl_gate_arm_next_block() : fsctl_gate_arm("X", GATE_FBLOCK);
    if (gate < 0) {
        app_fail("arming the gate failed: %s", strerror(errno));
        goto out;
    }
    if (start(&a) != 0) {
        fsctl_gate_release(gate);
        goto out;
    }
    /* Once a bound is missed, A is still stalled and B inside its call: neither is waited for again. */
    if (fsctl_gate_wait_stalled(gate, WAIT_MS) != 0) {
        app_fail("%s did not reach the disk within %d s (fsctl_gate_wait_stalled: %s)", a.what, WAIT_MS / 1000,
                 strerror(errno));
    } else if (start(&b) == 0) {
        if (!wait_done(&b, WAIT_MS)) {
            app_fail("%s did not finish within %d s while %s was stalled inside the disk: %s", b.what,
                     WAIT_MS / 1000, a.what, s->rule);
            missed = 1;
        } else if (wait_done(&a, 0)) {
            app_fail("%s finished while the gate still held it", a.what);
        }
    }
    if (fsctl_gate_release(gate) != 0) {
        app_fail("fsctl_gate_release failed: %s", strerror(errno));
    }
    if (!missed && !wait_done(&a, WAIT_MS)) {
        app_fail("%s did not finish within %d s after the gate was released", a.what, WAIT_MS / 1000);
    }

out:
    stuck = (a.started && !a.seen) || (b.started && !b.seen);
    settle(&a, !stuck);
    settle(&b, !stuck);
    if (stuck) {
        app_unjoined();
    }
}

static const char *const RULE_DIFF =
    "an operation on one file must not wait for the data I/O of an operation on another file";

static void case_diff_file_read(const struct app_opts *o)
{
    (void)o;
    gate_case(&(struct gate_spec){
        .awhat = "A's pread of file block 5 of X", .aop = op_read_x5, .aflags = FS_RDONLY,
        .bwhat = "B's pread of all of Y", .bop = op_read_y, .bfile = "Y", .bflags = FS_RDONLY,
        .rule = RULE_DIFF});
}

/* After a gate case whose B ran create_z: Z holds exactly B's block. */
static void check_z(void)
{
    if (app_failed()) {
        return;
    }
    int fd = open_ok("Z", FS_RDONLY);
    if (fd < 0) {
        return;
    }
    unsigned char buf[BLK + 1];
    check_read("reading Z back", pread_full(fd, buf, sizeof buf, 0), buf, wdata, BLK);
    fs_close(fd);
}

static void case_diff_file_write(const struct app_opts *o)
{
    (void)o;
    gate_case(&(struct gate_spec){
        .awhat = "A's pwrite of file block 5 of X (a write that grows X)", .aop = op_write_x5,
        .aflags = FS_RDWR, .xsize = GATE_FBLOCK * BLK + 100,
        .bwhat = "B's create of Z, write of a block to it and close, then unlink of Y",
        .bop = op_create_z_unlink_y, .rule = RULE_DIFF});
    check_z();
}

static void case_diff_file_grow(const struct app_opts *o)
{
    (void)o;
    gate_case(&(struct gate_spec){
        .awhat = "A's pwrite of file block 5 of X (a write that takes a new block)",
        .aop = op_write_x5, .aflags = FS_RDWR, .xsize = GATE_FBLOCK * BLK, .grow = 1,
        .bwhat = "B's create of Z, write of a block to it and close, then unlink of Y",
        .bop = op_create_z_unlink_y,
        .rule = "an operation on one file must not wait for the data I/O of an operation on "
                "another file, the zero fill of a block the other file takes included"});
    check_z();
}

static void case_diff_file_create(const struct app_opts *o)
{
    (void)o;
    gate_case(&(struct gate_spec){
        .awhat = "A's pread of file block 5 of X", .aop = op_read_x5, .aflags = FS_RDONLY,
        .bwhat = "B's create of Z, write of a block to it and close, then open, unlink and "
                 "close of Y",
        .bop = op_create_z_drop_y,
        .rule = "a create, an unlink or a close must not wait for the data I/O of an operation on "
                "another file"});
    check_z();
}

static void case_same_file_read(const struct app_opts *o)
{
    (void)o;
    gate_case(&(struct gate_spec){
        .awhat = "A's pread of file block 5 of X", .aop = op_read_x5, .aflags = FS_RDONLY,
        .bwhat = "B's pread of file block 0 of X", .bop = op_read_x0, .bfile = "X", .bflags = FS_RDONLY,
        .rule = "a read must not wait for another read's data I/O on the same file"});
}

struct cworker {
    const struct app_opts *o;
    unsigned t;
};

/*
 * Requires the file behind fd to hold exactly n records of rec bytes, record i stamped by writer w
 * with seq i at offset i * rec.
 */
static void expect_records(int fd, const char *name, unsigned w, uint32_t tag, size_t rec, unsigned n)
{
    size_t size = rec * n;
    struct fs_stat st;
    char why[256];

    if (app_fstat(fd, &st) != 0) {
        app_fail("thread %u: fs_fstat of %s failed: %s", w, name, strerror(errno));
        return;
    }
    if (st.size != size) {
        app_fail("thread %u: %s has size %llu after %u writes of %zu bytes, expected %zu", w, name,
                 (unsigned long long)st.size, n, rec, size);
        return;
    }
    unsigned char *got = malloc(size + 1), *want = malloc(size);
    if (!got || !want) {
        app_fail("out of memory");
        goto out;
    }
    for (unsigned i = 0; i < n; i++) {
        image(want + (size_t)i * rec, rec, (uint16_t)w, i, tag, (uint64_t)i * rec);
    }
    ssize_t r = pread_full(fd, got, size + 1, 0);
    if (r != (ssize_t)size) {
        app_fail("thread %u: reading %s back returned %zd (%s), expected %zu", w, name, r,
                 r < 0 ? strerror(errno) : "wrong length", size);
    } else if (stamp_diff(got, want, size, why, sizeof why) != 0) {
        app_fail("thread %u: %s: %s", w, name, why);
    }
out:
    free(got);
    free(want);
}

static void *inode_block_worker(void *p)
{
    struct cworker *a = p;
    unsigned w = a->t, n = a->o->scale;
    char name[FS_NAME_MAX + 1];
    unsigned char rec[2 * STAMP_UNIT];

    snprintf(name, sizeof name, "ib-%u", w);
    int fd = fs_open(name, FS_RDWR);
    if (fd < 0) {
        app_fail("thread %u: fs_open(\"%s\") failed: %s", w, name, strerror(errno));
        return NULL;
    }
    for (unsigned i = 0; i < n; i++) {
        image(rec, sizeof rec, (uint16_t)w, i, TAG_IB, (uint64_t)i * sizeof rec);
        ssize_t r = fs_pwrite(fd, rec, sizeof rec, (off_t)(i * sizeof rec));
        if (r != (ssize_t)sizeof rec) {
            app_fail("thread %u: pwrite %u of %s returned %zd (%s)", w, i, name, r, r < 0 ? strerror(errno) : "short");
            fs_close(fd);
            return NULL;
        }
    }
    errno = 0;
    ssize_t r = fs_pwrite(fd, rec, sizeof rec, (off_t)FS_MAX_FILE_SIZE);
    if (r != -1 || errno != EFBIG) {
        app_fail("thread %u: pwrite at FS_MAX_FILE_SIZE of %s returned %zd (%s), expected EFBIG", w,
                 name, r, strerror(errno));
    }
    expect_records(fd, name, w, TAG_IB, sizeof rec, n);
    fs_close(fd);
    return NULL;
}

/* Requires r to be -1 with errno e; errno holds what the call left. */
static int expect_err(unsigned w, const char *what, long r, int e)
{
    if (r != -1 || errno != e) {
        app_fail("thread %u: %s returned %ld (%s), expected -1 with %s", w, what, r,
                 strerror(errno), strerror(e));
        return -1;
    }
    return 0;
}

/* Creates name, unlinks it while open, writes and reads zero bytes, writes rec and closes it: the
 * close frees the file. Returns -1 after a failure. */
static int unlink_while_open(unsigned w, const char *name, const unsigned char *rec, size_t n)
{
    unsigned char none[1];
    const char *bad = NULL;
    int fd = fs_open(name, FS_RDWR | FS_CREAT);

    if (fd < 0) {
        app_fail("thread %u: fs_open(\"%s\", FS_CREAT) failed: %s", w, name, strerror(errno));
        return -1;
    }
    if (fs_unlink(name) != 0) {
        bad = "fs_unlink while open";
    } else if (fs_pwrite(fd, rec, 0, 0) != 0 || fs_pread(fd, none, 0, 0) != 0) {
        bad = "a zero-length fs_pwrite or fs_pread";
    } else if (fs_pwrite(fd, rec, n, 0) != (ssize_t)n) {
        bad = "fs_pwrite";
    }
    if (bad) {
        app_fail("thread %u: %s of %s failed: %s", w, bad, name, strerror(errno));
    }
    fs_close(fd);
    return bad ? -1 : 0;
}

static void *create_worker(void *p)
{
    struct cworker *a = p;
    unsigned w = a->t, n = a->o->scale;
    char name[FS_NAME_MAX + 1], longer[FS_NAME_MAX + 2];
    unsigned char rec[2 * STAMP_UNIT];
    struct fs_stat st;

    memset(longer, 'L', FS_NAME_MAX + 1);
    longer[FS_NAME_MAX + 1] = '\0';
    if (expect_err(w, "fs_open of a 28-byte name", fs_open(longer, FS_RDWR | FS_CREAT), ENAMETOOLONG) ||
        expect_err(w, "fs_open(\"a/b\")", fs_open("a/b", FS_RDWR | FS_CREAT), EINVAL) ||
        expect_err(w, "fs_unlink of a 28-byte name", fs_unlink(longer), ENAMETOOLONG) ||
        expect_err(w, "fs_unlink(\"..\")", fs_unlink(".."), EINVAL)) {
        return NULL;
    }
    snprintf(name, sizeof name, "uo-%u", w);
    image(rec, sizeof rec, (uint16_t)w, n, TAG_CR, 0);
    if (expect_err(w, "fs_unlink of a name not yet created", fs_unlink(name), ENOENT) ||
        unlink_while_open(w, name, rec, sizeof rec)) {
        return NULL;
    }
    for (unsigned i = 0; i < n; i++) {
        snprintf(name, sizeof name, "cr-%u-%u", w, i);
        if (expect_err(w, "fs_open of a name not yet created", fs_open(name, FS_RDWR), ENOENT)) {
            return NULL;
        }
        int fd = fs_open(name, FS_RDWR | FS_CREAT);
        if (fd < 0) {
            app_fail("thread %u: fs_open(\"%s\", FS_CREAT) failed: %s", w, name, strerror(errno));
            return NULL;
        }
        if (app_fstat(fd, &st) != 0 || st.size != 0) {
            app_fail("thread %u: the new %s is not empty, or fs_fstat failed", w, name);
        }
        image(rec, sizeof rec, (uint16_t)w, i, TAG_CR, 0);
        ssize_t r = fs_pwrite(fd, rec, sizeof rec, 0);
        if (r != (ssize_t)sizeof rec) {
            app_fail("thread %u: pwrite of %s returned %zd (%s)", w, name, r,
                     r < 0 ? strerror(errno) : "short");
        }
        fs_close(fd);
        if (fs_unlink(name) != 0) {
            app_fail("thread %u: fs_unlink(\"%s\") failed: %s", w, name, strerror(errno));
            return NULL;
        }
        if (expect_err(w, "fs_open of a name just unlinked", fs_open(name, FS_RDWR), ENOENT)) {
            return NULL;
        }
    }
    struct dirlist d;
    if (dir_list(&d) != 0) {
        app_fail("thread %u: fs_readdir failed: %s", w, strerror(errno));
        return NULL;
    }
    dir_free(&d);
    return NULL;
}

static void contract(const struct app_opts *o, void *(*fn)(void *))
{
    struct cworker *args = calloc(o->threads, sizeof *args);
    if (!args) {
        app_fail("out of memory");
        return;
    }
    for (unsigned t = 0; t < o->threads; t++) {
        args[t].o = o;
        args[t].t = t;
    }
    app_threads(o->threads, fn, args, sizeof *args);
    free(args);
}

static void case_contract_inode_block(const struct app_opts *o)
{
    /* Inodes 3-15 share the first inode-table block. Files created first and kept leave room there
     * for half the threads' files, so the threads' records straddle two table blocks. */
    unsigned pads = o->threads / 2 < 13 ? 13 - o->threads / 2 : 0;
    for (unsigned p = 0; p < pads; p++) {
        char name[FS_NAME_MAX + 1];
        snprintf(name, sizeof name, "ib-pad-%u", p);
        int fd = open_ok(name, FS_RDWR | FS_CREAT);
        if (fd < 0) {
            return;
        }
        if (fs_close(fd) != 0) {
            app_fail("fs_close of \"%s\" failed: %s", name, strerror(errno));
            return;
        }
    }
    for (unsigned t = 0; t < o->threads; t++) {
        char name[FS_NAME_MAX + 1];
        snprintf(name, sizeof name, "ib-%u", t);
        int fd = open_ok(name, FS_RDWR | FS_CREAT);
        if (fd < 0) {
            return;
        }
        fs_close(fd);
    }
    contract(o, inode_block_worker);
}

static void expect_empty_dir(const char *when)
{
    struct dirlist d;
    if (dir_list(&d) != 0) {
        app_fail("fs_readdir failed: %s", strerror(errno));
        return;
    }
    if (d.n > 0) {
        app_fail("the directory lists \"%s\" %s", d.names[0], when);
    }
    dir_free(&d);
}

#define KEEP_NAME "kept-through-the-whole-run!" /* the longest name: 27 bytes */

/*
 * The threads' calls on names of their own, among them unlinks of absent names, must leave every
 * other name in place: KEEP_NAME must still be there to unlink at the end. Every created name was
 * unlinked, so the directory lists nothing at the end either.
 */
static void case_contract_create(const struct app_opts *o)
{
    expect_empty_dir("before any create");
    if (app_failed()) {
        return;
    }
    int fd = open_ok(KEEP_NAME, FS_RDWR | FS_CREAT);
    if (fd < 0) {
        return;
    }
    if (fs_close(fd) != 0) {
        app_fail("fs_close of \"%s\" failed: %s", KEEP_NAME, strerror(errno));
        return;
    }
    contract(o, create_worker);
    if (app_failed()) {
        return;
    }
    if (fs_unlink(KEEP_NAME) != 0) {
        app_fail("fs_unlink(\"%s\") of the name created before the threads failed: %s", KEEP_NAME,
                 strerror(errno));
        return;
    }
    expect_empty_dir("after every created name was unlinked");
}

static const struct {
    const char *name;
    void (*fn)(const struct app_opts *);
} cases[] = {
    { "diff_file_read", case_diff_file_read },
    { "diff_file_write", case_diff_file_write },
    { "diff_file_grow", case_diff_file_grow },
    { "diff_file_create", case_diff_file_create },
    { "same_file_read", case_same_file_read },
    { "contract_inode_block", case_contract_inode_block },
    { "contract_create", case_contract_create },
};

static int phases(const struct app_opts *o, struct app_phases *p)
{
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        if (strcmp(cases[i].name, o->case_name) == 0) {
            p->run = cases[i].fn;
            return 0;
        }
    }
    fprintf(stderr, "progress: unknown case %s\ncases:", o->case_name);
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        fprintf(stderr, " %s", cases[i].name);
    }
    fputc('\n', stderr);
    return -1;
}

int main(int argc, char **argv)
{
    return app_main("progress", argc, argv, 1, phases);
}
