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

/* The test suites behind /bin/systest.
 *
 * Everything in this directory exists for testing and nothing else: the
 * pthread layer and the two dynamic-link fixtures (libs4, libdl1) the
 * probes drive.  Each suite is its own translation unit with one entry point
 * so systest can dispatch on argv[1]. */
#ifndef LNXRM_TLIB_H
#define LNXRM_TLIB_H

/* Each returns 0 when the suite passed, non-zero otherwise.  The pass/fail
 * tags printed to stdout are the contract smoke_test.py matches on. */
int run_ptest(void);   /* pthread mutex/cond/join stress */
int run_relro(void);   /* GOT write must SIGSEGV, .data write must not */
int run_s4test(void);  /* symbol versions + TLS templates in libs4 */
int run_dltest(void);  /* dlopen/dlclose, startup/RPATH/interposition */

#endif
