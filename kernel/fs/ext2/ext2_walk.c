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

#include <fs/ext2.h>
#include <internal/ext2_internal.h>

int ext2_split_path(const char *path, struct ext2_split *sp)
{
    while (*path == '/') path++;
    size_t end = strlen(path);
    while (end && path[end - 1] == '/') end--;
    if (!end) return LNXRM_EINVAL; /* the root is not a name */

    const char *slash = NULL;
    for (size_t i = 0; i < end; i++)
        if (path[i] == '/') slash = path + i;

    if (slash) {
        size_t pl = (size_t)(slash - path);
        if (pl >= sizeof(sp->parent)) return LNXRM_ENAMETOOLONG;
        memcpy(sp->parent, path, pl);
        sp->parent[pl] = 0;
        sp->name = slash + 1;
    } else {
        sp->parent[0] = 0;
        sp->name = path;
    }
    sp->nlen = (u32)(end - (size_t)(sp->name - path));
    if (!sp->nlen) return LNXRM_EINVAL;      /* "a//b" carries no last name */
    if (sp->nlen > 255) return LNXRM_ENAMETOOLONG;
    return 0;
}

bool ext2_split_is_dot(const struct ext2_split *sp)
{
    if (sp->nlen == 1) return sp->name[0] == '.';
    if (sp->nlen == 2) return sp->name[0] == '.' && sp->name[1] == '.';
    return false;
}

bool name_is(const u8 *p, u32 nlen, const char *s, u32 slen)
{
    return nlen == slen && !memcmp(p, s, slen);
}

bool is_dot(const u8 *p, u32 nlen) { return name_is(p, nlen, ".", 1); }
bool is_dotdot(const u8 *p, u32 nlen) { return name_is(p, nlen, "..", 2); }


bool ext2_path_rest_is_slash(const char *p)
{
    while (*p) {
        if (*p != '/') return false;
        p++;
    }
    return true;
}

int ext2_walk(struct ext2_mount *fs, const char *path, bool follow_last,
                     u32 *out)
{
    char work[EXT2_PATH_MAX];
    char next[EXT2_PATH_MAX];
    char prefix[EXT2_PATH_MAX];
    char target[EXT2_SYMLINK_MAX + 1];
    unsigned depth = 0;

    size_t plen = strlen(path);
    size_t skip = 0;
    while (skip < plen && path[skip] == '/') skip++;
    if (plen - skip + 2 > sizeof(work)) return LNXRM_ENAMETOOLONG;
    work[0] = '/';
    memcpy(work + 1, path + skip, plen - skip + 1);

restart:;
    u32 cur = EXT2_ROOT_INO;
    size_t pi = 1;
    prefix[0] = '/';
    prefix[1] = 0;

    const char *p = work;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;

        const char *e = p;
        while (*e && *e != '/') e++;
        u32 nlen = (u32)(e - p);
        if (nlen > 255) return LNXRM_ENAMETOOLONG;

        bool has_slash = (*e == '/');
        bool final = has_slash ? ext2_path_rest_is_slash(e) : true;
        bool trailing = final && has_slash;

        if (nlen == 1 && p[0] == '.') { p = e; continue; }

        if (nlen == 2 && p[0] == '.' && p[1] == '.') {
            u32 parent = 0;
            int rc = ext2_dir_find(fs, cur, "..", 2, &parent, NULL, NULL);
            if (rc) return rc;
            cur = parent;
            size_t k = pi;
            while (k > 1 && prefix[k - 1] != '/') k--;
            if (k > 1) {
                prefix[k - 1] = 0;
                pi = k - 1;
            } else {
                pi = 1;
                prefix[1] = 0;
            }
            p = e;
            continue;
        }

        u32 child = 0;
        int rc = ext2_dir_find(fs, cur, p, nlen, &child, NULL, NULL);
        if (rc) return rc;

        struct ext2_inode cin;
        rc = ext2_read_inode(fs, child, &cin);
        if (rc) return rc;
        u16 fmt = cin.i_mode & EXT2_S_IFMT;

        if (fmt == EXT2_S_IFLNK && (follow_last || !final)) {
            if (++depth > EXT2_SYMLINK_DEPTH) return LNXRM_ELOOP;
            u32 tlen = 0;
            rc = ext2_symlink_target(fs, &cin, target, sizeof(target), &tlen);
            if (rc) return rc;
            if (tlen > EXT2_SYMLINK_MAX) return LNXRM_ENAMETOOLONG;
            if (!tlen) return LNXRM_ENOENT; /* empty target names nothing */

            size_t nl = 0;
            if (target[0] != '/') {
                memcpy(next, prefix, pi);
                nl = pi;
                if (pi > 1) next[nl++] = '/';
            }
            if (nl + tlen + 1 > sizeof(next)) return LNXRM_ENAMETOOLONG;
            memcpy(next + nl, target, tlen);
            nl += tlen;
            if (!final || trailing) {
                size_t rest = strlen(e);
                if (nl + rest + 1 > sizeof(next)) return LNXRM_ENAMETOOLONG;
                memcpy(next + nl, e, rest + 1);
            } else {
                next[nl] = 0;
            }
            memcpy(work, next, strlen(next) + 1);
            goto restart;
        }

        if (fmt != EXT2_S_IFDIR) {
            if (!final) return LNXRM_ENOTDIR;
            if (trailing) return LNXRM_ENOTDIR;
            *out = child;
            return 0;
        }

        size_t add = nlen + (pi > 1 ? 1 : 0);
        if (pi + add + 1 > sizeof(prefix)) return LNXRM_ENAMETOOLONG;
        if (pi > 1) prefix[pi++] = '/';
        memcpy(prefix + pi, p, nlen);
        pi += nlen;
        prefix[pi] = 0;
        cur = child;
        p = e;
    }

    *out = cur;
    return 0;
}

int ext2_resolve_dir(struct ext2_mount *fs, const char *path, u32 *ino)
{
    u32 got = 0;
    int rc = ext2_walk(fs, path, true, &got);
    if (rc) return rc;
    struct ext2_inode in;
    rc = ext2_read_inode(fs, got, &in);
    if (rc) return rc;
    if ((in.i_mode & EXT2_S_IFMT) != EXT2_S_IFDIR) return LNXRM_ENOTDIR;
    *ino = got;
    return 0;
}
