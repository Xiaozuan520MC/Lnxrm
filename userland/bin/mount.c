// SPDX-License-Identifier: Apache-2.0

/* /bin/mount -- attach a block device at an existing namespace prefix.
 * mount <device> <dir>
 *
 * The kernel probes ONLY ext2 and FAT32 on the named device; a partition
 * with anything else is refused instead of mounted by accident.  "/" cannot
 * be replaced, and a prefix that is already a mount point must be umounted
 * first.  CAP_SYS_ADMIN gate: lsh runs as root. */
#include "ulib.h"

int main(int argc, char **argv)
{
    if (argc != 3) {
        xputs("usage: mount <device> <dir>\n");
        return 1;
    }

    long r = kmount(argv[1], argv[2]);
    if (r == 0) {
        xputs("mounted ");
        xputs(argv[1]);
        xputs(" at ");
        xputs(argv[2]);
        xputs("\n");
        return 0;
    }

    if (r == LNXRM_EACCES) {
        xputs("mount: permission denied\n");
    } else if (r == LNXRM_ENOENT) {
        xputs("mount: no such device: ");
        xputs(argv[1]);
        xputs("\n");
    } else if (r == LNXRM_EEXIST) {
        xputs("mount: already a mount point: ");
        xputs(argv[2]);
        xputs("\n");
    } else if (r == LNXRM_ENOSPC) {
        xputs("mount: mount table is full\n");
    } else if (r == LNXRM_EINVAL) {
        xputs("mount: ");
        xputs(argv[1]);
        xputs(" is not ext2/FAT32, or the mount point is invalid\n");
    } else {
        xputs("mount: failed (");
        xprinti(r);
        xputs(")\n");
    }
    return 1;
}
