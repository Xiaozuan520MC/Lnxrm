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

/* ioctl(47): the dispatcher interprets no request -- it hands both scalars
 * to the opened file's own door (file_ops.ioctl, which dev_fops forwards to
 * dev_ops.ioctl) and lets the descriptor's flavour decide the rest.
 *
 * These cases pin the three refusals (bad fd, a device with no request
 * door, a descriptor that names no character device) and the one successful
 * forward, end to end through open("/dev/..."): a real devfs node and a real
 * descriptor slot, not a hand-built struct file. */
#include <sys/ktest.h>
#include <sys/dev.h>
#include <sys/vfs.h>
#include <sys/sched.h>

static u64 seen_req, seen_arg;

static long ktest_ioctl(struct dev *d, u64 req, u64 arg)
{
    (void)d;
    seen_req = req;
    seen_arg = arg;
    return (long)(req + arg);
}

static const struct dev_ops ktest_dev_ops = {
    .ioctl = ktest_ioctl,
};

static void test_ioctl_dispatch(void)
{
    /* The fd gate comes first: neither a negative number nor the first
     * index past the table may reach a door. */
    K_EXPECT_EQ(sys_ioctl(-1, 1, 0), LNXRM_EBADF);
    K_EXPECT_EQ(sys_ioctl(NR_FDS, 1, 0), LNXRM_EBADF);
    K_EXPECT_EQ(syscall_probe(SYS_ioctl, (u64)-1, 1, 0), LNXRM_EBADF);

    /* A device with no ioctl op: /dev/console is read/write only. */
    long fd = sys_open("/dev/console", O_RDONLY);
    K_ASSERT(fd >= 0);
    K_EXPECT_EQ(sys_ioctl((int)fd, 1, 0), LNXRM_ENOTTY);
    K_EXPECT_EQ(sys_close((int)fd), 0);

    /* A directory is not a device: /dev itself is the builtin mount. */
    fd = sys_open("/dev", O_RDONLY);
    K_ASSERT(fd >= 0);
    K_EXPECT_EQ(sys_ioctl((int)fd, 1, 0), LNXRM_ENOTTY);
    K_EXPECT_EQ(sys_close((int)fd), 0);

    /* A registered device's door receives both scalars untouched. */
    K_ASSERT(dev_register("ktest-ioctl", &ktest_dev_ops, NULL) != NULL);
    fd = sys_open("/dev/ktest-ioctl", O_RDONLY);
    K_ASSERT(fd >= 0);
    seen_req = 0;
    seen_arg = 0;
    K_EXPECT_EQ(sys_ioctl((int)fd, 0x1234, 0x5678), 0x1234 + 0x5678);
    K_EXPECT_EQ(seen_req, 0x1234);
    K_EXPECT_EQ(seen_arg, 0x5678);
    K_EXPECT_EQ(sys_close((int)fd), 0);
}

KTEST("dev", KTEST_LATE, test_ioctl_dispatch);
