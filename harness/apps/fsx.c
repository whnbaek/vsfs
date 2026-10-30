/*
 * fsx [flags]: setup creates one empty file fsx-<W> per thread. In run, thread W makes a seeded
 * random sequence of pwrite, pread and fstat calls on its own file, all within its first `scale`
 * blocks, against a model of the file held in memory, and compares every read and size with the
 * model as it goes. verify replays the model and compares each whole file after the remount.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "appio.h"
#include "syscalls.h"

#define BLOCK 4096u
#define OPS 150
#define IO_MAX_LEN 6000u

struct targ {
    const struct app_opts *o;
    unsigned t;
};

enum op_kind { OP_WRITE, OP_READ, OP_STAT };

struct op {
    enum op_kind kind;
    uint64_t off, len;
};

/* The reference file: bytes past size are always zero. Operations start in [0, max). */
struct model {
    unsigned char *buf;
    uint64_t size, max;
};

static unsigned char pat_byte(uint64_t key, uint64_t off)
{
    uint64_t s = key * 0x9e3779b97f4a7c15ull ^ (off >> 3);
    return (unsigned char)(app_rand(&s) >> (8 * (off & 7)));
}

static uint64_t op_key(const struct app_opts *o, unsigned w, unsigned op)
{
    return (o->seed << 40) ^ ((uint64_t)w << 24) ^ op;
}

static uint64_t writer_rng(const struct app_opts *o, unsigned w)
{
    uint64_t s = (o->seed << 24) ^ w;
    app_rand(&s);
    return s;
}

static struct op next_op(uint64_t *rng, uint64_t max)
{
    struct op op;
    unsigned pick = (unsigned)(app_rand(rng) % 100);
    op.off = app_rand(rng) % max;
    op.len = 1 + app_rand(rng) % IO_MAX_LEN;
    if (pick < 45) {
        op.kind = OP_WRITE;
        if (op.off + op.len > max) {
            op.len = max - op.off;
        }
    } else if (pick < 85) {
        op.kind = OP_READ;
    } else {
        op.kind = OP_STAT;
    }
    return op;
}

static void model_write(struct model *m, uint64_t key, const struct op *op)
{
    for (uint64_t i = 0; i < op->len; i++) {
        m->buf[op->off + i] = pat_byte(key, op->off + i);
    }
    if (op->off + op->len > m->size) {
        m->size = op->off + op->len;
    }
}

static void file_name(unsigned w, char *name, size_t sz)
{
    snprintf(name, sz, "fsx-%u", w);
}

/* An empty model of the file; buf is NULL when it cannot be allocated. */
static struct model model_new(const struct app_opts *o)
{
    uint64_t max = (uint64_t)o->scale * BLOCK;
    struct model m = {calloc(1, (size_t)max), 0, max};
    return m;
}

static void setup(const struct app_opts *o)
{
    for (unsigned w = 0; w < o->threads; w++) {
        char name[32];
        file_name(w, name, sizeof name);
        int fd = fs_open(name, FS_RDWR | FS_CREAT);
        if (fd < 0) {
            app_fail("create %s: %s", name, strerror(errno));
            return;
        }
        fs_close(fd);
    }
}

