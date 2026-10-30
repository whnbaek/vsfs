/*
 * pagedb [flags]: a page file of `scale` pages of PAGE_BYTES (a page is PAGE_UNITS stamped units and
 * straddles block boundaries), written in setup. In run, thread t is a writer when t is even and a
 * reader when t is odd: writers rewrite whole pages in place, readers read whole pages and require
 * each to be one whole version. verify requires every page to be the initial version or the last
 * write of some writer to it.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "appio.h"
#include "syscalls.h"
#include "stamp.h"

#define PAGE_UNITS 188
#define PAGE_BYTES (PAGE_UNITS * STAMP_UNIT)
#define ITERATIONS 100
#define INITIAL_WRITER 0xFFFFu
#define FILE_NAME "pagedb.db"

struct targ {
    const struct app_opts *o;
    unsigned t;
};

static uint64_t page_seed(const struct app_opts *o, unsigned w, unsigned salt)
{
    uint64_t s = (o->seed << 24) ^ ((uint64_t)w << 8) ^ salt;
    app_rand(&s);
    return s;
}

static uint64_t page_pos(unsigned page)
{
    return (uint64_t)page * PAGE_BYTES;
}

/* Returns 0 when buf is one intact version of page, with its (writer, seq); else -1 and a reason. */
static int page_check(const unsigned char *buf, unsigned page, uint16_t *writer, uint32_t *seq, char *why,
                      size_t whysz)
{
    struct stamp first;
    memset(&first, 0, sizeof first);
    for (unsigned u = 0; u < PAGE_UNITS; u++) {
        struct stamp s;
        int r = stamp_check(buf + (size_t)u * STAMP_UNIT, &s);
        if (r <= 0) {
            snprintf(why, whysz, "page %u unit %u is %s", page, u, r == 0 ? "all zero" : "corrupt");
            return -1;
        }
        if (u == 0) {
            first = s;
        }
        if (s.writer != first.writer || s.seq != first.seq) {
            snprintf(why, whysz, "page %u is torn: unit 0 is writer %u seq %u, unit %u is writer %u seq %u", page,
                     first.writer, first.seq, u, s.writer, s.seq);
            return -1;
        }
        if (s.unit != u || s.nunits != PAGE_UNITS || s.tag != page || s.pos != page_pos(page) + (uint64_t)STAMP_UNIT * u) {
            snprintf(why, whysz, "page %u unit %u is misplaced", page, u);
            return -1;
        }
    }
    *writer = first.writer;
    *seq = first.seq;
    return 0;
}

static void setup(const struct app_opts *o)
{
    int fd = fs_open(FILE_NAME, FS_RDWR | FS_CREAT);
    unsigned char *buf = malloc(PAGE_BYTES);
    if (fd < 0 || !buf) {
        app_fail("create %s: %s", FILE_NAME, fd < 0 ? strerror(errno) : "out of memory");
        goto out;
    }
    for (unsigned p = 0; p < o->scale; p++) {
        stamp_fill(buf, PAGE_UNITS, INITIAL_WRITER, 0, p, page_pos(p));
        ssize_t r = fs_pwrite(fd, buf, PAGE_BYTES, (off_t)page_pos(p));
        if (r != PAGE_BYTES) {
            app_fail("initial write of page %u returned %zd", p, r);
            goto out;
        }
    }
out:
    if (fd >= 0) {
        fs_close(fd);
    }
    free(buf);
}

