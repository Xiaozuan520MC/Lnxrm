/*
 * Copyright 2026 Xiaozuan520MC
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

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
