#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "fakes/fake_inode.h"
#include "test_disk.h"
#include "test_main.h"
#include "fs.h"

#define BS      VSFS_BLOCK_SIZE
#define NAMESZ  (VSFS_NAME_MAX + 1)
#define NFILES  (VSFS_NINODES - VSFS_ROOT_INUM - 1)
/* Inode-layer latency in the concurrent tests: it widens the windows a missing lock leaves open. */
#define LAT_US  20

struct env {
    vdisk_t *d;
    vsfs_t *fs;
};

static void env_setup(struct env *e)
{
    e->d = test_disk(VSFS_NBLOCKS);
    e->fs = NULL;
    CHECK(vsfs_format(e->d, VSFS_NINODES) == 0);
    CHECK(vsfs_mount(e->d, &e->fs) == 0);
    if (!e->fs) {
        test_stop();
    }
}

/*
 * The mount is left in place when a test ends (each test runs in a process of its own) and stays
 * reachable, so a leak checker reports only what it lost.
 */
static vsfs_t *volatile kept;

/* Whether dir, every rw and ref_mu are free: a call that returned holding one blocks its next
 * taker. */
static int fs_locks_free(struct env *e)
{
    int ok = 1;
    if (pthread_rwlock_trywrlock(&e->fs->dir) == 0) {
        pthread_rwlock_unlock(&e->fs->dir);
    } else {
        ok = 0;
    }
    if (pthread_mutex_trylock(&e->fs->ref_mu) == 0) {
        pthread_mutex_unlock(&e->fs->ref_mu);
    } else {
        ok = 0;
    }
    for (uint32_t i = 0; i < VSFS_NINODES; ++i) {
        if (pthread_rwlock_trywrlock(&e->fs->rw[i]) == 0) {
            pthread_rwlock_unlock(&e->fs->rw[i]);
        } else {
            ok = 0;
        }
    }
    return ok;
}

/* Every test ends here with no call in progress, so no lock may be held. */
static void env_teardown(struct env *e)
{
    CHECK(fs_locks_free(e));
    kept = e->fs;
    vdisk_close(e->d);
}

/* Leaves nonzero bytes in the stack below the caller, where the next call's locals will lie. */
static void __attribute__((noinline)) dirty_stack(void)
{
    volatile uint8_t junk[2 * BS];
    for (size_t i = 0; i < sizeof junk; ++i) {
        junk[i] = 0xA5;
    }
}

/* Main thread only: a failed open ends the test. */
static uint32_t open_ok(struct env *e, const char *name, int create)
{
    uint32_t ino = 0;
    int rc = vsfs_open(e->fs, name, create, &ino);
    CHECK(rc == 0);
    if (rc != 0) {
        fprintf(stderr, "vsfs_open(\"%s\", %d) = %d\n", name, create, rc);
        test_stop();
    }
    CHECK(ino > VSFS_ROOT_INUM && ino < VSFS_NINODES);
    return ino;
}

/* The record of ino as the fake inode layer holds it, read without the fs layer's code. */
static struct vsfs_inode rec_of(struct env *e, uint32_t ino)
{
    struct vsfs_inode r;
    memset(&r, 0, sizeof r);
    CHECK(inode_read(e->fs->it, ino, &r) == 0);
    return r;
}

static void fill(uint8_t *buf, size_t n, uint64_t off)
{
    for (size_t i = 0; i < n; ++i) {
        buf[i] = (uint8_t)((off + i) % 251 + 1);
    }
}

/*
 * The names of the root directory's entries, read through the fake inode layer (not vsfs_readdir)
 * into names[0 .. max). The directory must fit in one block and every name must be NUL-terminated
 * within NAMESZ bytes; more than max names fails the test.
 */
static size_t list_names(struct env *e, char (*names)[NAMESZ], size_t max)
{
    struct vsfs_dirent ents[BS / sizeof(struct vsfs_dirent)];
    struct vsfs_inode root = rec_of(e, VSFS_ROOT_INUM);
    size_t n = 0;

    CHECK(root.size <= BS && root.size % sizeof ents[0] == 0);
    ssize_t got = inode_pread(e->fs->it, VSFS_ROOT_INUM, ents, sizeof ents, 0);
    for (size_t k = 0; got > 0 && k < (size_t)got / sizeof ents[0]; ++k) {
        if (ents[k].inum == 0) {
            continue;
        }
        CHECK(memchr(ents[k].name, '\0', NAMESZ) != NULL);
        CHECK(n < max);
        if (n >= max) {
            break;
        }
        memcpy(names[n], ents[k].name, NAMESZ);
        names[n++][VSFS_NAME_MAX] = '\0';
    }
    return n;
}

static size_t count_name(char (*names)[NAMESZ], size_t n, const char *name)
{
    size_t c = 0;
    for (size_t i = 0; i < n; ++i) {
        c += strcmp(names[i], name) == 0;
    }
    return c;
}

static int dir_empty(struct env *e)
{
    static char names[BS / sizeof(struct vsfs_dirent)][NAMESZ];
    return list_names(e, names, BS / sizeof(struct vsfs_dirent)) == 0;
}

static int start_threads(pthread_t *th, int n, void *(*fn)(void *), void *args, size_t arg_size)
{
    int started = 0;
    while (started < n) {
        int rc = pthread_create(&th[started], NULL, fn, (char *)args + (size_t)started * arg_size);
        CHECK(rc == 0);
        if (rc != 0) {
            break;
        }
        ++started;
    }
    return started;
}

