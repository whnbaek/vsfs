#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "fakes/fake_alloc.h"
#include "inode.h"
#include "test_disk.h"
#include "test_main.h"

#define BS      VSFS_BLOCK_SIZE
#define IPB     (VSFS_BLOCK_SIZE / sizeof(struct vsfs_inode))
#define MAXSZ   VSFS_MAX_FILE_SIZE

struct env {
    vdisk_t *d;
    struct vsfs_super sb;
    itable_t *it;
};

/* A disk with a superblock in block 0, so a hole read from block 0 is visible. */
static void env_disk(struct env *e)
{
    uint8_t blk[BS] = {0};

    e->d = test_disk(VSFS_NBLOCKS);
    e->it = NULL;
    test_geometry(VSFS_NBLOCKS, VSFS_NINODES, &e->sb);
    memcpy(blk, &e->sb, sizeof e->sb);
    vdisk_write(e->d, 0, blk);
}

static void env_mount(struct env *e)
{
    CHECK(inode_format(e->d, &e->sb) == 0);
    CHECK(inode_init(e->d, &e->sb, &e->it) == 0);
    if (!e->it) {
        test_stop();
    }
}

static void env_setup(struct env *e)
{
    env_disk(e);
    env_mount(e);
}

/*
 * The layer is left in place when a test ends (each test runs in a process of its own) and stays
 * reachable, so a leak checker reports only what it lost.
 */
static itable_t *volatile kept;

/* Every test ends here with no call in progress, so no inode-table block's mutex may be held. */
static void env_teardown(struct env *e)
{
    for (uint32_t b = 0; e->it && b < ITABLE_BLOCKS; ++b) {
        int free_now = pthread_mutex_trylock(&e->it->blk_mu[b]) == 0;
        CHECK(free_now);
        if (free_now) {
            pthread_mutex_unlock(&e->it->blk_mu[b]);
        }
    }
    kept = e->it;
    vdisk_close(e->d);
}

static uint8_t pat(uint64_t off) { return (uint8_t)(off % 251 + 1); }

static void fill(uint8_t *buf, size_t n, uint64_t off)
{
    for (size_t i = 0; i < n; ++i) {
        buf[i] = pat(off + i);
    }
}

static size_t count_nonzero(const uint8_t *buf, size_t n)
{
    size_t c = 0;
    for (size_t i = 0; i < n; ++i) {
        c += buf[i] != 0;
    }
    return c;
}

/* The record of inum as it is on disk. */
static void disk_rec(struct env *e, uint32_t inum, struct vsfs_inode *out)
{
    struct vsfs_inode blk[IPB];
    vdisk_read(e->d, e->sb.itable_start + inum / IPB, blk);
    *out = blk[inum % IPB];
}

static struct vsfs_inode fresh_rec(uint16_t type)
{
    struct vsfs_inode r;
    memset(&r, 0, sizeof r);
    r.type = type;
    return r;
}

/* Sets the record of inum on disk directly, without the layer's code. No call may be in progress. */
static void plant(struct env *e, uint32_t inum, const struct vsfs_inode *r)
{
    struct vsfs_inode blk[IPB];
    vdisk_read(e->d, e->sb.itable_start + inum / IPB, blk);
    blk[inum % IPB] = *r;
    vdisk_write(e->d, e->sb.itable_start + inum / IPB, blk);
}

/* A new empty file: a number from the allocator and a fresh record, made without inode_alloc. */
static uint32_t new_file(struct env *e)
{
    uint32_t inum = 0;
    CHECK(alloc_inode(e->it->a, &inum) == 0);
    CHECK(inum >= 3 && inum < VSFS_NINODES);
    if (inum < 3 || inum >= VSFS_NINODES) {
        test_stop();
    }
    struct vsfs_inode r = fresh_rec(1);
    plant(e, inum, &r);
    return inum;
}

static struct vsfs_inode rec(struct env *e, uint32_t inum)
{
    struct vsfs_inode r;
    memset(&r, 0xEE, sizeof r);
    CHECK(inode_read(e->it, inum, &r) == 0);
    return r;
}

