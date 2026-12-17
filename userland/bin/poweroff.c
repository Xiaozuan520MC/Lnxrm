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

/* /bin/poweroff -- ask the platform to switch off.
 * shutdown(LNXRM_RB_POWER_OFF) writes SLP_TYP=5|SLP_EN to the ACPI PM1a_CNT
 * port from the FADT; QEMU honours it and exits with status 0 instead of
 * resetting.  On real firmware this triggers a soft power-off (ACPI S5).
 * CAP_SYS_ADMIN gated; success never returns. */
#include "ulib.h"

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    long r = kshutdown(LNXRM_RB_POWER_OFF);
    if (r == LNXRM_EACCES)
        xputs("poweroff: permission denied\n");
    else if (r == LNXRM_EINVAL)
        xputs("poweroff: invalid command\n");
    else {
        xputs("poweroff: failed (");
        xprinti(r);
        xputs(")\n");
    }
    return 1;
}