static void join_threads(pthread_t *th, int n)
{
    for (int t = 0; t < n; ++t) {
        pthread_join(th[t], NULL);
    }
}

static void open_create_lookup(void)
{
    struct env e;
    env_setup(&e);
    dirty_stack();
    uint32_t a = open_ok(&e, "alpha", 1);
    CHECK(open_ok(&e, "alpha", 0) == a);
    CHECK(open_ok(&e, "alpha", 1) == a);
    dirty_stack();
    uint32_t b = open_ok(&e, "beta", 1);
    CHECK(b != a);
    CHECK(open_ok(&e, "beta", 0) == b);

    /* Each entry's name is padded with NULs to its full width. */
    struct vsfs_inode root = rec_of(&e, VSFS_ROOT_INUM);
    CHECK(root.type == 2 && root.size % sizeof(struct vsfs_dirent) == 0 && root.size <= BS);
    struct vsfs_dirent ents[BS / sizeof(struct vsfs_dirent)];
    ssize_t got = inode_pread(e.fs->it, VSFS_ROOT_INUM, ents, sizeof ents, 0);
    CHECK(got == (ssize_t)root.size);
    for (size_t k = 0; got > 0 && k < (size_t)got / sizeof ents[0]; ++k) {
        if (ents[k].inum == 0) {
            continue;
        }
        size_t len = strnlen(ents[k].name, sizeof ents[k].name);
        CHECK(len < sizeof ents[k].name);
        for (size_t i = len; i < sizeof ents[k].name; ++i) {
            CHECK(ents[k].name[i] == '\0');
        }
    }

    struct vsfs_inode st = rec_of(&e, a);
    CHECK(st.type == 1 && st.size == 0 && st.blocks == 0);
    char names[4][NAMESZ];
    size_t n = list_names(&e, names, 4);
    CHECK(n == 2 && count_name(names, n, "alpha") == 1 && count_name(names, n, "beta") == 1);
    env_teardown(&e);
}

static void open_noent(void)
{
    struct env e;
    env_setup(&e);
    uint32_t x = 0;
    CHECK(vsfs_open(e.fs, "alpha", 0, &x) == -ENOENT);
    CHECK(fs_locks_free(&e));
    CHECK(dir_empty(&e));
    uint32_t a = open_ok(&e, "alpha", 1);
    const char *absent[] = {"gamma", "alph", "alphaa", "Alpha", "a"};
    for (size_t i = 0; i < sizeof absent / sizeof absent[0]; ++i) {
        CHECK(vsfs_open(e.fs, absent[i], 0, &x) == -ENOENT);
        CHECK(fs_locks_free(&e));
    }
    CHECK(open_ok(&e, "alpha", 0) == a);
    char names[4][NAMESZ];
    size_t n = list_names(&e, names, 4);
    CHECK(n == 1 && count_name(names, n, "alpha") == 1);
    env_teardown(&e);
}

static void name_too_long(void)
{
    struct env e;
    env_setup(&e);
    char n27[VSFS_NAME_MAX + 1], n28[VSFS_NAME_MAX + 2], n100[101];
    memset(n27, 'a', VSFS_NAME_MAX);
    n27[VSFS_NAME_MAX] = '\0';
    memset(n28, 'a', VSFS_NAME_MAX + 1);
    n28[VSFS_NAME_MAX + 1] = '\0';
    memset(n100, 'c', 100);
    n100[100] = '\0';

    uint32_t x = 0;
    CHECK(vsfs_open(e.fs, n28, 1, &x) == -ENAMETOOLONG);
    CHECK(fs_locks_free(&e));
    CHECK(vsfs_open(e.fs, n28, 0, &x) == -ENAMETOOLONG);
    CHECK(fs_locks_free(&e));
    CHECK(vsfs_open(e.fs, n100, 1, &x) == -ENAMETOOLONG);
    CHECK(fs_locks_free(&e));
    CHECK(dir_empty(&e));
    uint32_t i27 = open_ok(&e, n27, 1);
    CHECK(open_ok(&e, n27, 0) == i27);
    CHECK(vsfs_open(e.fs, n28, 0, &x) == -ENAMETOOLONG);
    char names[4][NAMESZ];
    size_t n = list_names(&e, names, 4);
    CHECK(n == 1 && count_name(names, n, n27) == 1);
    env_teardown(&e);
}

static void name_invalid(void)
{
    struct env e;
    env_setup(&e);
    uint32_t x = 0;
    const char *invalid[] = {"", ".", "..", "a/b", "/", "ab/"};
    for (size_t i = 0; i < sizeof invalid / sizeof invalid[0]; ++i) {
        CHECK(vsfs_open(e.fs, invalid[i], 1, &x) == -EINVAL);
        CHECK(fs_locks_free(&e));
        CHECK(vsfs_open(e.fs, invalid[i], 0, &x) == -EINVAL);
        CHECK(fs_locks_free(&e));
    }
    CHECK(dir_empty(&e));

    const char *valid[] = {"sp ace", "\xc3\xa9", "...", ".a"};
    uint32_t vi[4];
    for (size_t i = 0; i < 4; ++i) {
        vi[i] = open_ok(&e, valid[i], 1);
        CHECK(open_ok(&e, valid[i], 0) == vi[i]);
    }
    char names[8][NAMESZ];
    size_t n = list_names(&e, names, 8);
    CHECK(n == 4);
    for (size_t i = 0; i < 4; ++i) {
        CHECK(count_name(names, n, valid[i]) == 1);
    }
    env_teardown(&e);
}

