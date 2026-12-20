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

/* The mount table: routing entries, registration/unregistration, the boot
 * probe and the placement rules.  Split out of vfs.c; path lookup in vfs.c
 * routes through these entries. */
#include <sys/vfs.h>
#include <internal/vfs_internal.h>
#include <fs/disk.h>
#include <fs/ext2.h>
#include <fs/fat32.h>
#include <console.h>
#include <mm/mm.h>

/* Four disk placements (home_prefixes below) plus room for the builtin /dev
 * and explicit mount(2)s. */
LNXRM_STATIC_ASSERT(MAX_MOUNTS <= DIR_ITER_MAX_MOUNTS,
                    "a directory scan must hold every mount point");
struct mounted_fs mounts[MAX_MOUNTS];
int mount_count;
bool disk_ready;

static void refresh_root(void)
{
    disk_ready = false;
    for (int i = 0; i < mount_count; i++)
        if (mounts[i].active && mounts[i].prefix_len == 1 && mounts[i].prefix[0] == '/')
            disk_ready = true;
}

/* Register a filesystem mount.  `source` names the block device ("" when
 * there is none); it is only published, never resolved. */
static int register_mount(struct fs_ops *ops, void *priv, const char *prefix,
                          bool builtin, const char *source)
{
    if (!ops || !prefix || prefix[0] != '/') return LNXRM_EINVAL;
    /* Two active entries under one prefix would make routing depend on
     * registration order, and umount() could not say which one it removed. */
    int slot = -1;
    for (int i = 0; i < mount_count; i++) {
        if (mounts[i].active && !strcmp(mounts[i].prefix, prefix)) return LNXRM_EFAIL;
        if (slot < 0 && !mounts[i].active) slot = i;
    }
    /* A deactivated slot is free again: appending unconditionally would spend
     * one fixed-array slot per mount/umount pair and lock mounting out of a
     * table standing three quarters empty.  Order carries no meaning --
     * routing takes the longest matching prefix, and two mounts may not share
     * a prefix at all (checked above). */
    if (slot < 0) {
        if (mount_count >= MAX_MOUNTS) return LNXRM_EFAIL;
        slot = mount_count++;
    }

    mounts[slot].ops = ops;
    mounts[slot].priv = priv;
    strncpy(mounts[slot].prefix, prefix, sizeof(mounts[slot].prefix) - 1);
    mounts[slot].prefix[sizeof(mounts[slot].prefix) - 1] = 0;
    mounts[slot].prefix_len = strlen(mounts[slot].prefix);
    mounts[slot].active = true;
    mounts[slot].builtin = builtin;
    mounts[slot].source[0] = 0;
    if (source)
        strncpy(mounts[slot].source, source, sizeof(mounts[slot].source) - 1);
    refresh_root();

    return 0;
}

/* Publish {ops, priv} under `prefix`.  The boot probe, the home-volume walk
 * and mount(41) share this one entry point so that a second mount point
 * cannot be wired up in a way umount() then cannot undo. */
int vfs_mount_fs(struct fs_ops *ops, void *priv, const char *prefix)
{ return register_mount(ops, priv, prefix, false, NULL); }

/* A mount the kernel publishes for itself (currently /dev, /proc and
 * /sys): no volume, no mount data, and immune to mount(2)/umount(2). */
int register_builtin(struct fs_ops *ops, const char *prefix)
{ return register_mount(ops, NULL, prefix, true, NULL); }

/* Deactivate every mount at `prefix`.
 *
 * Routing is all it does: the mount data is *shared* with any other mount of
 * the same volume (the root mount of a disk still holds it), so releasing it
 * here would free memory out from under a mount that stays.  There is no
 * fs-level release hook -- unmounting a volume out of the table is a change of
 * namespace, not of ownership.
 *
 * Sync first: after this returns the path is gone, so everything written
 * through it has to be durable before the last reference to the route is. */
