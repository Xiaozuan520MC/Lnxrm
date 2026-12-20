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

/* sys_nanosleep: park the caller until the tick wakes it.  Split out of
 * sched.c. */
#include <sys/sched.h>
#include <sys/spinlock.h>
#include <cpu.h>

long sys_nanosleep(u64 ns, struct lnxrm_timespec *urem)
{
    u64 ms = ns / 1000000;
    if (!ms) ms = 1; /* the tick is the finest granularity we have */
    u64 start = jiffies;
    u64 until = start + ms * HZ / 1000 + 1;
    bool interrupted = false;

    while ((i64)(jiffies - until) < 0) {
        /* Abort only for a signal that would actually do something: a
         * pending-but-ignored SIGCHLD must not cut the sleep short. */
        u64 ready = current->signal_pending & ~current->sig_blocked;
        interrupted = false;
        for (int s = 1; ready && s < _NSIG; s++) {
            if ((ready & (1ULL << s)) && !signal_ignored(current, s)) {
                interrupted = true;
                break;
            }
        }
        if (interrupted) break;

        current->sleep_until = until;
        current->state = T_SLEEPING;
        runqueue_remove(current);
        schedule();
    }

    if (urem) {
        /* Report what is left of the caller's own request, not of the
         * tick-rounded deadline, so the value is in the same units the
         * caller passed in. */
        i64 elapsed_ns = (i64)(jiffies - start) * (1000000000LL / HZ);
        i64 left_ns = (i64)ns - elapsed_ns;
        struct lnxrm_timespec rem;

        if (left_ns < 0) left_ns = 0;
        rem.tv_sec = left_ns / 1000000000LL;
        rem.tv_nsec = left_ns % 1000000000LL;
        if (copy_to_user(urem, &rem, sizeof(rem)) < 0) return LNXRM_EFAULT;
    }

    if (interrupted) return LNXRM_EINTR;
    return 0;
}
