/*
 * vsfs-fsck IMAGE: checks a saved disk image (see vdisk_save) against the on-disk rules. Exit 0
 * clean, 1 dirty, 2 unusable superblock or image, or usage.
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "fsck.h"
#include "vdisk_ctl.h"

int main(int argc, char **argv)
{
    const char *image = NULL;
    int bad = 0;
    struct fsck_report rep;
    vdisk_t *d;
    int rc;

    for (int i = 1; i < argc; ++i) {
        if (argv[i][0] != '-' && !image) {
            image = argv[i];
        } else {
            bad = 1;
        }
    }
    if (bad || !image) {
        fprintf(stderr, "usage: vsfs-fsck IMAGE\n");
        return 2;
    }

    if ((rc = vdisk_load(image, &d)) != 0) {
        fprintf(stderr, "vsfs-fsck: %s: %s\n", image, strerror(-rc));
        memset(&rep, 0, sizeof rep);
        rep.nerrors = rep.nreported = 1;
        snprintf(rep.errors[0], sizeof rep.errors[0], "cannot open the image: %s", strerror(-rc));
        fsck_print_json(&rep, stdout);
        return 2;
    }
    rc = fsck_check(d, &rep);
    fsck_print_json(&rep, stdout);
    vdisk_close(d);
    return rc != 0 ? 2 : rep.clean ? 0 : 1;
}