static void *thread_main(void *p)
{
    struct targ *a = p;
    const struct app_opts *o = a->o;
    unsigned w = a->t;
    int writer = a->t % 2 == 0;
    int fd = fs_open(FILE_NAME, writer ? FS_RDWR : FS_RDONLY);
    unsigned char *buf = malloc(PAGE_BYTES);
    if (fd < 0 || !buf) {
        app_fail("thread %u: open %s: %s", w, FILE_NAME, fd < 0 ? strerror(errno) : "out of memory");
        goto out;
    }
    uint64_t rng = page_seed(o, w, writer ? 1 : 2);
    for (unsigned i = 0; i < ITERATIONS; i++) {
        unsigned page = (unsigned)(app_rand(&rng) % o->scale);
        if (writer) {
            stamp_fill(buf, PAGE_UNITS, (uint16_t)w, i + 1, page, page_pos(page));
            ssize_t r = fs_pwrite(fd, buf, PAGE_BYTES, (off_t)page_pos(page));
            if (r != PAGE_BYTES) {
                app_fail("writer %u: pwrite of page %u returned %zd (%s)", w, page, r,
                         r < 0 ? strerror(errno) : "short");
                break;
            }
        } else {
            char why[200];
            uint16_t pw;
            uint32_t ps;
            ssize_t r = fs_pread(fd, buf, PAGE_BYTES, (off_t)page_pos(page));
            if (r != PAGE_BYTES) {
                app_fail("reader %u: pread of page %u returned %zd (%s)", w, page, r,
                         r < 0 ? strerror(errno) : "short");
                break;
            }
            if (page_check(buf, page, &pw, &ps, why, sizeof why) != 0) {
                app_fail("reader %u: %s", w, why);
                break;
            }
        }
    }
out:
    if (fd >= 0) {
        fs_close(fd);
    }
    free(buf);
    return NULL;
}

static void run(const struct app_opts *o)
{
    struct targ *args = calloc(o->threads, sizeof *args);
    if (!args) {
        app_fail("out of memory");
        return;
    }
    for (unsigned t = 0; t < o->threads; t++) {
        args[t].o = o;
        args[t].t = t;
    }
    app_threads(o->threads, thread_main, args, sizeof *args);
    free(args);
}

/* Page p must be the initial version when no writer wrote it, else the last write of one of them. */
static void verify(const struct app_opts *o)
{
    unsigned nw = (o->threads + 1) / 2;
    uint32_t *last = calloc((size_t)nw * o->scale, sizeof *last);
    unsigned char *buf = malloc(PAGE_BYTES);
    int fd = fs_open(FILE_NAME, FS_RDONLY);
    struct fs_stat st = {0};
    if (!last || !buf || fd < 0) {
        app_fail("open %s: %s", FILE_NAME, fd < 0 ? strerror(errno) : "out of memory");
        goto out;
    }
    for (unsigned k = 0; k < nw; k++) {
        uint64_t rng = page_seed(o, 2 * k, 1);
        for (unsigned i = 0; i < ITERATIONS; i++) {
            last[(size_t)k * o->scale + app_rand(&rng) % o->scale] = i + 1;
        }
    }
    if (app_fstat(fd, &st) != 0 || st.size != (uint64_t)o->scale * PAGE_BYTES) {
        app_fail("%s has size %llu, expected %llu", FILE_NAME, (unsigned long long)st.size,
                 (unsigned long long)o->scale * PAGE_BYTES);
        goto out;
    }
    for (unsigned p = 0; p < o->scale; p++) {
        char why[200];
        uint16_t pw;
        uint32_t ps;
        ssize_t r = fs_pread(fd, buf, PAGE_BYTES, (off_t)page_pos(p));
        if (r != PAGE_BYTES) {
            app_fail("pread of page %u returned %zd", p, r);
            goto out;
        }
        if (page_check(buf, p, &pw, &ps, why, sizeof why) != 0) {
            app_fail("%s", why);
            goto out;
        }
        int written = 0, ok = 0;
        for (unsigned k = 0; k < nw; k++) {
            uint32_t l = last[(size_t)k * o->scale + p];
            written |= l != 0;
            ok |= l != 0 && pw == 2 * k && ps == l;
        }
        if (!written ? !(pw == INITIAL_WRITER && ps == 0) : !ok) {
            app_fail("page %u holds writer %u seq %u, which is not %s", p, pw, ps,
                     written ? "the last write of a writer" : "the initial version");
            goto out;
        }
    }
out:
    if (fd >= 0) {
        fs_close(fd);
    }
    free(last);
    free(buf);
}

static int phases(const struct app_opts *o, struct app_phases *p)
{
    if (o->scale * (uint64_t)PAGE_BYTES > FS_MAX_FILE_SIZE) {
        fprintf(stderr, "pagedb: --scale %u pages do not fit in one file\n", o->scale);
        return -1;
    }
    p->setup = setup;
    p->run = run;
    p->verify = verify;
    return 0;
}

int main(int argc, char **argv)
{
    return app_main("pagedb", argc, argv, 0, phases);
}
