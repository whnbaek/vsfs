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

/* The number in the root directory's entry for name, read through the fake inode layer; 0 when no
 * entry holds name. */
static uint32_t entry_of(struct env *e, const char *name)
{
    struct vsfs_dirent ents[BS / sizeof(struct vsfs_dirent)];
    ssize_t got = inode_pread(e->fs->it, VSFS_ROOT_INUM, ents, sizeof ents, 0);
    for (size_t k = 0; got > 0 && k < (size_t)got / sizeof ents[0]; ++k) {
        if (ents[k].inum != 0 && strncmp(ents[k].name, name, NAMESZ) == 0) {
            return ents[k].inum;
        }
    }
    return 0;
}

/* The slot of the root directory's entry for name, read through the fake inode layer; -1 when no
 * entry holds name. */
static int slot_of(struct env *e, const char *name)
{
    struct vsfs_dirent ents[BS / sizeof(struct vsfs_dirent)];
    ssize_t got = inode_pread(e->fs->it, VSFS_ROOT_INUM, ents, sizeof ents, 0);
    for (size_t k = 0; got > 0 && k < (size_t)got / sizeof ents[0]; ++k) {
        if (ents[k].inum != 0 && strncmp(ents[k].name, name, NAMESZ) == 0) {
            return (int)k;
        }
    }
    return -1;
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

struct rl_arg {
    struct env *e;
    int op;           /* RL_OPEN of name (no create), RL_OPEN_CREATE of name, RL_CLOSE, RL_UNLINK
                         of name, RL_STAT of ino, RL_READDIR from slot 0, RL_READ of n bytes at 0
                         of ino into buf, RL_WRITE of byte 0 of ino (it writes the byte RL_READ
                         last read) */
    const char *name; /* "a" when NULL */
    uint32_t ino;
    void *buf;        /* RL_READ: rl_byte when NULL; RL_STAT: the struct vsfs_stat, or none */
    size_t n;         /* RL_READ: 1 when 0 */
    int rc;
    pthread_mutex_t mu;
    int done;         /* under mu */
};

enum { RL_OPEN, RL_OPEN_CREATE, RL_CLOSE, RL_UNLINK, RL_STAT, RL_READDIR, RL_READ, RL_WRITE };

static uint8_t rl_byte;

static void *rl_call(void *p)
{
    struct rl_arg *a = p;
    const char *name = a->name ? a->name : "a";
    struct vsfs_stat st;
    char nm[NAMESZ];
    uint32_t cur = 0;
    int rc;
    if (a->op == RL_OPEN || a->op == RL_OPEN_CREATE) {
        rc = vsfs_open(a->e->fs, name, a->op == RL_OPEN_CREATE, &a->ino);
    } else if (a->op == RL_CLOSE) {
        rc = vsfs_close(a->e->fs, a->ino);
    } else if (a->op == RL_UNLINK) {
        rc = vsfs_unlink(a->e->fs, name);
    } else if (a->op == RL_STAT) {
        rc = vsfs_stat(a->e->fs, a->ino, a->buf ? a->buf : &st);
    } else if (a->op == RL_READ) {
        rc = (int)vsfs_read(a->e->fs, a->ino, a->buf ? a->buf : &rl_byte, a->n ? a->n : 1, 0);
    } else if (a->op == RL_WRITE) {
        rc = (int)vsfs_write(a->e->fs, a->ino, &rl_byte, 1, 0);
    } else {
        rc = vsfs_readdir(a->e->fs, &cur, nm);
    }
    pthread_mutex_lock(&a->mu);
    a->rc = rc;
    a->done = 1;
    pthread_mutex_unlock(&a->mu);
    return NULL;
}

#define LP_WAIT_MS  5000
#define LP_PAUSE_MS 50

static int rl_done(struct rl_arg *a)
{
    pthread_mutex_lock(&a->mu);
    int done = a->done;
    pthread_mutex_unlock(&a->mu);
    return done;
}

static int dir_is_free(struct env *e)
{
    if (pthread_rwlock_trywrlock(&e->fs->dir) != 0) {
        return 0;
    }
    pthread_rwlock_unlock(&e->fs->dir);
    return 1;
}

/*
 * Runs op in a thread while the test holds ref_mu, and checks after a pause that the call is still
 * waiting for it and, when dir_held, that it holds dir meanwhile. With dir_held the pause starts
 * once the call holds dir (waiting up to LP_WAIT_MS): a call that keeps dir while it waits for
 * ref_mu holds it from then on, however late it ran. Returns the call's result.
 */
static int rl_run(struct env *e, int op, uint32_t ino, int dir_held, uint32_t *ino_out)
{
    struct rl_arg a = {.e = e, .op = op, .ino = ino};
    const struct timespec pause = {0, LP_PAUSE_MS * 1000 * 1000}, ms = {0, 1000 * 1000};
    pthread_t th;
    pthread_mutex_init(&a.mu, NULL);
    pthread_mutex_lock(&e->fs->ref_mu);
    if (pthread_create(&th, NULL, rl_call, &a) != 0) {
        pthread_mutex_unlock(&e->fs->ref_mu);
        CHECK(0);
        test_stop();
    }
    for (int t = 0; dir_held && t < LP_WAIT_MS && dir_is_free(e) && !rl_done(&a); ++t) {
        nanosleep(&ms, NULL);
    }
    nanosleep(&pause, NULL);
    /* The call waits for ref_mu, which the test holds: refs and unlinked change only under it. */
    CHECK(!rl_done(&a));
    if (dir_held) {
        /* An open holds dir from its lookup until it has its reference. */
        CHECK(!dir_is_free(e));
    }
    pthread_mutex_unlock(&e->fs->ref_mu);
    pthread_join(th, NULL);
    pthread_mutex_destroy(&a.mu);
    if (ino_out) {
        *ino_out = a.ino;
    }
    return a.rc;
}

/*
 * This test links with --wrap=pthread_mutex_unlock and --wrap=pthread_rwlock_unlock (see the
 * Makefile): a test arms the hook in a thread to run a call in the window right after that thread
 * releases a given mutex or rwlock.
 */
int __real_pthread_mutex_unlock(pthread_mutex_t *m);

static _Thread_local pthread_mutex_t *hook_mu;
static _Thread_local void (*hook_fn)(void *);
static _Thread_local void *hook_arg;

/* Every release is checked: releasing a lock no thread holds is undefined and can let a second
 * thread into the section of the thread that does hold it. */
int __wrap_pthread_mutex_unlock(pthread_mutex_t *m)
{
    if (pthread_mutex_trylock(m) == 0) {
        __real_pthread_mutex_unlock(m);
        CHECK(!"pthread_mutex_unlock of a mutex no thread holds");
        return EPERM;
    }
    int rc = __real_pthread_mutex_unlock(m);
    if (hook_mu && hook_mu == m) {
        hook_mu = NULL;
        hook_fn(hook_arg);
    }
    return rc;
}

/* The same for an rwlock: hook_rw names the rwlock whose release by this thread runs hook_fn. */
int __real_pthread_rwlock_unlock(pthread_rwlock_t *l);

static _Thread_local pthread_rwlock_t *hook_rw;

int __wrap_pthread_rwlock_unlock(pthread_rwlock_t *l)
{
    if (pthread_rwlock_trywrlock(l) == 0) {
        __real_pthread_rwlock_unlock(l);
        CHECK(!"pthread_rwlock_unlock of an rwlock no thread holds");
        return EPERM;
    }
    int rc = __real_pthread_rwlock_unlock(l);
    if (hook_rw && hook_rw == l) {
        hook_rw = NULL;
        hook_fn(hook_arg);
    }
    return rc;
}

#define WIN_WAIT_MS 1000

struct win_arg {
    struct env *e;
    uint32_t ino;
    pthread_t th;
    int started;
    int rc;
    pthread_mutex_t mu;
    int done;         /* under mu */
};

static void *win_close(void *p)
{
    struct win_arg *w = p;
    int rc = vsfs_close(w->e->fs, w->ino);
    pthread_mutex_lock(&w->mu);
    w->rc = rc;
    w->done = 1;
    pthread_mutex_unlock(&w->mu);
    return NULL;
}

/* Runs the close in a thread of its own and waits for it, up to WIN_WAIT_MS: a close that needs a
 * lock the interrupted call still holds ends after that call. */
static void close_in_window(void *p)
{
    struct win_arg *w = p;
    const struct timespec ms = {0, 1000 * 1000};
    int done = 0;
    w->started = pthread_create(&w->th, NULL, win_close, w) == 0;
    for (int t = 0; w->started && !done && t < WIN_WAIT_MS; ++t) {
        nanosleep(&ms, NULL);
        pthread_mutex_lock(&w->mu);
        done = w->done;
        pthread_mutex_unlock(&w->mu);
    }
}

struct ri_arg {
    struct env *e;
    uint32_t ino;
    int seen;
    int broken;       /* at some release, ino was marked unlinked with no reference left */
};

/* Runs at every release of ref_mu by the thread that armed it, until disarmed: records whether
 * ref_mu was left with unlinked[ino] set and refs[ino] 0, a file marked open that no one holds. */
static void check_ref_invariant(void *p)
{
    struct ri_arg *a = p;
    pthread_mutex_lock(&a->e->fs->ref_mu);
    a->broken |= a->e->fs->unlinked[a->ino] != 0 && a->e->fs->refs[a->ino] == 0;
    pthread_mutex_unlock(&a->e->fs->ref_mu);
    a->seen = 1;
    hook_fn = check_ref_invariant;
    hook_arg = a;
    hook_mu = &a->e->fs->ref_mu;
}

struct uw_arg {
    struct env *e;
    pthread_t th;
    int started;
    int unlink_rc, open_rc;
    uint32_t ino;
    pthread_mutex_t mu;
    int done;         /* under mu */
};

static void *win_unlink_create(void *p)
{
    struct uw_arg *w = p;
    uint32_t ino = 0;
    int u = vsfs_unlink(w->e->fs, "a");
    int o = vsfs_open(w->e->fs, "c", 1, &ino);
    pthread_mutex_lock(&w->mu);
    w->unlink_rc = u;
    w->open_rc = o;
    w->ino = ino;
    w->done = 1;
    pthread_mutex_unlock(&w->mu);
    return NULL;
}

/* Runs an unlink of "a" and then a create of "c" in a thread of their own and waits for them, up to
 * WIN_WAIT_MS, as close_in_window does. */
static void unlink_create_in_window(void *p)
{
    struct uw_arg *w = p;
    const struct timespec ms = {0, 1000 * 1000};
    int done = 0;
    w->started = pthread_create(&w->th, NULL, win_unlink_create, w) == 0;
    for (int t = 0; w->started && !done && t < WIN_WAIT_MS; ++t) {
        nanosleep(&ms, NULL);
        pthread_mutex_lock(&w->mu);
        done = w->done;
        pthread_mutex_unlock(&w->mu);
    }
}

/*
 * Runs op in a thread while the test holds lk, exclusive when excl, and returns whether the call
 * returned meanwhile: within LP_WAIT_MS when must_return (the call must not need lk in a mode that
 * conflicts), else within a pause of LP_PAUSE_MS (the call must wait for lk). The call's result
 * goes to *rc.
 */
static int lock_probe(struct env *e, pthread_rwlock_t *lk, int excl, int must_return, int op,
                      const char *name, uint32_t ino, int *rc)
{
    struct rl_arg a = {.e = e, .op = op, .name = name, .ino = ino, .rc = -1};
    const struct timespec ms = {0, 1000 * 1000};
    pthread_t th;
    int done = 0;
    pthread_mutex_init(&a.mu, NULL);
    if (excl) {
        pthread_rwlock_wrlock(lk);
    } else {
        pthread_rwlock_rdlock(lk);
    }
    if (pthread_create(&th, NULL, rl_call, &a) != 0) {
        pthread_rwlock_unlock(lk);
        CHECK(0);
        test_stop();
    }
    for (int t = 0; !done && t < (must_return ? LP_WAIT_MS : LP_PAUSE_MS); ++t) {
        nanosleep(&ms, NULL);
        pthread_mutex_lock(&a.mu);
        done = a.done;
        pthread_mutex_unlock(&a.mu);
    }
    pthread_rwlock_unlock(lk);
    pthread_join(th, NULL);
    pthread_mutex_destroy(&a.mu);
    if (rc) {
        *rc = a.rc;
    }
    return done;
}

/*
 * Runs op on ino in a thread while the test holds rw[ino] exclusive, as a write in progress would,
 * and returns whether dir and ref_mu are each free at some point within LP_WAIT_MS after a pause of
 * LP_PAUSE_MS: a call may wait for the write, but not while holding dir or ref_mu, or every
 * namespace call would wait for that write's data I/O too.
 */
static int locks_free_while_waiting(struct env *e, int op, uint32_t ino)
{
    struct rl_arg a = {.e = e, .op = op, .ino = ino, .rc = -1};
    const struct timespec pause = {0, LP_PAUSE_MS * 1000 * 1000}, ms = {0, 1000 * 1000};
    pthread_t th;
    int dir_free = 0, ref_free = 0;
    pthread_mutex_init(&a.mu, NULL);
    pthread_rwlock_wrlock(&e->fs->rw[ino]);
    if (pthread_create(&th, NULL, rl_call, &a) != 0) {
        pthread_rwlock_unlock(&e->fs->rw[ino]);
        CHECK(0);
        test_stop();
    }
    nanosleep(&pause, NULL);
    for (int t = 0; !(dir_free && ref_free) && t < LP_WAIT_MS; ++t) {
        if (!dir_free && pthread_rwlock_trywrlock(&e->fs->dir) == 0) {
            pthread_rwlock_unlock(&e->fs->dir);
            dir_free = 1;
        }
        if (!ref_free && pthread_mutex_trylock(&e->fs->ref_mu) == 0) {
            pthread_mutex_unlock(&e->fs->ref_mu);
            ref_free = 1;
        }
        if (!(dir_free && ref_free)) {
            nanosleep(&ms, NULL);
        }
    }
    pthread_rwlock_unlock(&e->fs->rw[ino]);
    pthread_join(th, NULL);
    pthread_mutex_destroy(&a.mu);
    return dir_free && ref_free;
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

    /* The root directory is whole entries in one block. */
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
        /* Each entry's name is padded with NULs to its full width. */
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

    /* A lookup takes dir shared: it waits for a holder of dir exclusive, not of dir shared; it does
     * not hold dir or ref_mu while it waits for a file's rw. */
    int rc = -1;
    CHECK(lock_probe(&e, &e.fs->dir, 0, 1, RL_OPEN, "alpha", 0, &rc) && rc == 0);
    CHECK(!lock_probe(&e, &e.fs->dir, 1, 0, RL_OPEN, "alpha", 0, &rc) && rc == 0);
    CHECK(locks_free_while_waiting(&e, RL_OPEN, open_ok(&e, "a", 1)));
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

    struct vsfs_dirent de = {.inum = 0};
    inode_pwrite(e.fs->it, VSFS_ROOT_INUM, &de, sizeof de, 0);
    /* Each lookup reads the directory anew: a name removed since the last call is gone. */
    CHECK(vsfs_open(e.fs, "alpha", 0, &x) == -ENOENT);
    memcpy(de.name, "gamma", sizeof "gamma");
    inode_alloc(e.fs->it, 1, &de.inum);
    inode_pwrite(e.fs->it, VSFS_ROOT_INUM, &de, sizeof de, sizeof de);
    /* Each lookup reads the directory anew and scans every slot: a name added since, after the slot
     * just emptied, is found. */
    CHECK(vsfs_open(e.fs, "gamma", 0, &x) == 0 && x == de.inum);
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

    /* A read takes the file's rw shared, a write exclusive; neither holds dir or ref_mu while it
     * waits. */
    int rc = -1;
    CHECK(lock_probe(&e, &e.fs->rw[a], 0, 1, RL_READ, NULL, a, &rc) && rc == 1 && rl_byte == w[0]);
    CHECK(!lock_probe(&e, &e.fs->rw[a], 1, 0, RL_READ, NULL, a, &rc) && rc == 1);
    CHECK(!lock_probe(&e, &e.fs->rw[a], 0, 0, RL_WRITE, NULL, a, &rc) && rc == 1);
    CHECK(locks_free_while_waiting(&e, RL_READ, a));
    CHECK(locks_free_while_waiting(&e, RL_WRITE, a));

    /* A read that waits for a write sees all of it or none of it, also when the write extends the
     * file: the size it cuts n by is the one under rw. The test holds rw exclusive and makes the
     * write in progress through the fake. */
    uint32_t c = open_ok(&e, "c", 1);
    uint8_t q[200];
    fill(q, sizeof q, 3);
    CHECK(vsfs_write(e.fs, c, w, 100, 0) == 100);
    memset(got, 0xEE, sizeof got);
    struct rl_arg rd = {.e = &e, .op = RL_READ, .ino = c, .rc = -1, .buf = got, .n = sizeof q};
    const struct timespec pause = {0, LP_PAUSE_MS * 1000 * 1000};
    pthread_t th;
    pthread_mutex_init(&rd.mu, NULL);
    pthread_rwlock_wrlock(&e.fs->rw[c]);
    if (pthread_create(&th, NULL, rl_call, &rd) != 0) {
        pthread_rwlock_unlock(&e.fs->rw[c]);
        CHECK(0);
        test_stop();
    }
    nanosleep(&pause, NULL);
    CHECK(inode_pwrite(e.fs->it, c, q, sizeof q, 0) == (ssize_t)sizeof q);
    pthread_rwlock_unlock(&e.fs->rw[c]);
    pthread_join(th, NULL);
    pthread_mutex_destroy(&rd.mu);
    CHECK((rd.rc == (int)sizeof q && memcmp(got, q, sizeof q) == 0) ||
          (rd.rc == 100 && memcmp(got, w, 100) == 0));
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

struct sw_arg {
    struct env *e;
    uint32_t ino;
    uint8_t buf[2 * BS];
    pthread_t th;
    int started;
};

static void *sw_write(void *p)
{
    struct sw_arg *s = p;
    vsfs_write(s->e->fs, s->ino, s->buf, sizeof s->buf, BS);
    return NULL;
}

/* Starts a write of two blocks at BS in a thread of its own and waits, up to WIN_WAIT_MS, until
 * its first block has raised the size from BS / 2. */
static void write_in_window(void *p)
{
    struct sw_arg *s = p;
    const struct timespec ms = {0, 1000 * 1000};
    s->started = pthread_create(&s->th, NULL, sw_write, s) == 0;
    for (int t = 0; s->started && t < WIN_WAIT_MS && rec_of(s->e, s->ino).size == BS / 2; ++t) {
        nanosleep(&ms, NULL);
    }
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
    /* The caller of vsfs_stat holds a reference on a file. */
    e.fs->refs[a] = e.fs->refs[b] = e.fs->refs[c] = 1;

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
    uint8_t one = 1;
    inode_pwrite(e.fs->it, a, &one, 1, 6 * BS);
    /* Each stat reads the record anew: a size changed since the last call shows. */
    CHECK(vsfs_stat(e.fs, a, &st) == 0 && st.size == 6 * BS + 1 && st.blocks == 2);

    /* A stat of a file takes its rw shared, without holding dir or ref_mu while it waits; of the
     * root, dir shared. */
    int rc = -1;
    CHECK(lock_probe(&e, &e.fs->rw[a], 0, 1, RL_STAT, NULL, a, &rc) && rc == 0);
    CHECK(!lock_probe(&e, &e.fs->rw[a], 1, 0, RL_STAT, NULL, a, &rc) && rc == 0);
    CHECK(locks_free_while_waiting(&e, RL_STAT, a));
    CHECK(lock_probe(&e, &e.fs->dir, 0, 1, RL_STAT, NULL, VSFS_ROOT_INUM, &rc) && rc == 0);
    CHECK(!lock_probe(&e, &e.fs->dir, 1, 0, RL_STAT, NULL, VSFS_ROOT_INUM, &rc) && rc == 0);

    /* A stat reads the record while it holds rw: a write that starts right after the stat first
     * releases rw (the hook) cannot show it the size between the write's two blocks. */
    static struct sw_arg sw;
    uint32_t f = open_ok(&e, "s", 1);
    sw.e = &e;
    sw.ino = f;
    fill(sw.buf, sizeof sw.buf, 0);
    CHECK(vsfs_write(e.fs, f, sw.buf, BS / 2, 0) == BS / 2);
    fake_inode_set_latency_us(300 * 1000);
    hook_fn = write_in_window;
    hook_arg = &sw;
    hook_rw = &e.fs->rw[f];
    memset(&st, 0xEE, sizeof st);
    CHECK(vsfs_stat(e.fs, f, &st) == 0);
    hook_rw = NULL;
    if (sw.started) {
        pthread_join(sw.th, NULL);
    }
    fake_inode_set_latency_us(0);
    /* The write runs once the stat releases the file's rw: a stat that never takes rw, or reads the
     * record after releasing it, fails here. */
    CHECK(sw.started && (st.size == BS / 2 || st.size == 3 * BS));

    CHECK(rec_of(&e, f).size == 3 * BS);

    /* A stat that waits for a write reads the record after it: the test holds rw exclusive and
     * makes the write's two blocks through the fake, the stat waiting between them. */
    struct rl_arg sa = {.e = &e, .op = RL_STAT, .ino = f, .rc = -1, .buf = &st};
    const struct timespec pause = {0, LP_PAUSE_MS * 1000 * 1000};
    pthread_t th;
    memset(&st, 0xEE, sizeof st);
    pthread_mutex_init(&sa.mu, NULL);
    pthread_rwlock_wrlock(&e.fs->rw[f]);
    CHECK(inode_pwrite(e.fs->it, f, sw.buf, BS, 3 * BS) == BS);
    if (pthread_create(&th, NULL, rl_call, &sa) != 0) {
        pthread_rwlock_unlock(&e.fs->rw[f]);
        CHECK(0);
        test_stop();
    }
    nanosleep(&pause, NULL);
    CHECK(inode_pwrite(e.fs->it, f, sw.buf, BS, 4 * BS) == BS);
    pthread_rwlock_unlock(&e.fs->rw[f]);
    pthread_join(th, NULL);
    pthread_mutex_destroy(&sa.mu);
    CHECK(sa.rc == 0 && st.size == 5 * BS);
    env_teardown(&e);
}

#define RD_SLOTS 10

/* Writes the entry of slot: inum and name (0 and "" empty it), through the fake inode layer. */
static void put_entry(struct env *e, uint32_t slot, uint32_t inum, const char *name)
{
    struct vsfs_dirent de;
    memset(&de, 0, sizeof de);
    de.inum = inum;
    snprintf(de.name, sizeof de.name, "%s", name);
    CHECK(inode_pwrite(e->fs->it, VSFS_ROOT_INUM, &de, sizeof de, (uint64_t)slot * sizeof de) ==
          (ssize_t)sizeof de);
}

struct dc_arg {
    struct env *e;
    pthread_t th;
    int started;
    pthread_mutex_t mu;
    int step;         /* under mu: 1 once the first entry write is made */
};

/* One namespace change under dir exclusive: empties slot 1, pauses, then names a new file "c" in
 * slot 0. */
static void *dc_change(void *p)
{
    struct dc_arg *c = p;
    const struct timespec pause = {0, 4 * LP_PAUSE_MS * 1000 * 1000};
    pthread_rwlock_wrlock(&c->e->fs->dir);
    put_entry(c->e, 1, 0, "");
    pthread_mutex_lock(&c->mu);
    c->step = 1;
    pthread_mutex_unlock(&c->mu);
    nanosleep(&pause, NULL);
    put_entry(c->e, 0, fake_file(c->e, 0, 0), "c");
    pthread_rwlock_unlock(&c->e->fs->dir);
    return NULL;
}

/* Starts dc_change in a thread of its own and waits, up to WIN_WAIT_MS, until it has made its first
 * entry write. */
static void dir_change_in_window(void *p)
{
    struct dc_arg *c = p;
    const struct timespec ms = {0, 1000 * 1000};
    int step = 0;
    c->started = pthread_create(&c->th, NULL, dc_change, c) == 0;
    for (int t = 0; c->started && !step && t < WIN_WAIT_MS; ++t) {
        nanosleep(&ms, NULL);
        pthread_mutex_lock(&c->mu);
        step = c->step;
        pthread_mutex_unlock(&c->mu);
    }
}

/* vsfs_readdir returns the names in slot order, each once, skipping empty slots; the cursor is a
 * slot index. */
struct rd_arg {
    struct env *e;
    int rc;
    char name[NAMESZ];
    pthread_t th;
    int started;
    pthread_mutex_t mu;
    int done;         /* under mu */
};

static void *rd_call(void *p)
{
    struct rd_arg *a = p;
    uint32_t cur = 6;
    int rc = vsfs_readdir(a->e->fs, &cur, a->name);
    pthread_mutex_lock(&a->mu);
    a->rc = rc;
    a->done = 1;
    pthread_mutex_unlock(&a->mu);
    return NULL;
}

/* Runs one whole listing call from slot 6 in a thread of its own and waits for it, up to
 * WIN_WAIT_MS: a design that serialises listings with a lock of its own makes it wait instead. */
static void readdir_in_window(void *p)
{
    struct rd_arg *a = p;
    const struct timespec ms = {0, 1000 * 1000};
    int done = 0;
    a->started = pthread_create(&a->th, NULL, rd_call, a) == 0;
    for (int t = 0; a->started && !done && t < WIN_WAIT_MS; ++t) {
        nanosleep(&ms, NULL);
        pthread_mutex_lock(&a->mu);
        done = a->done;
        pthread_mutex_unlock(&a->mu);
    }
}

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
    cur = 0;
    bad += vsfs_readdir(e.fs, &cur, name) != 1 || strcmp(name, "n1") != 0 || cur != 2;
    /* The cursor is a slot number: a call returns the first name at or after it and sets it to
     * the slot after that name's, wherever a listing started. */
    CHECK(bad == 0);
    put_entry(&e, 2, 0, "");
    put_entry(&e, 4, fake_file(&e, 0, 0), "n4");
    /* Each call reads the directory as it is then: a listing skips a name removed after it
     * started and returns one added ahead of its cursor. */
    CHECK(vsfs_readdir(e.fs, &cur, name) == 1 && strcmp(name, "n3") == 0 && cur == 4 &&
          vsfs_readdir(e.fs, &cur, name) == 1 && strcmp(name, "n4") == 0 && cur == 5);
    put_entry(&e, RD_SLOTS, fake_file(&e, 0, 0), "n10");
    cur = RD_SLOTS - 1;
    /* Each call reads the directory as it is then: a slot appended since the last call shows. */
    CHECK(vsfs_readdir(e.fs, &cur, name) == 1 && strcmp(name, "n10") == 0 && cur == RD_SLOTS + 1);

    /* A call returns a name the directory held at one instant: right after the call first releases
     * dir, a change under dir exclusive removes n1 (slot 1) and then names "c" in slot 0. */
    struct dc_arg dc = {.e = &e};
    pthread_mutex_init(&dc.mu, NULL);
    hook_fn = dir_change_in_window;
    hook_arg = &dc;
    hook_rw = &e.fs->dir;
    cur = 0;
    int got = vsfs_readdir(e.fs, &cur, name);
    hook_rw = NULL;
    if (dc.started) {
        pthread_join(dc.th, NULL);
    }
    pthread_mutex_destroy(&dc.mu);
    /* The change runs only once the listing releases dir: one that never takes dir fails here. */
    CHECK(dc.started && got == 1);
    /* A call reads the directory in one dir section: it returns n1 (before the change) or c
     * (after it). */
    CHECK((strcmp(name, "n1") == 0 && cur == 2) || (strcmp(name, "c") == 0 && cur == 1));

    /* A call's buffers are its own: right after a call from slot 3 first releases dir, a call from
     * slot 6 runs in another thread. */
    static struct rd_arg rd;
    rd.e = &e;
    rd.rc = -1;
    pthread_mutex_init(&rd.mu, NULL);
    hook_fn = readdir_in_window;
    hook_arg = &rd;
    hook_rw = &e.fs->dir;
    cur = 3;
    got = vsfs_readdir(e.fs, &cur, name);
    hook_rw = NULL;
    if (rd.started) {
        pthread_join(rd.th, NULL);
    }
    pthread_mutex_destroy(&rd.mu);
    CHECK(got == 1 && strcmp(name, "n3") == 0 && cur == 4);
    CHECK(rd.started && rd.rc == 1 && strcmp(rd.name, "n6") == 0);

    /* A listing takes dir shared. */
    int rc = -1;
    CHECK(lock_probe(&e, &e.fs->dir, 0, 1, RL_READDIR, NULL, 0, &rc) && rc == 1);
    CHECK(!lock_probe(&e, &e.fs->dir, 1, 0, RL_READDIR, NULL, 0, &rc) && rc == 1);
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

    /* An unlink of an absent name changes nothing. */
    CHECK(vsfs_unlink(e.fs, "gamma") == -ENOENT);
    /* An unlink of a name no one has open removes it and frees its file at once. */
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

    /* An unlink of an absent name fails. */
    CHECK(vsfs_unlink(e.fs, "eps") == -ENOENT);
    uint32_t d = fake_file(&e, 0, 0);
    put_entry(&e, 0, d, "delta");
    put_entry(&e, 1, fake_file(&e, 0, 0), "eps");
    /* Each unlink reads the directory anew: a name added since the last call is removed. */
    CHECK(vsfs_unlink(e.fs, "eps") == 0 && entry_of(&e, "eps") == 0);
    uint32_t g = fake_file(&e, 0, 0);
    put_entry(&e, 1, g, "phi");
    /* A create takes a slot empty in the directory it reads: one filled since is kept. */
    CHECK(vsfs_open(e.fs, "zeta", 1, &x) == 0 && entry_of(&e, "phi") == g &&
          entry_of(&e, "delta") == d && entry_of(&e, "zeta") == x);
    put_entry(&e, 0, 0, "");
    /* A create takes a slot empty in the directory it reads: one emptied since is reused. */
    CHECK(vsfs_open(e.fs, "eta", 1, &x) == 0 && slot_of(&e, "eta") == 0);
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
    /* A close or an unlink may wait for a write of the file in progress, but not while it holds
     * dir or ref_mu: the name goes at once. */
    CHECK(open_ok(&e, "a", 0) == a);
    CHECK(locks_free_while_waiting(&e, RL_CLOSE, a));
    CHECK(locks_free_while_waiting(&e, RL_UNLINK, a));
    CHECK(fs_locks_free(&e));
    /* The name goes at once; the file stays while references to it remain. */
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

/* refs and unlinked change only under ref_mu, an open (with or without create) holds dir from its
 * lookup until it has its reference, and an unlink's choice between freeing and marking holds
 * against a concurrent close. */
static void ref_locks(void)
{
    struct env e;
    env_setup(&e);
    uint32_t a = open_ok(&e, "a", 1), got = 0;
    CHECK(rl_run(&e, RL_OPEN, 0, 1, &got) == 0 && got == a);
    /* Each open that succeeds takes exactly one reference. */
    CHECK(e.fs->refs[a] == 2);
    CHECK(rl_run(&e, RL_OPEN_CREATE, 0, 1, &got) == 0 && got == a);
    CHECK(e.fs->refs[a] == 3);
    CHECK(vsfs_close(e.fs, a) == 0);
    CHECK(rl_run(&e, RL_CLOSE, a, 0, NULL) == 0);
    CHECK(e.fs->refs[a] == 1);
    CHECK(rl_run(&e, RL_UNLINK, 0, 0, NULL) == 0);
    CHECK(e.fs->unlinked[a] && fake_inode_free_calls(a) == 0);
    CHECK(rl_run(&e, RL_CLOSE, a, 0, NULL) == 0);
    CHECK(e.fs->refs[a] == 0 && !e.fs->unlinked[a] && fake_inode_free_calls(a) == 1);

    /* An unlink reads refs under ref_mu: the last close of "g" runs while the unlink waits for
     * ref_mu (the test, holding ref_mu, makes its effect: refs 1 -> 0, unlinked still 0), so the
     * unlink must free the file. */
    uint32_t g = open_ok(&e, "g", 1), gfrees = fake_inode_free_calls(g);
    struct rl_arg ua = {.e = &e, .op = RL_UNLINK, .name = "g", .rc = -1};
    const struct timespec pause = {0, LP_PAUSE_MS * 1000 * 1000};
    pthread_t uth;
    pthread_mutex_init(&ua.mu, NULL);
    pthread_mutex_lock(&e.fs->ref_mu);
    if (pthread_create(&uth, NULL, rl_call, &ua) != 0) {
        pthread_mutex_unlock(&e.fs->ref_mu);
        CHECK(0);
        test_stop();
    }
    nanosleep(&pause, NULL);
    CHECK(e.fs->refs[g] == 1 && !e.fs->unlinked[g]);
    e.fs->refs[g]--;
    pthread_mutex_unlock(&e.fs->ref_mu);
    pthread_join(uth, NULL);
    pthread_mutex_destroy(&ua.mu);
    CHECK(ua.rc == 0 && fake_inode_free_calls(g) == gfrees + 1);
    CHECK(e.fs->refs[g] == 0 && !e.fs->unlinked[g]);

    /* A close reads unlinked under ref_mu: the unlink of "k" takes effect while its last close
     * waits for ref_mu (the test removes the entry, then, holding ref_mu, marks the file, whose
     * refs is 1), so the close must free the file. */
    uint32_t k = open_ok(&e, "k", 1), kfrees = fake_inode_free_calls(k);
    int kslot = slot_of(&e, "k");
    CHECK(kslot >= 0);
    if (kslot >= 0) {
        put_entry(&e, (uint32_t)kslot, 0, "");
    }
    struct rl_arg ca = {.e = &e, .op = RL_CLOSE, .ino = k, .rc = -1};
    pthread_t cth;
    pthread_mutex_init(&ca.mu, NULL);
    pthread_mutex_lock(&e.fs->ref_mu);
    if (pthread_create(&cth, NULL, rl_call, &ca) != 0) {
        pthread_mutex_unlock(&e.fs->ref_mu);
        CHECK(0);
        test_stop();
    }
    nanosleep(&pause, NULL);
    /* The close waits for ref_mu, held here: it reads refs and unlinked only under it. */
    CHECK(e.fs->refs[k] == 1 && !e.fs->unlinked[k]);
    e.fs->unlinked[k] = 1;
    pthread_mutex_unlock(&e.fs->ref_mu);
    pthread_join(cth, NULL);
    pthread_mutex_destroy(&ca.mu);
    CHECK(ca.rc == 0 && fake_inode_free_calls(k) == kfrees + 1);
    CHECK(e.fs->refs[k] == 0 && !e.fs->unlinked[k]);

    /* A close of the last reference runs right after the unlink first releases ref_mu, where any
     * concurrent close can run: the unlink's choice between freeing and marking still leaves the
     * file freed exactly once. */
    uint32_t b = open_ok(&e, "b", 1), frees = fake_inode_free_calls(b);
    struct win_arg w = {.e = &e, .ino = b, .rc = -1};
    pthread_mutex_init(&w.mu, NULL);
    hook_fn = close_in_window;
    hook_arg = &w;
    hook_mu = &e.fs->ref_mu;
    CHECK(vsfs_unlink(e.fs, "b") == 0);
    hook_mu = NULL;
    /* The close runs once the unlink releases ref_mu: one that never takes ref_mu fails here. */
    CHECK(w.started);
    if (w.started) {
        pthread_join(w.th, NULL);
    }
    /* Whichever ran first, the file is freed exactly once: the unlink decides between freeing and
     * marking in one ref_mu section. */
    CHECK(w.rc == 0 && fake_inode_free_calls(b) == frees + 1);
    CHECK(e.fs->refs[b] == 0 && !e.fs->unlinked[b]);
    pthread_mutex_destroy(&w.mu);

    /* The close that drops an unlinked file's last reference clears unlinked in that same ref_mu
     * section: no release of ref_mu leaves the file marked open with no reference, or an unlink
     * that reads unlinked could free it a second time. */
    uint32_t h = open_ok(&e, "h", 1), hfrees = fake_inode_free_calls(h);
    CHECK(vsfs_unlink(e.fs, "h") == 0 && e.fs->unlinked[h]);
    struct ri_arg ri = {.e = &e, .ino = h};
    hook_fn = check_ref_invariant;
    hook_arg = &ri;
    hook_mu = &e.fs->ref_mu;
    CHECK(vsfs_close(e.fs, h) == 0);
    hook_mu = NULL;
    CHECK(ri.seen && !ri.broken);
    CHECK(fake_inode_free_calls(h) == hfrees + 1 && e.fs->refs[h] == 0 && !e.fs->unlinked[h]);

    /* Right after an open of "a" (absent with create; present without and with create) first
     * releases dir, an unlink of "a" and a create of "c" run. In whichever order the calls took
     * effect, the file the open returns is live and not c's, and it is marked unlinked exactly when
     * "a" no longer names it. */
    for (int k = 0; k < 3; ++k) {
        int create = k != 1;
        if (k > 0) {
            CHECK(vsfs_close(e.fs, open_ok(&e, "a", 1)) == 0);
        }
        struct uw_arg u = {.e = &e, .unlink_rc = 1, .open_rc = 1};
        uint32_t f = 0;
        pthread_mutex_init(&u.mu, NULL);
        hook_fn = unlink_create_in_window;
        hook_arg = &u;
        hook_rw = &e.fs->dir;
        int rc = vsfs_open(e.fs, "a", create, &f);
        hook_rw = NULL;
        /* The change runs once the open releases dir: an open that never takes dir fails here. */
        CHECK(u.started);
        if (u.started) {
            pthread_join(u.th, NULL);
        }
        pthread_mutex_destroy(&u.mu);
        CHECK(u.open_rc == 0 && (u.unlink_rc == 0 || u.unlink_rc == -ENOENT));
        CHECK(entry_of(&e, "c") == u.ino);
        CHECK(rc == 0 || (rc == -ENOENT && !create && u.unlink_rc == 0));
        if (rc == 0 && f > VSFS_ROOT_INUM && f < VSFS_NINODES) {
            int named = entry_of(&e, "a") == f;
            CHECK(f != u.ino && rec_of(&e, f).type == 1);
            CHECK(e.fs->refs[f] == 1 && (e.fs->unlinked[f] != 0) == !named);
            CHECK(vsfs_close(e.fs, f) == 0);
        }
        vsfs_unlink(e.fs, "a");
        CHECK(u.open_rc != 0 || vsfs_close(e.fs, u.ino) == 0);
        vsfs_unlink(e.fs, "c");
    }
    env_teardown(&e);
}

struct cw_arg {
    struct env *e;
    const char *name;
    pthread_t th;
    int started;
    int rc;
    uint32_t ino;
    pthread_mutex_t mu;
    int done;         /* under mu */
};

static void *win_create(void *p)
{
    struct cw_arg *w = p;
    uint32_t ino = 0;
    int rc = vsfs_open(w->e->fs, w->name, 1, &ino);
    pthread_mutex_lock(&w->mu);
    w->rc = rc;
    w->ino = ino;
    w->done = 1;
    pthread_mutex_unlock(&w->mu);
    return NULL;
}

/* Runs a create of w->name in a thread of its own and waits for it, up to WIN_WAIT_MS, as
 * close_in_window does. */
static void create_in_window(void *p)
{
    struct cw_arg *w = p;
    const struct timespec ms = {0, 1000 * 1000};
    int done = 0;
    w->started = pthread_create(&w->th, NULL, win_create, w) == 0;
    for (int t = 0; w->started && !done && t < WIN_WAIT_MS; ++t) {
        nanosleep(&ms, NULL);
        pthread_mutex_lock(&w->mu);
        done = w->done;
        pthread_mutex_unlock(&w->mu);
    }
}

/* Every inode but 0, 1 and the root's can hold a file; one more create fails and adds no name. */
static void create_until_enospc(void)
{
    struct env e;
    env_setup(&e);
    char name[NAMESZ];
    uint8_t seen[VSFS_NINODES] = {0};
    uint32_t first = 0;
    for (int i = 0; i < NFILES - 1; ++i) {
        snprintf(name, sizeof name, "file-%02d", i);
        uint32_t ino = open_ok(&e, name, 1);
        CHECK(!seen[ino]);
        seen[ino] = 1;
        first = i == 0 ? ino : first;
    }

    /* With one inode left, a second create of the same new name runs right after the first create
     * first releases dir. */
    snprintf(name, sizeof name, "file-%02d", NFILES - 1);
    struct cw_arg w = {.e = &e, .name = name, .rc = 1};
    uint32_t last = 0;
    pthread_mutex_init(&w.mu, NULL);
    hook_fn = create_in_window;
    hook_arg = &w;
    hook_rw = &e.fs->dir;
    int rc = vsfs_open(e.fs, name, 1, &last);
    hook_rw = NULL;
    /* The create runs once the open releases dir: an open that never takes dir fails here. */
    CHECK(w.started);
    if (w.started) {
        pthread_join(w.th, NULL);
    }
    pthread_mutex_destroy(&w.mu);
    /* Both return 0 and the same file: -ENOSPC is only for a name that is absent while no inode is
     * free, so the new inode is taken under dir exclusive, in the step that adds the name. */
    CHECK(rc == 0 && w.rc == 0 && last == w.ino);

    /* What *ino holds on entry is not an input: here it names a live file. */
    uint32_t x = first;
    CHECK(vsfs_open(e.fs, "extra", 1, &x) == -ENOSPC);
    /* A failed create holds no lock and adds no name. */
    CHECK(fs_locks_free(&e));
    CHECK(vsfs_open(e.fs, "extra", 0, &x) == -ENOENT);
    CHECK(fs_locks_free(&e));
    /* A failed open takes no reference. */
    CHECK(e.fs->refs[first] == 1);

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

#define US_THREADS 8
#define US_ROUNDS  16

struct us_arg {
    struct env *e;
    pthread_barrier_t *bar;
    int rc[US_ROUNDS];
};

static void *us_rounds(void *p)
{
    struct us_arg *a = p;
    char name[NAMESZ];
    for (int r = 0; r < US_ROUNDS; ++r) {
        snprintf(name, sizeof name, "s%d", r);
        pthread_barrier_wait(a->bar);
        a->rc[r] = vsfs_unlink(a->e->fs, name);
    }
    return NULL;
}

/* Threads that unlink one name at once: exactly one removes it and frees the file, once, also when
 * a create reuses the name's slot and number between two of them. */
static void concurrent_unlink_same_name(void)
{
    struct env e;
    env_setup(&e);
    char name[NAMESZ];
    uint32_t ino[US_ROUNDS];
    for (int r = 0; r < US_ROUNDS; ++r) {
        snprintf(name, sizeof name, "s%d", r);
        ino[r] = open_ok(&e, name, 1);
        CHECK(vsfs_close(e.fs, ino[r]) == 0);
    }
    fake_inode_set_latency_us(LAT_US);
    pthread_barrier_t bar;
    pthread_barrier_init(&bar, NULL, US_THREADS);
    static struct us_arg args[US_THREADS];
    pthread_t th[US_THREADS];
    for (int t = 0; t < US_THREADS; ++t) {
        args[t] = (struct us_arg){.e = &e, .bar = &bar};
    }
    if (start_threads(th, US_THREADS, us_rounds, args, sizeof args[0]) < US_THREADS) {
        test_stop();
    }
    join_threads(th, US_THREADS);
    pthread_barrier_destroy(&bar);
    fake_inode_set_latency_us(0);

    uint32_t bad = 0;
    for (int r = 0; r < US_ROUNDS; ++r) {
        int ok = 0;
        for (int t = 0; t < US_THREADS; ++t) {
            ok += args[t].rc[r] == 0;
            bad += args[t].rc[r] != 0 && args[t].rc[r] != -ENOENT;
        }
        bad += ok != 1 || fake_inode_free_calls(ino[r]) != 1;
    }
    CHECK(bad == 0);
    CHECK(dir_empty(&e));

    /* Right after an unlink of "a" first releases dir, another unlink removes "a" and a create of
     * "c" reuses its slot and its number: still exactly one unlink removes "a", and "c" stays. */
    uint32_t a = open_ok(&e, "a", 1), frees = fake_inode_free_calls(a);
    CHECK(vsfs_close(e.fs, a) == 0);
    struct uw_arg w = {.e = &e, .unlink_rc = 1, .open_rc = 1};
    pthread_mutex_init(&w.mu, NULL);
    hook_fn = unlink_create_in_window;
    hook_arg = &w;
    hook_rw = &e.fs->dir;
    int rc = vsfs_unlink(e.fs, "a");
    hook_rw = NULL;
    /* The change runs once the unlink releases dir: an unlink that never takes dir fails here. */
    CHECK(w.started);
    if (w.started) {
        pthread_join(w.th, NULL);
    }
    pthread_mutex_destroy(&w.mu);
    CHECK((rc == 0 && w.unlink_rc == -ENOENT) || (rc == -ENOENT && w.unlink_rc == 0));
    CHECK(w.open_rc == 0 && fake_inode_free_calls(a) == frees + 1);
    char names[2][NAMESZ];
    CHECK(list_names(&e, names, 2) == 1 && strcmp(names[0], "c") == 0);
    CHECK(w.open_rc != 0 || rec_of(&e, w.ino).type == 1);
    env_teardown(&e);
}

/* The last close of an unlinked file is still inside inode_free when its number is reused; the
 * reused number must behave as a fresh file's. */
#define RF_DELAY_US 300000
#define RF_WAIT_MS  5000

struct rf_arg {
    struct env *e;
    uint32_t ino;
    int rc;
};

static void *rf_close(void *p)
{
    struct rf_arg *a = p;
    a->rc = vsfs_close(a->e->fs, a->ino);
    return NULL;
}

static void reuse_after_free(void)
{
    struct env e;
    env_setup(&e);
    uint32_t x = open_ok(&e, "x", 1);
    CHECK(vsfs_unlink(e.fs, "x") == 0);
    fake_inode_set_free_delay_us(RF_DELAY_US);
    struct rf_arg arg = {.e = &e, .ino = x, .rc = -1};
    pthread_t th;
    if (start_threads(&th, 1, rf_close, &arg, sizeof arg) < 1) {
        test_stop();
    }
    for (int ms = 0; fake_inode_free_calls(x) == 0; ++ms) {
        if (ms == RF_WAIT_MS) {
            CHECK(fake_inode_free_calls(x) == 1);
            test_stop();
        }
        struct timespec ts = {0, 1000000};
        nanosleep(&ts, NULL);
    }
    /* Closed, y stays; unlinked while closed, it goes at once. */
    uint32_t y = open_ok(&e, "y", 1);
    CHECK(y == x);
    CHECK(vsfs_close(e.fs, y) == 0);
    CHECK(fake_inode_free_calls(x) == 1 && rec_of(&e, y).type == 1);
    if (fake_inode_free_calls(x) != 1) {
        test_stop();
    }
    CHECK(vsfs_unlink(e.fs, "y") == 0);
    CHECK(fake_inode_free_calls(x) == 2);
    if (fake_inode_free_calls(x) != 2) {
        test_stop();
    }
    /* Unlinked while open, z goes at its own last close, whenever the close of x ends. */
    uint32_t z = open_ok(&e, "z", 1);
    CHECK(z == x);
    CHECK(vsfs_unlink(e.fs, "z") == 0);
    join_threads(&th, 1);
    CHECK(arg.rc == 0);
    CHECK(vsfs_close(e.fs, z) == 0);
    CHECK(fake_inode_free_calls(x) == 3 && rec_of(&e, x).type == 0);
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
    {"concurrent_unlink_same_name", concurrent_unlink_same_name},
    {"reuse_after_free", reuse_after_free},
    {"concurrent_rw_same_file", concurrent_rw_same_file},
};

int main(int argc, char **argv)
{
    return test_main(argc, argv, cases, sizeof cases / sizeof cases[0], "test_fs");
}
