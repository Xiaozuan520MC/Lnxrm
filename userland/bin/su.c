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

/* /bin/su -- start a shell as uid/gid 1000. */
#include "ulib.h"

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    if (kgeteuid() != 0) {
        xputs("su: permission denied\n");
        return 1;
    }
    long pid = kfork();
    if (pid == 0) {
        if (ksetgid(1000) < 0 || ksetuid(1000) < 0) {
            xputs("su: drop failed\n");
            kexit(1);
        }
        char *av[2];
        av[0] = (char *)"/bin/lsh";
        av[1] = 0;
        kexecve("/bin/lsh", av, 0);
        xputs("su: exec failed\n");
        kexit(1);
    }
    if (pid < 0) {
        xputs("su: fork failed\n");
        return 1;
    }
    int st = 1;
    if (kwaitpid((int)pid, &st, 0) < 0) return 1;
    return st;
}
