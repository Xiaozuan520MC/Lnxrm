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

#include <sys/vfs.h>
#include <internal/vfs_internal.h>
#include <fs/disk.h>
#include <fs/ext2.h>
#include <fs/fat32.h>
#include <console.h>
#include <mm/mm.h>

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

static int register_mount(struct fs_ops *ops, void *priv, const char *prefix,
                          bool builtin, const char *source)
{
    if (!ops || !prefix || prefix[0] != '/') return LNXRM_EINVAL;
    int slot = -1;
    for (int i = 0; i < mount_count; i++) {
        if (mounts[i].active && !strcmp(mounts[i].prefix, prefix)) return LNXRM_EFAIL;
        if (slot < 0 && !mounts[i].active) slot = i;
    }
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

int vfs_mount_fs(struct fs_ops *ops, void *priv, const char *prefix)
{ return register_mount(ops, priv, prefix, false, NULL); }

int register_builtin(struct fs_ops *ops, const char *prefix)
{ return register_mount(ops, NULL, prefix, true, NULL); }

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

    refresh_root();
    return 0;
}

int vfs_umount(const char *prefix)
{ return umount_prefix(prefix, "umount"); }

bool vfs_root_ready(void) { return disk_ready; }

static struct fs_ops *root_ops(void)
{
    for (int i = 0; i < mount_count; i++) {
        if (!mounts[i].active || mounts[i].prefix_len != 1 || mounts[i].prefix[0] != '/')
            continue;
        return mounts[i].ops;
    }
    return NULL;
}

bool vfs_root_is_fat(void) { return root_ops() == &fat32_ops; }

bool vfs_root_is_ext2(void) { return root_ops() == &ext2_ops; }


static bool prefix_taken(const char *prefix)
{
    for (int i = 0; i < mount_count; i++)
        if (mounts[i].active && !strcmp(mounts[i].prefix, prefix)) return true;
    return false;
}

static int mounts_active(void)
{
    int n = 0;
    for (int i = 0; i < mount_count; i++)
        if (mounts[i].active) n++;
    return n;
}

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

static bool volume_has_init(struct fs_ops *ops, void *priv)
{
    if (!ops || !ops->lookup || !priv) return false;
    struct vnode vn;
    memset(&vn, 0, sizeof(vn)); /* a failed lookup hands out no node (fs_data stays NULL) */
    int rc = ops->lookup(priv, "bin/init", &vn);
    if (vn.fs_data && ops->close_node) ops->close_node(priv, vn.fs_data);
    return rc == 0 && vn.type == V_REG;
}

static const char *const home_prefixes[MAX_MOUNTS] = {"/", "/mnt", "/mnt2", "/mnt3"};

static const char *home_volume(bool has_init)
{
    for (int i = 0; i < MAX_MOUNTS; i++) {
        if (i > 0 && !home_prefixes[i]) break;
        if (prefix_taken(home_prefixes[i])) continue;
        if (i == 0 && !has_init) continue;
        return home_prefixes[i];
    }
    return NULL;
}

static int find_volume(struct blkdev *bd, struct fs_ops **ops, void **priv,
                       bool *whole, int *part)
{
    kprintf("[vfs] attempting disk mount on %s (%llu sectors, %llu MiB)\n", bd->name,
            bd->num_sectors, bd->num_sectors / 2048);

    /* Flush cache before mounting to ensure consistent state */
    blk_cache_flush(bd);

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

        struct blkdev *part_devs[MBR_MAX_PARTITIONS];
        for (int i = 0; i < MBR_MAX_PARTITIONS; i++) part_devs[i] = NULL;

        for (int i = 0; i < mbr.part_count; i++) {
            if (mbr.parts[i].type == PART_TYPE_NONE) continue;

            kprintf("[vfs] partition %d: type=0x%02X (%s)\n", i, mbr.parts[i].type,
                    mbr_type_name(mbr.parts[i].type));

            if (mbr.parts[i].is_extended) continue;

            struct blkdev *part_dev = kmalloc(sizeof(*part_dev));
            if (!part_dev) continue;

            if (mbr_get_partition(&mbr, i, part_dev, bd) == 0) {
                if (blk_register(part_dev) != 0) {
                    kfree(part_dev->drv);
                    kfree(part_dev);
                    continue;
                }
                part_devs[i] = part_dev;
                continue;
            }
            kfree(part_dev);
        }

        for (int i = 0; i < mbr.part_count; i++) {
            struct blkdev *part_dev = part_devs[i];
            if (!part_dev) continue;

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

static int vfs_try_mount_one(struct blkdev *bd, void **mounted)
{
    if (mounted) *mounted = NULL;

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

bool vfs_data_volume_ready(void)
{
    for (int i = 0; i < mount_count; i++)
        if (mounts[i].active && mounts[i].prefix_len > 1) return true;
    return false;
}

#ifdef CONFIG_KTEST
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

int vfs_probe_home(struct blkdev *bd, void **mounted)
{
    return vfs_try_mount_one(bd, mounted);
}
#endif
