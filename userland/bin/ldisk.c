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

/* /bin/ldisk -- list every registered block device and its size.
 *
 * Uses diskinfo(21), which returns packed 28-byte records:
 *   name[16] | sector_size (u32) | num_sectors (u64)
 * It lists every block device the kernel registered: whole disks plus every
 * non-extended MBR partition and every usable GPT partition of every probed
 * disk.  It does not report mount points -- those start as boot policy (boot
 * volume -> "/", data volumes -> /mnt, /mnt2, /mnt3) and are then whatever
 * mount(41)/umount(42) made them. */
#include "ulib.h"

#pragma pack(push, 1)
struct disk_ent {
    char name[16];
    uint32_t sector_size;
    uint64_t num_sectors;
};
#pragma pack(pop)

#define MAX_DISKS 64

static void pad_s(const char *s, int w)
{
    int n = (int)xstrlen(s);
    xputs(s);
    while (n++ < w) putc_(' ');
}

static void pad_i(long v, int w)
{
    char buf[24];
    int i = sizeof(buf) - 1;
    long n = v;
    int len;

    buf[i] = 0;
    if (n < 0) n = -n;
    if (n == 0) buf[--i] = '0';
    while (n) {
        buf[--i] = (char)('0' + n % 10);
        n /= 10;
    }
    if (v < 0) buf[--i] = '-';
    len = (int)xstrlen(&buf[i]);
    while (len++ < w) putc_(' ');
    xputs(&buf[i]);
}

int main(int argc, char **argv)
{
    struct disk_ent d[MAX_DISKS];
    long n;

    (void)argc;
    (void)argv;

    n = kdiskinfo(d, MAX_DISKS);
    if (n < 0) {
        xputs("ldisk: failed (");
        xprinti(n);
        xputs(")\n");
        return 1;
    }
    if (n == 0) {
        xputs("ldisk: no block devices\n");
        return 0;
    }

    xputs("NAME                SIZE        SECTORS  SECTOR\n");
    for (long i = 0; i < n; i++) {
        unsigned long long bytes =
            (unsigned long long)d[i].num_sectors * d[i].sector_size;
        unsigned long long mib = bytes / (1024ULL * 1024ULL);

        pad_s(d[i].name, 16);
        putc_(' ');
        if (mib >= 1024) {
            pad_i((long)(mib / 1024), 5);
            xputs(" GiB ");
        } else {
            pad_i((long)mib, 5);
            xputs(" MiB ");
        }
        pad_i((long)d[i].num_sectors, 12);
        pad_i((long)d[i].sector_size, 7);
        putc_('\n');
    }
    return 0;
}
