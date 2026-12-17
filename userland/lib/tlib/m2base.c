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

/* libm2base.so -- startup/RPATH/interposition probe.
 *
 * DT_NEEDED libm2deep.so lives in /lib/m2 and is found through this
 * object's DT_RPATH.  The constructor records that the dependency's own
 * constructor already ran, which proves dependency-first ordering. */
#include "ulib.h"

extern int m2_deep_value(void);
extern int m2_deep_ctor;

int m2_ctor_count;

__attribute__((constructor)) static void m2_base_ctor(void)
{
    m2_ctor_count = m2_deep_ctor + 1;
}

int m2_value(void) { return 10; }
int m2_call(void) { return m2_value(); }
int m2_deep_call(void) { return m2_deep_value(); }