static void read_write(void)
{
    struct env e;
    env_setup(&e);
    uint32_t inum = new_file(&e);
    struct vsfs_inode r = rec(&e, inum), want = fresh_rec(1), d;
    CHECK(memcmp(&r, &want, sizeof r) == 0);

    r.size = 100;
    r.blocks = 1;
    r.direct[0] = e.sb.data_start;
    CHECK(inode_write(e.it, inum, &r) == 0);
    struct vsfs_inode back = rec(&e, inum);
    CHECK(memcmp(&back, &r, sizeof back) == 0);
    disk_rec(&e, inum, &d);
    CHECK(memcmp(&d, &r, sizeof d) == 0);
    want = fresh_rec(2);
    back = rec(&e, VSFS_ROOT_INUM);
    CHECK(memcmp(&back, &want, sizeof back) == 0);
    env_teardown(&e);
}

static void rmw_neighbors(void)
{
    struct env e;
    env_setup(&e);
    struct vsfs_inode r[3];
    for (int k = 0; k < 3; ++k) {
        r[k] = fresh_rec(1);
        r[k].size = 1000u * (uint32_t)(k + 4) + 7u;
        CHECK(inode_write(e.it, 4 + (uint32_t)k, &r[k]) == 0);
    }
    struct vsfs_inode r5 = r[1];
    r5.size = 77777;
    r5.blocks = 3;
    CHECK(inode_write(e.it, 5, &r5) == 0);

    struct vsfs_inode got = rec(&e, 4), d;
    CHECK(memcmp(&got, &r[0], sizeof got) == 0);
    got = rec(&e, 6);
    CHECK(memcmp(&got, &r[2], sizeof got) == 0);
    got = rec(&e, 5);
    CHECK(memcmp(&got, &r5, sizeof got) == 0);
    disk_rec(&e, 4, &d);
    CHECK(memcmp(&d, &r[0], sizeof d) == 0);
    disk_rec(&e, 5, &d);
    CHECK(memcmp(&d, &r5, sizeof d) == 0);
    disk_rec(&e, 6, &d);
    CHECK(memcmp(&d, &r[2], sizeof d) == 0);
    struct vsfs_inode want = fresh_rec(2);
    got = rec(&e, VSFS_ROOT_INUM);
    CHECK(memcmp(&got, &want, sizeof got) == 0);
    env_teardown(&e);
}

/* inode_alloc takes each number from the allocator and writes a fresh record over the slot. */
static void alloc_fresh(void)
{
    struct env e;
    env_setup(&e);
    struct vsfs_inode junk[IPB], blk[IPB];
    memset(junk, 0x5A, sizeof junk);
    for (uint32_t b = 1; b < e.sb.itable_blocks; ++b) {
        vdisk_write(e.d, e.sb.itable_start + b, junk);
    }
    vdisk_read(e.d, e.sb.itable_start, blk);
    for (uint32_t i = VSFS_ROOT_INUM + 1; i < IPB; ++i) {
        memset(&blk[i], 0x5A, sizeof blk[i]);
    }
    vdisk_write(e.d, e.sb.itable_start, blk);

    uint8_t seen[VSFS_NINODES] = {0};
    struct vsfs_inode want = fresh_rec(1), d;
    uint32_t bad = 0;
    for (uint32_t k = 0; k < VSFS_NINODES - VSFS_ROOT_INUM - 1; ++k) {
        uint32_t inum = 0;
        CHECK(inode_alloc(e.it, 1, &inum) == 0);
        if (inum <= VSFS_ROOT_INUM || inum >= VSFS_NINODES) {
            ++bad;
            break;
        }
        bad += seen[inum] || !fake_alloc_inode_is_live(inum);
        seen[inum] = 1;
        disk_rec(&e, inum, &d);
        bad += memcmp(&d, &want, sizeof d) != 0;
    }
    CHECK(bad == 0);
    uint32_t x = 0;
    CHECK(inode_alloc(e.it, 1, &x) == -ENOSPC);
    struct vsfs_inode root = rec(&e, VSFS_ROOT_INUM);
    want = fresh_rec(2);
    CHECK(memcmp(&root, &want, sizeof root) == 0);
    CHECK(fake_alloc_live_count() == 0);
    env_teardown(&e);
}

