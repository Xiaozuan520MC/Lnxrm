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

/* seq_file, the kobject model and the two builtin filesystems.
 *
 * The shell-facing half is covered by smoke (cat /proc/..., sysctl writes);
 * these cases drive the same doors directly, before pid 1 exists, so a
 * broken iterator or attribute fails the boot self-test instead of a later
 * interactive session.  KTEST_LATE: /proc and /sys are mounted by
 * vfs_init(), but the sysfs tree itself is published after AP bring-up --
 * the cases build their own kobject under the root and take it back out. */
#include <sys/ktest.h>
#include <sys/vfs.h>
#include <fs/seq_file.h>
#include <fs/procfs.h>
#include <fs/sysfs.h>
#include <console.h>
#include <uapi/lnxrm_abi.h>

static bool contains(const char *hay, const char *needle)
{
    size_t nl = strlen(needle);
    for (; *hay; hay++)
        if (!memcmp(hay, needle, nl)) return true;
    return false;
}

/* ---- seq_file ---- */

static void *t_seq_start(struct seq_file *m, u64 *pos)
{
    (void)m;
    return *pos < 3 ? (void *)(uptr)(*pos + 1) : NULL;
}

static void t_seq_stop(struct seq_file *m, void *v)
{
    (void)m;
    (void)v;
}

static void *t_seq_next(struct seq_file *m, void *v, u64 *pos)
{
    (void)v;
    (*pos)++;
    return t_seq_start(m, pos);
}

static int t_seq_show(struct seq_file *m, void *v)
{
    seq_printf(m, "%lu\n", (unsigned long)(uptr)v);
    return 0;
}

static struct seq_operations t_seq_ops = {
    .start = t_seq_start,
    .next = t_seq_next,
    .stop = t_seq_stop,
    .show = t_seq_show,
};

/* Read `n` bytes at `off`; answers the count or the negative error. */
static long seq_at(struct seq_file *m, u64 off, char *out, size_t n)
{ return seq_read(m, off, out, n); }

static void test_seq_file_serves_records_across_small_reads(void)
{
    struct seq_file *m = seq_open(&t_seq_ops, NULL);
    K_ASSERT(m != NULL);

    char out[32];
    size_t total = 0;
    for (;;) {
        long r = seq_at(m, total, out + total, 4);
        K_ASSERT(r >= 0);
        if (r == 0) break;
        total += (size_t)r;
        K_ASSERT(total < sizeof(out));
    }
    K_ASSERT_EQ(total, 6);
    K_ASSERT(!memcmp(out, "1\n2\n3\n", 6));

    /* EOF keeps answering 0. */
    K_ASSERT_EQ(seq_at(m, total, out, sizeof(out)), 0);
    seq_close(m);
}

static void test_seq_file_forward_and_backward_seek(void)
{
    struct seq_file *m = seq_open(&t_seq_ops, NULL);
    K_ASSERT(m != NULL);

    char out[32];
    /* forward: start reading in the middle of the second record */
    K_ASSERT_EQ(seq_at(m, 2, out, 2), 2);
    K_ASSERT(!memcmp(out, "2\n", 2));

    /* backward restarts the listing from record 1 */
    long r = seq_at(m, 0, out, sizeof(out));
    K_ASSERT_EQ(r, 6);
    K_ASSERT(!memcmp(out, "1\n2\n3\n", 6));

    /* beyond EOF is a clean end, not a wrapped or short answer */
    K_ASSERT_EQ(seq_at(m, 100, out, sizeof(out)), 0);
    seq_close(m);
}

/* ---- kobject ---- */

static long t_attr_show(struct kobject *k, char *buf, size_t n)
{
    char tmp[16];
    int v = (int)(uptr)k->priv;
    int i = 0, j = 0;
    tmp[i++] = 'v';
    tmp[i++] = '=';
    tmp[i++] = (char)('0' + v);
    tmp[i++] = '\n';
    tmp[i] = 0;
    while (tmp[j] && (size_t)j + 1 < n) {
        buf[j] = tmp[j];
        j++;
    }
    buf[j] = 0;
    return j;
}

static const struct kobj_attribute t_val_attr = {
    .attr = {"val", LNXRM_S_IFREG | 0444}, .show = t_attr_show};
static const struct kobj_attribute *const t_attrs[] = {&t_val_attr, NULL};
static const struct kobj_type t_ktype = {.attrs = t_attrs};

static void test_kobject_tree_add_find_del(void)
{
    struct kobject *root = kobject_create("kt", NULL, &t_ktype, (void *)(uptr)7);
    K_ASSERT(root != NULL);
    K_ASSERT_EQ(kobject_add(root), 0);
    K_ASSERT(kobject_find(root, "child") == NULL);

    struct kobject *child = kobject_create("child", root, NULL, NULL);
    K_ASSERT(child != NULL);
    K_ASSERT_EQ(kobject_add(child), 0);
    K_ASSERT(kobject_find(root, "child") == child);

    kobject_del(child);
    kobject_put(child);
    K_ASSERT(kobject_find(root, "child") == NULL);

    /* the attribute is served as a file under the object */
    struct vnode vn;
    K_ASSERT_EQ(sysfs_ops.lookup(NULL, "kt/val", &vn), 0);
    K_ASSERT_EQ((u64)vn.type, (u64)V_REG);

    void *ctx = NULL;
    K_ASSERT_EQ(sysfs_ops.open_node(NULL, vn.fs_data, &ctx, O_RDONLY), 0);
    char buf[16];
    long r = sysfs_ops.read_ctx(NULL, vn.fs_data, ctx, 0, buf, sizeof(buf));
    K_ASSERT_EQ(r, 4);
    K_ASSERT(!memcmp(buf, "v=7\n", 4));
    /* attribute files end at their length */
    K_ASSERT_EQ(sysfs_ops.read_ctx(NULL, vn.fs_data, ctx, 4, buf, sizeof(buf)), 0);
    sysfs_ops.close_ctx(NULL, vn.fs_data, ctx);
    sysfs_ops.close_node(NULL, vn.fs_data);

    /* and the directory lists it */
    K_ASSERT_EQ(sysfs_ops.lookup(NULL, "kt", &vn), 0);
    struct dirent_out d;
    u64 cookie = 0;
    K_ASSERT_EQ(sysfs_ops.getdent(NULL, vn.fs_data, &cookie, &d), 1);
    K_ASSERT(!strcmp(d.name, "val"));
    K_ASSERT_EQ(sysfs_ops.getdent(NULL, vn.fs_data, &cookie, &d), 0);
    sysfs_ops.close_node(NULL, vn.fs_data);

    kobject_del(root);
    kobject_put(root);
}

