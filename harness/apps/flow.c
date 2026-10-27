/*
 * The parent of a test program (see app.h): it holds the disk, forks one child per phase, relays the
 * child's output, runs the checker between phases and prints the summaries. It is single-threaded,
 * forks only from that state, and never calls the module.
 */
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "app.h"
#include "frame.h"
#include "fsck.h"
#include "vdisk_ctl.h"
#include "inode.h"

#define UNMOUNT_GRACE_S 5
#define LINE_BYTES 8192

enum { KILL_NONE, KILL_HUNG };

/* An input from the child, read a line at a time. */
struct chan {
    int fd;                     /* -1 once at end of file */
    size_t n;
    char buf[LINE_BYTES];
};

static struct {
    const char *prog;
    const struct app_opts *o;
    long long grace_ms;
} flow;

/* A static, so that every child, which never closes it, still reaches it. */
static vdisk_t *disk;

/* The phase in progress. */
static struct {
    const char *name;
    pid_t pid;
    struct chan out, ctl;
    char result[LINE_BYTES], drained[LINE_BYTES], status[LINE_BYTES];   /* "" until printed */
    int killed;
    long long deadline_ms;      /* 0 until the drained line */
} ph;

static struct fsck_report report;

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void relay(const char *s, size_t n)
{
    printf("%s: ", ph.name);
    fwrite(s, 1, n, stdout);
    putchar('\n');
}

static int starts(const char *s, const char *prefix)
{
    return strncmp(s, prefix, strlen(prefix)) == 0;
}

/* A whole line of the phase's own channel: one of its lines, or anything else, which is relayed. */
static void ctl_line(const char *s, size_t n)
{
    char *slot = NULL;

    if (starts(s, "{\"prog\":")) {
        slot = ph.result;
    } else if (starts(s, "{\"drained\":")) {
        slot = ph.drained;
    } else if (starts(s, "{\"status\":")) {
        slot = ph.status;
    }
    if (!slot || slot[0] != '\0') {
        relay(s, n);
        return;
    }
    memcpy(slot, s, n + 1);
    if (slot == ph.drained) {
        ph.deadline_ms = now_ms() + flow.grace_ms;
    }
}

/*
 * Reads what the channel holds and handles every complete line. A line longer than the buffer, or
 * one cut off by the end of file, is relayed as it is.
 */
static void chan_read(struct chan *c)
{
    ssize_t r = read(c->fd, c->buf + c->n, sizeof c->buf - 1 - c->n);
    char *start, *nl;

    if (r < 0 && (errno == EINTR || errno == EAGAIN)) {
        return;
    }
    if (r <= 0) {
        if (c->n > 0) {
            relay(c->buf, c->n);
        }
        c->n = 0;
        close(c->fd);
        c->fd = -1;
        return;
    }
    c->n += (size_t)r;
    start = c->buf;
    while ((nl = memchr(start, '\n', (size_t)(c->buf + c->n - start))) != NULL) {
        *nl = '\0';
        if (c == &ph.ctl) {
            ctl_line(start, (size_t)(nl - start));
        } else {
            relay(start, (size_t)(nl - start));
        }
        start = nl + 1;
    }
    c->n = (size_t)(c->buf + c->n - start);
    memmove(c->buf, start, c->n);
    if (c->n == sizeof c->buf - 1) {
        relay(c->buf, c->n);
        c->n = 0;
    }
}

/*
 * Handles the child's output until the child has ended and both channels are at end of file. Kills
 * the child once the grace after its drained line has passed. Stores its wait status and returns 1,
 * or returns 0 when the child ended but its status could not be collected.
 */
static int wait_phase(int *status)
{
    int reaped = 0, known = 1;

    for (;;) {
        struct pollfd pf[2];
        struct chan *pc[2];
        nfds_t n = 0;
        int timeout = -1;

        if (ph.out.fd >= 0) {
            pf[n] = (struct pollfd){.fd = ph.out.fd, .events = POLLIN};
            pc[n++] = &ph.out;
        }
        if (ph.ctl.fd >= 0) {
            pf[n] = (struct pollfd){.fd = ph.ctl.fd, .events = POLLIN};
            pc[n++] = &ph.ctl;
        }
        if (reaped && n == 0) {
            break;
        }
        if (!reaped && n == 0) {
            timeout = 10;   /* the channels closed early: poll for the exit */
        }
        if (!reaped && ph.killed == KILL_NONE && ph.deadline_ms != 0) {
            long long left = ph.deadline_ms - now_ms();
            left = left < 0 ? 0 : left > INT_MAX ? INT_MAX : left;
            if (timeout < 0 || left < timeout) {
                timeout = (int)left;
            }
        }
        if (poll(pf, n, timeout) < 0 && errno != EINTR) {
            fprintf(stderr, "%s: poll: %s\n", flow.prog, strerror(errno));
            struct timespec ts = {0, 10000000};
            nanosleep(&ts, NULL);
            continue;
        }
        for (nfds_t i = 0; i < n; i++) {
            if (pf[i].revents != 0) {
                chan_read(pc[i]);
            }
        }
        if (!reaped) {
            pid_t w = waitpid(ph.pid, status, WNOHANG);
            if (w == ph.pid) {
                reaped = 1;
            } else if (w < 0 && errno == ECHILD) {
                reaped = 1;
                known = 0;
            }
        }
        if (!reaped && ph.killed == KILL_NONE && ph.deadline_ms != 0 && now_ms() >= ph.deadline_ms &&
            kill(ph.pid, SIGKILL) == 0) {
            ph.killed = KILL_HUNG;
        }
    }
    return known;
}

