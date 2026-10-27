#include "vdisk_ctl.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* ARMED -> PARKED when a request stalls, PARKED -> RELEASED on release, and the stalled request
 * frees the slot once it resumes. ARMED -> FREE on a release before any request arrived. */
enum gate_state { GATE_FREE, GATE_ARMED, GATE_PARKED, GATE_RELEASED };

struct gate {
    enum gate_state state;
    uint32_t blk;
};

struct inflight {
    uint32_t readers, writers;
};

struct vdisk {
    uint32_t nblocks;
    unsigned char *base;
    size_t size;

    /* mu guards everything below. It is held for bookkeeping only, never across a delay or a copy. */
    pthread_mutex_t mu;
    pthread_cond_t gate_cv;     /* broadcast on every gate state change */
    struct inflight *inflight;  /* per block */
    unsigned latency_us;
    struct vdisk_stats stats;
    struct gate gates[VDISK_MAX_GATES];
};

#if defined(__SANITIZE_THREAD__)
#define VDISK_TSAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define VDISK_TSAN 1
#endif
#endif

/*
 * mu serializes vdisk's own bookkeeping; it is not synchronization the disk offers its callers. Under
 * TSan a bookkeeping section neither creates happens-before edges nor records its accesses, so only
 * the callers' own synchronization orders their requests and the block copies, which stay outside
 * these sections, are checked as the plain memory accesses they are.
 */
#ifdef VDISK_TSAN
void AnnotateIgnoreSyncBegin(const char *file, int line);
void AnnotateIgnoreSyncEnd(const char *file, int line);
void AnnotateIgnoreReadsBegin(const char *file, int line);
void AnnotateIgnoreReadsEnd(const char *file, int line);
void AnnotateIgnoreWritesBegin(const char *file, int line);
void AnnotateIgnoreWritesEnd(const char *file, int line);

static void book_lock(struct vdisk *d)
{
    AnnotateIgnoreSyncBegin(__FILE__, __LINE__);
    AnnotateIgnoreReadsBegin(__FILE__, __LINE__);
    AnnotateIgnoreWritesBegin(__FILE__, __LINE__);
    pthread_mutex_lock(&d->mu);
}

static void book_unlock(struct vdisk *d)
{
    pthread_mutex_unlock(&d->mu);
    AnnotateIgnoreWritesEnd(__FILE__, __LINE__);
    AnnotateIgnoreReadsEnd(__FILE__, __LINE__);
    AnnotateIgnoreSyncEnd(__FILE__, __LINE__);
}
#else
static void book_lock(struct vdisk *d)
{
    pthread_mutex_lock(&d->mu);
}

static void book_unlock(struct vdisk *d)
{
    pthread_mutex_unlock(&d->mu);
}
#endif

int vdisk_create(uint32_t nblocks, vdisk_t **out)
{
    struct vdisk *d;
    pthread_condattr_t ca;

    if (nblocks == 0) {
        return -EINVAL;
    }
    d = calloc(1, sizeof *d);
    if (!d) {
        return -ENOMEM;
    }
    d->nblocks = nblocks;
    d->size = (size_t)nblocks * VDISK_BLOCK_SIZE;
    d->inflight = calloc(nblocks, sizeof *d->inflight);
    d->base = mmap(NULL, d->size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (!d->inflight || d->base == MAP_FAILED) {
        if (d->base != MAP_FAILED) {
            munmap(d->base, d->size);
        }
        free(d->inflight);
        free(d);
        return -ENOMEM;
    }
    pthread_mutex_init(&d->mu, NULL);
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&d->gate_cv, &ca);
    pthread_condattr_destroy(&ca);
    *out = d;
    return 0;
}

/* The file starts as one hole of the disk's size; only the blocks that are not all zeros are written. */
int vdisk_save(vdisk_t *d, const char *path)
{
    static const unsigned char zeros[VDISK_BLOCK_SIZE];
    int fd, r = 0;

    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        return -errno;
    }
    if (ftruncate(fd, (off_t)d->size) != 0) {
        r = -errno;
    }
    for (size_t blk = 0; r == 0 && blk < d->nblocks; blk++) {
        size_t off = blk * VDISK_BLOCK_SIZE, end = off + VDISK_BLOCK_SIZE;
        if (memcmp(d->base + off, zeros, VDISK_BLOCK_SIZE) == 0) {
            continue;
        }
        while (off < end) {
            ssize_t n = pwrite(fd, d->base + off, end - off, (off_t)off);
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0) {
                r = n < 0 ? -errno : -EIO;
                break;
            }
            off += (size_t)n;
        }
    }
    if (close(fd) != 0 && r == 0) {
        r = -errno;
    }
    return r;
}

int vdisk_load(const char *path, vdisk_t **out)
{
    struct stat st;
    vdisk_t *d;
    size_t off = 0;
    int fd, r;

    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return -errno;
    }
    if (fstat(fd, &st) != 0) {
        r = -errno;
        goto out;
    }
    if (!S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size % VDISK_BLOCK_SIZE != 0 ||
        st.st_size / VDISK_BLOCK_SIZE > UINT32_MAX) {
        r = -EINVAL;
        goto out;
    }
    if ((r = vdisk_create((uint32_t)(st.st_size / VDISK_BLOCK_SIZE), &d)) != 0) {
        goto out;
    }
    while (off < d->size) {
        ssize_t n = read(fd, d->base + off, d->size - off);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            r = n < 0 ? -errno : -EIO;
            vdisk_close(d);
            goto out;
        }
        off += (size_t)n;
    }
    *out = d;
    r = 0;
out:
    close(fd);
    return r;
}

