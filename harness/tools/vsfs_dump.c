/* vsfs-dump IMAGE [--super] [--bitmaps] [--inodes] [--dir]: human-readable dump; no flags = all. */
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vdisk_ctl.h"
#include "fs.h"

#define BS VSFS_BLOCK_SIZE

static int get_bit(const uint8_t *bm, uint32_t i) { return (bm[i / 8] >> (i % 8)) & 1; }

static void print_ranges(const char *label, const uint8_t *bm, uint32_t n, uint32_t base)
{
    printf("%s:", label);
    uint32_t i = 0;
    int any = 0;
    while (i < n) {
        if (!get_bit(bm, i)) {
            i++;
            continue;
        }
        uint32_t j = i;
        while (j + 1 < n && get_bit(bm, j + 1)) {
            j++;
        }
        if (i == j) {
            printf(" %u", base + i);
        } else {
            printf(" %u-%u", base + i, base + j);
        }
        any = 1;
        i = j + 1;
    }
    printf("%s\n", any ? "" : " (none)");
}

static void print_name(const char *name)
{
    putchar('"');
    for (int k = 0; k < VSFS_NAME_MAX + 1 && name[k]; ++k) {
        unsigned char ch = (unsigned char)name[k];
        if (ch == '"' || ch == '\\') {
            printf("\\%c", ch);
        } else if (ch < 0x20 || ch >= 0x7f) {
            printf("\\x%02x", ch);
        } else {
            putchar(ch);
        }
    }
    putchar('"');
}

int main(int argc, char **argv)
{
    int f_super = 0, f_bitmaps = 0, f_inodes = 0, f_dir = 0, bad = 0;
    const char *disk = NULL;

    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--super")) {
            f_super = 1;
        } else if (!strcmp(argv[i], "--bitmaps")) {
            f_bitmaps = 1;
        } else if (!strcmp(argv[i], "--inodes")) {
            f_inodes = 1;
        } else if (!strcmp(argv[i], "--dir")) {
            f_dir = 1;
        } else if (argv[i][0] != '-' && !disk) {
            disk = argv[i];
        } else {
            bad = 1;
        }
    }
    if (bad || !disk) {
        fprintf(stderr, "usage: vsfs-dump IMAGE [--super] [--bitmaps] [--inodes] [--dir]\n");
        return 1;
    }
    if (!f_super && !f_bitmaps && !f_inodes && !f_dir) {
        f_super = f_bitmaps = f_inodes = f_dir = 1;
    }

    vdisk_t *d;
    int rc = vdisk_load(disk, &d);
    if (rc != 0) {
        fprintf(stderr, "vsfs-dump: %s: %s\n", disk, strerror(-rc));
        return 1;
    }

    uint8_t blk[BS];
    struct vsfs_super sb, want;
    vdisk_read(d, 0, blk);
    memcpy(&sb, blk, sizeof sb);
    if (f_super) {
        printf("superblock: magic=0x%08x nblocks=%u ninodes=%u itable_start=%u itable_blocks=%u "
               "data_start=%u data_blocks=%u\n",
               sb.magic, sb.nblocks, sb.ninodes, sb.itable_start, sb.itable_blocks, sb.data_start,
               sb.data_blocks);
    }
    if (sb.magic != VSFS_MAGIC || vsfs_geometry(sb.nblocks, sb.ninodes, &want) != 0 ||
        memcmp(&sb, &want, sizeof want) != 0 || sb.nblocks > vdisk_nblocks(d)) {
        printf("superblock is not usable\n");
        vdisk_close(d);
        return 1;
    }

    uint8_t ibm[BS], dbm[BS];
    vdisk_read(d, 1, ibm);
    vdisk_read(d, 2, dbm);
    if (f_bitmaps) {
        print_ranges("inode bitmap (set inodes)", ibm, sb.ninodes, 0);
        print_ranges("data bitmap (set blocks)", dbm, sb.data_blocks, sb.data_start);
    }

    struct vsfs_inode *itab = calloc(sb.ninodes, sizeof *itab);
    if (!itab) {
        return 1;
    }
    for (uint32_t b = 0; b < sb.itable_blocks; ++b) {
        vdisk_read(d, sb.itable_start + b, (uint8_t *)itab + (size_t)b * BS);
    }

    if (f_inodes) {
        for (uint32_t i = 0; i < sb.ninodes; ++i) {
            const struct vsfs_inode *in = &itab[i];
            if (!in->type && !get_bit(ibm, i)) {
                continue;
            }
            printf("inode %u: type=%u size=%u blocks=%u direct=[", i, in->type, in->size,
                   in->blocks);
            for (int k = 0; k < VSFS_NDIRECT; ++k) {
                printf("%s%u", k ? " " : "", in->direct[k]);
            }
            printf("]\n");
        }
    }

    if (f_dir) {
        const struct vsfs_inode *r = &itab[VSFS_ROOT_INUM];
        uint64_t nent = r->size > VSFS_MAX_FILE_SIZE ? 0 : r->size / sizeof(struct vsfs_dirent);
        printf("root directory: size=%u entries=%llu\n", r->size, (unsigned long long)nent);
        for (uint64_t slot = 0; slot < nent; ++slot) {
            uint64_t lb = slot / (BS / sizeof(struct vsfs_dirent));
            uint32_t p = 0;
            struct vsfs_dirent e;
            uint8_t db[BS];

            if (lb < VSFS_NDIRECT) {
                p = r->direct[lb];
            }
            if (p == 0 || p < sb.data_start || p >= sb.nblocks) {
                continue;
            }
            vdisk_read(d, p, db);
            memcpy(&e, db + (slot % (BS / sizeof e)) * sizeof e, sizeof e);
            if (e.inum == 0) {
                continue;
            }
            printf("  slot %llu: inum=%u name=", (unsigned long long)slot, e.inum);
            print_name(e.name);
            putchar('\n');
        }
    }

    free(itab);
    vdisk_close(d);
    return 0;
}
