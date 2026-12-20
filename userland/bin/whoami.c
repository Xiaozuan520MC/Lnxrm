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

/* /bin/whoami -- report the ids this process actually runs with.
 *
 * The set-user-ID test needs a program whose answer comes from the
 * credential it was exec'd WITH; a shell builtin could only show the ids
 * the shell already had.  Output is the stable `whoami.*=value` shape
 * smoke matches on. */
#include "ulib.h"

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    xputs("whoami.uid=");
    xprinti((long)kgetuid());
    xputs("\n");
    xputs("whoami.euid=");
    xprinti((long)kgeteuid());
    xputs("\n");
    xputs("whoami.gid=");
    xprinti((long)kgetgid());
    xputs("\n");
    xputs("whoami.egid=");
    xprinti((long)kgetegid());
    xputs("\n");
    return 0;
}