static void read_write(void)
{
    struct env e;
    env_setup(&e);
    enum { N = 9000 };
    uint8_t w[N], got[N + 100];
    fill(w, N, 0);
    uint32_t a = open_ok(&e, "a", 1), b = open_ok(&e, "b", 1);
    CHECK(vsfs_read(e.fs, a, got, 10, 0) == 0);
    CHECK(vsfs_write(e.fs, a, w, N, 0) == N);
    CHECK(vsfs_write(e.fs, b, w, 10, 5000) == 10);
    struct vsfs_inode st = rec_of(&e, a);
    CHECK(st.size == N && st.blocks == 3);
    st = rec_of(&e, b);
    CHECK(st.size == 5010 && st.blocks == 1);

    memset(got, 0xEE, sizeof got);
    CHECK(vsfs_read(e.fs, a, got, N + 100, 0) == N);
    CHECK(memcmp(got, w, N) == 0);
    memset(got, 0xEE, sizeof got);
    CHECK(vsfs_read(e.fs, a, got, 1000, 4000) == 1000);
    CHECK(memcmp(got, w + 4000, 1000) == 0);
    CHECK(vsfs_read(e.fs, a, got, 100, N - 7) == 7);
    CHECK(memcmp(got, w + N - 7, 7) == 0);
    CHECK(vsfs_read(e.fs, a, got, 100, N) == 0);
    CHECK(vsfs_read(e.fs, a, got, 100, 3 * N) == 0);

    memset(got, 0xEE, sizeof got);
    CHECK(vsfs_read(e.fs, b, got, 5010, 0) == 5010);
    for (size_t i = 0; i < 5000; ++i) {
        CHECK(got[i] == 0);
        if (got[i] != 0) {
            break;
        }
    }
    CHECK(memcmp(got + 5000, w, 10) == 0);
    env_teardown(&e);
}

static void write_limits(void)
{
    struct env e;
    env_setup(&e);
    const uint64_t max = VSFS_MAX_FILE_SIZE;
    uint8_t w[100], got[100];
    fill(w, sizeof w, 0);
    uint32_t a = open_ok(&e, "a", 1);
    CHECK(vsfs_write(e.fs, a, w, 0, 0) == 0);
    CHECK(fs_locks_free(&e));
    CHECK(vsfs_write(e.fs, a, w, 0, max) == 0);
    CHECK(vsfs_read(e.fs, a, got, 0, 0) == 0);
    CHECK(rec_of(&e, a).size == 0);
    CHECK(vsfs_write(e.fs, a, w, 1, max) == -EFBIG);
    CHECK(fs_locks_free(&e));
    CHECK(vsfs_write(e.fs, a, w, 10, max + BS) == -EFBIG);
    CHECK(fs_locks_free(&e));
    CHECK(rec_of(&e, a).size == 0);
    CHECK(vsfs_write(e.fs, a, w, 100, max - 30) == 30);
    CHECK(rec_of(&e, a).size == max);
    memset(got, 0xEE, sizeof got);
    CHECK(vsfs_read(e.fs, a, got, 100, max - 30) == 30);
    CHECK(memcmp(got, w, 30) == 0);
    CHECK(vsfs_read(e.fs, a, got, 100, max) == 0);
    env_teardown(&e);
}

/* A file made through the fake inode layer alone: n bytes at off. */
static uint32_t fake_file(struct env *e, size_t n, uint64_t off)
{
    uint8_t buf[BS];
    uint32_t ino = 0;
    CHECK(inode_alloc(e->fs->it, 1, &ino) == 0);
    fill(buf, sizeof buf, off);
    for (size_t done = 0; done < n;) {
        size_t m = n - done < sizeof buf ? n - done : sizeof buf;
        CHECK(inode_pwrite(e->fs->it, ino, buf, m, off + done) == (ssize_t)m);
        done += m;
    }
    return ino;
}

/* vsfs_stat reports what the record of a file and of the root holds. */
static void stat_reports(void)
{
    struct env e;
    env_setup(&e);
    uint32_t a = fake_file(&e, 100, 5 * BS), b = fake_file(&e, 0, 0);
    uint32_t c = fake_file(&e, 2 * BS + 1, 0);
    struct vsfs_dirent de = {.inum = a, .name = "a"};
    CHECK(inode_pwrite(e.fs->it, VSFS_ROOT_INUM, &de, sizeof de, sizeof de) == (ssize_t)sizeof de);

    struct vsfs_stat st;
    const struct { uint32_t ino; uint16_t type; uint64_t size; uint32_t blocks; } want[] = {
        {a, 1, 5 * BS + 100, 1}, {b, 1, 0, 0}, {c, 1, 2 * BS + 1, 3},
        {VSFS_ROOT_INUM, 2, 2 * sizeof de, 1},
    };
    for (size_t i = 0; i < sizeof want / sizeof want[0]; ++i) {
        memset(&st, 0xEE, sizeof st);
        CHECK(vsfs_stat(e.fs, want[i].ino, &st) == 0);
        CHECK(st.ino == want[i].ino && st.type == want[i].type);
        CHECK(st.size == want[i].size && st.blocks == want[i].blocks);
        CHECK(fs_locks_free(&e));
    }
    env_teardown(&e);
}

#define RD_SLOTS 10