static int umount_prefix(const char *prefix, const char *why)
{
    if (!prefix || prefix[0] != '/') return LNXRM_EINVAL;
    int n = 0;
    for (int i = 0; i < mount_count; i++) {
        if (!mounts[i].active || strcmp(mounts[i].prefix, prefix)) continue;
        /* The kernel's own mounts are not the caller's to remove. */
        if (mounts[i].builtin) return LNXRM_EINVAL;
        mounts[i].active = false;
        n++;
        kprintf("[vfs] unmounted %s (%s)\n", prefix, why);
    }
    if (!n) return LNXRM_ENOENT;
    blk_cache_sync_all();

    /* "a filesystem answers at /" must be recomputed, not assumed: dropping
     * the root mount must not leave vfs_root_ready() claiming there is one,
     * or the boot self-test would assert on a root that no longer resolves. */
    refresh_root();
    return 0;
}

int vfs_umount(const char *prefix)
{ return umount_prefix(prefix, "umount"); }

/* True once a real filesystem answers at "/".  Lets the boot self-test skip
 * root-path assertions on a diskless boot instead of reporting them failed. */
bool vfs_root_ready(void) { return disk_ready; }

/* The ops table of whatever owns "/", or NULL on a diskless boot.  Both
 * vfs_root_is_*() answers are this one lookup with a different name on the
 * end: "is the root this filesystem" is one question about one mount entry. */
static struct fs_ops *root_ops(void)
{
    for (int i = 0; i < mount_count; i++) {
        if (!mounts[i].active || mounts[i].prefix_len != 1 || mounts[i].prefix[0] != '/')
            continue;
        return mounts[i].ops;
    }
    return NULL;
}

/* Is that root the on-disk FAT32 volume?  The boot self-test asks before
 * filling the volume to provoke ENOSPC: a volume with no bottom to hit would
 * walk straight into the OOM tests' territory.  A diskless boot answers
 * nothing at "/", so the question still has a false answer worth asking for. */
bool vfs_root_is_fat(void) { return root_ops() == &fat32_ops; }

/* Is that root the on-disk ext2 volume?  The counterpart of
 * vfs_root_is_fat(): the boot self-test asks which filesystem owns "/" before
 * making assertions that hold on only one of them (free-space accounting,
 * mnt_data identity).  A diskless boot answers false, like the FAT one. */
bool vfs_root_is_ext2(void) { return root_ops() == &ext2_ops; }

/* which volume goes where
 *
 * Two rules, and the second is the one that makes the first safe:
 *   1. a volume is placed by home_volume(): "/" only to a volume that
 *      carries /bin/init -- the disk this kernel can actually spawn pid 1
 *      from -- and every other volume to the first free /mnt[N];
 *   2. "a filesystem answers at /" is derived from the table
 *      (refresh_root()), never asserted by a caller.
 *
 * Rule 1 is what keeps a data disk from squatting at the root path and
 * displacing the disk that does carry pid 1. */

/* Is `prefix` already an active mount? */
static bool prefix_taken(const char *prefix)
{
    for (int i = 0; i < mount_count; i++)
        if (mounts[i].active && !strcmp(mounts[i].prefix, prefix)) return true;
    return false;
}

/* How many mounts are live -- the table's real occupancy, since a slot an
 * umount left behind is reusable (register_mount()). */
static int mounts_active(void)
{
    int n = 0;
    for (int i = 0; i < mount_count; i++)
        if (mounts[i].active) n++;
    return n;
}

/* One live row per call, `index` carrying the cursor (0 to start).  Returns
 * 1 when `out` was filled and 0 at the end of the table.  Stale rows from an
 * umount are skipped, so the answer never names a prefix that is gone. */