/* inode_free zeroes the record, then gives each of its blocks and its number back. */
static void free_releases(void)
{
    struct env e;
    env_setup(&e);
    uint32_t inum = new_file(&e), keep = new_file(&e);
    struct vsfs_inode r = fresh_rec(1), k = fresh_rec(1), zero = fresh_rec(0), d;
    const uint32_t at[] = {0, 3, VSFS_NDIRECT - 1};
    for (size_t i = 0; i < sizeof at / sizeof at[0]; ++i) {
        CHECK(alloc_block(e.it->a, &r.direct[at[i]]) == 0);
    }
    r.size = MAXSZ;
    r.blocks = sizeof at / sizeof at[0];
    plant(&e, inum, &r);
    CHECK(alloc_block(e.it->a, &k.direct[0]) == 0);
    k.size = 10;
    k.blocks = 1;
    plant(&e, keep, &k);

    CHECK(inode_free(e.it, inum) == 0);
    disk_rec(&e, inum, &d);
    CHECK(memcmp(&d, &zero, sizeof d) == 0);
    for (size_t i = 0; i < sizeof at / sizeof at[0]; ++i) {
        CHECK(!fake_alloc_is_live(r.direct[at[i]]));
    }
    CHECK(fake_alloc_live_count() == 1 && fake_alloc_is_live(k.direct[0]));
    CHECK(!fake_alloc_inode_is_live(inum) && fake_alloc_inode_is_live(keep));
    disk_rec(&e, keep, &d);
    CHECK(memcmp(&d, &k, sizeof d) == 0);
    env_teardown(&e);
}

static void bmap_direct(void)
{
    struct env e;
    env_setup(&e);
    uint32_t inum = new_file(&e), blk[VSFS_NDIRECT];
    for (uint32_t i = 0; i < VSFS_NDIRECT; ++i) {
        blk[i] = 0;
        CHECK(inode_bmap(e.it, inum, i, 1, &blk[i]) == 0);
        CHECK(blk[i] != 0 && fake_alloc_is_live(blk[i]));
        for (uint32_t j = 0; j < i; ++j) {
            CHECK(blk[j] != blk[i]);
        }
    }
    CHECK(fake_alloc_live_count() == VSFS_NDIRECT);
    struct vsfs_inode r = rec(&e, inum);
    for (uint32_t i = 0; i < VSFS_NDIRECT; ++i) {
        CHECK(r.direct[i] == blk[i]);
    }
    CHECK(r.blocks == VSFS_NDIRECT && r.size == 0);
    for (uint32_t i = 0; i < VSFS_NDIRECT; ++i) {
        uint32_t b = 0;
        CHECK(inode_bmap(e.it, inum, i, 0, &b) == 0);
        CHECK(b == blk[i]);
        CHECK(inode_bmap(e.it, inum, i, 1, &b) == 0);
        CHECK(b == blk[i]);
    }
    uint32_t b = 0xDEADBEEF;
    CHECK(inode_bmap(e.it, inum, VSFS_NDIRECT, 1, &b) == -EFBIG);
    CHECK(inode_bmap(e.it, inum, VSFS_NDIRECT, 0, &b) == -EFBIG);
    CHECK(inode_bmap(e.it, inum, 1000, 1, &b) == -EFBIG);
    CHECK(fake_alloc_live_count() == VSFS_NDIRECT);
    struct vsfs_inode d;
    disk_rec(&e, inum, &d);
    CHECK(memcmp(&d, &r, sizeof d) == 0);
    env_teardown(&e);
}

static void bmap_hole(void)
{
    struct env e;
    env_setup(&e);
    uint32_t inum = new_file(&e), b = 0xDEADBEEF;
    CHECK(inode_bmap(e.it, inum, 0, 0, &b) == 0);
    CHECK(b == 0);
    b = 0xDEADBEEF;
    CHECK(inode_bmap(e.it, inum, VSFS_NDIRECT - 1, 0, &b) == 0);
    CHECK(b == 0);
    CHECK(fake_alloc_live_count() == 0);
    struct vsfs_inode r = rec(&e, inum), want = fresh_rec(1);
    CHECK(memcmp(&r, &want, sizeof r) == 0);

    uint32_t mapped = 0;
    CHECK(inode_bmap(e.it, inum, 3, 1, &mapped) == 0);
    const uint32_t holes[] = {0, 2, 4, 7, VSFS_NDIRECT - 1};
    for (size_t i = 0; i < sizeof holes / sizeof holes[0]; ++i) {
        b = 0xDEADBEEF;
        CHECK(inode_bmap(e.it, inum, holes[i], 0, &b) == 0);
        CHECK(b == 0);
    }
    CHECK(fake_alloc_live_count() == 1);
    r = rec(&e, inum);
    CHECK(r.blocks == 1 && r.size == 0 && r.direct[3] == mapped);
    env_teardown(&e);
}

