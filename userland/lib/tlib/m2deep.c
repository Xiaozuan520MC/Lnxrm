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

/* libm2deep.so (real copy, in /lib/m2): only reachable through
 * libm2base's DT_RPATH.  The /lib copy of the same soname returns 1. */
int m2_deep_ctor;

__attribute__((constructor)) static void m2_deep_ctor_fn(void)
{
    m2_deep_ctor = 1;
}

int m2_deep_value(void) { return 2; }
