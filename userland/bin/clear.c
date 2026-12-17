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

/* userland/clear.c -- 清屏 */
#include "ulib.h"

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    /* ESC[2J  清除整屏
     * ESC[H   光标移到左上角
     * ESC[3J  清除滚动缓冲(可选, 很多终端支持)
     */
    const char *seq = "\x1b[2J\x1b[H\x1b[3J";
    kwrite(1, seq, xstrlen(seq));

    return 0;
}
