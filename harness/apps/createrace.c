/*
 * createrace [flags]: `scale` names that exist nowhere yet. In run, the threads start together and
 * each visits every name in the same order: it opens the name with FS_CREAT, notes the inode number
 * fs_fstat reports, writes its own record (thread t's at offset t * REC), reads it back and closes.
 * Once all are joined, run requires every thread to have got the same inode for a name and each
 * file to hold every thread's record; verify requires the directory to list exactly the names, once
 * each, and the files to hold every record.
 */
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "appio.h"

#define REC_UNITS 4
#define REC (REC_UNITS * STAMP_UNIT)

struct targ {
    const struct app_opts *o;
    unsigned t;
    pthread_barrier_t *start;
    uint32_t *ino;  /* the inode number this thread got for each name, 0 if none */
};

static void name_of(unsigned n, char *name, size_t sz)
{
    snprintf(name, sz, "cr-%u", n);
}

/* What the file of name n must hold: every thread's record. */
static void file_image(const struct app_opts *o, unsigned n, unsigned char *buf)
{
    for (unsigned t = 0; t < o->threads; t++) {
        stamp_fill(buf + (size_t)t * REC, REC_UNITS, (uint16_t)t, n, n, (uint64_t)t * REC);
    }
}

static void *thread_main(void *p)
{
    struct targ *a = p;
    unsigned char rec[REC], back[REC];
    char name[FS_NAME_MAX + 1], why[256];

    pthread_barrier_wait(a->start);
    for (unsigned n = 0; n < a->o->scale; n++) {
        name_of(n, name, sizeof name);
        int fd = fs_open(name, FS_RDWR | FS_CREAT);
        if (fd < 0) {
            app_fail("thread %u: fs_open(\"%s\", FS_CREAT) failed: %s", a->t, name,
                     strerror(errno));
            return NULL;
        }
        struct fs_stat st;
        if (fs_fstat(fd, &st) != 0) {
            app_fail("thread %u: fs_fstat of %s failed: %s", a->t, name, strerror(errno));
        } else {
            a->ino[n] = st.ino;
        }
        stamp_fill(rec, REC_UNITS, (uint16_t)a->t, n, n, (uint64_t)a->t * REC);
        ssize_t r = fs_pwrite(fd, rec, REC, (off_t)a->t * REC);
        if (r != REC) {
            app_fail("thread %u: pwrite of %s returned %zd (%s)", a->t, name, r,
                     r < 0 ? strerror(errno) : "short");
        } else if ((r = fs_pread(fd, back, REC, (off_t)a->t * REC)) != REC ||
                   stamp_diff(back, rec, REC, why, sizeof why) != 0) {
            app_fail("thread %u: reading its record of %s back: %s", a->t, name,
                     r != REC ? "wrong length" : why);
        }
        fs_close(fd);
    }
    return NULL;
}

/* Requires the file of name n to hold exactly every thread's record; returns its inode number. */
static uint32_t check_file(const struct app_opts *o, unsigned n, unsigned char *got,
                           unsigned char *want)
{
    char name[FS_NAME_MAX + 1], why[256];
    size_t size = (size_t)o->threads * REC;
    struct fs_stat st;
    uint32_t ino = 0;

    name_of(n, name, sizeof name);
    int fd = fs_open(name, FS_RDONLY);
    if (fd < 0) {
        app_fail("fs_open(\"%s\") failed: %s", name, strerror(errno));
        return 0;
    }
    if (fs_fstat(fd, &st) != 0) {
        app_fail("fs_fstat of %s failed: %s", name, strerror(errno));
    } else if (st.size != size) {
        app_fail("%s has size %llu, expected %zu", name, (unsigned long long)st.size, size);
    } else {
        ino = st.ino;
        file_image(o, n, want);
        ssize_t r = pread_full(fd, got, size + 1, 0);
        if (r != (ssize_t)size) {
            app_fail("reading %s returned %zd, expected %zu", name, r, size);
        } else if (stamp_diff(got, want, size, why, sizeof why) != 0) {
            app_fail("%s: %s", name, why);
        }
    }
    fs_close(fd);
    return ino;
}

static void run(const struct app_opts *o)
{
    struct targ *args = calloc(o->threads, sizeof *args);
    uint32_t *inos = calloc((size_t)o->threads * o->scale, sizeof *inos);
    unsigned char *got = malloc((size_t)o->threads * REC + 1);
    unsigned char *want = malloc((size_t)o->threads * REC);
    pthread_barrier_t start;
    if (!args || !inos || !got || !want || pthread_barrier_init(&start, NULL, o->threads) != 0) {
        app_fail("out of memory");
        goto out;
    }
    for (unsigned t = 0; t < o->threads; t++) {
        args[t] = (struct targ){.o = o, .t = t, .start = &start,
                                .ino = inos + (size_t)t * o->scale};
    }
    app_threads(o->threads, thread_main, args, sizeof *args);
    pthread_barrier_destroy(&start);
    for (unsigned n = 0; n < o->scale && !app_failed(); n++) {
        uint32_t ino = check_file(o, n, got, want);
        for (unsigned t = 0; t < o->threads && ino != 0; t++) {
            if (args[t].ino[n] != ino) {
                app_fail("thread %u got inode %u for cr-%u, which is inode %u", t, args[t].ino[n],
                         n, ino);
                break;
            }
        }
    }
out:
    free(args);
    free(inos);
    free(got);
    free(want);
}

static void verify(const struct app_opts *o)
{
    unsigned char *got = malloc((size_t)o->threads * REC + 1);
    unsigned char *want = malloc((size_t)o->threads * REC);
    struct dirlist d = {NULL, 0};
    if (!got || !want) {
        app_fail("out of memory");
        goto out;
    }
    if (dir_list(&d) != 0) {
        app_fail("fs_readdir failed: %s", strerror(errno));
        goto out;
    }
    long dup = dir_find_dup(&d);
    if (dup >= 0) {
        app_fail("the directory lists %s twice", d.names[dup]);
        goto out;
    }
    if (d.n != o->scale) {
        app_fail("the directory lists %zu names, expected %u", d.n, o->scale);
        goto out;
    }
    for (unsigned n = 0; n < o->scale && !app_failed(); n++) {
        check_file(o, n, got, want);
    }
out:
    dir_free(&d);
    free(got);
    free(want);
}

static int phases(const struct app_opts *o, struct app_phases *p)
{
    if ((uint64_t)o->threads * REC > FS_MAX_FILE_SIZE || o->threads > 0xFFFF) {
        fprintf(stderr, "createrace: --threads %u records do not fit in one file\n", o->threads);
        return -1;
    }
    p->run = run;
    p->verify = verify;
    return 0;
}

int main(int argc, char **argv)
{
    return app_main("createrace", argc, argv, 0, phases);
}
