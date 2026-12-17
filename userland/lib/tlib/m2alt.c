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

/* libm2alt.so -- interposition and INIT/FINI array order probe.
 *
 * m2_value() here must never win a lookup: libm2base was loaded first as
 * a global object, so m2_alt_call() has to see base's 10, not this 20.
 * The two constructors and two destructors make the array direction
 * visible on the serial console. */
#include "ulib.h"

volatile int m2_alt_seq;

int m2_value(void) { return 20; }

/* A pointer initialized through R_X86_64_64 is resolved at load time, so
 * it sees the interposed definition; an inlined direct call would not. */
int (*m2_alt_fp)(void) = m2_value;

__attribute__((noinline)) int m2_alt_call(void) { return m2_alt_fp(); }
int m2_alt_ctor_state(void) { return m2_alt_seq; }

__attribute__((constructor)) static void m2_alt_c1(void)
{
    xputs("m2.alt.c1\n");
    m2_alt_seq |= 1;
}

__attribute__((constructor)) static void m2_alt_c2(void)
{
    xputs("m2.alt.c2\n");
    m2_alt_seq |= 2;
}

__attribute__((destructor)) static void m2_alt_d1(void)
{
    xputs("m2.alt.d1\n");
}

__attribute__((destructor)) static void m2_alt_d2(void)
{
    xputs("m2.alt.d2\n");
}