/* vsfs_readdir returns the names in slot order, each once, skipping empty slots; the cursor is a
 * slot index. */
static void readdir_lists(void)
{
    struct env e;
    env_setup(&e);
    char name[NAMESZ];
    uint32_t cur = 0;
    CHECK(vsfs_readdir(e.fs, &cur, name) == 0);
    CHECK(fs_locks_free(&e));

    static const int empty[RD_SLOTS] = {1, 0, 0, 0, 1, 1, 0, 0, 0, 1};
    struct vsfs_dirent ents[RD_SLOTS];
    memset(ents, 0, sizeof ents);
    for (int k = 0; k < RD_SLOTS; ++k) {
        if (!empty[k]) {
            ents[k].inum = fake_file(&e, 0, 0);
            snprintf(ents[k].name, sizeof ents[k].name, "n%d", k);
        }
    }
    memset(ents[2].name, 'w', VSFS_NAME_MAX);
    ents[2].name[VSFS_NAME_MAX] = '\0';
    CHECK(inode_pwrite(e.fs->it, VSFS_ROOT_INUM, ents, sizeof ents, 0) == (ssize_t)sizeof ents);

    uint32_t bad = 0;
    for (int pass = 0; pass < 2; ++pass) {
        cur = 0;
        for (int k = 0; k < RD_SLOTS; ++k) {
            if (empty[k]) {
                continue;
            }
            memset(name, 0x7F, sizeof name);
            bad += vsfs_readdir(e.fs, &cur, name) != 1;
            bad += cur != (uint32_t)k + 1 || memchr(name, '\0', NAMESZ) == NULL ||
                   strcmp(name, ents[k].name) != 0;
        }
        bad += vsfs_readdir(e.fs, &cur, name) != 0;
    }
    cur = 3;
    bad += vsfs_readdir(e.fs, &cur, name) != 1 || memchr(name, '\0', NAMESZ) == NULL ||
           strcmp(name, "n3") != 0 || cur != 4;
    cur = RD_SLOTS - 1;
    bad += vsfs_readdir(e.fs, &cur, name) != 0;
    cur = 1000;
    bad += vsfs_readdir(e.fs, &cur, name) != 0;
    CHECK(bad == 0);
    env_teardown(&e);
}

/* An unlink of a file no one has open removes the name and frees the file at once; a later create
 * reuses the empty slot. */
static void unlink_basic(void)
{
    struct env e;
    env_setup(&e);
    uint32_t a = open_ok(&e, "alpha", 1), b = open_ok(&e, "beta", 1), x = 0;
    uint8_t w[100];
    fill(w, sizeof w, 0);
    CHECK(inode_pwrite(e.fs->it, a, w, sizeof w, 5 * BS) == (ssize_t)sizeof w);
    CHECK(vsfs_close(e.fs, a) == 0 && vsfs_close(e.fs, b) == 0);
    CHECK(fs_locks_free(&e));
    CHECK(fake_inode_free_calls(a) == 0);
    uint32_t dir_size = rec_of(&e, VSFS_ROOT_INUM).size;

    CHECK(vsfs_unlink(e.fs, "alpha") == 0);
    CHECK(fs_locks_free(&e));
    CHECK(fake_inode_free_calls(a) == 1 && fake_inode_free_calls(b) == 0);
    CHECK(vsfs_open(e.fs, "alpha", 0, &x) == -ENOENT);
    CHECK(vsfs_unlink(e.fs, "alpha") == -ENOENT);
    CHECK(fs_locks_free(&e));
    CHECK(vsfs_unlink(e.fs, "alph") == -ENOENT);
    CHECK(fs_locks_free(&e));
    char n28[VSFS_NAME_MAX + 2];
    memset(n28, 'a', VSFS_NAME_MAX + 1);
    n28[VSFS_NAME_MAX + 1] = '\0';
    CHECK(vsfs_unlink(e.fs, n28) == -ENAMETOOLONG);
    CHECK(fs_locks_free(&e));
    const char *invalid[] = {"", ".", "..", "a/b"};
    for (size_t i = 0; i < sizeof invalid / sizeof invalid[0]; ++i) {
        CHECK(vsfs_unlink(e.fs, invalid[i]) == -EINVAL);
        CHECK(fs_locks_free(&e));
    }
    CHECK(fake_inode_free_calls(a) == 1 && fake_inode_free_calls(b) == 0);
    char names[4][NAMESZ];
    size_t n = list_names(&e, names, 4);
    CHECK(n == 1 && count_name(names, n, "beta") == 1);
    CHECK(open_ok(&e, "beta", 0) == b);
    CHECK(vsfs_close(e.fs, b) == 0);

    uint32_t c = open_ok(&e, "gamma", 1);
    CHECK(vsfs_close(e.fs, c) == 0);
    CHECK(rec_of(&e, c).size == 0);
    CHECK(rec_of(&e, VSFS_ROOT_INUM).size == dir_size);
    n = list_names(&e, names, 4);
    CHECK(n == 2 && count_name(names, n, "beta") == 1 && count_name(names, n, "gamma") == 1);
    CHECK(vsfs_unlink(e.fs, "beta") == 0 && vsfs_unlink(e.fs, "gamma") == 0);
    CHECK(fake_inode_free_calls(b) == 1);
    CHECK(dir_empty(&e));
    env_teardown(&e);
}

