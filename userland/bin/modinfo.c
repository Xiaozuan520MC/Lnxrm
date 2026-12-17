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