static void pwrite_pread_roundtrip(void)
{
    struct env e;
    env_setup(&e);
    uint32_t inum = new_file(&e);
    enum { N = 10000, OFF = 4000 };
    uint8_t *w = malloc(N), *got = malloc(2 * N);
    fill(w, N, OFF);
    CHECK(inode_pwrite(e.it, inum, w, N, OFF) == N);
    struct vsfs_inode r = rec(&e, inum), d;
    CHECK(r.size == OFF + N && r.blocks == 4);
    disk_rec(&e, inum, &d);
    CHECK(memcmp(&d, &r, sizeof d) == 0);

    memset(got, 0xEE, 2 * N);
    CHECK(inode_pread(e.it, inum, got, N, OFF) == N);
    CHECK(memcmp(got, w, N) == 0);
    memset(got, 0xEE, 2 * N);
    CHECK(inode_pread(e.it, inum, got, 2 * N, 0) == OFF + N);
    CHECK(count_nonzero(got, OFF) == 0);
    CHECK(memcmp(got + OFF, w, N) == 0);
    memset(got, 0xEE, 2 * N);
    CHECK(inode_pread(e.it, inum, got, 777, 8191) == 777);
    CHECK(memcmp(got, w + (8191 - OFF), 777) == 0);
    CHECK(inode_pread(e.it, inum, got, 100, OFF + N - 10) == 10);
    CHECK(memcmp(got, w + N - 10, 10) == 0);
    CHECK(inode_pread(e.it, inum, got, 100, OFF + N) == 0);
    CHECK(inode_pread(e.it, inum, got, 100, 3 * N) == 0);
    free(w);
    free(got);
    env_teardown(&e);
}

static void pwrite_sparse(void)
{
    struct env e;
    env_setup(&e);
    uint32_t inum = new_file(&e);
    const uint64_t off = 10 * BS;
    uint8_t one = 0x7C, buf[BS];
    CHECK(inode_pwrite(e.it, inum, &one, 1, off) == 1);
    struct vsfs_inode r = rec(&e, inum);
    CHECK(r.size == off + 1 && r.blocks == 1 && r.direct[10] != 0);
    for (uint32_t i = 0; i < VSFS_NDIRECT; ++i) {
        CHECK(i == 10 || r.direct[i] == 0);
    }
    CHECK(fake_alloc_live_count() == 1);

    memset(buf, 0xEE, sizeof buf);
    CHECK(inode_pread(e.it, inum, buf, BS, 0) == BS);
    CHECK(count_nonzero(buf, BS) == 0);
    memset(buf, 0xEE, sizeof buf);
    CHECK(inode_pread(e.it, inum, buf, BS, 9 * BS) == BS);
    CHECK(count_nonzero(buf, BS) == 0);
    memset(buf, 0xEE, sizeof buf);
    CHECK(inode_pread(e.it, inum, buf, BS, off - 100) == 101);
    CHECK(count_nonzero(buf, 100) == 0 && buf[100] == one);
    env_teardown(&e);
}

/* A write raises the size to its end and never lowers it; it changes only the bytes it covers. */
static void pwrite_keeps_size(void)
{
    struct env e;
    env_setup(&e);
    uint32_t inum = new_file(&e);
    enum { N = 3 * BS + 500 };
    uint8_t *w = malloc(N), *v = malloc(N), *got = malloc(N);
    fill(w, N, 0);
    fill(v, N, 77);
    CHECK(inode_pwrite(e.it, inum, w, N, 0) == N);
    CHECK(inode_pwrite(e.it, inum, v, 10, 100) == 10);
    CHECK(inode_pwrite(e.it, inum, v, 2 * BS, BS - 50) == 2 * BS);
    struct vsfs_inode r = rec(&e, inum);
    CHECK(r.size == N && r.blocks == 4);
    memcpy(w + 100, v, 10);
    memcpy(w + BS - 50, v, 2 * BS);
    memset(got, 0xEE, N);
    CHECK(inode_pread(e.it, inum, got, N, 0) == N);
    CHECK(memcmp(got, w, N) == 0);
    CHECK(inode_pwrite(e.it, inum, v, 600, N - 100) == 600);
    r = rec(&e, inum);
    CHECK(r.size == N + 500 && r.blocks == 4);
    free(w);
    free(v);
    free(got);
    env_teardown(&e);
}