/* An unlinked file stays usable through its references, and the last close frees it. */
static void unlink_while_open(void)
{
    struct env e;
    env_setup(&e);
    uint32_t a = open_ok(&e, "a", 1), x = 0;
    CHECK(open_ok(&e, "a", 0) == a);
    uint8_t w[100], got[110];
    fill(w, sizeof w, 0);
    CHECK(vsfs_write(e.fs, a, w, sizeof w, 0) == (ssize_t)sizeof w);
    CHECK(vsfs_unlink(e.fs, "a") == 0);
    CHECK(fs_locks_free(&e));
    CHECK(fake_inode_free_calls(a) == 0);
    CHECK(vsfs_open(e.fs, "a", 0, &x) == -ENOENT);
    CHECK(dir_empty(&e));
    CHECK(vsfs_write(e.fs, a, w, 10, sizeof w) == 10);
    memset(got, 0, sizeof got);
    CHECK(vsfs_read(e.fs, a, got, sizeof got, 0) == (ssize_t)sizeof got);
    CHECK(memcmp(got, w, sizeof w) == 0 && memcmp(got + sizeof w, w, 10) == 0);

    /* The name is free for another file. */
    uint32_t b = open_ok(&e, "a", 1);
    CHECK(b != a && rec_of(&e, b).size == 0);
    CHECK(vsfs_close(e.fs, b) == 0);

    CHECK(vsfs_close(e.fs, a) == 0);
    CHECK(fake_inode_free_calls(a) == 0 && rec_of(&e, a).size == sizeof got);
    CHECK(vsfs_close(e.fs, a) == 0);
    CHECK(fs_locks_free(&e));
    CHECK(fake_inode_free_calls(a) == 1 && rec_of(&e, a).type == 0);
    CHECK(fake_inode_free_calls(b) == 0 && rec_of(&e, b).type == 1);
    char names[2][NAMESZ];
    CHECK(list_names(&e, names, 2) == 1 && strcmp(names[0], "a") == 0);
    env_teardown(&e);
}

struct rl_arg {
    struct env *e;
    int op;           /* 0 open of "a" (no create), 1 close, 2 unlink of "a" */
    uint32_t ino;
    int rc;
    pthread_mutex_t mu;
    int done;         /* under mu */
};

static void *rl_call(void *p)
{
    struct rl_arg *a = p;
    int rc;
    if (a->op == 0) {
        rc = vsfs_open(a->e->fs, "a", 0, &a->ino);
    } else if (a->op == 1) {
        rc = vsfs_close(a->e->fs, a->ino);
    } else {
        rc = vsfs_unlink(a->e->fs, "a");
    }
    pthread_mutex_lock(&a->mu);
    a->rc = rc;
    a->done = 1;
    pthread_mutex_unlock(&a->mu);
    return NULL;
}

/*
 * Runs op in a thread while the test holds ref_mu, and checks after a pause that the call is still
 * waiting for it and, when dir_held, that it holds dir meanwhile. Returns the call's result.
 */
static int rl_run(struct env *e, int op, uint32_t ino, int dir_held, uint32_t *ino_out)
{
    struct rl_arg a = {.e = e, .op = op, .ino = ino};
    const struct timespec pause = {0, 50 * 1000 * 1000};
    pthread_t th;
    pthread_mutex_init(&a.mu, NULL);
    pthread_mutex_lock(&e->fs->ref_mu);
    if (pthread_create(&th, NULL, rl_call, &a) != 0) {
        pthread_mutex_unlock(&e->fs->ref_mu);
        CHECK(0);
        test_stop();
    }
    nanosleep(&pause, NULL);
    pthread_mutex_lock(&a.mu);
    int done = a.done;
    pthread_mutex_unlock(&a.mu);
    CHECK(!done);
    if (dir_held) {
        int dir_free = pthread_rwlock_trywrlock(&e->fs->dir) == 0;
        if (dir_free) {
            pthread_rwlock_unlock(&e->fs->dir);
        }
        CHECK(!dir_free);
    }
    pthread_mutex_unlock(&e->fs->ref_mu);
    pthread_join(th, NULL);
    pthread_mutex_destroy(&a.mu);
    if (ino_out) {
        *ino_out = a.ino;
    }
    return a.rc;
}

/* refs and unlinked change only under ref_mu, and an open holds dir until it has its reference. */
static void ref_locks(void)
{
    struct env e;
    env_setup(&e);
    uint32_t a = open_ok(&e, "a", 1), got = 0;
    CHECK(rl_run(&e, 0, 0, 1, &got) == 0 && got == a);
    CHECK(e.fs->refs[a] == 2);
    CHECK(rl_run(&e, 1, a, 0, NULL) == 0);
    CHECK(e.fs->refs[a] == 1);
    CHECK(rl_run(&e, 2, 0, 0, NULL) == 0);
    CHECK(e.fs->unlinked[a] && fake_inode_free_calls(a) == 0);
    CHECK(rl_run(&e, 1, a, 0, NULL) == 0);
    CHECK(e.fs->refs[a] == 0 && !e.fs->unlinked[a] && fake_inode_free_calls(a) == 1);
    env_teardown(&e);
}

