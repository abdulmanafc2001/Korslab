/*
 * On-disk format v1 (spec Section 3.4): superblocks, region layout, format and mount.
 *
 * Every disk, in 4 KB blocks:
 *
 *   0                    primary superblock
 *   [bir]                Block Integrity Records: CRC32C per data block (4 B each)
 *   [slabmap A][slabmap B]  ping-pong copies of the slab allocation bitmap
 *   [journal]            Tier 0 only: one 256 MB intent-journal ring per reactor
 *   [meta]               Tier 0 only: ETT, BMAP, B+ tree pages, checkpoints
 *   [data]               64 MB slabs, first one aligned to 64 MB
 *   last block           backup superblock
 *
 * Superblock updates write the primary, flush, then the backup, flush. Mount takes
 * the highest valid generation and rewrites the other copy if it is stale or torn.
 * All fields are little-endian.
 */
#ifndef SDS_FORMAT_H
#define SDS_FORMAT_H

#include "sds/blkdev.h"

#include <stdint.h>

#if !defined(__BYTE_ORDER__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "on-disk format v1 assumes a little-endian host"
#endif

#define SDS_SB_MAGIC          0x314C4F4F50534453ull /* "SDSPOOL1" */
#define SDS_FORMAT_MAJOR      1
#define SDS_FORMAT_MINOR      0
#define SDS_SLAB_BLOCKS       16384u               /* 64 MB */
#define SDS_JOURNAL_RING_BLKS 65536u               /* 256 MB per reactor */
#define SDS_BITS_PER_BLOCK    (SDS_BLOCK_SIZE * 8u)
#define SDS_POOL_MAX_DISKS    32u                  /* members of one pool (Tier 0 disk included) */

enum sds_media_tier { SDS_TIER_NVME = 0, SDS_TIER_SSD = 1, SDS_TIER_HDD = 2 };

enum sds_sb_flags {
	SDS_SB_TIER0 = 1u << 0, /* holds journal + metadata regions */
};

struct sds_layout {
	uint64_t disk_blocks;
	uint64_t bir_start, bir_blocks;
	uint64_t smap_a_start, smap_b_start, smap_blocks; /* per copy: 1 header + bitmap */
	uint64_t journal_start, journal_blocks;           /* 0 if not Tier 0 */
	uint64_t meta_start, meta_blocks;                 /* 0 if not Tier 0 */
	uint64_t data_start;                              /* slab 0, 64 MB aligned */
	uint32_t nslabs;
	uint32_t reactors;
};

typedef struct __attribute__((packed)) {
	uint64_t magic;
	uint16_t format_major;
	uint16_t format_minor;
	uint32_t block_size;
	uint8_t  pool_uuid[16];
	uint8_t  disk_uuid[16];
	uint16_t disk_id;
	uint8_t  media_tier;
	uint8_t  flags;              /* enum sds_sb_flags */
	uint32_t slab_blocks;
	uint64_t generation;
	uint64_t created_unix;
	uint64_t disk_blocks;
	uint64_t bir_start, bir_blocks;
	uint64_t smap_a_start, smap_b_start, smap_blocks;
	uint64_t journal_start, journal_blocks;
	uint64_t meta_start, meta_blocks;
	uint64_t data_start;
	uint32_t nslabs;
	uint32_t reactors;
	char     label[64];
	uint8_t  reserved[SDS_BLOCK_SIZE - 236];
	uint32_t crc32c;             /* over the whole block with this field = 0 */
} sds_superblock_t;

_Static_assert(sizeof(sds_superblock_t) == SDS_BLOCK_SIZE, "superblock must be exactly 4 KB");

struct sds_format_opts {
	uint8_t pool_uuid[16];   /* all zero: generate */
	uint16_t disk_id;
	uint8_t media_tier;      /* enum sds_media_tier */
	int tier0;               /* reserve journal + metadata regions */
	uint32_t reactors;       /* journal rings (Tier 0); 0 = 1 */
	uint64_t meta_blocks;    /* Tier 0 metadata area; 0 = default */
	uint64_t ring_blocks;    /* journal ring per reactor; 0 = SDS_JOURNAL_RING_BLKS (tests use less) */
	const char *label;
};

/* Compute the region layout. -ENOSPC if the disk is too small for one slab. */
int sds_layout_compute(uint64_t disk_blocks, const struct sds_format_opts *o, struct sds_layout *l);

/* Default Tier 0 metadata area: max(1 GiB, 1% of the disk). */
uint64_t sds_default_meta_blocks(uint64_t disk_blocks);

/* Write a fresh superblock pair and empty slab maps. Destroys existing data. */
int sds_format(struct sds_blkdev *dev, const struct sds_format_opts *o, sds_superblock_t *out);

struct sds_mount_info {
	int primary_valid, backup_valid;
	int repaired;            /* 1 if a stale or torn copy was rewritten */
};

/*
 * Read and validate both superblocks, choose the newest valid one, repair the other.
 * Returns 0, -EUCLEAN (no valid superblock), -EPROTONOSUPPORT (format major
 * mismatch) or -ERANGE (device smaller than the recorded size).
 */
int sds_mount(struct sds_blkdev *dev, sds_superblock_t *sb, struct sds_mount_info *info);

/* Persist sb with generation + 1 (primary, flush, backup, flush). */
int sds_sb_update(struct sds_blkdev *dev, sds_superblock_t *sb);

/* Encode/validate helpers (exposed for tests and tools). */
void sds_sb_seal(sds_superblock_t *sb);
int sds_sb_check(const sds_superblock_t *sb);   /* 0, -EUCLEAN, -EPROTONOSUPPORT */
void sds_sb_to_layout(const sds_superblock_t *sb, struct sds_layout *l);

#endif
