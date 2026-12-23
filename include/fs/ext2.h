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

#ifndef LNXRM_EXT2_H
#define LNXRM_EXT2_H

#include <types.h>
#include <sys/vfs.h>
#include <console.h> /* kprintf + memset/memcpy, the driver's whole toolkit */
#include <mm/mm.h>   /* kmalloc/kfree: bitmap and indirect-block buffers */
#include <fs/disk.h>
#include <sys/spinlock.h>
#include <sys/wait.h>

#define EXT2_SUPER_MAGIC   0xEF53
#define EXT2_SUPER_OFFSET  1024 /* byte offset of the primary superblock */

#define EXT2_INCOMPAT_FILETYPE   0x0002
#define EXT2_INCOMPAT_SUPP       (EXT2_INCOMPAT_FILETYPE)
#define EXT2_COMPAT_HAS_JOURNAL  0x0004

#define EXT2_FT_UNKNOWN 0
#define EXT2_FT_REG     1
#define EXT2_FT_DIR     2
#define EXT2_FT_CHR     3
#define EXT2_FT_SYMLINK 7

#define EXT2_S_IFMT   0xF000
#define EXT2_S_IFREG  0x8000
#define EXT2_S_IFDIR  0x4000
#define EXT2_S_IFCHR  0x2000
#define EXT2_S_IFLNK  0xA000

#define EXT2_SYMLINK_FAST   60
#define EXT2_SYMLINK_MAX    255
#define EXT2_PATH_MAX       512
#define EXT2_SYMLINK_DEPTH  8

#define EXT2_ROOT_INO 2u

#define EXT2_DIR_PAD    4
#define EXT2_DIR_ROUND  (EXT2_DIR_PAD - 1)
#define EXT2_DIR_REC_LEN(n) \
    ((((u32)(n)) + 8u + EXT2_DIR_ROUND) & ~(u32)EXT2_DIR_ROUND)


struct ext2_super_block {
    u32 s_inodes_count;      /*  0 */
    u32 s_blocks_count;      /*  4 */
    u32 s_r_blocks_count;    /*  8: reserved for root, nobody enforces it */
    u32 s_free_blocks_count; /* 12: kept in step with the bitmaps */
    u32 s_free_inodes_count; /* 16 */
    u32 s_first_data_block;  /* 20: 1 for 1 KiB blocks, 0 otherwise */
    u32 s_log_block_size;    /* 24: block_size = 1024 << this */
    u32 s_log_frag_size;     /* 28: fragments do not exist in ext2 */
    u32 s_blocks_per_group;  /* 32 */
    u32 s_frags_per_group;   /* 36 */
    u32 s_inodes_per_group;  /* 40 */
    u32 s_mtime;             /* 44 */
    u32 s_wtime;             /* 48 */
    u16 s_mnt_count;         /* 52 */
    u16 s_max_mnt_count;     /* 54 */
    u16 s_magic;             /* 56 */
    u16 s_state;             /* 58: 1 = valid, 2 = errors detected */
    u16 s_errors;            /* 60: behaviour on error */
    u16 s_minor_rev_level;   /* 62 */
    u32 s_lastcheck;         /* 64 */
    u32 s_checkinterval;     /* 68 */
    u32 s_creator_os;        /* 72: 0 = Linux */
    u32 s_rev_level;         /* 76: 0 = static, 1 = dynamic */
    u16 s_def_resuid;        /* 80 */
    u16 s_def_resgid;        /* 82 */
    u32 s_first_ino;         /* 84: first non-reserved inode (11) */
    u16 s_inode_size;        /* 88: 128 on rev 0, 256 with mke2fs defaults */
    u16 s_block_group_nr;    /* 90 */
    u32 s_feature_compat;    /* 92 */
    u32 s_feature_incompat;  /* 96 */
    u32 s_feature_ro_compat; /* 100 */
    u8  s_uuid[16];          /* 104 */
    char s_volume_name[16];  /* 120 */
    char s_last_mounted[64]; /* 136 */
    u32 s_algo_bitmap;       /* 200 */
    u8  s_pad[1024 - 204];
} __attribute__((packed));
LNXRM_STATIC_ASSERT(sizeof(struct ext2_super_block) == 1024, "ext2 superblock");

struct ext2_group_desc {
    u32 bg_block_bitmap;      /*  0: absolute block number */
    u32 bg_inode_bitmap;      /*  4 */
    u32 bg_inode_table;       /*  8 */
    u16 bg_free_blocks_count; /* 12 */
    u16 bg_free_inodes_count; /* 14 */
    u16 bg_used_dirs_count;   /* 16 */
    u16 bg_pad;               /* 18 */
    u32 bg_reserved[3];       /* 20 */
} __attribute__((packed));
LNXRM_STATIC_ASSERT(sizeof(struct ext2_group_desc) == 32, "ext2 group descriptor");