/* Every inode but 0, 1 and the root's can hold a file; one more create fails and adds no name. */
static void create_until_enospc(void)
{
    struct env e;
    env_setup(&e);
    char name[NAMESZ];
    uint8_t seen[VSFS_NINODES] = {0};
    for (int i = 0; i < NFILES; ++i) {
        snprintf(name, sizeof name, "file-%02d", i);
        uint32_t ino = open_ok(&e, name, 1);
        CHECK(!seen[ino]);
        seen[ino] = 1;
    }
    uint32_t x = 0;
    CHECK(vsfs_open(e.fs, "extra", 1, &x) == -ENOSPC);
    CHECK(fs_locks_free(&e));
    CHECK(vsfs_open(e.fs, "extra", 0, &x) == -ENOENT);
    CHECK(fs_locks_free(&e));
    uint32_t f7 = open_ok(&e, "file-07", 1);
    CHECK(open_ok(&e, "file-07", 0) == f7);
    CHECK(rec_of(&e, VSFS_ROOT_INUM).size <= BS);
    static char names[NFILES + 8][NAMESZ];
    size_t n = list_names(&e, names, NFILES + 8);
    CHECK(n == NFILES && count_name(names, n, "extra") == 0);
    env_teardown(&e);
}

#define SAME_THREADS 8
#define SAME_ROUNDS  16

struct same_arg {
    struct env *e;
    pthread_barrier_t *bar;
    uint32_t ino[SAME_ROUNDS];
};

static void *same_rounds(void *p)
{
    struct same_arg *a = p;
    char name[NAMESZ];
    for (int r = 0; r < SAME_ROUNDS; ++r) {
        snprintf(name, sizeof name, "r%d", r);
        pthread_barrier_wait(a->bar);
        a->ino[r] = 0;
        CHECK(vsfs_open(a->e->fs, name, 1, &a->ino[r]) == 0);
    }
    return NULL;
}

/* Threads that open one absent name with create at once all get the one file created. */
static void concurrent_create_same_name(void)
{
    struct env e;
    env_setup(&e);
    fake_inode_set_latency_us(LAT_US);
    pthread_barrier_t bar;
    pthread_barrier_init(&bar, NULL, SAME_THREADS);
    static struct same_arg args[SAME_THREADS];
    pthread_t th[SAME_THREADS];
    for (int t = 0; t < SAME_THREADS; ++t) {
        args[t] = (struct same_arg){.e = &e, .bar = &bar};
    }
    if (start_threads(th, SAME_THREADS, same_rounds, args, sizeof args[0]) < SAME_THREADS) {
        test_stop();
    }
    join_threads(th, SAME_THREADS);
    pthread_barrier_destroy(&bar);
    fake_inode_set_latency_us(0);

    uint32_t split = 0;
    for (int r = 0; r < SAME_ROUNDS; ++r) {
        for (int t = 1; t < SAME_THREADS; ++t) {
            split += args[t].ino[r] != args[0].ino[r];
        }
    }
    CHECK(split == 0);
    static char names[4 * SAME_ROUNDS][NAMESZ];
    size_t n = list_names(&e, names, 4 * SAME_ROUNDS);
    CHECK(n == SAME_ROUNDS);
    uint32_t bad = 0;
    for (int r = 0; r < SAME_ROUNDS; ++r) {
        char name[NAMESZ];
        snprintf(name, sizeof name, "r%d", r);
        bad += count_name(names, n, name) != 1;
    }
    CHECK(bad == 0);
    env_teardown(&e);
}

#define DIST_THREADS 8
#define DIST_NAMES   8

struct dist_arg {
    struct env *e;
    pthread_barrier_t *bar;
    int id;
    uint32_t ino[DIST_NAMES];
};

static void *dist_creates(void *p)
{
    struct dist_arg *a = p;
    char name[NAMESZ];
    pthread_barrier_wait(a->bar);
    for (int i = 0; i < DIST_NAMES; ++i) {
        snprintf(name, sizeof name, "t%d-%d", a->id, i);
        a->ino[i] = 0;
        CHECK(vsfs_open(a->e->fs, name, 1, &a->ino[i]) == 0);
    }
    return NULL;
}

/* Concurrent creates of different names each add exactly their own entry. */
static void concurrent_create_distinct(void)
{
    struct env e;
    env_setup(&e);
    fake_inode_set_latency_us(LAT_US);
    pthread_barrier_t bar;
    pthread_barrier_init(&bar, NULL, DIST_THREADS);
    static struct dist_arg args[DIST_THREADS];
    pthread_t th[DIST_THREADS];
    for (int t = 0; t < DIST_THREADS; ++t) {
        args[t] = (struct dist_arg){.e = &e, .bar = &bar, .id = t};
    }
    if (start_threads(th, DIST_THREADS, dist_creates, args, sizeof args[0]) < DIST_THREADS) {
        test_stop();
    }
    join_threads(th, DIST_THREADS);
    pthread_barrier_destroy(&bar);
    fake_inode_set_latency_us(0);

    static char names[2 * DIST_THREADS * DIST_NAMES][NAMESZ];
    size_t n = list_names(&e, names, 2 * DIST_THREADS * DIST_NAMES);
    CHECK(n == DIST_THREADS * DIST_NAMES);
    uint8_t seen[VSFS_NINODES] = {0};
    uint32_t bad = 0;
    for (int t = 0; t < DIST_THREADS; ++t) {
        for (int i = 0; i < DIST_NAMES; ++i) {
            char name[NAMESZ];
            uint32_t ino = 0, want = args[t].ino[i];
            snprintf(name, sizeof name, "t%d-%d", t, i);
            bad += count_name(names, n, name) != 1;
            bad += vsfs_open(e.fs, name, 0, &ino) != 0 || ino != want;
            bad += want >= VSFS_NINODES || seen[want % VSFS_NINODES]++ != 0;
        }
    }
    CHECK(bad == 0);
    env_teardown(&e);
}

