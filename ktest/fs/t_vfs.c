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

/* Late self-tests: the root filesystem, exercised through the same
 * vfs_open_file()/vfs_read_file() path user space reaches via sys_open.
     *
 * These run after vfs_try_mount_disk() and before /bin/init is spawned, so
 * a broken disk driver fails the boot log instead of showing up later as a
 * user process that mysteriously cannot read its own files.  The
 * root is ext2; the FAT32 cases run against the seeded RAM volume
 * (ktest_seed_fat_volume), and the cases that speak to "/" take their
 * answer from whichever of the two owns it. */
#include <sys/ktest.h>
#include <sys/vfs.h>
#include <console.h>
#include <fs/disk.h>
#include <fs/fat32.h>
#include <fs/ext2.h> /* ext2_priv/ext2_ops: the root mount */
#include <mm/mm.h>
#include <string.h>
#include "kblk.h"

/* a path that does not fit the 128-byte scratch buffer abs_path
 * normalises into is refused with ENAMETOOLONG.  Cutting it short instead
 * would hand vfs_lookup() a *shorter* path -- the kernel would open a file
 * the caller never named.  An absolute path never enters that buffer, so
 * length alone must not refuse one. */
static void test_path_too_long(void)
{
    char longp[200];
    size_t i;
    for (i = 0; i + 1 < sizeof(longp); i++) longp[i] = 'a';
    longp[sizeof(longp) - 1] = 0;

    struct file *f = NULL;
    K_EXPECT_EQ(vfs_open_file(longp, O_RDONLY, 0, &f), (u64)LNXRM_ENAMETOOLONG);
    K_EXPECT(f == NULL);

    char longabs[200];
    longabs[0] = '/';
    for (i = 1; i + 1 < sizeof(longabs); i++) longabs[i] = 'a';
    longabs[sizeof(longabs) - 1] = 0;

    struct file *g = NULL;
    long r = vfs_open_file(longabs, O_RDONLY, 0, &g);
    K_EXPECT(g == NULL);
    K_EXPECT(r < 0 && r != LNXRM_ENAMETOOLONG); /* named, just not present */
}

/* Matches what the Makefile writes into build/README.md -- if these two ever
 * drift apart the image, not the test, is what needs looking at. */
#define README_TEXT "A tiny unix-like kernel in ASM + C!"

static bool root_ready(void)
{
    if (vfs_root_ready()) return true;
    ktest_skip("no root filesystem mounted");
    return false;
}

static void test_read_readme(void)
{
    if (!root_ready()) return;

    static const char line[] = README_TEXT;
    const size_t len = sizeof(line) - 1;

    struct file *f = NULL;
    K_ASSERT_EQ(vfs_open_file("/README.md", O_RDONLY, 0, &f), 0);
    K_ASSERT(f != NULL);
    K_EXPECT(!f->is_dir);
    /* echo adds one newline, so the file is the text plus that byte */
    K_EXPECT_EQ(vfs_file_size(f), len + 1);

    char buf[64];
    memset(buf, 0xAA, sizeof(buf));
    K_EXPECT_EQ(vfs_read_file(f, buf, len + 1), (u64)(len + 1));
    K_EXPECT_EQ(memcmp(buf, line, len), 0);
    K_EXPECT_EQ(buf[len], '\n');

    /* a second read from the advanced file position must return EOF, not
     * loop over the same bytes */
    K_EXPECT_EQ(vfs_read_file(f, buf, 1), 0);
    vfs_close_file(f);

    /* a missing path must answer ENOENT -- not a zero-length file */
    struct file *g = NULL;
    K_EXPECT_EQ(vfs_open_file("/no-such-file.xyz", O_RDONLY, 0, &g), (u64)LNXRM_ENOENT);
    K_EXPECT(g == NULL);
}