static void *writer(void *p)
{
    struct targ *a = p;
    const struct app_opts *o = a->o;
    unsigned w = a->t;
    char name[32];
    file_name(w, name, sizeof name);
    struct model m = model_new(o);
    unsigned char *io = malloc(IO_MAX_LEN);
    int fd = fs_open(name, FS_RDWR);
    if (!m.buf || !io || fd < 0) {
        app_fail("writer %u: cannot start: %s", w, fd < 0 ? strerror(errno) : "out of memory");
        goto out;
    }
    uint64_t rng = writer_rng(o, w);
    for (unsigned i = 0; i < OPS; i++) {
        struct op op = next_op(&rng, m.max);
        switch (op.kind) {
        case OP_WRITE: {
            uint64_t key = op_key(o, w, i);
            for (uint64_t k = 0; k < op.len; k++) {
                io[k] = pat_byte(key, op.off + k);
            }
            ssize_t r = fs_pwrite(fd, io, op.len, (off_t)op.off);
            if (r != (ssize_t)op.len) {
                app_fail("writer %u op %u: pwrite(%llu, %llu) returned %zd (%s)", w, i, (unsigned long long)op.off,
                         (unsigned long long)op.len, r, r < 0 ? strerror(errno) : "short");
                goto out;
            }
            model_write(&m, key, &op);
            break;
        }
        case OP_READ: {
            uint64_t want = op.off >= m.size ? 0 : (m.size - op.off < op.len ? m.size - op.off : op.len);
            ssize_t r = fs_pread(fd, io, op.len, (off_t)op.off);
            if (r != (ssize_t)want) {
                app_fail("writer %u op %u: pread(%llu, %llu) returned %zd, expected %llu", w, i,
                         (unsigned long long)op.off, (unsigned long long)op.len, r, (unsigned long long)want);
                goto out;
            }
            for (uint64_t k = 0; k < want; k++) {
                if (io[k] != m.buf[op.off + k]) {
                    app_fail("writer %u op %u: byte %llu of the file is 0x%02x, expected 0x%02x", w, i,
                             (unsigned long long)(op.off + k), io[k], m.buf[op.off + k]);
                    goto out;
                }
            }
            break;
        }
        case OP_STAT: {
            struct fs_stat st = {0};
            if (app_fstat(fd, &st) != 0 || st.size != m.size) {
                app_fail("writer %u op %u: fstat size is %llu, expected %llu", w, i, (unsigned long long)st.size,
                         (unsigned long long)m.size);
                goto out;
            }
            break;
        }
        }
    }
out:
    if (fd >= 0) {
        fs_close(fd);
    }
    free(m.buf);
    free(io);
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
    app_threads(o->threads, writer, args, sizeof *args);
    free(args);
}

static void verify_writer(const struct app_opts *o, unsigned w)
{
    char name[32];
    file_name(w, name, sizeof name);
    struct model m = model_new(o);
    unsigned char *got = malloc((size_t)m.max);
    int fd = fs_open(name, FS_RDONLY);
    if (!m.buf || !got || fd < 0) {
        app_fail("open %s: %s", name, fd < 0 ? strerror(errno) : "out of memory");
        goto out;
    }
    uint64_t rng = writer_rng(o, w);
    for (unsigned i = 0; i < OPS; i++) {
        struct op op = next_op(&rng, m.max);
        if (op.kind == OP_WRITE) {
            model_write(&m, op_key(o, w, i), &op);
        }
    }
    struct fs_stat st = {0};
    if (app_fstat(fd, &st) != 0 || st.size != m.size) {
        app_fail("%s has size %llu, expected %llu", name, (unsigned long long)st.size,
                 (unsigned long long)m.size);
        goto out;
    }
    ssize_t r = fs_pread(fd, got, (size_t)m.size, 0);
    if (r != (ssize_t)m.size) {
        app_fail("pread of all of %s returned %zd, expected %llu", name, r, (unsigned long long)m.size);
        goto out;
    }
    for (uint64_t k = 0; k < m.size; k++) {
        if (got[k] != m.buf[k]) {
            app_fail("%s: byte %llu is 0x%02x, expected 0x%02x", name, (unsigned long long)k, got[k], m.buf[k]);
            goto out;
        }
    }
out:
    if (fd >= 0) {
        fs_close(fd);
    }
    free(m.buf);
    free(got);
}

static void verify(const struct app_opts *o)
{
    for (unsigned w = 0; w < o->threads && !app_failed(); w++) {
        verify_writer(o, w);
    }
}

static int phases(const struct app_opts *o, struct app_phases *p)
{
    if (strcmp(o->variant, "") != 0) {
        fprintf(stderr, "fsx: unknown variant %s (it takes none)\n", o->variant);
        return -1;
    }
    if ((uint64_t)o->scale * BLOCK > FS_MAX_FILE_SIZE) {
        fprintf(stderr, "fsx: --scale takes at most %lld blocks\n", FS_MAX_FILE_SIZE / BLOCK);
        return -1;
    }
    p->setup = setup;
    p->run = run;
    p->verify = verify;
    return 0;
}

int main(int argc, char **argv)
{
    return app_main("fsx", argc, argv, 0, phases);
}
