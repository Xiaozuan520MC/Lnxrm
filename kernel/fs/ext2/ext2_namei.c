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

/* Name operations: create, mkdir, symlink, link, unlink, rmdir, rename.
 * Split out of ext2_dir.c -- the directory-record editor stays there, this
 * file is the namespace layer that decides which records to touch. */
#include <fs/ext2.h>
#include <sys/sched.h>
#include <internal/ext2_internal.h>

/* ======================= mutations ======================= */

/* Owner ids of a node being created.  The boot self-test drives the
 * fs_ops table directly with no task current, and "created by root" is
 * the honest answer there. */
u32 cur_uid(void) { return current ? current->cred.uid : CRED_UID_PRIV; }
u32 cur_gid(void) { return current ? current->cred.gid : CRED_UID_PRIV; }

int ext2_create(void *mnt, const char *path, u32 mode)
{
    struct ext2_mount *fs = mnt;
    struct ext2_lock_set ls = {0};
    struct ext2_split sp;
    int rc = ext2_split_path(path, &sp);
    if (rc) goto out;
    if (ext2_split_is_dot(&sp)) { rc = LNXRM_EINVAL; goto out; }

    u32 dir_ino;
    rc = ext2_resolve_dir(fs, sp.parent, &dir_ino);
    if (rc) goto out;
    ext2_lock_inode_add(fs, dir_ino, &ls);

    u32 exist;
    rc = ext2_dir_find(fs, dir_ino, sp.name, sp.nlen, &exist, NULL, NULL);
    if (rc == 0) { rc = LNXRM_EEXIST; goto out; }
    if (rc != LNXRM_ENOENT) goto out;

    u32 ino;
    rc = ext2_inode_alloc(fs, &ino);
    if (rc) goto out;

    struct ext2_inode in;
    memset(&in, 0, sizeof(in));
    /* The caller (VFS) has already applied the process umask; what
     * arrives here is the final permission word. */
    in.i_mode = EXT2_S_IFREG | (u16)(mode & 0777);
    in.i_uid = (u16)cur_uid();
    in.i_gid = (u16)cur_gid();
    in.i_links_count = 1;
    in.i_atime = in.i_ctime = in.i_mtime = now_secs();
    rc = ext2_write_inode(fs, ino, &in);
    if (rc) { ext2_inode_free(fs, ino); goto out; }

    rc = ext2_dir_add(fs, dir_ino, sp.name, sp.nlen, ino, ft_of_mode(in.i_mode));
    if (rc) { ext2_inode_free(fs, ino); goto out; }
    rc = 0;
out:
    rc = ext2_finish(fs, rc);
    ext2_unlock_inodes(&ls);
    return rc;
}