int vfs_mount_iter(int *index, struct vfs_mount_info *out)
{
    if (!index || !out) return 0;
    int i = *index;
    while (i < mount_count && !mounts[i].active) i++;
    if (i >= mount_count) {
        *index = i;
        return 0;
    }
    memset(out, 0, sizeof(*out));
    strncpy(out->prefix, mounts[i].prefix, sizeof(out->prefix) - 1);
    strncpy(out->source, mounts[i].source, sizeof(out->source) - 1);
    out->fstype = mounts[i].ops && mounts[i].ops->name ? mounts[i].ops->name
                                                      : "unknown";
    out->builtin = mounts[i].builtin;
    *index = i + 1;
    return 1;
}

/* mount(41) core: resolve `devname` in the block registry and probe ONLY
 * ext2/FAT32 on that exact device.  It never walks partitions and never
 * falls back to another volume: "the disk has a partition table" is not a
 * reason to mount one of its partitions behind the caller's back.  All
 * refusal checks run before the probe, so a rejected mount changes neither
 * the namespace nor the registry.  "/" is the boot root -- mount will not
 * replace it, and umount will not remove it. */
int vfs_mount_dev(const char *devname, const char *prefix)
{
    if (!devname || !devname[0] || !prefix || prefix[0] != '/') return LNXRM_EINVAL;
    if (prefix[1] == 0) return LNXRM_EINVAL;

    size_t plen = strlen(prefix);
    if (plen >= sizeof(mounts[0].prefix)) return LNXRM_ENAMETOOLONG;
    if (prefix[plen - 1] == '/') return LNXRM_EINVAL;
    if (prefix_taken(prefix)) return LNXRM_EEXIST;
    if (mounts_active() >= MAX_MOUNTS) return LNXRM_ENOSPC;

    struct blkdev *bd = NULL;
    for (int i = 0; i < blkdev_count(); i++) {
        struct blkdev *b = blkdev_at(i);
        if (b && !strcmp(b->name, devname)) {
            bd = b;
            break;
        }
    }
    if (!bd) return LNXRM_ENOENT;

    blk_cache_flush(bd);
    void *priv = ext2_mount(bd);
    struct fs_ops *ops = &ext2_ops;
    if (!priv) {
        priv = fat_mount(bd);
        ops = &fat32_ops;
    }
    if (!priv) {
        kprintf("[vfs] mount %s at %s refused: not ext2/FAT32\n", devname, prefix);
        return LNXRM_EINVAL;
    }

    int rc = register_mount(ops, priv, prefix, false, devname);
    if (rc == 0)
        kprintf("[vfs] %s mounted at %s (device %s, explicit)\n",
                ops == &ext2_ops ? "ext2" : "FAT32", prefix, devname);
    return rc;
}

/* Does this volume carry the program the kernel spawns as pid 1?  Asked by
 * a direct lookup, not by mounting the candidate at "/" and looking there:
 * that would put a data disk in the root slot first and displace it
 * afterwards, and every path lookup in between would resolve through a
 * volume that cannot be booted from. */
static bool volume_has_init(struct fs_ops *ops, void *priv)
{
    if (!ops || !ops->lookup || !priv) return false;
    struct vnode vn;
    memset(&vn, 0, sizeof(vn)); /* a failed lookup hands out no node (fs_data stays NULL) */
    int rc = ops->lookup(priv, "bin/init", &vn);
    if (vn.fs_data && ops->close_node) ops->close_node(priv, vn.fs_data);
    return rc == 0 && vn.type == V_REG;
}

/* Where a volume may be mounted, in preference order.  The four data
 * placements (/ plus three spares) leave the rest of MAX_MOUNTS to the
 * builtin /dev and explicit mount(2)s; the trailing NULLs are slots a data
 * volume never takes and home_volume() skips. */
static const char *const home_prefixes[MAX_MOUNTS] = {"/", "/mnt", "/mnt2", "/mnt3"};

static const char *home_volume(bool has_init)
{
    for (int i = 0; i < MAX_MOUNTS; i++) {
        if (i > 0 && !home_prefixes[i]) break;
        if (prefix_taken(home_prefixes[i])) continue;
        /* "/" is not a data slot: an init-less disk mounted there would
         * displace nothing -- it would just leave every path resolving
         * through a volume with no pid 1 in it. */
        if (i == 0 && !has_init) continue;
        return home_prefixes[i];
    }
    return NULL;
}