static void test_root_listing(void)
{
    if (!root_ready()) return;

    struct file *d = NULL;
    K_ASSERT_EQ(vfs_open_file("/", O_RDONLY, 0, &d), 0);
    K_ASSERT(d != NULL);
    K_EXPECT(d->is_dir);
    K_EXPECT(d->ops->getdent != NULL);
    K_EXPECT_EQ(vfs_file_size(d), 0); /* directories are not byte streams */

    struct lnxrm_dirent ents[16];
    long n = d->ops->getdent(d, ents, sizeof(ents));
    K_ASSERT(n > 0);
    K_EXPECT_EQ(n % (long)sizeof(struct lnxrm_dirent), 0);

    bool saw_readme = false, saw_bin = false, saw_dev = false;
    long count = n / (long)sizeof(struct lnxrm_dirent);
    for (long i = 0; i < count; i++) {
        /* the name must terminate inside the field: strlen() downstream
         * (shell, sys_execve, ...) walks it as a C string */
        size_t l = 0;
        while (l < sizeof(ents[i].d_name) && ents[i].d_name[l]) l++;
        K_EXPECT(l < sizeof(ents[i].d_name));
        if (strcasecmp(ents[i].d_name, "readme.md") == 0) saw_readme = true;
        if (strcasecmp(ents[i].d_name, "bin") == 0) saw_bin = true;
/* /dev holds no directory on the volume -- it is a mounted prefix,
         * so it can only be here because the scan synthesised it. */
        if (strcasecmp(ents[i].d_name, "dev") == 0) saw_dev = true;
    }
    K_EXPECT(saw_readme); /* the file we just read must be visible here */
    K_EXPECT(saw_bin);    /* ... and the program directory */
    K_EXPECT(saw_dev); /* a mount point is a name while it is mounted */
    vfs_close_file(d);

    /* regular files expose no getdent: the syscall layer's EBADF for
     * "not a directory" rests on that hole in the ops table */
    struct file *r = NULL;
    K_ASSERT_EQ(vfs_open_file("/README.md", O_RDONLY, 0, &r), 0);
    K_EXPECT(r != NULL);
    K_EXPECT(r->ops->getdent == NULL);
    K_EXPECT(!r->is_dir);
    vfs_close_file(r);
}

/* Does a fresh scan of directory `path` contain `want`?  A mount point has
 * no volume entry behind it, so this is what proves the listing synthesises
 * one from the routing table -- and stops doing it once umounted. */
static bool listing_has(const char *path, const char *want)
{
    struct file *d = NULL;
    bool seen = false;
    if (vfs_open_file(path, O_RDONLY, 0, &d) < 0 || !d) return false;
    struct lnxrm_dirent ents[24];
    long n = d->ops->getdent(d, ents, sizeof(ents));
    for (long i = 0; i < n / (long)sizeof(ents[0]); i++)
        if (strcasecmp(ents[i].d_name, want) == 0) seen = true;
    vfs_close_file(d);
    return seen;
}

/* file_alloc deliberately leaves `priv` NULL for a character device
 * (there is no backing vnode), so vfs_file_size() must not read a size out
 * of a NULL vnode -- /dev/console is what user space lseeks and exec's. */
static void test_char_device_size(void)
{
    struct file *c = NULL;
    K_ASSERT_EQ(vfs_open_file("/dev/console", O_RDONLY, 0, &c), 0);
    K_ASSERT(c != NULL);
    K_EXPECT(!c->is_dir);
    K_EXPECT(c->priv == NULL); /* the exact thing that must not be deref'd */
    K_EXPECT_EQ(vfs_file_size(c), 0);
    vfs_close_file(c);
}

/* the capacity field is where a fabricated disk size comes from.
 * Four IDENTIFY shapes, one answer each -- the whole "2097151" bug is the
 * second row turning into the first row's value. */
