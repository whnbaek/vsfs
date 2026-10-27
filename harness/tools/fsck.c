#include "fsck.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fs.h"

#define BS VSFS_BLOCK_SIZE
#define EPB (BS / (unsigned)sizeof(struct vsfs_dirent))

static void err(struct fsck_report *r, const char *fmt, ...)
{
    va_list ap;

    r->nerrors++;
    if (r->nreported >= FSCK_MAX_REPORTED) {
        return;
    }
    va_start(ap, fmt);
    vsnprintf(r->errors[r->nreported++], sizeof r->errors[0], fmt, ap);
    va_end(ap);
}

void fsck_print_json(const struct fsck_report *r, FILE *f)
{
    fprintf(f, "{\"clean\":%s,\"errors\":[", r->clean ? "true" : "false");
    for (unsigned i = 0; i < r->nreported; ++i) {
        fprintf(f, "%s\"", i ? "," : "");
        for (const unsigned char *p = (const unsigned char *)r->errors[i]; *p; ++p) {
            if (*p == '"' || *p == '\\') {
                fprintf(f, "\\%c", *p);
            } else if (*p < 0x20 || *p >= 0x7f) {
                fprintf(f, "\\u%04x", *p);
            } else {
                fputc(*p, f);
            }
        }
        fputc('"', f);
    }
    fprintf(f, "],\"files\":%lu,\"used_blocks\":%lu,\"used_inodes\":%lu}\n", r->files, r->used_blocks,
            r->used_inodes);
}

static int get_bit(const uint8_t *bm, uint32_t i) { return (bm[i / 8] >> (i % 8)) & 1; }

static int cmp_ent(const void *a, const void *b)
{
    return strcmp((const char *)a + 4, (const char *)b + 4);
}

struct ctx {
    struct vsfs_super sb;
    vdisk_t *d;
    struct fsck_report *rep;
    struct vsfs_inode *itab;
    uint32_t *owner; /* per data block: owning inode, 0 = none */
};

static int in_data(const struct ctx *c, uint32_t blk)
{
    return blk >= c->sb.data_start && blk < c->sb.nblocks;
}

/* Claims blk for inum if it is a valid, unclaimed data block; returns 1 on success. */
static int claim(struct ctx *c, uint32_t inum, uint32_t blk, const char *what)
{
    if (!in_data(c, blk)) {
        err(c->rep, "inode %u: %s pointer %u is outside the data region", inum, what, blk);
        return 0;
    }
    uint32_t *o = &c->owner[blk - c->sb.data_start];
    if (*o != 0) {
        err(c->rep, "block %u is referenced twice (inodes %u and %u)", blk, *o, inum);
        return 0;
    }
    *o = inum;
    return 1;
}

/* Logical-block pointers of the root directory that passed validation; 0 reads as a hole. */
struct reader {
    uint32_t ptr[VSFS_NDIRECT];
    uint32_t nptr;
};

static void check_name(struct fsck_report *rep, uint32_t slot, const struct vsfs_dirent *e)
{
    size_t len = 0;

    while (len <= VSFS_NAME_MAX && e->name[len] != '\0') {
        len++;
    }
    if (len > VSFS_NAME_MAX) {
        err(rep, "root entry %u: name is not NUL-terminated within %d bytes", slot, VSFS_NAME_MAX + 1);
    } else if (len == 0) {
        err(rep, "root entry %u: empty name", slot);
    } else if (memchr(e->name, '/', len)) {
        err(rep, "root entry %u: name contains '/'", slot);
    } else if (!strcmp(e->name, ".") || !strcmp(e->name, "..")) {
        err(rep, "root entry %u: name is \"%s\"", slot, e->name);
    }
}