struct ext2_inode {
    u16 i_mode;         /*  0 */
    u16 i_uid;          /*  2 */
    u32 i_size;         /*  4: bytes (i_dir_acl is the high half for files
                                * rev >= 1 with LARGE_FILE -- not used) */
    u32 i_atime;        /*  8 */
    u32 i_ctime;        /* 12 */
    u32 i_mtime;        /* 16 */
    u32 i_dtime;        /* 20: deletion time, 0 while alive */
    u16 i_gid;          /* 24 */
    u16 i_links_count;  /* 26 */
    u32 i_blocks;       /* 28: allocated bytes / 512, INDIRECT BLOCKS COUNTED */
    u32 i_flags;        /* 32 */
    u32 i_osd1;         /* 36 */
    u32 i_block[15];    /* 40: 12 direct, [12] single, [13] double, [14] triple */
    u32 i_generation;   /* 100 */
    u32 i_file_acl;     /* 104 */
    u32 i_dir_acl;      /* 108 */
    u32 i_faddr;        /* 112 */
    u8  i_osd2[12];     /* 116 */
} __attribute__((packed));
LNXRM_STATIC_ASSERT(sizeof(struct ext2_inode) == 128, "ext2 inode");

struct ext2_dirent {
    u32 inode;     /*  0: 0 = the slot is free */
    u16 rec_len;   /*  4: >= 8 and 4-byte aligned, always */
    u8  name_len;  /*  6 */
    u8  file_type; /*  7 */
    char name[256];/*  8 */
} __attribute__((packed));


#define EXT2_INO_STRIPES 64

#define EXT2_ITABLE_STRIPES 64

struct ext2_mount {
    struct blkdev *dev;
    /* geometry, copied out of the superblock at mount */
    u32 blocks_count;
    u32 inodes_count;
    u32 first_data_block;
    u32 blocks_per_group;
    u32 inodes_per_group;
    u32 block_size;      /* bytes: 1024 << s_log_block_size */
    u32 sectors_per_block; /* block_size / 512 */
    u32 inode_size;      /* bytes: 128 on rev 0 */
    u32 first_ino;       /* first allocatable inode */
    u32 groups;          /* ceil((blocks_count - first_data_block) / bpg) */
    u32 free_blocks;
    u32 free_inodes;
    struct ext2_group_desc *gd; /* `groups` descriptors, loaded at mount */
    bool space_dirty;

    struct mutex *ino_locks; /* EXT2_INO_STRIPES */
    struct mutex *itable_locks; /* EXT2_ITABLE_STRIPES */
    struct mutex *grp_locks; /* one per block group */
    spinlock_t gd_lock;
    struct mutex ns_lock;
    u32 gd_gen;              /* bumped on every counter change, under gd_lock */
};

#define EXT2_LOCK_MAX 4
struct ext2_lock_set {
    struct mutex *m[EXT2_LOCK_MAX];
    int n;
};

void ext2_lock_inodes(struct ext2_mount *fs, const u32 *inos, int n,
                      struct ext2_lock_set *set);
void ext2_lock_inode_add(struct ext2_mount *fs, u32 ino, struct ext2_lock_set *set);
void ext2_unlock_inodes(struct ext2_lock_set *set);

void ext2_gd_account(struct ext2_mount *fs, u32 g, int dblk, int dino, int ddir);

static inline struct mutex *ext2_group_mutex(struct ext2_mount *fs, u32 g)
{ return &fs->grp_locks[g]; }

/* Serialise the read-modify-write of one inode-table block. */
static inline struct mutex *ext2_itable_mutex(struct ext2_mount *fs, u32 blk)
{ return &fs->itable_locks[blk % EXT2_ITABLE_STRIPES]; }

extern struct fs_ops ext2_ops;
void *ext2_mount(struct blkdev *dev);

extern void *ext2_priv;

struct ext2_node {
    u32 ino;
    u8 is_dir;
};

/* ---- block/block.c: data blocks */

int ext2_read_data_block(struct ext2_mount *fs, u32 blk, void *buf);
int ext2_write_data_block(struct ext2_mount *fs, u32 blk, const void *buf);

int ext2_bmap(struct ext2_mount *fs, const struct ext2_inode *in, u32 lblk, u32 *pblk);
int ext2_bmap_alloc(struct ext2_mount *fs, struct ext2_inode *in, u32 lblk, u32 *pblk);

int ext2_truncate_blocks(struct ext2_mount *fs, struct ext2_inode *in, u32 keep_lblk);

int ext2_block_alloc(struct ext2_mount *fs, u32 *out);
void ext2_block_free(struct ext2_mount *fs, u32 blk);


int ext2_read_inode(struct ext2_mount *fs, u32 ino, struct ext2_inode *out);
int ext2_write_inode(struct ext2_mount *fs, u32 ino, const struct ext2_inode *in);

int ext2_inode_alloc(struct ext2_mount *fs, u32 *ino);
void ext2_inode_free(struct ext2_mount *fs, u32 ino);

void ext2_sync_space(struct ext2_mount *fs);

#endif /* LNXRM_EXT2_H */
