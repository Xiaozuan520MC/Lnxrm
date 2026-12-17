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

/* /bin/touch -- create an empty file. */
#include "ulib.h"

int main(int argc, char **argv)
{
    if (argc < 2) {
        xputs("touch: missing file operand\n");
        return 1;
    }
    long fd = kopen(argv[1], 0100 | 1);
    if (fd < 0) {
        xputs("touch: cannot create '");
        xputs(argv[1]);
        xputs("'\n");
        return 1;
    }
    kclose(fd);
    return 0;
}
