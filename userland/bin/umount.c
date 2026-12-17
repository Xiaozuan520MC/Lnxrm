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
