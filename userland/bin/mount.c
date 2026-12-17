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
