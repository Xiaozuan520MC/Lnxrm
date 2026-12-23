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

/* Block layer: MBR partition parsing and sector cache. */
#pragma once
#include <types.h>
#include <sys/vfs.h>

#ifdef __cplusplus
extern "C" {
#endif


struct mbr_entry {
    u8 status;         /* 0x80 = active/bootable */
    u8 chs_first[3];   /* CHS of first sector */
    u8 type;           /* partition type */
    u8 chs_last[3];    /* CHS of last sector */
    u32 lba_first;     /* LBA of first sector */
    u32 sectors_count; /* number of sectors */
} __attribute__((packed));

#define MBR_SIGNATURE              0xAA55
#define MBR_PARTITION_TABLE_OFFSET 446
#define MBR_PARTITION_ENTRY_SIZE   16

#define PART_TYPE_NONE       0x00
#define PART_TYPE_FAT12      0x01
#define PART_TYPE_FAT16_SM   0x04 /* <32MB */
#define PART_TYPE_EXTENDED   0x05
#define PART_TYPE_FAT16      0x06
#define PART_TYPE_FAT32      0x0B
#define PART_TYPE_FAT32_LBA  0x0C
#define PART_TYPE_FAT16_LBA  0x0E
#define PART_TYPE_EXT_LBA    0x0F
#define PART_TYPE_LINUX      0x83 /* ext2/ext3/ext4 */
#define PART_TYPE_LINUX_SWAP 0x82
#define PART_TYPE_GPT_PROTECTIVE 0xEE /* MBR entry covering a GPT disk */

#define MBR_MAX_PARTITIONS (4 + 32)

struct mbr_info {
    struct blkdev *dev;
    u32 total_sectors;
    u8 boot_ind; /* active partition index or -1 */
    struct {
        u8 type;
        u32 lba_first;
        u32 sectors_count;
        bool is_extended;
    } parts[MBR_MAX_PARTITIONS];
    int part_count;
};

/* Parse MBR from a block device. Returns 0 on success. */
int mbr_parse(struct blkdev *dev, struct mbr_info *out);
int gpt_parse(struct blkdev *dev, struct mbr_info *out);

/* Get partition as a virtual block device (for reading partition contents) */
int mbr_get_partition(struct mbr_info *mbr, int index, struct blkdev *out_dev,
                      struct blkdev *parent);

const char *mbr_type_name(u8 type);


#define BLK_IO_READ  0x1
#define BLK_IO_WRITE 0x2

int blk_io_read(struct blkdev *dev, u64 lba, u32 count, void *buf);
int blk_io_write(struct blkdev *dev, u64 lba, u32 count, const void *buf);

void blk_inject_io(struct blkdev *dev, u64 lba, int ops);
void blk_inject_io_off(void);

#ifdef CONFIG_KTEST
struct blk_req *blk_queue_push_test(struct blkdev *dev, bool is_write, u64 lba, u32 count,
                                    void *buf);
#endif


#define CACHE_SECTOR_SIZE 512
#define CACHE_ENTRIES     64 /* Number of cached sectors */

struct cache_entry {
    u64 lba; /* Logical Block Address */
    u8 data[CACHE_SECTOR_SIZE];
    bool valid;         /* Is this entry valid? */
    bool dirty;         /* Does this entry need writeback? */
    bool busy;
    struct blkdev *dev; /* Associated block device */
    u64 stamp;
};

void blk_cache_init(void);

int blk_cache_read(struct blkdev *dev, u64 lba, void *buf);

int blk_cache_write(struct blkdev *dev, u64 lba, const void *buf);

int blk_cache_flush(struct blkdev *dev);

int blk_cache_sync_all(void);
int blk_cache_sync_all_try(void);
void blk_cache_tick(void);
void blk_cache_kick(void);

/* ---- counters, introspection and a known starting state */

struct blk_cache_stats {
    u64 hits;      /* lookup answered from a resident sector */
    u64 misses;    /* lookup that had to go to the device */
    u64 evictions; /* resident sectors dropped to make room for another */
    u64 writebacks; /* dirty sectors pushed out (eviction or flush) */
    u64 dev_reads;  /* blk_io_read transfers that reached a driver */
    u64 dev_writes; /* blk_io_write transfers that reached a driver */
};
void blk_cache_stats_get(struct blk_cache_stats *out);
void blk_cache_stats_reset(void);

int blk_cache_lookup(struct blkdev *dev, u64 lba);

#ifdef CONFIG_KTEST
bool blk_cache_lock_is_free(void);

void blk_cache_set_io_probe(void (*fn)(void));
#endif

int blk_cache_purge(struct blkdev *dev);

#ifdef __cplusplus
}
#endif