static void test_ata_capacity(void)
{
    u16 id[256];

    /* plain 28-bit device: words 60-61 say it, words 100-103 are 0 */
    memset(id, 0, sizeof(id));
    id[60] = 131072 & 0xFFFF;
    id[61] = 131072 >> 16;
    K_EXPECT_EQ(ata_total_sectors(id), 131072u);

    /* ATA's "read words 100-103 instead" marker in the 28-bit field.  Taken
     * verbatim it would publish num_sectors = 0xFFFFFFFF, which
     * `num_sectors / 2048` prints as 2097151. */
    memset(id, 0, sizeof(id));
    id[60] = 0xFFFF;
    id[61] = 0xFFFF;
    id[100] = 976773168 & 0xFFFF;
    id[101] = (976773168 >> 16) & 0xFFFF;
    K_EXPECT_EQ(ata_total_sectors(id), 976773168ull);

    /* marker with no 48-bit data behind it: unknown, not 2 TiB.
     * 0 must come back so the caller declines to register the device. */
    memset(id, 0, sizeof(id));
    id[60] = 0xFFFF;
    id[61] = 0xFFFF;
    K_EXPECT_EQ(ata_total_sectors(id), 0u);

    /* >= 2 TiB saturates the 28-bit field but not the 48-bit one */
    memset(id, 0, sizeof(id));
    id[60] = 0xFFFF;
    id[61] = 0xFFFF;
    id[100] = 0x0000;
    id[101] = 0x0000;
    id[102] = 0x0004; /* bits 47:32 -> sector 0x4_0000_0000 = 2^34 */
    K_EXPECT_EQ(ata_total_sectors(id), 0x400000000ull);
}

/* Fill the boot volume until it answers ENOSPC, then prove the failure is
 * clean: the write reports -28 instead of a swallowed short count, the
 * file still unlinks, and one write succeeds again afterwards -- space
 * that does not come back is a leak one write away from a volume that
 * never recovers.  Guarded to a root volume with a bottom to hit (FAT32
 * or ext2, which is what "/" is).  No K_ASSERT before
 * the unlink: a mid-case abort would leave the volume full for every
 * later smoke step. */
#define ENSPC_CHUNK (16 * 1024)
/* 64 MiB of attempts: past that, skip, do not fail.  A 16 KiB payload is
 * sized so this case never *allocates* while the volume is under test --
 * a heap buffer handed back to the block layer mid-fill would have the
 * allocator racing the very ENOSPC it is measuring. */
#define ENSPC_MAX 4096

static void test_enospc_on_full_volume(void)
{
    if (!vfs_root_ready()) {
        ktest_skip("no root filesystem");
        return;
    }
    if (!vfs_root_is_fat() && !vfs_root_is_ext2()) {
        ktest_skip("root is neither the FAT32 nor the ext2 volume");
        return;
    }

    /* kmalloc, not a static buffer: a 16 KiB array in every ktest object
     * is .bss the linker does not account for when it places the heap. */
    u8 *buf = kmalloc(ENSPC_CHUNK);
    if (!buf) {
        ktest_skip("no memory for the fill buffer");
        return;
    }

    struct file *f = NULL;
    long r = vfs_open_file("/ENOSPC.T", O_CREAT | 1 /* O_WRONLY */ | O_TRUNC, 0, &f);
    K_EXPECT_EQ(r, 0);
    if (r != 0 || !f) return;

    long hit = 0, bad = 0, nwrite = 0;
    for (int i = 0; i < ENSPC_MAX; i++) {
        long w = f->ops->write(f, buf, ENSPC_CHUNK);
        if (w == LNXRM_ENOSPC) { hit = 1; break; }
        if (w != ENSPC_CHUNK) { bad = w; break; }
        nwrite++;
    }
    kprintf("[t-enspc] wrote=%ld hit=%d bad=%ld\n", nwrite, (int)hit, bad);
    vfs_close_file(f);
    kfree(buf);

    /* remove first, judge after: the assertions must not run before the
     * volume has been given back its space */
    long un = sys_unlink("/ENOSPC.T");

    K_EXPECT_EQ(bad, 0); /* no short count, no surprise errno */
    if (!hit) {
        /* a volume larger than the attempt cap is not a failure */
        K_EXPECT_EQ(un, 0);
        ktest_skip("volume did not fill within the attempt cap");
        return;
    }
    K_EXPECT(nwrite > 100); /* it really filled a volume, not one cluster */
    K_EXPECT_EQ(un, 0);

    /* space is back: one more file writes normally and removes again */
    buf = kmalloc(ENSPC_CHUNK);
    if (!buf) {
        ktest_skip("no memory for the recovery buffer");
        return;
    }
    struct file *g = NULL;
    r = vfs_open_file("/ENOSPC.T", O_CREAT | 1 | O_TRUNC, 0, &g);
    K_EXPECT_EQ(r, 0);
    if (r == 0 && g) {
        long w2 = g->ops->write(g, buf, ENSPC_CHUNK);
        K_EXPECT_EQ(w2, ENSPC_CHUNK);
        vfs_close_file(g);
    }
    kfree(buf);
    K_EXPECT_EQ(sys_unlink("/ENOSPC.T"), 0);
}