/* ---- procfs ---- */

static long read_all(struct fs_ops *ops, struct vnode *vn, char *buf, size_t n)
{
    void *ctx = NULL;
    long err = ops->open_node(NULL, vn->fs_data, &ctx, O_RDONLY);
    if (err < 0) return err;
    long total = 0;
    for (;;) {
        long r = ops->read_ctx(NULL, vn->fs_data, ctx, (u64)total, buf + total,
                               n - (size_t)total - 1);
        if (r <= 0) break;
        total += r;
        if ((size_t)total + 1 >= n) break;
    }
    ops->close_ctx(NULL, vn->fs_data, ctx);
    buf[total] = 0;
    return total;
}

static void test_procfs_global_files_report_live_numbers(void)
{
    struct vnode vn;
    char buf[2048];

    K_ASSERT_EQ(procfs_ops.lookup(NULL, "meminfo", &vn), 0);
    K_ASSERT(read_all(&procfs_ops, &vn, buf, sizeof(buf)) > 0);
    procfs_ops.close_node(NULL, vn.fs_data);
    K_ASSERT(contains(buf, "MemTotal:"));
    K_ASSERT(contains(buf, "MemFree:"));

    K_ASSERT_EQ(procfs_ops.lookup(NULL, "stat", &vn), 0);
    K_ASSERT(read_all(&procfs_ops, &vn, buf, sizeof(buf)) > 0);
    procfs_ops.close_node(NULL, vn.fs_data);
    K_ASSERT(contains(buf, "ctxt "));
    K_ASSERT(contains(buf, "processes "));
    K_ASSERT(contains(buf, "cpu0 "));

    /* unknown names, and pid directories for a task that does not exist,
     * are ENOENT -- a listing never invents an entry. */
    K_ASSERT_EQ(procfs_ops.lookup(NULL, "no-such-file", &vn), LNXRM_ENOENT);
    K_ASSERT_EQ(procfs_ops.lookup(NULL, "9999/status", &vn), LNXRM_ENOENT);
    K_ASSERT_EQ(procfs_ops.lookup(NULL, "9999", &vn), LNXRM_ENOENT);
}

static void test_procfs_hostname_accepts_a_write(void)
{
    struct vnode vn;
    char buf[64];
    static const char want[] = "ktest-host\n";

    /* write through the same door a user write() lands on */
    K_ASSERT_EQ(procfs_ops.lookup(NULL, "sys/kernel/hostname", &vn), 0);
    void *ctx = NULL;
    K_ASSERT_EQ(procfs_ops.open_node(NULL, vn.fs_data, &ctx, O_WRONLY), 0);
    long wr = procfs_ops.write_ctx(NULL, vn.fs_data, ctx, 0, want,
                                   sizeof(want) - 1);
    K_ASSERT_EQ(wr, (long)(sizeof(want) - 1));
    procfs_ops.close_ctx(NULL, vn.fs_data, ctx);
    procfs_ops.close_node(NULL, vn.fs_data);

    K_ASSERT_EQ(procfs_ops.lookup(NULL, "sys/kernel/hostname", &vn), 0);
    K_ASSERT(read_all(&procfs_ops, &vn, buf, sizeof(buf)) > 0);
    procfs_ops.close_node(NULL, vn.fs_data);
    K_ASSERT(!strcmp(buf, want));

    /* put the released name back for the rest of the boot */
    K_ASSERT_EQ(procfs_ops.lookup(NULL, "sys/kernel/hostname", &vn), 0);
    ctx = NULL;
    K_ASSERT_EQ(procfs_ops.open_node(NULL, vn.fs_data, &ctx, O_WRONLY), 0);
    K_ASSERT_EQ(procfs_ops.write_ctx(NULL, vn.fs_data, ctx, 0, "lnxrm\n", 6), 6);
    procfs_ops.close_ctx(NULL, vn.fs_data, ctx);
    procfs_ops.close_node(NULL, vn.fs_data);
}

KTEST("seq_file", KTEST_LATE, test_seq_file_serves_records_across_small_reads);
KTEST("seq_file", KTEST_LATE, test_seq_file_forward_and_backward_seek);
KTEST("kobject", KTEST_LATE, test_kobject_tree_add_find_del);
KTEST("procfs", KTEST_LATE, test_procfs_global_files_report_live_numbers);
KTEST("procfs", KTEST_LATE, test_procfs_hostname_accepts_a_write);