#define CU_THREADS 8
#define CU_ROUNDS  12

struct cu_arg {
    struct env *e;
    pthread_barrier_t *bar;
    int id;
    uint32_t keep;
};

static void *cu_rounds(void *p)
{
    struct cu_arg *a = p;
    char name[NAMESZ];
    uint32_t ino = 0;
    pthread_barrier_wait(a->bar);
    for (int r = 0; r < CU_ROUNDS; ++r) {
        snprintf(name, sizeof name, "u%d-%d", a->id, r);
        CHECK(vsfs_open(a->e->fs, name, 1, &ino) == 0);
        if (r % 2) {
            CHECK(vsfs_unlink(a->e->fs, name) == 0);
            CHECK(vsfs_close(a->e->fs, ino) == 0);
        } else {
            CHECK(vsfs_close(a->e->fs, ino) == 0);
            CHECK(vsfs_unlink(a->e->fs, name) == 0);
        }
        CHECK(vsfs_open(a->e->fs, name, 0, &ino) == -ENOENT);
    }
    snprintf(name, sizeof name, "k%d", a->id);
    CHECK(vsfs_open(a->e->fs, name, 1, &a->keep) == 0);
    return NULL;
}

/* Threads that create, close and unlink names of their own, in either order, leave exactly the
 * names they kept, and each file is freed once. */
static void concurrent_create_unlink(void)
{
    struct env e;
    env_setup(&e);
    fake_inode_set_latency_us(LAT_US);
    pthread_barrier_t bar;
    pthread_barrier_init(&bar, NULL, CU_THREADS);
    static struct cu_arg args[CU_THREADS];
    pthread_t th[CU_THREADS];
    for (int t = 0; t < CU_THREADS; ++t) {
        args[t] = (struct cu_arg){.e = &e, .bar = &bar, .id = t};
    }
    if (start_threads(th, CU_THREADS, cu_rounds, args, sizeof args[0]) < CU_THREADS) {
        test_stop();
    }
    join_threads(th, CU_THREADS);
    pthread_barrier_destroy(&bar);
    fake_inode_set_latency_us(0);

    static char names[4 * CU_THREADS][NAMESZ];
    size_t n = list_names(&e, names, 4 * CU_THREADS);
    CHECK(n == CU_THREADS);
    uint8_t seen[VSFS_NINODES] = {0};
    uint32_t bad = 0, frees = 0;
    for (int t = 0; t < CU_THREADS; ++t) {
        char name[NAMESZ];
        uint32_t ino = 0, want = args[t].keep;
        snprintf(name, sizeof name, "k%d", t);
        bad += count_name(names, n, name) != 1;
        if (want <= VSFS_ROOT_INUM || want >= VSFS_NINODES) {
            ++bad;
            continue;
        }
        bad += vsfs_open(e.fs, name, 0, &ino) != 0 || ino != want;
        bad += seen[want]++ != 0 || rec_of(&e, want).type != 1;
    }
    for (uint32_t i = 0; i < VSFS_NINODES; ++i) {
        frees += fake_inode_free_calls(i);
    }
    CHECK(bad == 0);
    CHECK(frees == CU_THREADS * CU_ROUNDS);
    CHECK(rec_of(&e, VSFS_ROOT_INUM).size <= 2 * CU_THREADS * sizeof(struct vsfs_dirent));
    env_teardown(&e);
}

#define UC_THREADS 8
#define UC_ROUNDS  16

struct uc_arg {
    struct env *e;
    pthread_barrier_t *bar;
    int id;
    const uint32_t *ino;
};

static void *uc_rounds(void *p)
{
    struct uc_arg *a = p;
    char name[NAMESZ];
    uint8_t byte = 0;
    for (int r = 0; r < UC_ROUNDS; ++r) {
        pthread_barrier_wait(a->bar);
        if (a->id == 0) {
            snprintf(name, sizeof name, "x%d", r);
            CHECK(vsfs_unlink(a->e->fs, name) == 0);
        }
        CHECK(vsfs_read(a->e->fs, a->ino[r], &byte, 1, 0) == 1 && byte == (uint8_t)r);
        CHECK(vsfs_close(a->e->fs, a->ino[r]) == 0);
    }
    return NULL;
}

/* One thread unlinks a file while every thread closes its reference to it: the file stays readable
 * until the last close, which frees it exactly once. */
static void concurrent_unlink_close(void)
{
    struct env e;
    env_setup(&e);
    static uint32_t ino[UC_ROUNDS];
    char name[NAMESZ];
    for (int r = 0; r < UC_ROUNDS; ++r) {
        uint8_t byte = (uint8_t)r;
        snprintf(name, sizeof name, "x%d", r);
        ino[r] = open_ok(&e, name, 1);
        CHECK(vsfs_write(e.fs, ino[r], &byte, 1, 0) == 1);
        for (int t = 1; t < UC_THREADS; ++t) {
            CHECK(open_ok(&e, name, 0) == ino[r]);
        }
    }
    fake_inode_set_latency_us(LAT_US);
    pthread_barrier_t bar;
    pthread_barrier_init(&bar, NULL, UC_THREADS);
    static struct uc_arg args[UC_THREADS];
    pthread_t th[UC_THREADS];
    for (int t = 0; t < UC_THREADS; ++t) {
        args[t] = (struct uc_arg){.e = &e, .bar = &bar, .id = t, .ino = ino};
    }
    if (start_threads(th, UC_THREADS, uc_rounds, args, sizeof args[0]) < UC_THREADS) {
        test_stop();
    }
    join_threads(th, UC_THREADS);
    pthread_barrier_destroy(&bar);
    fake_inode_set_latency_us(0);

    uint32_t bad = 0;
    for (int r = 0; r < UC_ROUNDS; ++r) {
        bad += fake_inode_free_calls(ino[r]) != 1 || rec_of(&e, ino[r]).type != 0;
    }
    CHECK(bad == 0);
    CHECK(dir_empty(&e));
    env_teardown(&e);
}

