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

/* kobject + sysfs: a directory of objects, each with a type that names its
 * attributes.  Kernel objects (block devices, char devices, CPUs) are
 * published here once at boot and read back through the filesystem; the
 * driver-facing model is deliberately small -- no hotplug, no refcounted
 * parents, no symlinks.  /sys/block/<dev>/ is a real directory tree, which
 * is why this kernel needs no sysfs symlink support. */
#pragma once
#include <types.h>
#include <sys/vfs.h>

#ifdef __cplusplus
extern "C" {
#endif

struct kobject;

struct attribute {
    const char *name;
    u32 mode; /* LNXRM_S_IFREG | permission bits */
};

/* One readable (and optionally writable) attribute file.  `show` fills
 * `buf` and answers the byte count; `store` consumes a write and answers
 * the bytes accepted. */
struct kobj_attribute {
    struct attribute attr;
    long (*show)(struct kobject *kobj, char *buf, size_t n);
    long (*store)(struct kobject *kobj, const char *buf, size_t n);
};

struct kobj_type {
    const struct kobj_attribute *const *attrs; /* NULL-terminated */
    void (*release)(struct kobject *kobj);
};

struct kobject {
    const char *name;
    struct kobject *parent;
    struct kobject *children;
    struct kobject *sibling;
    const struct kobj_type *type;
    void *priv;
    int refcnt;
    bool registered;
    /* Stable identity for st_ino: one counter, never a heap address.  A
     * pointer-derived inode both changes per lookup and leaks KASLR. */
    u64 id;
};

/* Allocate a kobject named `name` (must outlive it) under `parent`.
 * Answers NULL on ENOMEM.  kobject_add() publishes it in the parent's
 * child list; kobject_del() takes it back out and kobject_put() drops the
 * creator's reference. */
struct kobject *kobject_create(const char *name, struct kobject *parent,
                               const struct kobj_type *type, void *priv);
int kobject_add(struct kobject *kobj);
void kobject_del(struct kobject *kobj);
void kobject_put(struct kobject *kobj);
struct kobject *kobject_find(struct kobject *parent, const char *name);

extern struct fs_ops sysfs_ops;
/* Publish the kernel's device model under /sys.  Runs once, after the block
 * and char device registries are populated. */
void sysfs_init(void);

#ifdef __cplusplus
}
#endif