static const char *or_null(const char *line)
{
    return line[0] != '\0' ? line : "null";
}

/* known: 0 when the phase could not be started or its wait status could not be collected. */
static void print_summary(int known, int status)
{
    printf("{\"phase\":\"%s\",\"end\":", ph.name);
    if (!known) {
        printf("null,\"code\":null");
    } else if (WIFSIGNALED(status)) {
        int sig = WTERMSIG(status);
        const char *end = "signal";
        if (sig == SIGKILL && ph.killed == KILL_HUNG) {
            end = "hung";
        }
        printf("\"%s\",\"code\":%d", end, sig);
    } else {
        printf("\"exit\",\"code\":%d", WEXITSTATUS(status));
    }
    printf(",\"result\":%s,\"drained\":%s,\"status\":%s}\n", or_null(ph.result), or_null(ph.drained),
           or_null(ph.status));
    fflush(stdout);
}

static void run_phase(enum app_phase phase, void (*fn)(const struct app_opts *))
{
    int out[2], ctl[2];
    pid_t parent = getpid(), pid;

    ph.name = app_phase_name[phase];
    ph.out.n = ph.ctl.n = 0;
    ph.result[0] = ph.drained[0] = ph.status[0] = '\0';
    ph.killed = KILL_NONE;
    ph.deadline_ms = 0;
    if (pipe(out) != 0) {
        fprintf(stderr, "%s: %s: pipe: %s\n", flow.prog, ph.name, strerror(errno));
        print_summary(0, 0);
        return;
    }
    if (pipe(ctl) != 0) {
        fprintf(stderr, "%s: %s: pipe: %s\n", flow.prog, ph.name, strerror(errno));
        close(out[0]);
        close(out[1]);
        print_summary(0, 0);
        return;
    }
    fflush(stdout);
    fflush(stderr);
    pid = fork();
    if (pid == 0) {
        /* The phase ends with the parent, whichever way the parent ends. */
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (getppid() != parent) {
            _exit(127);
        }
        close(out[0]);
        close(ctl[0]);
        if (out[1] != STDOUT_FILENO) {
            if (dup2(out[1], STDOUT_FILENO) < 0) {
                _exit(127);
            }
            close(out[1]);
        }
        app_run_phase(flow.prog, phase, fn, flow.o, disk, ctl[1]);
    }
    close(out[1]);
    close(ctl[1]);
    if (pid < 0) {
        fprintf(stderr, "%s: %s: fork: %s\n", flow.prog, ph.name, strerror(errno));
        close(out[0]);
        close(ctl[0]);
        print_summary(0, 0);
        return;
    }
    ph.pid = pid;
    ph.out.fd = out[0];
    ph.ctl.fd = ctl[0];
    int status = 0, known = wait_phase(&status);
    print_summary(known, status);
}

static void check_disk(const char *after)
{
    char *json = NULL;
    size_t len = 0;
    FILE *f;

    fsck_check(disk, &report);
    if ((f = open_memstream(&json, &len)) != NULL) {
        fsck_print_json(&report, f);
        if (fclose(f) != 0) {
            len = 0;
        }
    }
    if (json && len > 1 && json[0] == '{') {
        printf("{\"phase\":\"fsck\",\"after\":\"%s\",%s", after, json + 1);
    } else {
        printf("{\"phase\":\"fsck\",\"after\":\"%s\",\"clean\":false,\"errors\":[\"the checker's report "
               "could not be printed\"],\"files\":0,\"used_blocks\":0,\"used_inodes\":0}\n", after);
    }
    free(json);
    fflush(stdout);
}

static int parse_uint(const char *s, uint64_t *v)
{
    char *end;
    if (*s == '\0' || *s == '-' || *s == '+') {
        return -1;
    }
    errno = 0;
    unsigned long long x = strtoull(s, &end, 10);
    if (errno != 0 || *end != '\0') {
        return -1;
    }
    *v = x;
    return 0;
}