int ext2_mkdir(void *mnt, const char *path, u32 mode)
{
    struct ext2_mount *fs = mnt;
    struct ext2_lock_set ls = {0};
    struct ext2_split sp;
    int rc = ext2_split_path(path, &sp);
    if (rc) goto out;
    if (ext2_split_is_dot(&sp)) { rc = LNXRM_EINVAL; goto out; }

    u32 dir_ino;
    rc = ext2_resolve_dir(fs, sp.parent, &dir_ino);
    if (rc) goto out;
    ext2_lock_inode_add(fs, dir_ino, &ls);

    u32 exist;
    rc = ext2_dir_find(fs, dir_ino, sp.name, sp.nlen, &exist, NULL, NULL);
    if (rc == 0) { rc = LNXRM_EEXIST; goto out; }
    if (rc != LNXRM_ENOENT) goto out;

    /* The parent gains a subdirectory link before the child exists, the way
     * ext2_mkdir() does it -- a later failure walks it back. */
    struct ext2_inode pin;
    rc = ext2_read_inode(fs, dir_ino, &pin);
    if (rc) goto out;
    pin.i_links_count++;
    pin.i_mtime = now_secs();
    rc = ext2_write_inode(fs, dir_ino, &pin);
    if (rc) goto out;

    u32 ino;
    rc = ext2_inode_alloc(fs, &ino);
    if (rc) { pin.i_links_count--; ext2_write_inode(fs, dir_ino, &pin); goto out; }

    struct ext2_inode in;
    memset(&in, 0, sizeof(in));
    in.i_mode = EXT2_S_IFDIR | (u16)(mode & 0777);
    in.i_uid = (u16)cur_uid();
    in.i_gid = (u16)cur_gid();
    in.i_links_count = 2; /* "." and the parent's entry */
    in.i_atime = in.i_ctime = in.i_mtime = now_secs();
    rc = ext2_write_inode(fs, ino, &in);
    if (rc) { ext2_inode_free(fs, ino); goto undo_parent; }

    /* The record is a directory now, so its group counts it as one.  This
     * runs before any failure path that could free the inode again, because
     * ext2_inode_free() steps the same counter down when the record it frees
     * says "directory" -- an increment after those paths would have nothing
     * to undo and the count would drift. */
    ext2_gd_account(fs, (ino - 1) / fs->inodes_per_group, 0, 0, +1);

    rc = ext2_dir_make_empty(fs, ino, dir_ino, &in);
    if (rc) { ext2_inode_discard(fs, ino, &in); goto undo_parent; }
    rc = ext2_write_inode(fs, ino, &in);
    if (rc) { ext2_inode_discard(fs, ino, &in); goto undo_parent; }

    rc = ext2_dir_add(fs, dir_ino, sp.name, sp.nlen, ino, ft_of_mode(in.i_mode));
    if (rc) { ext2_inode_discard(fs, ino, &in); goto undo_parent; }
    rc = 0;
    goto out;

undo_parent:
    if (pin.i_links_count) pin.i_links_count--;
    pin.i_mtime = now_secs();
    ext2_write_inode(fs, dir_ino, &pin);
out:
    rc = ext2_finish(fs, rc);
    ext2_unlock_inodes(&ls);
    return rc;
}

/* symlink(43): a new inode whose bytes ARE the target.  Up to 60 bytes
 * live in i_block[] itself (the ext2 "fast symlink" shape e2fsprogs
 * writes); anything longer takes one data block.  A failed directory add
 * goes through ext2_inode_discard(), which knows about the block the slow
 * shape claimed, so a refused symlink never leaks a bitmap bit. */
int ext2_symlink(void *mnt, const char *target, const char *path)
{
    struct ext2_mount *fs = mnt;
    struct ext2_lock_set ls = {0};
    struct ext2_split sp;
    int rc = ext2_split_path(path, &sp);
    if (rc) goto out;
    if (ext2_split_is_dot(&sp)) { rc = LNXRM_EINVAL; goto out; }
    if (!target) { rc = LNXRM_EINVAL; goto out; }

    size_t tlen = strlen(target);
    if (tlen > EXT2_SYMLINK_MAX) { rc = LNXRM_ENAMETOOLONG; goto out; }

    u32 dir_ino;
    rc = ext2_resolve_dir(fs, sp.parent, &dir_ino);
    if (rc) goto out;
    ext2_lock_inode_add(fs, dir_ino, &ls);

    u32 exist;
    rc = ext2_dir_find(fs, dir_ino, sp.name, sp.nlen, &exist, NULL, NULL);
    if (rc == 0) { rc = LNXRM_EEXIST; goto out; }
    if (rc != LNXRM_ENOENT) goto out;

    u32 ino;
    rc = ext2_inode_alloc(fs, &ino);
    if (rc) goto out;

    struct ext2_inode in;
    memset(&in, 0, sizeof(in));
    in.i_mode = EXT2_S_IFLNK | 0777;
    in.i_uid = (u16)cur_uid();
    in.i_gid = (u16)cur_gid();
    in.i_links_count = 1;
    in.i_size = (u32)tlen;
    in.i_atime = in.i_ctime = in.i_mtime = now_secs();

    if (tlen <= EXT2_SYMLINK_FAST) {
        memcpy(in.i_block, target, tlen);
    } else {
        u32 pblk = 0;
        rc = ext2_bmap_alloc(fs, &in, 0, &pblk);
        if (rc) { ext2_inode_free(fs, ino); goto out; }
        u8 *blk = (u8 *)kmalloc(fs->block_size);
        if (!blk) { ext2_inode_discard(fs, ino, &in); rc = LNXRM_ENOMEM; goto out; }
        memset(blk, 0, fs->block_size);
        memcpy(blk, target, tlen);
        rc = ext2_write_data_block(fs, pblk, blk);
        kfree(blk);
        if (rc) { ext2_inode_discard(fs, ino, &in); goto out; }
    }

    rc = ext2_write_inode(fs, ino, &in);
    if (rc) { ext2_inode_discard(fs, ino, &in); goto out; }
    rc = ext2_dir_add(fs, dir_ino, sp.name, sp.nlen, ino, EXT2_FT_SYMLINK);
    if (rc) { ext2_inode_discard(fs, ino, &in); goto out; }
    rc = 0;
out:
    rc = ext2_finish(fs, rc);
    ext2_unlock_inodes(&ls);
    return rc;
}

