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
#include <sys/vfs.h>

#ifdef __cplusplus
extern "C" {
#endif

struct kobject;

struct attribute {
    const char *name;
    u32 mode; /* LNXRM_S_IFREG | permission bits */
};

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
    u64 id;
};

struct kobject *kobject_create(const char *name, struct kobject *parent,
                               const struct kobj_type *type, void *priv);
int kobject_add(struct kobject *kobj);
void kobject_del(struct kobject *kobj);
void kobject_put(struct kobject *kobj);
struct kobject *kobject_find(struct kobject *parent, const char *name);

extern struct fs_ops sysfs_ops;
void sysfs_init(void);

#ifdef __cplusplus
}
#endif