static void max_size(void)
{
    struct env e;
    env_setup(&e);
    uint32_t inum = new_file(&e);
    uint8_t *w = malloc(MAXSZ + BS), *got = malloc(MAXSZ + BS);
    fill(w, MAXSZ + BS, 0);
    CHECK(inode_pwrite(e.it, inum, w, 0, 0) == 0);
    CHECK(inode_pread(e.it, inum, got, 0, 0) == 0);
    CHECK(inode_pwrite(e.it, inum, w, 1, MAXSZ) == -EFBIG);
    CHECK(inode_pwrite(e.it, inum, w, 10, MAXSZ + BS) == -EFBIG);
    CHECK(inode_pwrite(e.it, inum, w, 0, MAXSZ) == 0);
    CHECK(inode_pwrite(e.it, inum, w, 0, MAXSZ + BS) == 0);
    struct vsfs_inode r = rec(&e, inum);
    CHECK(r.size == 0 && r.blocks == 0);
    CHECK(fake_alloc_live_count() == 0);

    /* A write that crosses the largest size is cut there. */
    CHECK(inode_pwrite(e.it, inum, w, 10, MAXSZ - 4) == 4);
    r = rec(&e, inum);
    CHECK(r.size == MAXSZ && r.blocks == 1 && r.direct[VSFS_NDIRECT - 1] != 0);
    memset(got, 0xEE, 10);
    CHECK(inode_pread(e.it, inum, got, 10, MAXSZ - 4) == 4);
    CHECK(memcmp(got, w, 4) == 0);
    CHECK(inode_pread(e.it, inum, got, 10, MAXSZ) == 0);

    /* One write from 0 past the end fills every direct block and stops at the largest size. */
    CHECK(inode_pwrite(e.it, inum, w, MAXSZ + BS, 0) == (ssize_t)MAXSZ);
    r = rec(&e, inum);
    CHECK(r.size == MAXSZ && r.blocks == VSFS_NDIRECT);
    CHECK(fake_alloc_live_count() == VSFS_NDIRECT);
    memset(got, 0xEE, MAXSZ + BS);
    CHECK(inode_pread(e.it, inum, got, MAXSZ + BS, 0) == (ssize_t)MAXSZ);
    CHECK(memcmp(got, w, MAXSZ) == 0);
    CHECK(inode_pwrite(e.it, inum, w, 0, MAXSZ) == 0);
    CHECK(rec(&e, inum).size == MAXSZ);
    free(w);
    free(got);
    env_teardown(&e);
}

/* A write the disk cuts short changes exactly the bytes it reports and maps no block past them. */
static void enospc_short_write(void)
{
    struct env e;
    env_setup(&e);
    uint8_t *w = malloc(5 * BS), *got = malloc(5 * BS);
    fill(w, 5 * BS, 0);
    uint32_t inum = new_file(&e);
    fake_alloc_set_limit(3);
    CHECK(inode_pwrite(e.it, inum, w, 5 * BS, 0) == 3 * BS);
    struct vsfs_inode r = rec(&e, inum);
    CHECK(r.size == 3 * BS && r.blocks == 3);
    CHECK(r.direct[3] == 0 && r.direct[4] == 0);
    CHECK(fake_alloc_live_count() == 3);
    CHECK(inode_pwrite(e.it, inum, w, 1, 3 * BS) == -ENOSPC);
    CHECK(inode_pwrite(e.it, inum, w, 1, 9 * BS) == -ENOSPC);
    r = rec(&e, inum);
    CHECK(r.size == 3 * BS && r.blocks == 3);
    CHECK(fake_alloc_live_count() == 3);
    memset(got, 0xEE, 5 * BS);
    CHECK(inode_pread(e.it, inum, got, 5 * BS, 0) == 3 * BS);
    CHECK(memcmp(got, w, 3 * BS) == 0);

    /* Mapped blocks are still writable with the disk full. */
    CHECK(inode_pwrite(e.it, inum, w + BS, BS + 10, 100) == BS + 10);
    CHECK(inode_pread(e.it, inum, got, 3 * BS, 0) == 3 * BS);
    CHECK(memcmp(got, w, 100) == 0 && memcmp(got + 100, w + BS, BS + 10) == 0);
    CHECK(memcmp(got + BS + 110, w + BS + 110, 2 * BS - 110) == 0);
    CHECK(rec(&e, inum).size == 3 * BS);
    free(w);
    free(got);
    env_teardown(&e);
}