static int usage(const char *prog, int takes_case, const char *why)
{
    fprintf(stderr, "usage: %s%s [--threads T] [--seed S] [--scale N] [--variant V] [--latency-us L] "
                    "[--save-image PATH]\n", prog, takes_case ? " CASE" : "");
    if (why) {
        fprintf(stderr, "error: %s\n", why);
    }
    return 2;
}

/* Returns NULL, or what is wrong with the command line. */
static const char *parse(int argc, char **argv, int takes_case, struct app_opts *o)
{
    static char why[128];
    int i = 1;

    memset(o, 0, sizeof *o);
    o->threads = o->scale = 1;
    o->seed = 1;
    o->variant = "";
    if (takes_case) {
        if (argc < 2 || argv[1][0] == '-') {
            return "missing CASE";
        }
        o->case_name = argv[1];
        i = 2;
    }
    for (; i < argc; i += 2) {
        const char *flag = argv[i], *val;
        uint64_t v;
        if (flag[0] != '-') {
            snprintf(why, sizeof why, "unexpected argument %.80s", flag);
            return why;
        }
        if (i + 1 >= argc) {
            return "a flag needs a value";
        }
        val = argv[i + 1];
        if (strcmp(flag, "--variant") == 0) {
            o->variant = val;
            continue;
        }
        if (strcmp(flag, "--save-image") == 0) {
            if (val[0] == '\0') {
                return "--save-image needs a path";
            }
            o->save_image = val;
            continue;
        }
        if (parse_uint(val, &v) != 0) {
            return "a numeric flag needs an unsigned integer";
        }
        if (strcmp(flag, "--seed") == 0) {
            o->seed = v;
            continue;
        }
        if (v > 0xffffffffu) {
            return "a numeric flag is out of range";
        }
        if (strcmp(flag, "--threads") == 0) {
            o->threads = (unsigned)v;
        } else if (strcmp(flag, "--scale") == 0) {
            o->scale = (unsigned)v;
        } else if (strcmp(flag, "--latency-us") == 0) {
            o->latency_us = (unsigned)v;
        } else {
            snprintf(why, sizeof why, "unknown flag %.80s", flag);
            return why;
        }
    }
    if (o->threads < 1 || o->scale < 1) {
        return "--threads and --scale must be at least 1";
    }
    return NULL;
}

/* The unmount grace in milliseconds, or -1 for a bad $VSFS_GRACE_FACTOR. */
static long long grace_ms(void)
{
    const char *s = getenv("VSFS_GRACE_FACTOR");
    double f = 1;

    if (s && *s) {
        char *end;
        errno = 0;
        f = strtod(s, &end);
        if (errno != 0 || *end != '\0' || !(f > 0 && f <= 1e6)) {
            return -1;
        }
    }
    long long ms = (long long)(UNMOUNT_GRACE_S * 1000 * f + 0.5);
    return ms > 0 ? ms : 1;
}

int app_main(const char *prog, int argc, char **argv, int takes_case,
             int (*phases)(const struct app_opts *, struct app_phases *))
{
    struct app_opts o;
    struct app_phases fns = {NULL, NULL, NULL};
    const char *why;
    int r;

    setvbuf(stdout, NULL, _IOLBF, 0);
    /* An inherited SIG_IGN would let the children be reaped before waitpid could collect them. */
    signal(SIGCHLD, SIG_DFL);
    if ((why = parse(argc, argv, takes_case, &o)) != NULL) {
        return usage(prog, takes_case, why);
    }
    if (phases(&o, &fns) != 0 || !fns.run) {
        return usage(prog, takes_case, NULL);
    }
    flow.prog = prog;
    flow.o = &o;
    if ((flow.grace_ms = grace_ms()) < 0) {
        return usage(prog, takes_case, "VSFS_GRACE_FACTOR must be a positive number");
    }
    if ((r = vdisk_create(VSFS_NBLOCKS, &disk)) != 0) {
        fprintf(stderr, "%s: cannot create a disk of %u blocks: %s\n", prog, VSFS_NBLOCKS, strerror(-r));
        return 1;
    }
    ph.out.fd = ph.ctl.fd = -1;

    run_phase(APP_FORMAT, NULL);
    if (fns.setup) {
        run_phase(APP_SETUP, fns.setup);
    }
    run_phase(APP_RUN, fns.run);
    check_disk("run");
    if (o.save_image && (r = vdisk_save(disk, o.save_image)) != 0) {
        fprintf(stderr, "%s: --save-image %s: %s\n", prog, o.save_image, strerror(-r));
    }
    if (fns.verify) {
        run_phase(APP_VERIFY, fns.verify);
    } else {
        run_phase(APP_MOUNT, NULL);
    }
    check_disk("verify");

    vdisk_close(disk);
    disk = NULL;
    return 0;
}