int fsck_check(vdisk_t *d, struct fsck_report *r)
{
    struct ctx c;

    memset(r, 0, sizeof *r);
    memset(&c, 0, sizeof c);
    c.d = d;
    c.rep = r;

    uint8_t blk[BS];
    struct vsfs_super want;
    vdisk_read(c.d, 0, blk);
    memcpy(&c.sb, blk, sizeof c.sb);
    if (c.sb.magic != VSFS_MAGIC || vsfs_geometry(c.sb.nblocks, c.sb.ninodes, &want) != 0 ||
        memcmp(&c.sb, &want, sizeof want) != 0 || c.sb.nblocks > vdisk_nblocks(c.d)) {
        err(r, "superblock: bad magic or geometry");
        return 2;
    }
    const struct vsfs_super *sb = &c.sb;

    uint8_t ibm[BS], dbm[BS];
    vdisk_read(c.d, 1, ibm);
    vdisk_read(c.d, 2, dbm);
    c.itab = calloc(sb->ninodes, sizeof *c.itab);
    c.owner = calloc(sb->data_blocks, sizeof *c.owner);
    uint32_t *refs = calloc(sb->ninodes, sizeof *refs);
    if (!c.itab || !c.owner || !refs) {
        free(c.itab);
        free(c.owner);
        free(refs);
        err(r, "out of memory");
        return 2;
    }
    for (uint32_t b = 0; b < sb->itable_blocks; ++b) {
        vdisk_read(c.d, sb->itable_start + b, (uint8_t *)c.itab + (size_t)b * BS);
    }

    unsigned long files = 0, used_blocks = 0, used_inodes = 0;

    /* The inode bitmap against the records, and each record's type and padding. */
    for (uint32_t i = 0; i < sb->ninodes; ++i) {
        const struct vsfs_inode *in = &c.itab[i];
        int bit = get_bit(ibm, i);
        int zero_reserved = in->pad == 0;

        used_inodes += bit;
        for (size_t k = 0; k < sizeof in->reserved; ++k) {
            if (in->reserved[k]) {
                zero_reserved = 0;
            }
        }
        if (i < VSFS_ROOT_INUM) {
            if (!bit) {
                err(r, "inode %u: reserved inode is not marked in the inode bitmap", i);
            }
            const uint8_t *raw = (const uint8_t *)in;
            for (size_t k = 0; k < sizeof *in; ++k) {
                if (raw[k]) {
                    err(r, "inode %u: reserved inode is not all zero", i);
                    break;
                }
            }
            continue;
        }
        if (in->type == 0) {
            if (bit) {
                err(r, "inode %u: marked in the inode bitmap but has type 0", i);
            }
            const uint8_t *raw = (const uint8_t *)in;
            for (size_t k = 0; k < sizeof *in; ++k) {
                if (raw[k]) {
                    err(r, "inode %u: free inode is not all zero", i);
                    break;
                }
            }
            continue;
        }
        if (!bit) {
            err(r, "inode %u: has type %u but is not marked in the inode bitmap", i, in->type);
        }
        if (in->type != 1 && in->type != 2) {
            err(r, "inode %u: invalid type %u", i, in->type);
        }
        if (i == VSFS_ROOT_INUM ? in->type != 2 : in->type == 2) {
            err(r, "inode %u: type %u is wrong for this inode", i, in->type);
        }
        if (!zero_reserved) {
            err(r, "inode %u: reserved bytes are not zero", i);
        }
        if (in->type == 1) {
            files++;
        }
    }
    for (uint32_t i = sb->ninodes; i < BS * 8; ++i) {
        if (get_bit(ibm, i)) {
            err(r, "inode bitmap: bit %u is set beyond the %u inodes", i, sb->ninodes);
        }
    }

    /* One owner per block, pointers in the data region and below the size, blocks, tail zeros. */
    struct reader root = { .nptr = 0 };
    for (uint32_t i = VSFS_ROOT_INUM; i < sb->ninodes; ++i) {
        const struct vsfs_inode *in = &c.itab[i];
        if (in->type != 1 && in->type != 2) {
            continue;
        }

        uint64_t nblk = ((uint64_t)in->size + BS - 1) / BS;
        uint32_t count = 0;
        uint32_t ptr[VSFS_NDIRECT] = { 0 };

        if (in->size > VSFS_MAX_FILE_SIZE) {
            err(r, "inode %u: size %u exceeds the maximum file size", i, in->size);
        }
        for (int k = 0; k < VSFS_NDIRECT; ++k) {
            uint32_t p = in->direct[k];
            if (!p) {
                continue;
            }
            count++;
            if ((uint64_t)k >= nblk) {
                err(r, "inode %u: direct[%d]=%u lies at or beyond the size", i, k, p);
            }
            if (claim(&c, i, p, "direct") && (uint64_t)k < nblk) {
                ptr[k] = p;
            }
        }
        if (in->blocks != count) {
            err(r, "inode %u: blocks is %u but %u blocks are held", i, in->blocks, count);
        }

        if (in->size % BS != 0 && nblk >= 1 && nblk <= VSFS_NDIRECT && ptr[nblk - 1]) {
            uint8_t db[BS];
            vdisk_read(c.d, ptr[nblk - 1], db);
            for (uint32_t k = in->size % BS; k < BS; ++k) {
                if (db[k]) {
                    err(r, "inode %u: block %u has a nonzero byte past EOF", i, ptr[nblk - 1]);
                    break;
                }
            }
        }
        if (i == VSFS_ROOT_INUM && in->type == 2) {
            memcpy(root.ptr, ptr, sizeof ptr);
            root.nptr = nblk > VSFS_NDIRECT ? VSFS_NDIRECT : (uint32_t)nblk;
        }
    }

    /* The data bitmap against ownership. */
    for (uint32_t k = 0; k < sb->data_blocks; ++k) {
        int bit = get_bit(dbm, k);
        used_blocks += bit;
        if (bit && !c.owner[k]) {
            err(r, "block %u: marked in the data bitmap but referenced by no inode", sb->data_start + k);
        } else if (!bit && c.owner[k]) {
            err(r, "block %u: referenced by inode %u but clear in the data bitmap", sb->data_start + k, c.owner[k]);
        }
    }
    for (uint32_t k = sb->data_blocks; k < BS * 8; ++k) {
        if (get_bit(dbm, k)) {
            err(r, "data bitmap: bit %u is set beyond the %u data blocks", k, sb->data_blocks);
        }
    }

    /* The root directory. */
    const struct vsfs_inode *ri = &c.itab[VSFS_ROOT_INUM];
    if (ri->type == 2) {
        if (ri->size % sizeof(struct vsfs_dirent) != 0) {
            err(r, "inode %u: root size %u is not a multiple of 32", VSFS_ROOT_INUM, ri->size);
        }
        if (ri->size > BS) {
            err(r, "inode %u: root size %u is more than one block", VSFS_ROOT_INUM, ri->size);
        }
        uint64_t nent = ri->size > VSFS_MAX_FILE_SIZE ? 0 : ri->size / sizeof(struct vsfs_dirent);
        char (*names)[32] = malloc((size_t)(nent ? nent : 1) * 32);
        size_t nn = 0;
        if (!names) {
            free(c.itab);
            free(c.owner);
            free(refs);
            err(r, "out of memory");
            return 2;
        }
        for (uint32_t b = 0; b < root.nptr; ++b) {
            struct vsfs_dirent eb[EPB];
            if (!root.ptr[b]) {
                continue;
            }
            vdisk_read(c.d, root.ptr[b], eb);
            for (uint32_t k = 0; k < EPB; ++k) {
                uint64_t slot = (uint64_t)b * EPB + k;
                const struct vsfs_dirent *e = &eb[k];
                if (slot >= nent) {
                    break;
                }
                if (e->inum == 0) {
                    continue;
                }
                if (e->inum >= sb->ninodes || e->inum < VSFS_ROOT_INUM + 1) {
                    err(r, "root entry %llu: inode number %u is invalid", (unsigned long long)slot, e->inum);
                    continue;
                }
                const struct vsfs_inode *t = &c.itab[e->inum];
                if (t->type != 1) {
                    err(r, "root entry %llu: inode %u is not an allocated regular file",
                        (unsigned long long)slot, e->inum);
                }
                refs[e->inum]++;
                check_name(r, (uint32_t)slot, e);
                memcpy(names[nn], &e->inum, 4);
                memcpy(names[nn] + 4, e->name, 28);
                names[nn][31] = '\0';
                nn++;
            }
        }
        qsort(names, nn, 32, cmp_ent);
        for (size_t k = 1; k < nn; ++k) {
            if (!strcmp(names[k] + 4, names[k - 1] + 4)) {
                err(r, "duplicate name \"%s\" in the root directory", names[k] + 4);
            }
        }
        free(names);
        for (uint32_t i = VSFS_ROOT_INUM + 1; i < sb->ninodes; ++i) {
            const struct vsfs_inode *t = &c.itab[i];
            if (t->type == 1 && refs[i] != 1) {
                err(r, "inode %u: regular file named by %u root entries", i, refs[i]);
            }
        }
    }

    r->files = files;
    r->used_blocks = used_blocks;
    r->used_inodes = used_inodes;
    r->clean = r->nerrors == 0;
    free(c.itab);
    free(c.owner);
    free(refs);
    return 0;
}
