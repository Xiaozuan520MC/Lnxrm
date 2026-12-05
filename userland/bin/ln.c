// SPDX-License-Identifier: Apache-2.0

/* /bin/ln -- create a hard or symbolic link.
 *   ln target linkname      hard link (one inode, two names)
 *   ln -s target linkname   symbolic link (the target is the new file's
 *                           content; it is not resolved here)
 */
#include "ulib.h"

int main(int argc, char **argv)
{
    int symbolic = 0;
    int first = 1;

    if (first < argc && argv[first][0] == '-' && argv[first][1] == 's' &&
        argv[first][2] == 0) {
        symbolic = 1;
        first++;
    }
    if (argc - first != 2) {
        xputs("usage: ln [-s] <target> <linkname>\n");
        return 1;
    }

    const char *target = argv[first];
    const char *linkname = argv[first + 1];
    long r = symbolic ? ksymlink(target, linkname) : klink(target, linkname);
    if (r < 0) {
        xputs("ln: cannot create '");
        xputs(linkname);
        xputs("' (errno ");
        xprinti(-r);
        xputs(")\n");
        return 1;
    }
    return 0;
}
