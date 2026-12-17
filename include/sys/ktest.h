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

/* Kernel self-test framework: the kernel proves its invariants on every boot.
 *
 * Each case is one struct ktest_case in the .ktest section (KEEP'd by
 * arch/x86_64/boot/kernel.ld), so --gc-sections cannot drop it; ktest_run(stage) walks
 * the section and calls the matching stage.  A case is `static void f(void)`
 * plus one KTEST("suite", STAGE, f) line -- nothing registers at runtime.
 *
 * Stages: EARLY after console_init(); MM after pmm/vmm/kheap/cpu; LATE
 * after the root filesystem and scheduler, before the first user process.
 *
 * A failed check prints
 *   [ktest] FAIL <suite>.<name> <file>:<line>: <expr> [got=.. want=..]
 * and a failing stage panics before user space unless ktest=continue;
 * ktest=off skips the framework.  ktest_summary() prints the two verdicts
 * smoke greps: [ktest] selftest PASS (N cases, M checks) and
 * [selftest] N/M pass.  ASSERT/WARN/BUG_ON outside a case report through
 * console.h's own counters. */
#pragma once
#include <types.h>

#ifdef __cplusplus
extern "C" {
#endif

enum ktest_stage {
    KTEST_EARLY = 0,
    KTEST_MM = 1,
    KTEST_LATE = 2,
    KTEST_STAGE_MAX
};

struct ktest_case {
    const char *suite;
    const char *name;
    u8 stage;
    void (*fn)(void);
};

/* Register `fn` (a `static void fn(void)` defined above this line). */
#define KTEST(suite, stage, fn)                                        \
    static const struct ktest_case __ktest_case_##fn                   \
        __attribute__((used, section(".ktest"))) = {suite, #fn, (u8)(stage), fn}

/* One failed check: record it, print it, hand back `ok` so K_ASSERT can bail. */
bool ktest_check(bool ok, const char *file, int line, const char *expr);
bool ktest_check_eq(u64 got, u64 want, const char *file, int line, const char *gexpr,
                    const char *wexpr);
/* Mark the running case as skipped (not a failure) and give a reason. */
void ktest_skip(const char *why);

/* Run every registered case of one stage. */
void ktest_run(enum ktest_stage stage);
/* Mount a forged RAM FAT32 volume so the FAT cases have one when "/" is
 * ext2.  Call once, after the root mount and before KTEST_LATE; a
 * FAT32 root or ktest=off makes it do nothing. */
void ktest_seed_fat_volume(void);
/* Print the overall verdict (call once, after the last stage). */
void ktest_summary(void);

/* A failing check the case cannot continue past: returns from the caller. */
#define K_ASSERT(cond)                                                       \
    do {                                                                     \
        if (!ktest_check(!!(cond), __FILE__, __LINE__, #cond)) return;       \
    } while (0)

#define K_ASSERT_EQ(got, want)                                               \
    do {                                                                     \
        if (!ktest_check_eq((u64)(got), (u64)(want), __FILE__, __LINE__, #got, #want)) \
            return;                                                          \
    } while (0)

/* A failing check worth recording but not worth stopping the case for. */
#define K_EXPECT(cond) ((void)ktest_check(!!(cond), __FILE__, __LINE__, #cond))
#define K_EXPECT_EQ(got, want) \
    ((void)ktest_check_eq((u64)(got), (u64)(want), __FILE__, __LINE__, #got, #want))

#ifdef __cplusplus
}
#endif
