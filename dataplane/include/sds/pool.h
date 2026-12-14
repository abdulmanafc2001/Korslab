/*
 * Single-disk storage pool and thin volumes (spec Sections 3 and 4.1): the Phase 1
 * core engine.
 *
 * The engine is synchronous and has exactly one owner thread. It runs on any
 * struct sds_blkdev: the crash simulator in tests, a file or block device in the
 * daemon (see bdev_sdsvol, which gives it a dedicated thread).
 *
 * Crash consistency (spec 3.5, with the changes described in journal.h and below):
 *
 *   Metadata  Extent allocations, volume-map updates and grain ownership are redo
 *             records in the intent journal. Volume create/delete write a checkpoint.
 *   Checkpoint  Flush, write changed BIR pages and a full image (ETT, volume table,
 *             B+ tree pages) to the inactive slot, flush, write its header, flush.
 *             The journal then starts a new epoch.
 *   First write to a 64 KB grain  The whole grain (new data merged with zeroes) is
 *             written and flushed before its OWN record is journaled, so a recovered
 *             OWN record always points at real data, never at a previous owner's blocks.
 *             One flush covers all first writes of a request (or of a batch).
 *   Overwrite of an owned grain  The first overwrite of a grain in each checkpoint
 *             epoch journals a DIRTY mark and makes it durable before the data write.
 *             Recovery re-reads every dirty grain and recomputes its block CRCs.
 *
 * Spec fix: 3.5 writes the CRC intent and the data in parallel and treats a block that
 * matches neither old_crc nor new_crc as corrupt. A volatile cache can persist the data
 * and lose the intent, so recovery would never look at that block and later reads would
 * fail with a false CRC error. The DIRTY mark (the spec's write-intent bitmap, 5.6,
 * applied locally) closes that gap at the cost of one journal write per grain per epoch.
 *
 * Reads verify every block against its BIR CRC and return -EIO on mismatch.
 */
#ifndef SDS_POOL_H
#define SDS_POOL_H

#include "sds/blkdev.h"
#include "sds/format.h"

#include <stdint.h>

#define SDS_CKPT_MAGIC      0x31545043534453ull /* "SDSCPT1" */
#define SDS_MAX_VOLUMES     1024u
#define SDS_VOL_NAME_MAX    63u

enum {
	SDS_IO_FUA = 1u << 0,
};

struct sds_pool;

struct sds_pool_opts {
	/* Checkpoint when the journal epoch uses this many blocks (0 = half the ring). */
	uint64_t ckpt_journal_blocks;
};

struct sds_recovery_stats {
	uint64_t checkpoint_generation;
	uint64_t journal_blocks, journal_records;
	int journal_stop_reason;
	uint64_t grains_rescanned;
	uint64_t ms;
};

struct sds_pool_stats {
	uint64_t generation;
	uint32_t volumes;
	uint32_t extents_total, extents_used;
	uint32_t slabs_total, slabs_used;
	uint64_t checkpoints;
	uint64_t journal_records, journal_block_writes, journal_used_blocks, journal_ring_blocks;
	uint64_t dirty_marks, grain_first_writes;
	uint64_t reads, writes, flushes, crc_errors;
};

struct sds_vol_info {
	uint64_t id;
	char name[SDS_VOL_NAME_MAX + 1];
	uint64_t size_blocks;
	uint64_t mapped_extents;
};

/* Initialise an empty pool on a formatted Tier 0 disk (writes checkpoint 1). */
int sds_pool_create(struct sds_blkdev *dev);

/* Mount, load the newest checkpoint, replay the journal, write a fresh checkpoint. */
int sds_pool_open(struct sds_blkdev *dev, const struct sds_pool_opts *opts, struct sds_pool **out,
		  struct sds_recovery_stats *rs);

/* Checkpoint (unless failed) and free. The device is not closed. */
int sds_pool_close(struct sds_pool *p);

/* Free without writing anything (simulated power cut in tests). */
void sds_pool_abandon(struct sds_pool *p);

int sds_pool_checkpoint(struct sds_pool *p);
void sds_pool_get_stats(const struct sds_pool *p, struct sds_pool_stats *st);
void sds_pool_get_uuid(const struct sds_pool *p, uint8_t uuid[16]);

/* Volumes. size is rounded up to a whole number of 4 KB blocks. */
int sds_vol_create(struct sds_pool *p, const char *name, uint64_t size_bytes, uint64_t *vol_id);
int sds_vol_delete(struct sds_pool *p, uint64_t vol_id);
int sds_vol_find(struct sds_pool *p, const char *name, uint64_t *vol_id);
/* Fills up to max entries; returns the number of volumes. */
int sds_vol_list(struct sds_pool *p, struct sds_vol_info *out, int max);
int sds_vol_info(struct sds_pool *p, uint64_t vol_id, struct sds_vol_info *out);

/* I/O in 4 KB blocks. Unwritten blocks read as zeroes. */
int sds_vol_read(struct sds_pool *p, uint64_t vol_id, uint64_t lba, uint32_t nblocks, void *buf);
int sds_vol_write(struct sds_pool *p, uint64_t vol_id, uint64_t lba, uint32_t nblocks, const void *buf,
		  unsigned flags);
/* Everything acknowledged before this call is durable when it returns 0. */
int sds_vol_flush(struct sds_pool *p);

/*
 * Group commit for a server that has many requests at once (bdev_sdsvol worker):
 *
 *   sds_pool_batch_begin(p);
 *   for each queued write: sds_vol_prepare_write(...)   allocate + DIRTY marks
 *   sds_pool_sync_marks(p);                             one journal flush for all marks
 *   run the requests in order (reads, writes, flushes)
 *   sds_pool_batch_end(p);                              one flush, then OWN records
 *
 * Without a batch every write does this on its own. A write acknowledged inside a batch
 * is durable after the next sds_vol_flush, as always.
 */
void sds_pool_batch_begin(struct sds_pool *p);
int sds_pool_batch_end(struct sds_pool *p);
int sds_vol_prepare_write(struct sds_pool *p, uint64_t vol_id, uint64_t lba, uint32_t nblocks);
int sds_pool_sync_marks(struct sds_pool *p);

/* Structural self-check (tests): maps reference valid extents, no extent mapped twice. */
int sds_pool_check(struct sds_pool *p);

#endif
