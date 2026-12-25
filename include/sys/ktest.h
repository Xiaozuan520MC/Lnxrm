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

#define KTEST(suite, stage, fn)                                        \
    static const struct ktest_case __ktest_case_##fn                   \
        __attribute__((used, section(".ktest"))) = {suite, #fn, (u8)(stage), fn}

bool ktest_check(bool ok, const char *file, int line, const char *expr);
bool ktest_check_eq(u64 got, u64 want, const char *file, int line, const char *gexpr,
                    const char *wexpr);
void ktest_skip(const char *why);

void ktest_run(enum ktest_stage stage);
void ktest_seed_fat_volume(void);

/* Tear down a bare test aspace under a synthetic zero-initialized mm. */
void ktest_destroy_aspace(u64 root);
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

#define K_EXPECT(cond) ((void)ktest_check(!!(cond), __FILE__, __LINE__, #cond))
#define K_EXPECT_EQ(got, want) \
    ((void)ktest_check_eq((u64)(got), (u64)(want), __FILE__, __LINE__, #got, #want))

#ifdef __cplusplus
}
#endif