/* a regular file's priv is a kmalloc'd vnode copy; a close that freed
 * nothing lost it forever, one open at a time.  The allocator is the
 * assertion: a warmed open/close pair must settle back to exactly the
 * handed-out total it started from.  The first pair warms any one-time
 * lookup caches the path resolution keeps, so the measured pair is pure
 * file lifetime. */
static void test_open_close_leaks_nothing(void)
{
    struct file *w = NULL;
    K_EXPECT_EQ(vfs_open_file("/README.md", O_RDONLY, 0, &w), 0); /* warm */
    if (w) vfs_close_file(w);

    u64 before = kheap_used_bytes();
    struct file *f = NULL;
    K_ASSERT_EQ(vfs_open_file("/README.md", O_RDONLY, 0, &f), 0);
    K_ASSERT(f != NULL);
    u64 opened = kheap_used_bytes();
    vfs_close_file(f);

    K_EXPECT(opened > before);              /* the copy was really handed out */
    K_EXPECT_EQ(kheap_used_bytes(), before); /* and came back, byte for byte */
}

/* access modes are enforced and O_APPEND lands at the fs's current
 * end.  The append check is differential: an ignored O_APPEND would have
 * written "B\n" over "A\n" at pos 0, so the readback must fail. */
static void test_access_mode_and_append(void)
{
    if (!vfs_root_ready()) {
        ktest_skip("no root filesystem");
        return;
    }
    u8 buf[16];

    /* O_RDONLY: reads pass, writes refuse */
    struct file *ro = NULL;
    K_ASSERT_EQ(vfs_open_file("/README.md", O_RDONLY, 0, &ro), 0);
    K_ASSERT(ro != NULL);
    K_EXPECT(ro->ops->read(ro, buf, sizeof(buf)) > 0);
    K_EXPECT_EQ(ro->ops->write(ro, "x", 1), LNXRM_EBADF);
    vfs_close_file(ro);

    /* O_WRONLY: writes pass, reads refuse */
    struct file *wo = NULL;
    long r = vfs_open_file("/C41AP.T", O_CREAT | O_WRONLY | O_TRUNC, 0, &wo);
    K_EXPECT_EQ(r, 0);
    if (r == 0 && wo) {
        K_EXPECT_EQ(wo->ops->read(wo, buf, sizeof(buf)), LNXRM_EBADF);
        K_EXPECT_EQ(wo->ops->write(wo, "A\n", 2), 2);
        vfs_close_file(wo);
    }

    /* O_APPEND on its own handle: pos poked to zero, the write still lands
     * at the current end -- differential: an ignored O_APPEND would have
     * overwritten "A\n" and left the file "B\n" */
    struct file *ap = NULL;
    r = vfs_open_file("/C41AP.T", O_APPEND | O_WRONLY, 0, &ap);
    K_EXPECT_EQ(r, 0);
    if (r == 0 && ap) {
        ap->pos = 0;
        K_EXPECT_EQ(ap->ops->write(ap, "B\n", 2), 2);
        vfs_close_file(ap);
    }

    /* O_RDWR: both directions; a plain write honours pos (end after read) */
    struct file *rw = NULL;
    r = vfs_open_file("/C41AP.T", O_RDWR, 0, &rw);
    K_EXPECT_EQ(r, 0);
    if (r == 0 && rw) {
        memset(buf, 0, sizeof(buf));
        K_EXPECT_EQ(rw->ops->read(rw, buf, sizeof(buf)), 4);
        K_EXPECT(memcmp(buf, "A\nB\n", 4) == 0); /* O_APPEND did its job */
        K_EXPECT_EQ(rw->ops->write(rw, "C\n", 2), 2);
        vfs_close_file(rw);
    }

    struct file *rd = NULL;
    if (vfs_open_file("/C41AP.T", O_RDONLY, 0, &rd) == 0 && rd) {
        memset(buf, 0, sizeof(buf));
        K_EXPECT_EQ(rd->ops->read(rd, buf, sizeof(buf)), 6);
        K_EXPECT(memcmp(buf, "A\nB\nC\n", 6) == 0);
        vfs_close_file(rd);
    }
    K_EXPECT_EQ(sys_unlink("/C41AP.T"), 0);
}