#define NAPPENDERS 16
#define ROUNDS     200
#define RECSZ      32

struct appender {
    struct env *e;
    uint32_t inum;
    int id;
};

static uint8_t rec_byte(int id, int round, int i) { return (uint8_t)(id * 31 + round * 7 + i + 1); }

static void *append_rounds(void *arg)
{
    struct appender *a = arg;
    uint8_t buf[RECSZ];
    for (int round = 0; round < ROUNDS; ++round) {
        struct vsfs_inode r;
        CHECK(inode_read(a->e->it, a->inum, &r) == 0);
        if (r.size != (uint32_t)round * RECSZ) {
            CHECK(r.size == (uint32_t)round * RECSZ);
            return NULL;
        }
        for (int i = 0; i < RECSZ; ++i) {
            buf[i] = rec_byte(a->id, round, i);
        }
        CHECK(inode_pwrite(a->e->it, a->inum, buf, RECSZ, r.size) == RECSZ);
    }
    return NULL;
}

static void concurrent_inodes_same_block(void)
{
    struct env e;
    env_setup(&e);
    struct appender ap[NAPPENDERS];
    pthread_t th[NAPPENDERS];
    for (int t = 0; t < NAPPENDERS; ++t) {
        ap[t] = (struct appender){.e = &e, .inum = new_file(&e), .id = t};
    }
    CHECK(ap[0].inum / IPB != ap[NAPPENDERS - 1].inum / IPB);
    vdisk_set_latency_us(e.d, 20);
    int started = 0;
    while (started < NAPPENDERS) {
        int rc = pthread_create(&th[started], NULL, append_rounds, &ap[started]);
        CHECK(rc == 0);
        if (rc != 0) {
            break;
        }
        ++started;
    }
    for (int t = 0; t < started; ++t) {
        pthread_join(th[t], NULL);
    }
    vdisk_set_latency_us(e.d, 0);
    if (started < NAPPENDERS) {
        env_teardown(&e);
        return;
    }

    enum { TOTAL = ROUNDS * RECSZ };
    uint8_t *got = malloc(TOTAL);
    for (int t = 0; t < NAPPENDERS; ++t) {
        struct vsfs_inode r = rec(&e, ap[t].inum);
        CHECK(r.size == TOTAL && r.blocks == (TOTAL + BS - 1) / BS);
        memset(got, 0, TOTAL);
        CHECK(inode_pread(e.it, ap[t].inum, got, TOTAL, 0) == TOTAL);
        uint32_t bad = 0;
        for (int i = 0; i < TOTAL; ++i) {
            bad += got[i] != rec_byte(t, i / RECSZ, i % RECSZ);
        }
        CHECK(bad == 0);
    }
    struct vdisk_stats st;
    vdisk_get_stats(e.d, &st);
    CHECK(st.violations == 0);
    if (st.violations) {
        fprintf(stderr, "first violation: %s\n", st.first_violation);
    }
    free(got);
    env_teardown(&e);
}

static const struct test_case cases[] = {
    {"read_write", read_write},
    {"rmw_neighbors", rmw_neighbors},
    {"alloc_fresh", alloc_fresh},
    {"free_releases", free_releases},
    {"bmap_direct", bmap_direct},
    {"bmap_hole", bmap_hole},
    {"pwrite_pread_roundtrip", pwrite_pread_roundtrip},
    {"pwrite_sparse", pwrite_sparse},
    {"pwrite_keeps_size", pwrite_keeps_size},
    {"max_size", max_size},
    {"enospc_short_write", enospc_short_write},
    {"concurrent_inodes_same_block", concurrent_inodes_same_block},
};

int main(int argc, char **argv)
{
    return test_main(argc, argv, cases, sizeof cases / sizeof cases[0], "test_inode");
}
