#include "app.h"

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "frame.h"
#include "fsctl.h"
#include "fs.h"

const char *const app_phase_name[] = {"format", "setup", "run", "verify", "mount"};

/*
 * The first failure's message is kept under fail_mu, which only failing threads and the end of the
 * phase take. failed is set after the message and read with no ordering, so polling it creates no
 * happens-before between threads that make file-system calls.
 */
static pthread_mutex_t fail_mu = PTHREAD_MUTEX_INITIALIZER;
static int fail_recorded;
static char fail_msg[512];
static atomic_int failed;
static atomic_int unjoined;

static const char *prog_name, *phase_name;
static int ctl_fd = -1;

/* A line for the parent, at most PIPE_BUF bytes so that one write delivers it whole. */
struct line {
    size_t n;
    char s[PIPE_BUF];
};

_Static_assert(sizeof fail_msg * 6 + 256 <= PIPE_BUF, "a result line fits in one pipe write");
_Static_assert(sizeof ((struct vdisk_stats *)0)->first_violation * 6 + 256 <= PIPE_BUF,
               "a statistics line fits in one pipe write");

static void put(struct line *l, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static void put(struct line *l, const char *fmt, ...)
{
    va_list ap;
    size_t room = sizeof l->s - 1 - l->n;   /* one byte stays free for the newline */

    va_start(ap, fmt);
    int r = vsnprintf(l->s + l->n, room + 1, fmt, ap);
    va_end(ap);
    if (r > 0) {
        l->n += (size_t)r < room ? (size_t)r : room;
    }
}

static void put_str(struct line *l, const char *s)
{
    put(l, "\"");
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            put(l, "\\%c", c);
        } else if (c < 0x20 || c == 0x7f) {
            put(l, "\\u%04x", c);
        } else {
            put(l, "%c", c);
        }
    }
    put(l, "\"");
}

static void send_line(struct line *l)
{
    l->s[l->n++] = '\n';
    for (size_t off = 0; off < l->n;) {
        ssize_t r = write(ctl_fd, l->s + off, l->n - off);
        if (r < 0 && errno == EINTR) {
            continue;
        }
        if (r <= 0) {
            return;
        }
        off += (size_t)r;
    }
}

static void send_result(void)
{
    struct line l = {0};
    char msg[sizeof fail_msg];

    pthread_mutex_lock(&fail_mu);
    int f = fail_recorded;
    memcpy(msg, fail_msg, sizeof msg);
    pthread_mutex_unlock(&fail_mu);

    put(&l, "{\"prog\":");
    put_str(&l, prog_name);
    put(&l, ",\"mode\":");
    put_str(&l, phase_name);
    put(&l, ",\"ok\":%s,\"fail\":", f ? "false" : "true");
    put_str(&l, f ? msg : "");
    put(&l, "}");
    send_line(&l);
    if (f) {
        fprintf(stderr, "%s: %s: %s\n", prog_name, phase_name, msg);
    }
}

/*
 * One line: the members in head, then the statistics of the disk requests this phase made. The
 * counts a phase inherits at the fork are the parent's checker reads, which are serial and in range
 * and so never count a violation.
 */
static void send_stats(const char *head, const struct vdisk_stats *base)
{
    struct line l = {0};
    struct vdisk_stats s;

    fsctl_stats(&s);
    put(&l, "{%s,\"violations\":%llu,\"first_violation\":", head,
        (unsigned long long)(s.violations - base->violations));
    put_str(&l, s.first_violation);
    put(&l, ",\"reads\":%llu,\"writes\":%llu}", (unsigned long long)(s.reads - base->reads),
        (unsigned long long)(s.writes - base->writes));
    send_line(&l);
}

static void send_status(const char *status, int err, const struct vdisk_stats *base)
{
    char head[64];

    snprintf(head, sizeof head, "\"status\":\"%s\",\"err\":%d", status, err);
    send_stats(head, base);
}