/* a getdent buffer that cannot hold one record refuses with EINVAL --
 * answering zero would keep a data-hungry caller looping. */
static void test_getdent_small_buffer_refused(void)
{
    struct file *d = NULL;
    K_ASSERT_EQ(vfs_open_file("/bin", O_RDONLY, 0, &d), 0);
    K_ASSERT(d != NULL && d->is_dir);
    u8 buf[72];
    K_EXPECT_EQ(d->ops->getdent(d, buf, 0), LNXRM_EINVAL);
    K_EXPECT_EQ(d->ops->getdent(d, buf, 1), LNXRM_EINVAL);
    K_EXPECT_EQ(d->ops->getdent(d, buf, 71), LNXRM_EINVAL);
    K_EXPECT(d->ops->getdent(d, buf, sizeof(buf)) > 0); /* a record fits */
    vfs_close_file(d);
}

/* dropping a reference must not be able to run the count below zero,
 * and a drop that arrives with nothing left to drop must leave the file
 * alone instead of freeing it out from under whoever still holds it. */
static void test_close_saturates_the_refcount(void)
{
    struct file *f = NULL;
    K_ASSERT_EQ(vfs_open_file("/README.md", O_RDONLY, 0, &f), 0);
    K_ASSERT(f != NULL);
    K_EXPECT_EQ(f->refcnt, 1);

    /* two holders: the first close is not the last one */
    f->refcnt = 2;
    vfs_close_file(f);
    K_EXPECT_EQ(f->refcnt, 1);
    char buf[8];
    K_EXPECT_EQ(vfs_read_file(f, buf, sizeof(buf)), (u64)sizeof(buf));

    /* nothing left to drop: refused, not underflowed, and not freed --
     * the reads below only hold if the object is still there */
    f->refcnt = 0;
    vfs_close_file(f);
    K_EXPECT_EQ(f->refcnt, 0);
    K_EXPECT(f->ops != NULL && f->ops->read != NULL);
    K_EXPECT_EQ(vfs_read_file(f, buf, sizeof(buf)), (u64)sizeof(buf));

    /* the same for a count already driven negative */
    f->refcnt = -3;
    vfs_close_file(f);
    K_EXPECT_EQ(f->refcnt, -3);

    /* and the real last drop still frees exactly once */
    f->refcnt = 1;
    vfs_close_file(f);
}

/* a node carries the mount it was resolved through, and the freespace
 * hook has a caller.  Neither is a placeholder -- vnode.mnt_data is a real
 * volume and ops->freespace gets called -- which is what makes the whole
 * mount layer more than decorative. */
