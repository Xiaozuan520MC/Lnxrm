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

/* /bin/reboot -- reset the machine.
 * Asks the kernel for shutdown(LNXRM_RB_REBOOT): it flushes the disk cache
 * and pulses the chipset reset line (CAP_SYS_ADMIN gate -- lsh runs as root,
 * so the shell gets through).  The kernel's success path never returns, so
 * anything printed below means the call was REFUSED, not that a reset failed. */
#include "ulib.h"

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    long r = kshutdown(LNXRM_RB_REBOOT);
    if (r == LNXRM_EACCES)
        xputs("reboot: permission denied\n");
    else {
        xputs("reboot: failed (");
        xprinti(r);
        xputs(")\n");
    }
    return 1;
}