/* Find the first volume on `bd` that can be mounted -- whole disk first
 * (the shipped image is a superfloppy), then each MBR partition -- WITHOUT
 * mounting it.  Every non-extended partition is published as a device
 * before any probe runs, so diskinfo sees the full MBR list whether
 * or not a volume can be mounted.  `whole`/`part` say where the answer came
 * from, for the mount line. */
static int find_volume(struct blkdev *bd, struct fs_ops **ops, void **priv,
                       bool *whole, int *part)
{
    kprintf("[vfs] attempting disk mount on %s (%llu sectors, %llu MiB)\n", bd->name,
            bd->num_sectors, bd->num_sectors / 2048);

    /* Flush cache before mounting to ensure consistent state */
    blk_cache_flush(bd);

    /* 1. Try the whole disk first (the shipped image is a superfloppy, no
     * partition table): ext2, then FAT32.  The two probes cannot claim each
     * other's volume -- ext2_mount() answers only for the 0xEF53 magic at
     * byte 1024, where a FAT32 volume carries its reserved area and FAT
     * data, and fat_mount() answers only for a boot sector whose BPB passes
     * its checks, where an ext2 image has an empty boot block -- so the
     * order decides which refusal prints first, not which volume wins. */
    kprintf("[vfs] trying ext2 (whole disk)...\n");
    void *m = ext2_mount(bd);
    if (m) {
                *ops = &ext2_ops;
        *priv = m;
        *whole = true;
        *part = 0;
        return 0;
    }

    kprintf("[vfs] trying FAT32 (whole disk)...\n");
    m = fat_mount(bd);
    if (m) {
                *ops = &fat32_ops;
        *priv = m;
        *whole = true;
        *part = 0;
        return 0;
    }

    /* 2. Partition table.  A GPT disk carries a protective MBR whose only
     * 0xEE entry covers the whole disk; publishing that entry would register
     * a "partition" containing the GPT header, not a filesystem.  Parse the
     * GPT array first and use it in place of the MBR table. */
    kprintf("[vfs] trying MBR/GPT partition table...\n");
    struct mbr_info mbr;
    struct mbr_info gpt;
    bool have_table = false;
    if (mbr_parse(bd, &mbr) == 0 && mbr.part_count > 0) {
        have_table = true;
        bool protective = false;
        for (int i = 0; i < mbr.part_count; i++)
            if (mbr.parts[i].type == PART_TYPE_GPT_PROTECTIVE) protective = true;

        if (protective) {
            if (gpt_parse(bd, &gpt) == 0 && gpt.part_count > 0) {
                mbr = gpt;
                kprintf("[vfs] GPT detected, %d partitions\n", mbr.part_count);
            } else {
                kprintf("[vfs] protective MBR but no usable GPT header\n");
            }
        } else {
            kprintf("[vfs] MBR detected, %d partitions\n", mbr.part_count);
        }
    }
    if (have_table) {

        /* Phase 1: publish every non-extended partition before probing any
         * of them, so a partition that cannot be mounted still stays visible
         * to diskinfo instead of hiding every later partition the table
         * lists. */
        struct blkdev *part_devs[MBR_MAX_PARTITIONS];
        for (int i = 0; i < MBR_MAX_PARTITIONS; i++) part_devs[i] = NULL;

        for (int i = 0; i < mbr.part_count; i++) {
            if (mbr.parts[i].type == PART_TYPE_NONE) continue;

            kprintf("[vfs] partition %d: type=0x%02X (%s)\n", i, mbr.parts[i].type,
                    mbr_type_name(mbr.parts[i].type));

            /* a partition is published as a device *before* anything is
             * tried on it, so diskinfo sees every partition of every disk
             * whether or not this volume happens to be one we can mount --
             * "the disk has a Linux partition on it" is exactly the case
             * that must stay visible.  Extended partitions are the exception: they are
             * containers holding a link record, so they are not devices
             * either (Linux does not export them as /dev nodes either). */
            if (mbr.parts[i].is_extended) continue;

            /* Heap-allocate: fat_mount stores dev pointer in fat_priv */
            struct blkdev *part_dev = kmalloc(sizeof(*part_dev));
            if (!part_dev) continue;

            if (mbr_get_partition(&mbr, i, part_dev, bd) == 0) {
                if (blk_register(part_dev) != 0) {
                    /* Nobody owns it after a refusal: the mount never saw it
                     * and the registry did not take it. */
                    kfree(part_dev->drv);
                    kfree(part_dev);
                    continue;
                }
                /* The registry owns it from here: a failed probe in phase 2
                 * must not free a pointer diskinfo is publishing. */
                part_devs[i] = part_dev;
                continue;
            }
            kfree(part_dev);
        }

        /* Phase 2: walk the published partitions in MBR order and mount the
         * first volume that answers.  Registration is already complete, so
         * partitions after the winner stay visible to diskinfo/ldisk. */
        for (int i = 0; i < mbr.part_count; i++) {
            struct blkdev *part_dev = part_devs[i];
            if (!part_dev) continue;

            /* Try ext2 and FAT32 regardless of the partition's *type byte*.
             * That byte is a label written by whatever formatted the disk
             * and it lies routinely: Windows puts FAT32 in 0x06 as often as
             * 0x0B, a GPT protective MBR stamps 0xEE over a perfectly good
             * FAT32 partition, and hand-built/USB images carry whatever the
             * tool felt like.  What actually decides which filesystem is on
             * the partition is the probe itself: ext2_mount() reads the
             * superblock magic at byte 1024, fat_mount() reads the boot
             * sector and checks the geometry -- so a Linux or NTFS partition
             * fails there in one sector read instead of by name. */
            kprintf("[vfs]   trying ext2 on partition %d...\n", i);
            void *pm = ext2_mount(part_dev);
            if (pm) {
                *ops = &ext2_ops;
                *priv = pm;
                *whole = false;
                *part = i;
                return 0;
            }
            kprintf("[vfs]   trying FAT32 on partition %d...\n", i);
            pm = fat_mount(part_dev);
            if (pm) {
                *ops = &fat32_ops;
                *priv = pm;
                *whole = false;
                *part = i;
                return 0;
            }
        }
    }

    return LNXRM_EFAIL;
}

