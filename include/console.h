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

void kprintf(const char *fmt, ...);
void kvprintf(const char *fmt, __builtin_va_list ap);
void console_init(void);
void console_putc(char c); /* dual: VGA + COM1 */

void console_out_lock(u64 *flags);
void console_out_unlock(u64 flags);

void kvprintf_unlocked(const char *fmt, __builtin_va_list ap);
void kprintf_unlocked(const char *fmt, ...);

/* Last resort for a wedged machine: serial plus the bottom VGA row, taken
 * without print_lock and without the framebuffer. */
void console_raw_line(const char *s, int len);
int console_raw_printf(const char *fmt, ...);

int in_panic(void);

void panic(const char *fmt, ...) __attribute__((noreturn));

int backtrace(uptr *frames, int max);

/* ---- assertion infrastructure */
extern unsigned selftest_pass; /* checks that passed */
extern unsigned selftest_fail; /* checks that failed */
extern unsigned selftest_warn; /* warnings raised */
extern bool selftest_case_failed; /* a check failed inside the running case */
extern bool selftest_bug_seen;    /* a BUG_ON fired: always fatal */

void selftest_note_fail(const char *file, int line, const char *expr, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));
void selftest_note_warn(const char *file, int line, const char *expr, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));
void selftest_note_bug(const char *file, int line, const char *expr);

#define ASSERT(cond, fmt, ...)                                                \
    do {                                                                      \
        if (cond)                                                             \
            __atomic_add_fetch(&selftest_pass, 1u, __ATOMIC_RELAXED);         \
        else                                                                  \
            selftest_note_fail(__FILE__, __LINE__, #cond, fmt, ##__VA_ARGS__); \
    } while (0)

#define WARN(cond, fmt, ...)                                                  \
    do {                                                                      \
        if (!(cond))                                                          \
            selftest_note_warn(__FILE__, __LINE__, #cond, fmt, ##__VA_ARGS__); \
    } while (0)

#define BUG_ON(cond)                                          \
    do {                                                      \
        if (cond) selftest_note_bug(__FILE__, __LINE__, #cond); \
    } while (0)

size_t vsnprintf(char *buf, size_t size, const char *fmt, __builtin_va_list ap);

int ring_get_count(void);
char ring_get_char(int i);

/* ---- ANSI (CSI) escape tokenizer (kernel/lib/.. ansi.c) */

#define ANSI_SEQ_MAX 8

struct ansi_seq {
    int phase; /* 0 = text, 1 = got ESC, 2 = got ESC[ */
    int len;
    char buf[ANSI_SEQ_MAX]; /* params + final byte, NUL terminated */
};

enum {
    ANSI_TEXT = -1,    /* ordinary character: render it */
    ANSI_CONSUMED = 0, /* part of a sequence: swallow it */
    ANSI_DONE = 1,     /* complete sequence in s->buf */
};

int ansi_feed(struct ansi_seq *s, char c);

int ansi_color_index(int code);

void *memset(void *d, int c, size_t n);
void *memcpy(void *d, const void *s, size_t n);
size_t strlen(const char *s);
int strcmp(const char *a, const char *b);
int strcasecmp(const char *a, const char *b);
int strncmp(const char *a, const char *b, size_t n);
char *strcpy(char *d, const char *s);
char *strncpy(char *d, const char *s, size_t n);
char *strchr(const char *s, int c);
char *strrchr(const char *s, int c);
int memcmp(const void *a, const void *b, size_t n);

#ifdef __cplusplus
}
#endif
