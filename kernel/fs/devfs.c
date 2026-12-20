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

/* The builtin /dev mount.  It owns no blocks and has no private mount data:
 * a node there is a struct dev from the table below, and every door is the
 * device's own.
 *
 * A builtin mount
 * makes /dev routable like any other prefix -- and, because it is routed, an
 * ordinary root that happens to carry a /dev directory can no longer shadow
 * the kernel's devices. */
#include <sys/dev.h>
#include <sys/vfs.h>
#include <console.h>

#define MAX_DEVS 16

static struct dev devs[MAX_DEVS];
static int dev_count;

struct dev *dev_register(const char *name, const struct dev_ops *ops, void *priv)
{
    if (!name || !name[0] || !ops || dev_count >= MAX_DEVS) return NULL;
    for (int i = 0; i < dev_count; i++)
        if (!strcmp(devs[i].name, name)) return NULL;

    struct dev *d = &devs[dev_count];
    d->name = name;
    d->ops = ops;
    d->priv = priv;
    d->ino = (u64)dev_count + 1;
    dev_count++;
    return d;
}

/* Cursor over the registered devices (/proc/devices).  Start at 0; answers
 * 1 while a name was produced and 0 at the end.  An empty slot was never
 * possible -- dev_register appends contiguously. */
int devfs_iter(int *idx, const char **name, u64 *ino)
{
    if (!idx || *idx < 0 || *idx >= dev_count) return 0;
    if (name) *name = devs[*idx].name;
    if (ino) *ino = devs[*idx].ino;
    (*idx)++;
    return 1;
}

/* `path` is relative to the mount root, so /dev is "" and
 * /dev/console is "console". */
static int devfs_lookup(void *mnt, const char *path, struct vnode *vn)
{
    (void)mnt;
    char p[32];
    strncpy(p, path, sizeof(p) - 1);
    p[sizeof(p) - 1] = 0;
    size_t n = strlen(p);
    while (n > 1 && p[n - 1] == '/') p[--n] = 0;
    if (!p[0]) n = 0;

    if (!n) {
        vn->type = V_DIR;
        vn->ops = &devfs_ops;
        vn->ino = 0;
        vn->ro = false;
        vn->uid = 0;
        vn->gid = 0;
        vn->mode = LNXRM_S_IFDIR | 0755;
        vn->nlink = 1;
        return 0;
    }
    for (int i = 0; i < dev_count; i++) {
        if (strcmp(p, devs[i].name)) continue;
        vn->type = V_CHR;
        vn->devnode = &devs[i];
        vn->ops = &devfs_ops;
        vn->ino = devs[i].ino;
        vn->ro = false;
        /* Synthesised nodes carry no owner and are open to everyone;
         * the capability their open hook checks is a separate gate. */
        vn->uid = 0;
        vn->gid = 0;
        vn->mode = LNXRM_S_IFCHR | 0666;
        vn->nlink = 1;
        return 0;
    }
    return LNXRM_ENOENT;
}

static int devfs_getdent(void *mnt, void *dirnode, u64 *cookie, struct dirent_out *d)
{
    (void)mnt;
    (void)dirnode;
    /* End of directory, not an error: dir_getdent() treats a negative
     * answer as a dead scan and keeps repeating it, so EFAIL here would
     * turn "no more names" into a failure for every caller that reads
     * until getdent returns 0. */
    if (*cookie >= (u64)dev_count) return 0;
    struct dev *dv = &devs[*cookie];
    (*cookie)++;

    memset(d, 0, sizeof(*d));
    strncpy(d->name, dv->name, sizeof(d->name) - 1);
    d->name[sizeof(d->name) - 1] = 0;
    d->type = 3; /* DT_CHR */
    d->ino = dv->ino;
    return 1; /* ONE name produced: dir_getdent() reads 0 as end-of-listing */
}

struct fs_ops devfs_ops = {
    .lookup = devfs_lookup,
    .getdent = devfs_getdent,
    .name = "devfs",
};