void app_run_phase(const char *prog, enum app_phase phase, void (*fn)(const struct app_opts *),
                   const struct app_opts *o, vdisk_t *disk, int fd)
{
    struct vdisk_stats base;
    int r, err;

    prog_name = prog;
    phase_name = app_phase_name[phase];
    ctl_fd = fd;
    if (phase == APP_FORMAT) {
        r = vsfs_format(disk, VSFS_NINODES);
        if (r < 0) {
            app_fail("vsfs_format failed: %s", strerror(-r));
        } else if (r > 0) {
            app_fail("vsfs_format returned %d", r);
        }
        send_result();
        exit(app_failed() ? 1 : 0);
    }

    vdisk_get_stats(disk, &base);
    fsctl_set_latency_us(o->latency_us);
    if (fsctl_mount(disk) != 0) {
        err = errno;
        app_fail("vsfs_mount failed: %s", strerror(err));
        send_result();
        send_status("mount_failed", err, &base);
        exit(3);
    }
    if (fn) {
        fn(o);
    }
    if (atomic_load_explicit(&unjoined, memory_order_relaxed)) {
        send_result();
        fflush(stdout);
        _exit(1);
    }
    send_result();

    /* Gates first, so that no close stalls at a gate the phase left armed. */
    for (int g = 0; g < VDISK_MAX_GATES; g++) {
        fsctl_gate_release(g);
    }
    fsctl_close_all();
    send_stats("\"drained\":true", &base);
    r = fsctl_unmount();
    err = r == 0 ? 0 : errno;
    send_status(r == 0 ? "ok" : "unmount_failed", err, &base);
    exit(app_failed() ? 1 : r != 0 ? 4 : 0);
}

void app_fail(const char *fmt, ...)
{
    va_list ap;

    pthread_mutex_lock(&fail_mu);
    if (!fail_recorded) {
        fail_recorded = 1;
        va_start(ap, fmt);
        vsnprintf(fail_msg, sizeof fail_msg, fmt, ap);
        va_end(ap);
    }
    pthread_mutex_unlock(&fail_mu);
    atomic_store_explicit(&failed, 1, memory_order_relaxed);
}

int app_failed(void)
{
    return atomic_load_explicit(&failed, memory_order_relaxed);
}

void app_unjoined(void)
{
    atomic_store_explicit(&unjoined, 1, memory_order_relaxed);
}

/* One thread of app_threads; returned is set by the thread and read after the join. */
struct app_thread {
    void *(*fn)(void *arg);
    void *arg;
    int returned;
};

static void *app_thread_main(void *p)
{
    struct app_thread *t = p;

    t->fn(t->arg);
    t->returned = 1;
    return NULL;
}

void app_threads(unsigned n, void *(*fn)(void *arg), void *args, size_t arg_size)
{
    pthread_t *tid = calloc(n, sizeof *tid);
    struct app_thread *th = calloc(n, sizeof *th);
    unsigned started = 0;
    if (!tid || !th) {
        free(tid);
        free(th);
        app_fail("out of memory");
        return;
    }
    for (unsigned i = 0; i < n; i++) {
        th[i] = (struct app_thread){.fn = fn, .arg = (char *)args + (size_t)i * arg_size};
        int r = pthread_create(&tid[i], NULL, app_thread_main, &th[i]);
        if (r != 0) {
            app_fail("cannot create thread %u: %s", i, strerror(r));
            break;
        }
        started++;
    }
    for (unsigned i = 0; i < started; i++) {
        pthread_join(tid[i], NULL);
        if (!th[i].returned) {
            app_fail("thread %u ended without returning from its function", i);
        }
    }
    free(th);
    free(tid);
}

uint64_t app_rand(uint64_t *state)
{
    uint64_t z = (*state += 0x9e3779b97f4a7c15ull);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
    return z ^ (z >> 31);
}