/* Mount one device's first volume where the rules put it.
 * Returns 0 = it became the root, 1 = a data volume, <0 = nothing to mount;
 * `mounted` (optional) receives the mount object so the ktest case behind
 * vfs_probe_home() can release it -- fs_ops has no release hook. */
static int vfs_try_mount_one(struct blkdev *bd, void **mounted)
{
    if (mounted) *mounted = NULL;

    /* Placement needs a free prefix, and a volume with nowhere to go has to
     * be *refused*, not mounted and dropped: fs_ops has no release hook, so
     * an unplaceable volume would leak its whole mount object.  The check
     * runs before the probe for that reason, and it cannot go stale -- the
     * mount probe is single-threaded. */
    if (mounts_active() >= MAX_MOUNTS) {
        kprintf("[vfs] mount table full, %s not probed\n", bd->name);
        return LNXRM_EFAIL;
    }

    struct fs_ops *ops;
    void *priv;
    bool whole;
    int part;
    if (find_volume(bd, &ops, &priv, &whole, &part) != 0) return LNXRM_EFAIL;

    bool has_init = volume_has_init(ops, priv);
    const char *where = home_volume(has_init);
    if (!where) { /* unreachable: the occupancy check above took this path */
        kprintf("[vfs] no place left for %s\n", bd->name);
        return LNXRM_EFAIL;
    }
    if (register_mount(ops, priv, where, false, bd->name) != 0) return LNXRM_EFAIL;
    if (mounted) *mounted = priv;

    /* the FAT32 helpers that take no mount argument work through
     * fat_priv, and with it every boot self-test that drives them -- they
     * must name the volume paths under "/" resolve through, never whichever
     * volume happened to mount first or last.  fat_mount() itself claims the
     * pointer only when it is empty (see fat32.c), so probe order alone
     * cannot decide this on a machine with a data disk enumerated first.
     * The ops test is load-bearing: an ext2 root's priv is not a
     * struct fat_mount *, and handing it to fat_*_impl would read an ext2
     * mount as a FAT one.  ext2_priv follows the same rule for the other
     * direction -- root slot only, for the self-test's mnt_data check. */
    if (where[1] == 0) {
        if (ops == &fat32_ops) fat_priv = priv;
        else if (ops == &ext2_ops) ext2_priv = priv;
    }

    const char *kind = ops == &ext2_ops ? "ext2" : "FAT32";
    if (whole)
        kprintf("[vfs] %s mounted at %s (whole disk, %s)\n", kind, where,
                has_init ? "has /bin/init" : "no /bin/init");
    else
        kprintf("[vfs] %s mounted at %s (partition %d, %s)\n", kind, where, part,
                has_init ? "has /bin/init" : "no /bin/init");
    blk_cache_flush(bd);
    return where[1] == 0 ? 0 : 1;
}

