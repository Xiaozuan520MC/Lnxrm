// SPDX-License-Identifier: Apache-2.0

/* modinfo <file.km> -- print the .kmod_meta record init acts on.  This uses
 * the same reader ulib gives init, so what it prints is exactly what the
 * service manager sees; "no metadata" explains why a module started with
 * nothing but its file name. */
#include "ulib.h"

int main(int argc, char **argv)
{
    if (argc < 2) {
        xputs("usage: modinfo <file.km>\n");
        return 2;
    }

    long fd = kopen(argv[1], 0);
    if (fd < 0) {
        xputs("modinfo: cannot open ");
        xputs(argv[1]);
        xputs("\n");
        return 1;
    }

    struct lnxrm_kmod_meta m;
    int r = kmod_meta_read(fd, &m);
    (void)kclose((int)fd);

    if (r == 0) {
        xputs("modinfo: no metadata in ");
        xputs(argv[1]);
        xputs("\n");
        return 1;
    }
    if (r < 0) {
        xputs("modinfo: untrusted metadata in ");
        xputs(argv[1]);
        xputs("\n");
        return 1;
    }

    xputs("kmod.name=");
    xputs(m.name);
    xputs("\n");
    xputs("kmod.requires=");
    xputs(m.requires);
    xputs("\n");
    xputs("kmod.args=");
    xputs(m.args);
    xputs("\n");
    xputs("kmod.priority=");
    xprinti(m.priority);
    xputs("\n");
    xputs("kmod.flags=");
    xprinti(m.flags);
    xputs("\n");
    return 0;
}