/* A record spans two blocks; each 64-bit word of a version is (writer + 1) << 40 | seq << 8 | k. */
#define RW_RECS    4
#define RW_REC     (2 * BS)
#define RW_WORDS   (RW_REC / 8)
#define RW_WRITERS 4
#define RW_READERS 4
#define RW_ITERS   200

struct rw_arg {
    struct env *e;
    uint32_t ino;
    int id;
    int writer;
    uint32_t torn;
};

static void rw_version(uint64_t *rec, int writer, uint32_t seq, uint32_t k)
{
    uint64_t v = (uint64_t)(writer + 1) << 40 | (uint64_t)seq << 8 | k;
    for (int i = 0; i < RW_WORDS; ++i) {
        rec[i] = v;
    }
}

/* Whether rec is one whole version of record k. */
static int rw_whole(const uint64_t *rec, uint32_t k)
{
    for (int i = 1; i < RW_WORDS; ++i) {
        if (rec[i] != rec[0]) {
            return 0;
        }
    }
    return (rec[0] & 0xFF) == k;
}

static void *rw_thread(void *p)
{
    struct rw_arg *a = p;
    uint64_t rec[RW_WORDS];
    uint32_t rng = 2654435761u * (uint32_t)(a->id + 1);
    for (uint32_t i = 0; i < RW_ITERS; ++i) {
        rng = rng * 1103515245u + 12345u;
        uint32_t k = (rng >> 16) % RW_RECS;
        if (a->writer) {
            rw_version(rec, a->id, i + 1, k);
            CHECK(vsfs_write(a->e->fs, a->ino, rec, RW_REC, (uint64_t)k * RW_REC) == RW_REC);
        } else {
            CHECK(vsfs_read(a->e->fs, a->ino, rec, RW_REC, (uint64_t)k * RW_REC) == RW_REC);
            a->torn += !rw_whole(rec, k);
        }
    }
    return NULL;
}

/* Readers of a file that writers rewrite record by record see whole records only. */
static void concurrent_rw_same_file(void)
{
    struct env e;
    env_setup(&e);
    static uint64_t rec[RW_WORDS];
    uint32_t ino = open_ok(&e, "db", 1);
    for (uint32_t k = 0; k < RW_RECS; ++k) {
        rw_version(rec, -1, 0, k);
        CHECK(vsfs_write(e.fs, ino, rec, RW_REC, (uint64_t)k * RW_REC) == RW_REC);
    }
    fake_inode_set_latency_us(LAT_US);
    static struct rw_arg args[RW_WRITERS + RW_READERS];
    pthread_t th[RW_WRITERS + RW_READERS];
    for (int t = 0; t < RW_WRITERS + RW_READERS; ++t) {
        args[t] = (struct rw_arg){.e = &e, .ino = ino, .id = t, .writer = t < RW_WRITERS};
    }
    int started = start_threads(th, RW_WRITERS + RW_READERS, rw_thread, args, sizeof args[0]);
    join_threads(th, started);
    fake_inode_set_latency_us(0);
    if (started < RW_WRITERS + RW_READERS) {
        test_stop();
    }

    uint32_t torn = 0;
    for (int t = RW_WRITERS; t < RW_WRITERS + RW_READERS; ++t) {
        torn += args[t].torn;
    }
    CHECK(torn == 0);
    uint32_t bad_final = 0;
    for (uint32_t k = 0; k < RW_RECS; ++k) {
        CHECK(vsfs_read(e.fs, ino, rec, RW_REC, (uint64_t)k * RW_REC) == RW_REC);
        bad_final += !rw_whole(rec, k);
    }
    CHECK(bad_final == 0);
    CHECK(rec_of(&e, ino).size == RW_RECS * RW_REC);
    env_teardown(&e);
}

static const struct test_case cases[] = {
    {"open_create_lookup", open_create_lookup},
    {"open_noent", open_noent},
    {"name_too_long", name_too_long},
    {"name_invalid", name_invalid},
    {"read_write", read_write},
    {"write_limits", write_limits},
    {"stat_reports", stat_reports},
    {"readdir_lists", readdir_lists},
    {"unlink_basic", unlink_basic},
    {"unlink_while_open", unlink_while_open},
    {"ref_locks", ref_locks},
    {"create_until_enospc", create_until_enospc},
    {"concurrent_create_same_name", concurrent_create_same_name},
    {"concurrent_create_distinct", concurrent_create_distinct},
    {"concurrent_create_unlink", concurrent_create_unlink},
    {"concurrent_unlink_close", concurrent_unlink_close},
    {"concurrent_rw_same_file", concurrent_rw_same_file},
};

int main(int argc, char **argv)
{
    return test_main(argc, argv, cases, sizeof cases / sizeof cases[0], "test_fs");
}