/* Place every registered disk volume, and report whether one of them became
 * the root: 0 = "/" has a disk on it, negative = it does not.  A data volume
 * that mounted is not that answer -- main.c tells the two apart with
 * vfs_data_volume_ready().
 *
 * The policy is "every device that actually mounts", each with its own attempt
 * line: a speculative probe that finds a phantom disk must not lock out the
 * real one behind it.  The loop does NOT stop at the device that filled "/":
 * a data disk behind the boot disk still gets placed at /mnt..., and a boot
 * disk behind a data disk still wins "/" because only its volume carries
 * /bin/init.
 *
 * The bound is snapshotted because an attempt *grows* the table: the
 * partitions of disk N are registered while disk N is being tried, and a bound
 * read fresh each round would then walk into those partitions and try to parse
 * a partition table on them. */
int vfs_try_mount_disk(void)
{
    int n = blkdev_count();
    if (!n) return LNXRM_EFAIL;
    int root = LNXRM_EFAIL;
    for (int i = 0; i < n; i++) {
        struct blkdev *b = blkdev_at(i);
        if (b && vfs_try_mount_one(b, NULL) == 0) root = 0;
    }
    return root;
}

/* does any volume answer *below* "/"? This is what separates "no disk"
 * from "a disk, just not one that can be booted from" -- two cases that look
 * identical through vfs_root_ready(), which only ever knows about "/". */
bool vfs_data_volume_ready(void)
{
    for (int i = 0; i < mount_count; i++)
        if (mounts[i].active && mounts[i].prefix_len > 1) return true;
    return false;
}

#ifdef CONFIG_KTEST
/* test support (ktest/t_vfs.c): the root mount's {ops, priv}, so a case
 * can take "/" down and put the very same volume back.  umount deactivates a
 * mount, it never releases it, so the object handed out here stays
 * valid for the whole run. */
int vfs_root_mount(struct fs_ops **ops, void **priv)
{
    for (int i = 0; i < mount_count; i++) {
        if (!mounts[i].active || mounts[i].prefix_len != 1 || mounts[i].prefix[0] != '/')
            continue;
        *ops = mounts[i].ops;
        *priv = mounts[i].priv;
        return 0;
    }
    return LNXRM_ENOENT;
}

/* drive the placement rules directly -- find `bd`'s first volume and
 * mount it where home_volume() says.  Returns 0 = root, 1 = data prefix,
 * <0 = nothing mountable; *mounted receives the mount object when one was
 * created so the case can release it after unmounting. */
int vfs_probe_home(struct blkdev *bd, void **mounted)
{
    return vfs_try_mount_one(bd, mounted);
}
#endif
