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

/* Kernel entropy and the /dev/{u,}random doors.  The generator is
 * xorshift128+ seeded once at boot; RDRAND/RDSEED, when present, are mixed
 * into every draw so a compromised state does not survive one call. */
#include <sys/random.h>
#include <sys/dev.h>
#include <console.h>
#include <cpu.h>

static u64 rng_s[2];
static bool have_rdrand;
static bool have_rdseed;

static void cpuid(u32 leaf, u32 sub, u32 *a, u32 *b, u32 *c, u32 *d)
{
    __asm__ volatile("cpuid"
                     : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d)
                     : "a"(leaf), "c"(sub));
}

static bool cpuid_ecx_bit(u32 leaf, u32 sub, u32 bit)
{
    u32 a, b, c, d;
    cpuid(leaf, sub, &a, &b, &c, &d);
    return (c >> bit) & 1;
}

static bool rdrand64(u64 *out)
{
    if (!have_rdrand) return false;
    u64 v;
    u8 ok;
    __asm__ volatile("rdrand %0; setc %1" : "=r"(v), "=qm"(ok));
    if (!ok) return false;
    *out = v;
    return true;
}

static bool rdseed64(u64 *out)
{
    if (!have_rdseed) return false;
    u64 v;
    u8 ok;
    __asm__ volatile("rdseed %0; setc %1" : "=r"(v), "=qm"(ok));
    if (!ok) return false;
    *out = v;
    return true;
}

static u64 rotl64(u64 x, int n)
{ return (x << n) | (x >> (64 - n)); }

/* xorshift128+; the state is seeded non-zero, and random_init() guarantees
 * that even when every entropy source answered 0. */
static u64 rng_next(void)
{
    u64 x = rng_s[0], y = rng_s[1];
    rng_s[0] = y;
    x ^= x << 23;
    rng_s[1] = x ^ y ^ (x >> 17) ^ (y >> 26);
    return rng_s[1] + y;
}

static void rng_mix(u64 v)
{
    rng_s[0] ^= v;
    rng_s[0] = rotl64(rng_s[0], 17);
    rng_s[1] += v ^ 0x9E3779B97F4A7C15ULL;
    rng_s[1] = rotl64(rng_s[1], 41) * 0xBF58476D1CE4E5B9ULL;
    if (!rng_s[0] && !rng_s[1]) rng_s[0] = 1;
}

/* This function CHANGES __stack_chk_guard, so it must not carry a canary of
 * its own: the epilogue would compare the new global against the value
 * saved at entry and report a corruption that never happened. */
__attribute__((no_stack_protector))
void random_init(void)
{
    u32 a, b, c, d;
    cpuid(0, 0, &a, &b, &c, &d);
    u64 vendor = ((u64)b << 32) ^ ((u64)c << 16) ^ d;
    have_rdrand = cpuid_ecx_bit(1, 0, 30);
    cpuid(7, 0, &a, &b, &c, &d);
    have_rdseed = (b >> 18) & 1;

    u64 seed = vendor ^ ((u64)jiffies << 32) ^ rdtsc();
    u64 v;
    for (int i = 0; i < 8; i++) {
        if (rdseed64(&v) || rdrand64(&v)) seed ^= rotl64(v, i * 7 + 1);
        seed ^= rdtsc() << (i & 7);
        seed ^= (u64)(uptr)&seed >> (i + 1);
    }
    rng_s[0] = seed | 1;
    rng_s[1] = rotl64(seed, 29) ^ 0x94D049BB133111EBULL;
    if (!rng_s[1]) rng_s[1] = 0x123456789ABCDEFULL;
    (void)rng_next();

    /* The stack canary is drawn once here: a fixed or predictable guard is
     * worth nothing, and a global (not TLS) guard is deliberate -- ring 0's
     * IA32_FS_BASE is user-controlled through arch_prctl. */
    extern u64 __stack_chk_guard;
    __stack_chk_guard = rng_next() | 1;
}

u64 get_random_u64(void)
{
    u64 v;
    if (rdseed64(&v) || rdrand64(&v)) rng_mix(v);
    return rng_next();
}

void get_random_bytes(void *buf, size_t n)
{
    u8 *p = buf;
    while (n) {
        u64 v = get_random_u64();
        size_t take = n < sizeof(v) ? n : sizeof(v);
        for (size_t i = 0; i < take; i++) p[i] = (u8)(v >> (i * 8));
        p += take;
        n -= take;
    }
}

/* ---- /dev/urandom and /dev/random -------------------------------------- */

static long rnd_read(struct dev *d, void *buf, size_t n)
{
    (void)d;
    get_random_bytes(buf, n);
    return (long)n;
}

static long rnd_write(struct dev *d, const void *buf, size_t n)
{
    /* Accepting and discarding writes is the least surprising answer; it
     * keeps `dd of=/dev/urandom` from failing without pretending to stir
     * the pool (there is no pool estimate to stir). */
    (void)d;
    (void)buf;
    return (long)n;
}

static const struct dev_ops rnd_ops = {
    .read = rnd_read,
    .write = rnd_write,
};

void random_register_devs(void)
{
    dev_register("urandom", &rnd_ops, NULL);
    dev_register("random", &rnd_ops, NULL);
}
