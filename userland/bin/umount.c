// SPDX-License-Identifier: Apache-2.0

/* /bin/umount -- detach a mount point from the namespace.
 * umount <dir>
 *
 * "/" is the boot root and cannot be detached.  Everything written through
 * the mount is synced before the call returns.  CAP_SYS_ADMIN gate: lsh
 * runs as root. */
#include "ulib.h"

int main(int argc, char **argv)
{
    if (argc != 2) {
        xputs("usage: umount <dir>\n");
        return 1;
    }

    long r = kumount(argv[1]);
    if (r == 0) {
        xputs("unmounted ");
        xputs(argv[1]);
        xputs("\n");
        return 0;
    }

    if (r == LNXRM_EACCES) {
        xputs("umount: permission denied\n");
    } else if (r == LNXRM_ENOENT) {
        xputs("umount: not mounted: ");
        xputs(argv[1]);
        xputs("\n");
    } else if (r == LNXRM_EINVAL) {
        xputs("umount: cannot unmount '/' or invalid path\n");
    } else {
        xputs("umount: failed (");
        xprinti(r);
        xputs(")\n");
    }
    return 1;
}