void vdisk_close(vdisk_t *d)
{
    if (!d) {
        return;
    }
    munmap(d->base, d->size);
    pthread_cond_destroy(&d->gate_cv);
    pthread_mutex_destroy(&d->mu);
    free(d->inflight);
    free(d);
}

uint32_t vdisk_nblocks(const vdisk_t *d)
{
    return d->nblocks;
}

/* Caller holds mu. */
static void note_violation(struct vdisk *d, uint32_t blk, const char *what)
{
    if (d->stats.violations++ == 0) {
        snprintf(d->stats.first_violation, sizeof d->stats.first_violation, "block %u: %s", blk, what);
    }
}

/* Caller holds mu; returns with mu held once the gate, if any, lets the request through. */
static void stall_at_gate(struct vdisk *d, uint32_t blk)
{
    for (int i = 0; i < VDISK_MAX_GATES; i++) {
        struct gate *g = &d->gates[i];
        if (g->state != GATE_ARMED || g->blk != blk) {
            continue;
        }
        g->state = GATE_PARKED;
        pthread_cond_broadcast(&d->gate_cv);
        while (g->state == GATE_PARKED) {
            pthread_cond_wait(&d->gate_cv, &d->mu);
        }
        g->state = GATE_FREE;
        return;
    }
}

/* Marks a request in flight and returns the latency to apply, or -1 for an out-of-range block. */
static long begin_request(struct vdisk *d, uint32_t blk, int write)
{
    long latency_us;

    book_lock(d);
    if (write) {
        d->stats.writes++;
    } else {
        d->stats.reads++;
    }
    if (blk >= d->nblocks) {
        note_violation(d, blk, write ? "write out of range" : "read out of range");
        book_unlock(d);
        return -1;
    }
    struct inflight *f = &d->inflight[blk];
    if (f->writers) {
        note_violation(d, blk, write ? "write during write" : "read during write");
    } else if (write && f->readers) {
        note_violation(d, blk, "write during read");
    }
    if (write) {
        f->writers++;
    } else {
        f->readers++;
    }
    stall_at_gate(d, blk);
    latency_us = d->latency_us;
    book_unlock(d);
    return latency_us;
}

static void end_request(struct vdisk *d, uint32_t blk, int write)
{
    book_lock(d);
    if (write) {
        d->inflight[blk].writers--;
    } else {
        d->inflight[blk].readers--;
    }
    book_unlock(d);
}

static void delay(long us)
{
    struct timespec ts = { us / 1000000, (us % 1000000) * 1000 };
    if (us > 0) {
        while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
        }
    }
}

void vdisk_read(vdisk_t *d, uint32_t blk, void *buf)
{
    long latency_us = begin_request(d, blk, 0);
    if (latency_us < 0) {
        memset(buf, 0, VDISK_BLOCK_SIZE);
        return;
    }
    delay(latency_us);
    memcpy(buf, d->base + (size_t)blk * VDISK_BLOCK_SIZE, VDISK_BLOCK_SIZE);
    end_request(d, blk, 0);
}

void vdisk_write(vdisk_t *d, uint32_t blk, const void *buf)
{
    long latency_us = begin_request(d, blk, 1);
    if (latency_us < 0) {
        return;
    }
    delay(latency_us);
    memcpy(d->base + (size_t)blk * VDISK_BLOCK_SIZE, buf, VDISK_BLOCK_SIZE);
    end_request(d, blk, 1);
}

void vdisk_set_latency_us(vdisk_t *d, unsigned us)
{
    book_lock(d);
    d->latency_us = us;
    book_unlock(d);
}

void vdisk_get_stats(vdisk_t *d, struct vdisk_stats *out)
{
    book_lock(d);
    *out = d->stats;
    book_unlock(d);
}

int vdisk_gate_arm(vdisk_t *d, uint32_t blk)
{
    if (blk >= d->nblocks) {
        return -EINVAL;
    }
    book_lock(d);
    for (int i = 0; i < VDISK_MAX_GATES; i++) {
        if (d->gates[i].state == GATE_FREE) {
            d->gates[i].state = GATE_ARMED;
            d->gates[i].blk = blk;
            book_unlock(d);
            return i;
        }
    }
    book_unlock(d);
    return -ENOSPC;
}

/* 0 once a request has stalled at the gate; -EINVAL for a gate that is not armed. */
int vdisk_gate_wait_stalled(vdisk_t *d, int gate, unsigned timeout_ms)
{
    struct timespec deadline;
    int r = 0;

    if (gate < 0 || gate >= VDISK_MAX_GATES) {
        return -EINVAL;
    }
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_sec += timeout_ms / 1000;
    deadline.tv_nsec += (long)(timeout_ms % 1000) * 1000000;
    if (deadline.tv_nsec >= 1000000000) {
        deadline.tv_sec++;
        deadline.tv_nsec -= 1000000000;
    }

    book_lock(d);
    struct gate *g = &d->gates[gate];
    while (g->state == GATE_ARMED && r == 0) {
        if (pthread_cond_timedwait(&d->gate_cv, &d->mu, &deadline) == ETIMEDOUT && g->state == GATE_ARMED) {
            r = -ETIMEDOUT;
        }
    }
    if (g->state == GATE_FREE) {
        r = -EINVAL;
    }
    book_unlock(d);
    return r;
}

void vdisk_gate_release(vdisk_t *d, int gate)
{
    if (gate < 0 || gate >= VDISK_MAX_GATES) {
        return;
    }
    book_lock(d);
    struct gate *g = &d->gates[gate];
    if (g->state == GATE_ARMED) {
        g->state = GATE_FREE;
    } else if (g->state == GATE_PARKED) {
        g->state = GATE_RELEASED;
    }
    pthread_cond_broadcast(&d->gate_cv);
    book_unlock(d);
}