static void test_mount_data_reaches_the_node(void)
{
    if (!root_ready()) return;

    struct file *f = NULL;
    K_ASSERT_EQ(vfs_open_file("/README.md", O_RDONLY, 0, &f), 0);
    K_ASSERT(f != NULL && !f->is_dir);
    struct vnode *vn = f->priv;
    K_ASSERT(vn != NULL);
    K_EXPECT(vn->ops != NULL);
    /* the whole point: not a placeholder, and specifically not the
     * (void*)1 sentinel */
    K_EXPECT(vn->mnt_data != NULL);
    K_EXPECT(vn->mnt_data != (void *)1);
    if (vfs_root_is_fat()) K_EXPECT_EQ((u64)vn->mnt_data, (u64)fat_priv);
    if (vfs_root_is_ext2()) K_EXPECT_EQ((u64)vn->mnt_data, (u64)ext2_priv);
    vfs_close_file(f);

    /* a directory's iterator carries the same mount, since file_alloc() has
     * to hand the ops layer something to call the volume with */
    struct file *d = NULL;
    K_ASSERT_EQ(vfs_open_file("/", O_RDONLY, 0, &d), 0);
    K_ASSERT(d != NULL && d->is_dir);
    struct dir_iter *it = d->priv;
    K_EXPECT(it != NULL);
    K_EXPECT(it->mnt_data != NULL && it->mnt_data != (void *)1);
    if (vfs_root_is_fat()) K_EXPECT_EQ((u64)it->mnt_data, (u64)fat_priv);
    if (vfs_root_is_ext2()) K_EXPECT_EQ((u64)it->mnt_data, (u64)ext2_priv);
    vfs_close_file(d);

    /* vfs_free_space() routes a path to its mount's hook and answers with
     * bytes: the same number the volume's own ops entry gives when asked
     * directly, and never an error code for a path that is mounted. */
    long via_path = vfs_free_space("/");
    K_EXPECT(via_path >= 0);
    if (vfs_root_is_fat())
        K_EXPECT_EQ((u64)via_path, fat32_ops.freespace(fat_priv));
    else if (vfs_root_is_ext2())
        K_EXPECT_EQ((u64)via_path, ext2_ops.freespace(ext2_priv));
    else
        K_EXPECT_EQ(via_path, 0); /* a read-only archive has no free space */
}

/* two mounts of the SAME ops table, each with its own volume.
 * Only that shape can falsify "the mount travels with the path": with one
 * volume, routing could hand back any priv at all and every answer would
 * still look right.  So a second FAT32 volume is forged, mounted at "/alt",
 * and both roots are asked to list themselves -- the answer each gives is
 * the volume routing actually picked. */
static void test_second_mount_routes_to_its_own_volume(void)
{
    if (!root_ready()) {
        ktest_skip("no root filesystem to bind a second mount point to");
        return;
    }

    /* before it exists, "/alt" is just a name under the root mount */
    struct file *pre = NULL;
    K_EXPECT_EQ(vfs_open_file("/alt", O_RDONLY, 0, &pre), (u64)LNXRM_ENOENT);
    K_EXPECT(pre == NULL);
    struct file *pref = NULL;
    K_EXPECT_EQ(vfs_open_file("/alt/README.md", O_RDONLY, 0, &pref), (u64)LNXRM_ENOENT);
    K_EXPECT(pref == NULL);

    struct kblk *k = kblk_make("kmntalt", 256, 16);
    K_ASSERT(k != NULL);
    u8 *s0 = kblk_sector(k, 0);
    K_ASSERT(s0 != NULL);
    kblk_forge_fat32_bpb(s0, 1, 8, 2, 1 /* FAT = 512 B = 128 cells */, 256, 2);

    /* fat_mount() publishes its result into fat_priv, which by now names a
     * real volume (the seeded RAM volume, or the root) --
     * park it and put it straight back, or every case behind this one would
     * be reading the forged disk. */
    struct fat_mount *active = fat_priv;
    struct fat_mount *m2 = fat_mount(&k->dev);
    fat_priv = active;
    K_ASSERT(m2 != NULL); /* leaked (m2 + kblk) rather than left mounted */

    K_ASSERT_EQ(vfs_mount_fs(&fat32_ops, m2, "/alt"), 0);
/* The mount point is a name in "/" from now until it is taken out. */
    K_EXPECT(listing_has("/", "alt"));

    struct file *a = NULL, *r = NULL;
    K_EXPECT_EQ(vfs_open_file("/alt", O_RDONLY, 0, &a), 0);
    K_EXPECT_EQ(vfs_open_file("/", O_RDONLY, 0, &r), 0);
    if (a && r) {
        struct dir_iter *ia = a->priv, *ir = r->priv;
        K_EXPECT(a->is_dir && r->is_dir);
        /* which mount each iterator belongs to -- the root's is
         * whichever mount took "/" (ext2 or FAT32) */
        K_EXPECT_EQ((u64)ia->mnt_data, (u64)m2);
        if (vfs_root_is_fat()) K_EXPECT_EQ((u64)ir->mnt_data, (u64)fat_priv);
        if (vfs_root_is_ext2()) K_EXPECT_EQ((u64)ir->mnt_data, (u64)ext2_priv);
        K_EXPECT(ia->mnt_data != ir->mnt_data);

        /* ... and the answers come from those volumes, not from whichever
         * one the ops table happened to name */
        char bufa[256], bufr[256];
        memset(bufa, 0, sizeof(bufa));
        memset(bufr, 0, sizeof(bufr));
        K_EXPECT_EQ(a->ops->getdent(a, bufa, sizeof(bufa)), 0); /* forged root: empty */
        K_EXPECT(r->ops->getdent(r, bufr, sizeof(bufr)) > 0);   /* real root: has names */
    }
    if (a) vfs_close_file(a);
    if (r) vfs_close_file(r);

    /* taking it back out of the table removes the route, and the root
     * mount underneath is neither disturbed nor removed with it. */
    K_EXPECT_EQ(vfs_umount("/alt"), 0);
/* ... and gone from the listing with it: no volume ever held a directory
     * named "alt", so nothing else can put the name there. */
    K_EXPECT(!listing_has("/", "alt"));

    struct file *post = NULL;
    K_EXPECT_EQ(vfs_open_file("/alt/README.md", O_RDONLY, 0, &post), (u64)LNXRM_ENOENT);
    K_EXPECT(post == NULL);
    K_EXPECT_EQ(vfs_umount("/alt"), (u64)LNXRM_ENOENT); /* not mounted: says so */

    struct file *ok = NULL;
    K_EXPECT_EQ(vfs_open_file("/README.md", O_RDONLY, 0, &ok), 0);
    if (ok) vfs_close_file(ok);

    fat_pages_free(m2);
    kfree(m2);
    /* drop the forged volume's cache lines before the device goes away, so
     * a later writeback cannot find a pointer to freed memory */
    blk_cache_purge(&k->dev);
    kblk_free(k);
}