/* link(44): a second directory entry for `oldpath`'s inode.  Neither end
 * dereferences a final symlink (POSIX link(2)); a directory is refused
 * with EACCES -- this errno table has no EPERM -- and 65000 links is ext2's
 * own ceiling.  The order is Linux's ext2_link(): publish the entry, then
 * step i_links_count.  A failed inode write is walked back by deleting
 * that very entry, so the volume never keeps a name whose inode does not
 * know about it.
 *
 * Multi-inode: the namespace lock serialises it against the other
 * multi-inode ops, and each stripe is added as its inode number becomes
 * known (safe here because only one such op runs at a time). */
int ext2_link(void *mnt, const char *oldpath, const char *newpath)
{
    struct ext2_mount *fs = mnt;
    struct ext2_lock_set ls = {0};
    struct ext2_split os, ns;
    mutex_lock(&fs->ns_lock);
    int rc = ext2_split_path(oldpath, &os);
    if (rc) goto out;
    if (ext2_split_is_dot(&os)) { rc = LNXRM_EINVAL; goto out; }
    rc = ext2_split_path(newpath, &ns);
    if (rc) goto out;
    if (ext2_split_is_dot(&ns)) { rc = LNXRM_EINVAL; goto out; }

    u32 old_dir;
    rc = ext2_resolve_dir(fs, os.parent, &old_dir);
    if (rc) goto out;
    ext2_lock_inode_add(fs, old_dir, &ls);

    u32 old_ino = 0;
    u8 old_ft = EXT2_FT_UNKNOWN;
    rc = ext2_dir_find(fs, old_dir, os.name, os.nlen, &old_ino, &old_ft, NULL);
    if (rc) goto out;
    ext2_lock_inode_add(fs, old_ino, &ls);

    struct ext2_inode in;
    rc = ext2_read_inode(fs, old_ino, &in);
    if (rc) goto out;
    if ((in.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR) { rc = LNXRM_EACCES; goto out; }
    if (in.i_links_count >= 65000) { rc = LNXRM_EMLINK; goto out; }
    if (old_ft == EXT2_FT_UNKNOWN) old_ft = ft_of_mode(in.i_mode);

    u32 new_dir;
    rc = ext2_resolve_dir(fs, ns.parent, &new_dir);
    if (rc) goto out;
    ext2_lock_inode_add(fs, new_dir, &ls);

    u32 exist;
    rc = ext2_dir_find(fs, new_dir, ns.name, ns.nlen, &exist, NULL, NULL);
    if (rc == 0) { rc = LNXRM_EEXIST; goto out; }
    if (rc != LNXRM_ENOENT) goto out;

    rc = ext2_dir_add(fs, new_dir, ns.name, ns.nlen, old_ino, old_ft);
    if (rc) goto out;

    in.i_links_count++;
    in.i_ctime = now_secs();
    rc = ext2_write_inode(fs, old_ino, &in);
    if (rc) {
        u32 back = 0;
        u64 back_off = 0;
        if (ext2_dir_find(fs, new_dir, ns.name, ns.nlen, &back, NULL, &back_off) == 0 &&
            back == old_ino)
            ext2_dir_del_at(fs, new_dir, back_off);
        goto out;
    }
    rc = 0;
out:
    rc = ext2_finish(fs, rc);
    ext2_unlock_inodes(&ls);
    mutex_unlock(&fs->ns_lock);
    return rc;
}

int ext2_unlink(void *mnt, const char *path)
{
    struct ext2_mount *fs = mnt;
    struct ext2_lock_set ls = {0};
    struct ext2_split sp;
    mutex_lock(&fs->ns_lock);
    int rc = ext2_split_path(path, &sp);
    if (rc) goto out;
    if (ext2_split_is_dot(&sp)) { rc = LNXRM_EINVAL; goto out; }

    u32 dir_ino;
    rc = ext2_resolve_dir(fs, sp.parent, &dir_ino);
    if (rc) goto out;
    ext2_lock_inode_add(fs, dir_ino, &ls);

    u32 ino;
    u64 off;
    rc = ext2_dir_find(fs, dir_ino, sp.name, sp.nlen, &ino, NULL, &off);
    if (rc) goto out;
    ext2_lock_inode_add(fs, ino, &ls);

    struct ext2_inode in;
    rc = ext2_read_inode(fs, ino, &in);
    if (rc) goto out;
    if ((in.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR) {
        rc = LNXRM_EFAIL; /* a directory goes through rmdir, not unlink */
        goto out;
    }

    rc = ext2_dir_del_at(fs, dir_ino, off);
    if (rc) goto out;

    if (in.i_links_count) in.i_links_count--;
    if (in.i_links_count) {
        rc = ext2_write_inode(fs, ino, &in);
    } else {
        /* Last reference gone: its blocks go with it, or the bitmap would
         * keep bytes nobody can reach any more. */
        int r = ext2_truncate_blocks(fs, &in, 0);
        if (r < 0) { rc = r; goto out; }
        in.i_size = 0;
        ext2_inode_free(fs, ino); /* wipes the record, links_count and all */
        rc = 0;
    }
out:
    rc = ext2_finish(fs, rc);
    ext2_unlock_inodes(&ls);
    mutex_unlock(&fs->ns_lock);
    return rc;
}

int ext2_rmdir(void *mnt, const char *path)
{
    struct ext2_mount *fs = mnt;
    struct ext2_lock_set ls = {0};
    struct ext2_split sp;
    mutex_lock(&fs->ns_lock);
    int rc = ext2_split_path(path, &sp);
    if (rc) goto out;
    if (ext2_split_is_dot(&sp)) { rc = LNXRM_EINVAL; goto out; }

    u32 dir_ino;
    rc = ext2_resolve_dir(fs, sp.parent, &dir_ino);
    if (rc) goto out;
    ext2_lock_inode_add(fs, dir_ino, &ls);

    u32 ino;
    u64 off;
    rc = ext2_dir_find(fs, dir_ino, sp.name, sp.nlen, &ino, NULL, &off);
    if (rc) goto out;
    ext2_lock_inode_add(fs, ino, &ls);

    struct ext2_inode in;
    rc = ext2_read_inode(fs, ino, &in);
    if (rc) goto out;
    if ((in.i_mode & EXT2_S_IFMT) != EXT2_S_IFDIR) {
        rc = LNXRM_ENOTDIR;
        goto out;
    }

    rc = ext2_dir_is_empty(fs, ino);
    if (rc <= 0) { rc = rc < 0 ? rc : LNXRM_ENOTEMPTY; goto out; }

    rc = ext2_dir_del_at(fs, dir_ino, off);
    if (rc) goto out;

    /* ext2_rmdir(): the entry goes, the child's two links go (its "." and
     * the parent's), the parent loses one, and the empty block it still
     * holds goes too. */
    int r = ext2_truncate_blocks(fs, &in, 0);
    if (r < 0) { rc = r; goto out; }
    ext2_inode_free(fs, ino); /* the group's used-dir count follows it */

    struct ext2_inode pin;
    rc = ext2_read_inode(fs, dir_ino, &pin);
    if (rc) goto out;
    if (pin.i_links_count) pin.i_links_count--;
    pin.i_mtime = now_secs();
    rc = ext2_write_inode(fs, dir_ino, &pin);
out:
    rc = ext2_finish(fs, rc);
    ext2_unlock_inodes(&ls);
    mutex_unlock(&fs->ns_lock);
    return rc;
}

/* rename() may not put a directory inside its own subtree: renaming /a to
 * /a/b would hang the move point off itself with no way back out.
 * vfs_rename_path() compares only the two mounts (EXDEV for a cross-volume
 * move), so this check belongs to the filesystem.  Walking ".." from the
 * destination parent answers it on resolved inodes -- a string-prefix test
 * cannot, because abs_path() does not resolve "." and ".." and the same move
 * written as "a" -> "./a/b" would slip past one.  Sets *out when `candidate`
 * is `dir` itself or one of its ancestors. */
int ext2_is_ancestor(struct ext2_mount *fs, u32 candidate, u32 dir,
                            bool *out)
{
    u32 probe = dir;
    /* Every directory on the volume can appear at most once on the way to
     * the root, so a walk longer than the inode count is a cycle in a
     * corrupt tree, not a legitimately deep one. */
    for (u32 steps = 0; steps < fs->inodes_count; steps++) {
        if (probe == candidate) { *out = true; return 0; }
        u32 parent;
        int rc = ext2_dir_find(fs, probe, "..", 2, &parent, NULL, NULL);
        if (rc == LNXRM_ENOENT) rc = LNXRM_EIO; /* every directory owns a ".." */
        if (rc) return rc;
        if (parent == probe) { *out = false; return 0; } /* reached the root */
        probe = parent;
    }
    return LNXRM_EIO; /* the chain never reached the root */
}

/* ext2_rename(), in the order Linux runs it (kernel/fs/ext2/namei.c):
 *   1. reject a move of a directory into itself,
 *   2. either retarget the destination record at the source (replacement)
 *      or add the source under the new name,
 *   3. stamp the source's ctime,
 *   4. delete the source's old record,
 *   5. for a directory: repoint ".." at the new parent, then step both
 *      parents' link counts -- new parent +1 only in the add branch (a
 *      replacement trades its victim's link for the source's), old parent
 *      -1 either way, which cancels when both ends share a parent. */
int ext2_rename(void *mnt, const char *oldpath, const char *newpath)
{
    struct ext2_mount *fs = mnt;
    struct ext2_lock_set ls = {0};
    struct ext2_split os, ns;
    int rc;
    mutex_lock(&fs->ns_lock);

    if (!strcmp(oldpath, newpath)) { rc = 0; goto out; } /* nothing to do */

    rc = ext2_split_path(oldpath, &os);
    if (rc) goto out;
    if (ext2_split_is_dot(&os)) { rc = LNXRM_EINVAL; goto out; }
    rc = ext2_split_path(newpath, &ns);
    if (rc) goto out;
    if (ext2_split_is_dot(&ns)) { rc = LNXRM_EINVAL; goto out; }

    u32 old_dir;
    rc = ext2_resolve_dir(fs, os.parent, &old_dir);
    if (rc) goto out;
    ext2_lock_inode_add(fs, old_dir, &ls);

    u32 old_ino;
    u8 old_ft;
    u64 old_off;
    rc = ext2_dir_find(fs, old_dir, os.name, os.nlen, &old_ino, &old_ft, &old_off);
    if (rc) goto out;
    ext2_lock_inode_add(fs, old_ino, &ls);

    struct ext2_inode old_in;
    rc = ext2_read_inode(fs, old_ino, &old_in);
    if (rc) goto out;
    bool old_is_dir = (old_in.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR;

    u32 new_dir;
    rc = ext2_resolve_dir(fs, ns.parent, &new_dir);
    if (rc) goto out;
    ext2_lock_inode_add(fs, new_dir, &ls);

    if (old_is_dir) {
        bool inside = false;
        rc = ext2_is_ancestor(fs, old_ino, new_dir, &inside);
        if (rc) goto out;
        if (inside) { rc = LNXRM_EINVAL; goto out; }
    }

    u32 new_ino = 0;
    u64 new_off = 0;
    rc = ext2_dir_find(fs, new_dir, ns.name, ns.nlen, &new_ino, NULL, &new_off);
    if (rc && rc != LNXRM_ENOENT) goto out;
    bool replacing = (rc == 0);
    rc = 0;
    if (replacing) ext2_lock_inode_add(fs, new_ino, &ls);
    /* Two names already pointing at one inode: rename between them changes
     * nothing.  The VFS answers 0 for that before Linux's ext2_rename() runs;
     * vfs_rename_path() does not, and without the guard the replacement half
     * below would free the source's own blocks. */
    if (replacing && new_ino == old_ino) { rc = 0; goto out; }

    if (replacing) {
        struct ext2_inode new_in;
        rc = ext2_read_inode(fs, new_ino, &new_in);
        if (rc) goto out;
        bool new_is_dir = (new_in.i_mode & EXT2_S_IFMT) == EXT2_S_IFDIR;
        /* Linux has vfs_rename() reject a type mismatch with EISDIR/ENOTDIR
         * first; there is no EISDIR in this errno table, so both directions
         * answer ENOTDIR. */
        if (new_is_dir != old_is_dir) { rc = LNXRM_ENOTDIR; goto out; }
        if (old_is_dir) {
            rc = ext2_dir_is_empty(fs, new_ino);
            if (rc <= 0) { rc = rc < 0 ? rc : LNXRM_ENOTEMPTY; goto out; }
            rc = 0;
        }

        /* Retarget the victim's own record rather than deleting it and
         * re-adding: the new name exists at every instant, so no failure in
         * between can leave the source unnamed. */
        rc = ext2_dir_set_at(fs, new_dir, new_off, old_ino, old_ft);
        if (rc) goto out;

        /* The victim loses the link its record was, and -- being a
         * directory -- the one its "." held: two steps for a directory, one
         * for a file, exactly drop_nlink() + inode_dec_link_count(). */
        new_in.i_ctime = now_secs();
        if (old_is_dir && new_in.i_links_count) new_in.i_links_count--;
        if (new_in.i_links_count) new_in.i_links_count--;
        if (new_in.i_links_count) {
            rc = ext2_write_inode(fs, new_ino, &new_in);
            if (rc) goto out;
        } else {
            /* Last link gone: the blocks go before the record does, or the
             * bitmap would keep bytes no inode can reach.  truncate answers
             * with the number of blocks it freed, so -- as in unlink and
             * rmdir -- only a negative value is a failure. */
            if (new_in.i_blocks) {
                int r = ext2_truncate_blocks(fs, &new_in, 0);
                if (r < 0) { rc = r; goto out; }
            }
            ext2_inode_free(fs, new_ino); /* wipes the record; used-dir count follows it */
        }
    } else {
        /* The new name is born pointing at the source.  Adding before
         * deleting keeps the source reachable if this fails: a rename that
         * runs out of space may leave an extra name, never no name. */
        rc = ext2_dir_add(fs, new_dir, ns.name, ns.nlen, old_ino, old_ft);
        if (rc) goto out;
        if (old_is_dir) {
            rc = ext2_dir_link(fs, new_dir, +1);
            if (rc) goto out;
        }
    }

    /* Linux stamps the source's ctime on every rename.  Re-read first: the
     * copy taken at the top predates the record surgery above. */
    struct ext2_inode stamp;
    rc = ext2_read_inode(fs, old_ino, &stamp);
    if (rc) goto out;
    stamp.i_ctime = now_secs();
    rc = ext2_write_inode(fs, old_ino, &stamp);
    if (rc) goto out;

    rc = ext2_dir_del_at(fs, old_dir, old_off);
    if (rc) goto out;

    if (old_is_dir) {
        if (old_dir != new_dir) {
            /* The moved directory's ".." follows it to the new parent. */
            rc = ext2_dir_set_dotdot(fs, old_ino, new_dir);
            if (rc) goto out;
        }
        rc = ext2_dir_link(fs, old_dir, -1);
        if (rc) goto out;
    }
out:
    rc = ext2_finish(fs, rc);
    ext2_unlock_inodes(&ls);
    mutex_unlock(&fs->ns_lock);
    return rc;
}