/* a disk that carries no /bin/init is data, not root -- and the only
 * honest way to ask that question is with "/" free, so the real root goes
 * down first and the very same volume comes back afterwards umount
 * deactivates a mount, it never releases it).  The forged volume is both
 * empty and init-less, so placement that put it at "/", or that displaced
 * the root with it, shows up in the return code and in what each path then
 * answers.  The other half of the rule -- a volume WITH /bin/init takes "/"
 * -- is what every boot does, and what the smoke log's
 * "[vfs] ext2 mounted at /" line records. */
static void test_a_disk_without_init_is_placed_below_root(void)
{
    if (!root_ready()) {
        ktest_skip("no root filesystem to take down");
        return;
    }

    /* The root's identity is fetched before anything is unmounted, so a
     * later failure still leaves a way back to it. */
    struct fs_ops *rops;
    void *rpriv;
    K_ASSERT_EQ(vfs_root_mount(&rops, &rpriv), 0);

    /* Forge the data volume BEFORE touching "/": a failed allocation must
     * not be able to leave the machine with no root at all. */
    struct kblk *k = kblk_make("kmntdata", 256, 16);
    K_ASSERT(k != NULL);
    u8 *s0 = kblk_sector(k, 0);
    K_ASSERT(s0 != NULL);
    kblk_forge_fat32_bpb(s0, 1, 8, 2, 1 /* FAT = 512 B = 128 cells */, 256, 2);

    /* a dual-disk boot already carries a real data volume at /mnt, so
     * the forged one lands on the first FREE prefix, exactly as the
     * placement rule says.  Ask the same prefixes the rule walks rather than
     * hardcoding /mnt.
     *
     * "Free" is decided by mount identity, not by vfs_free_space(): an
     * unmounted prefix falls through to the "/" mount and reports the ROOT's
     * free space, which looks exactly like a mounted volume.  A mounted
     * prefix resolves to its own mount slot, so compare `dev`.  A prefix
     * that does not exist on the root volume (the shipped image has no
     * /mnt directory) answers ENOENT -- also free. */
    struct vfs_attr root_attr;
    K_ASSERT_EQ(vfs_stat_path("/", &root_attr), 0);

    static const char *const cand[] = {"/mnt", "/mnt2", "/mnt3"};
    const char *where = NULL;
    for (int i = 0; i < (int)(sizeof(cand) / sizeof(cand[0])); i++) {
        struct vfs_attr a;
        /* Free: no such node on the root volume, or it resolved through the
         * root mount itself.  Taken: it resolved to another mount slot. */
        if (vfs_stat_path(cand[i], &a) != 0 || a.dev == root_attr.dev) {
            where = cand[i];
            break;
        }
    }
    K_ASSERT(where != NULL);

    /* "/" free -- the state the rule exists for */
    K_EXPECT_EQ(vfs_umount("/"), 0);
    K_EXPECT(!vfs_root_ready()); /* derived from the table, not remembered */

    void *m = NULL;
    int rc = vfs_probe_home(&k->dev, &m);
    K_EXPECT_EQ(rc, 1);        /* a data prefix, not the root slot */
    K_EXPECT(m != NULL);
    K_EXPECT(!vfs_root_ready());  /* an init-less volume took "/" anyway? */
    K_EXPECT(vfs_data_volume_ready());   /* ...it did not: it is a data volume */
    K_EXPECT(vfs_free_space(where) >= 0); /* and it answers under `where` */

    /* Root back: same ops, same volume, no second mount of "/" created */
    if (rc == 0) vfs_umount("/"); /* bug path: give the slot back first */
    K_EXPECT_EQ(vfs_mount_fs(rops, rpriv, "/"), 0);
    K_EXPECT(vfs_root_ready());

    /* Both volumes are mounted now, so routing can be told apart by what
     * each path answers: the root is the real disk, `where` the empty forge. */
    char probe[32];
    size_t wl = strlen(where);
    memcpy(probe, where, wl);
    memcpy(probe + wl, "/README.md", sizeof("/README.md"));
    struct file *r = NULL;
    K_EXPECT_EQ(vfs_open_file("/README.md", O_RDONLY, 0, &r), 0);
    if (r) vfs_close_file(r);
    struct file *d = NULL;
    K_EXPECT_EQ(vfs_open_file(probe, O_RDONLY, 0, &d), (u64)LNXRM_ENOENT);
    K_EXPECT(d == NULL);
    K_EXPECT(vfs_free_space(where) < vfs_free_space("/"));

    /* Take the forged volume back out: the root stays, and `where` is free
     * again -- which the root mount answers for it, so "free" is mount
     * identity once more, not vfs_free_space() (an unmounted prefix reports
     * the ROOT's free space).  A dual-disk boot still has its own /mnt
     * mounted, so vfs_data_volume_ready() is not the answer here either. */
    K_EXPECT_EQ(vfs_umount(where), 0);
    K_EXPECT(vfs_root_ready());
    struct vfs_attr after;
    K_EXPECT(vfs_stat_path(where, &after) != 0 || after.dev == root_attr.dev);
    K_EXPECT(vfs_file_exists("/bin/init"));

    if (m) {
        fat_pages_free(m);
        kfree(m);
    }
    /* drop the forged volume's cache lines before the device goes away, so
     * a later writeback cannot find a pointer to freed memory */
    blk_cache_purge(&k->dev);
    kblk_free(k);
}

KTEST("vfs", KTEST_LATE, test_ata_capacity);
KTEST("vfs", KTEST_LATE, test_read_readme);
KTEST("vfs", KTEST_LATE, test_root_listing);
KTEST("vfs", KTEST_LATE, test_char_device_size);
KTEST("vfs", KTEST_LATE, test_path_too_long);
KTEST("vfs", KTEST_LATE, test_enospc_on_full_volume);
KTEST("vfs", KTEST_LATE, test_open_close_leaks_nothing);
KTEST("vfs", KTEST_LATE, test_access_mode_and_append);
KTEST("vfs", KTEST_LATE, test_getdent_small_buffer_refused);
KTEST("vfs", KTEST_LATE, test_close_saturates_the_refcount);
KTEST("vfs", KTEST_LATE, test_mount_data_reaches_the_node);
KTEST("vfs", KTEST_LATE, test_second_mount_routes_to_its_own_volume);
KTEST("vfs", KTEST_LATE, test_a_disk_without_init_is_placed_below_root);
