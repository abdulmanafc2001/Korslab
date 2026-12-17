/*
 * Multi-disk storage pool and thin volumes (spec Sections 3, 4.1 and 11): the Phase 1
 * core engine.
 *
 * The engine is synchronous and has exactly one owner thread. It runs on any
 * struct nvx_blkdev: the crash simulator in tests, a file or block device in the
 * daemon (see bdev_nvxvol, which gives it a dedicated thread).
 *
 * Disks: a pool starts on one Tier 0 disk (journal, checkpoints, and data slabs).
 * nvx_pool_add_disk formats further disks (NVMe, SSD or HDD) into the pool; each adds
 * 4 MB extent slots. The checkpoint header carries the member table (disk uuid, id,
 * tier, slot range), so adding a disk is one checkpoint: a crash before it leaves the
 * old table and the half-added disk is ignored. Open takes the members in any order and
 * fails with -ENODEV if one is missing, unless nvx_pool_opts.allow_missing asks for a
 * degraded open (below).
 *
 * Degraded open: a missing data disk (never the Tier 0 disk or the metadata mirror)
 * stays in the member table without a device. Volumes whose data is elsewhere work as
 * usual. Reads of an extent whose data (or whose parent's data) is on the missing disk
 * fail with -EIO, and so do writes and TRIMs that touch one, before anything changes.
 * New extents never go there. Grains on it that recovery should have rescanned are
 * carried by every checkpoint, so the open that finds the disk again rescans them;
 * opened again with every member, the pool is whole. Draining a missing disk fails with
 * -ENODEV (replacing a dead disk is Phase 2 M4.5d).
 *
 * Metadata mirror (spec 3.4): nvx_pool_add_mirror makes a second Tier 0 disk hold a
 * copy of the journal ring and of both checkpoint slots. Writes go to both and are
 * acknowledged only when both are flushed. A checkpoint commits when its header is
 * durable on either disk (the image is flushed on both first). Open takes the newest
 * intact checkpoint copy and the longest valid journal copy, so a torn, corrupt or
 * unreadable block on one disk's metadata is survived and rewritten by the next
 * checkpoint. Losing a whole member is still -ENODEV: its data slabs are not mirrored.
 *
 * Placement: each new extent goes to the disk with the largest free fraction among the
 * volume's preferred tier (NVX_TIER_ANY: all disks), falling back to any disk when that
 * tier is full. Equal disks therefore alternate, which spreads a volume's extents (and
 * its I/O) over all of them.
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
 *             That flush waits for the next nvx_vol_flush (or checkpoint, or 4,096
 *             pending grains): one flush covers every first write since the last one.
 *             A grain whose OWN record is not yet durable reads as before after a power
 *             cut, which is allowed: nothing written since the last flush was promised.
 *   Overwrite of an owned grain  The first overwrite of a grain in each checkpoint
 *             epoch journals a DIRTY mark and makes it durable before the data write.
 *             Recovery re-reads every dirty grain and recomputes its block CRCs.
 *             The first 2,048 marks of an epoch (nvx_pool_opts.dirty_extent_max) cover
 *             the whole extent, so the rest of its grains need no record and no flush.
 *             A checkpoint carries the grains written in place during the epoch it
 *             closes (at most nvx_pool_opts.carry_max_grains) in its image: they stay
 *             dirty, so a grain overwritten again and again needs one DIRTY record, not
 *             one per epoch. Recovery rescans them too.
 *
 * Spec fix: 3.5 writes the CRC intent and the data in parallel and treats a block that
 * matches neither old_crc nor new_crc as corrupt. A volatile cache can persist the data
 * and lose the intent, so recovery would never look at that block and later reads would
 * fail with a false CRC error. The DIRTY mark (the spec's write-intent bitmap, 5.6,
 * applied locally) closes that gap at the cost of one journal write per grain that is not already carried.
 *
 * Reads verify every block against its BIR CRC and return -EIO on mismatch.
 *
 * Snapshots and clones (spec 4.2, 4.3): a snapshot is a read-only volume whose map is a
 * copy of the source's map at that moment; every extent it references gains a refcount
 * (eager, not the spec's lazy per-leaf increment: one checkpoint, O(mapped extents)).
 * A clone is a writable volume made the same way from a snapshot. A write to an extent
 * with refcount > 1 first allocates a child extent (parent = the shared one, no grains)
 * and remaps the volume to it (one journal record); the child's grains are then filled
 * by the normal first-write rule, merging the parent's data for partial writes (a 4 KB
 * write copies 64 KB, not 4 MB). Unowned grains read through the parent chain.
 *
 * Flattening keeps chains short: before a copy-on-write whose parent would be more than
 * NVX_COW_MAX_DEPTH hops from data, and when a child owns 75% of its grains, the
 * remaining grains are copied into the extent (first-write rule: data, flush, OWN
 * records) and then an UNPARENT record drops the parent reference. Both run inline on
 * the write path (bounded: at most 63 grains, once per extent). nvx_pool_flatten_step
 * does the same in the background for children whose parent no one else uses any more
 * (its snapshot was deleted): flattening frees the parent's space.
 *
 * TRIM / UNMAP (spec 4.5): nvx_vol_unmap makes a range read as zeroes. A whole extent of
 * a thin volume is unmapped (UNMAP record; its space returns to the pool at the next
 * checkpoint, or is kept by the snapshots that share it). Whole grains stop being owned
 * (ZERO record; with a parent they are marked zeroed so reads stop there), and a thin
 * extent left with nothing is unmapped too. Partial grains at the ends are written as
 * zeroes. Shared extents are copied on write first, so snapshots keep their data. The
 * records are made durable before it returns: the next write to a zeroed grain rewrites
 * its blocks in place.
 */
#ifndef NVX_POOL_H
#define NVX_POOL_H

#include "korslab/blkdev.h"
#include "korslab/format.h"

#include <stdint.h>

#define NVX_CKPT_MAGIC      0x32545043534453ull /* "SDSCPT2": v2 adds the disk table */
#define NVX_MAX_VOLUMES     1024u
#define NVX_VOL_NAME_MAX    63u

enum {
	NVX_IO_FUA = 1u << 0,
};

#define NVX_TIER_ANY 0xffu   /* volume tier preference: no preference */

struct nvx_pool;

struct nvx_pool_opts {
	/* Checkpoint when the journal epoch uses this many blocks (0 = half the ring). */
	uint64_t ckpt_journal_blocks;
	/*
	 * Most grains a checkpoint carries as dirty into the next epoch (0 = 16,384: 1 GiB
	 * that recovery may have to rescan). Grains beyond it need a DIRTY record again.
	 */
	uint32_t carry_max_grains;
	/*
	 * Most whole-extent DIRTY marks per epoch (0 = 2,048: 8 GiB of owned grains that
	 * recovery may have to rescan; NVX_DIRTY_EXTENT_NONE = mark single grains only).
	 * Past it, each grain needs its own DIRTY record.
	 */
	uint32_t dirty_extent_max;
	/*
	 * Degraded open: a missing data disk is not an error (see above). The Tier 0 disk and
	 * the metadata mirror must still be present (-ENODEV).
	 */
	uint8_t allow_missing;
};
#define NVX_DIRTY_EXTENT_NONE 0xffffffffu

struct nvx_recovery_stats {
	uint64_t checkpoint_generation;
	uint64_t journal_blocks, journal_records;
	int journal_stop_reason;
	uint64_t grains_rescanned;
	uint64_t ms;
	uint32_t disks;            /* members opened */
	uint32_t disks_ignored;    /* devices passed in that are not members (e.g. an add that crashed) */
	uint16_t missing_disk_id;  /* with -ENODEV (or a degraded open): the (first) member not passed in */
	uint32_t disks_missing;    /* degraded open: members opened without a device */
	uint32_t disks_failed;     /* persisted failed members opened without a device */
	uint64_t grains_stale;     /* degraded open: grains to rescan once the missing member is back */
	uint32_t meta_copies;      /* metadata members: 1, or 2 with a mirror */
	uint16_t checkpoint_disk_id; /* member whose checkpoint image was loaded */
	uint16_t journal_disk_id;  /* member whose journal ring was replayed */
	uint32_t meta_fallbacks;   /* checkpoint copies skipped because their image was bad */
};

struct nvx_pool_stats {
	uint64_t generation;
	uint32_t volumes;
	uint32_t extents_total, extents_used;
	uint32_t slabs_total, slabs_used;
	uint64_t checkpoints;
	uint64_t journal_records, journal_block_writes, journal_used_blocks, journal_ring_blocks;
	uint64_t dirty_marks, grain_first_writes;
	uint64_t dirty_extent_marks; /* DIRTY marks that covered a whole extent */
	uint64_t reads, writes, flushes, crc_errors;
	uint32_t disks;
	uint64_t tier_fallbacks;   /* extents placed outside the volume's preferred tier */
	uint64_t cow_extents;      /* child extents allocated by copy-on-write */
	uint64_t cow_grain_copies; /* partial first writes that merged a parent's grain */
	uint64_t grain_zero_fills; /* partial first writes to fresh grains: rest zeroed, not written */
	uint64_t flattens, flatten_grains;
	uint64_t restores;             /* nvx_vol_restore calls that succeeded */
	uint64_t extents_moved;        /* extents moved to another disk (drain) */
	uint64_t grows;                /* nvx_vol_grow calls that succeeded */
	uint64_t unmaps;               /* nvx_vol_unmap calls */
	uint64_t unmap_grains;         /* owned grains given up by TRIM */
	uint64_t unmap_extents;        /* extents a volume stopped mapping (TRIM) */
	uint64_t unmap_partial;        /* partial grains TRIM wrote as zeroes */
	uint64_t bg_flattens;          /* flattens done by nvx_pool_flatten_step */
	uint32_t flatten_pending;      /* extents the background flattener would flatten */
	uint32_t disks_missing;        /* degraded open: members without a device */
	uint32_t disks_failed;         /* members marked failed (no I/O until replaced) */
};

struct nvx_disk_info {
	uint16_t disk_id;
	uint8_t media_tier;        /* enum nvx_media_tier */
	uint8_t tier0;             /* holds the journal and checkpoints */
	uint8_t meta_mirror;       /* tier0 and the second copy (not member 0) */
	uint8_t disk_uuid[16];
	char label[64];
	uint32_t slabs_total, slabs_used;
	uint32_t extents_total, extents_used;
	uint64_t read_ios, write_ios, flushes;
	const struct nvx_blkdev *dev;   /* the device given to open / add_disk for this member; NULL once removed */
	uint8_t draining;          /* nvx_pool_drain_disk: no new extents, data being moved off */
	uint8_t removed;           /* nvx_pool_remove_disk: no device; its ids live on elsewhere */
	uint8_t missing;           /* degraded open: not passed in; its data cannot be read */
	uint8_t failed;            /* I/O error or health check: no I/O until replaced */
	uint32_t data_extents;     /* extents whose data is on this disk (0: drained) */
};

struct nvx_vol_info {
	uint64_t id;
	char name[NVX_VOL_NAME_MAX + 1];
	uint64_t size_blocks;
	uint64_t mapped_extents;
	uint8_t tier;              /* preferred media tier or NVX_TIER_ANY */
	uint8_t snapshot;          /* read-only point-in-time copy */
	uint8_t thick;             /* all extents were allocated when it was created */
	uint64_t origin_id;        /* snapshot: its source volume; clone: its snapshot; else 0 */
	uint64_t shared_extents;   /* mapped extents also used by another volume or as a parent */
};

/* Initialise an empty pool on a formatted Tier 0 disk (writes checkpoint 1). */
int nvx_pool_create(struct nvx_blkdev *dev);

/*
 * Mount every device, read the checkpoint headers of every Tier 0 disk (primary and
 * metadata mirror), load the newest checkpoint whose image is intact (at equal
 * generation the primary's copy first), match its member table to the devices (any
 * order), replay the longest valid copy of the journal, write a fresh checkpoint (which
 * rewrites both metadata copies, repairing a damaged one).
 * Errors: -ENOENT no pool, -ENODEV a member is missing (rs->missing_disk_id; see
 * allow_missing), -EINVAL
 * devices from different pools, -EMEDIUMTYPE no Tier 0 disk, -EUCLEAN corrupt metadata
 * (every copy).
 */
int nvx_pool_open(struct nvx_blkdev *const *devs, uint32_t ndevs, const struct nvx_pool_opts *opts,
		  struct nvx_pool **out, struct nvx_recovery_stats *rs);

/*
 * Format dev as a data disk of this pool (destroys its contents) and add it: writes a
 * checkpoint. dev must stay valid while the pool is open. Not inside a batch.
 * -EBUSY dev is already a member, -E2BIG member limit, -ENOSPC disk too small or the
 * metadata area cannot hold the larger extent table.
 */
int nvx_pool_add_disk(struct nvx_pool *p, struct nvx_blkdev *dev, uint8_t media_tier, const char *label,
		      uint16_t *disk_id);
/*
 * Like nvx_pool_add_disk, but the new disk also becomes the metadata mirror (spec 3.4:
 * Tier 0 metadata "mirrored on 2 Tier 0 disks when available"): it gets a journal ring
 * and metadata area the size of the primary's, and from the checkpoint written here on
 * every journal block and checkpoint goes to both disks. Its remaining space holds data
 * slabs like any member. -EEXIST the pool already has a mirror, -EINVAL the disk cannot
 * hold the primary's journal and metadata area.
 */
int nvx_pool_add_mirror(struct nvx_pool *p, struct nvx_blkdev *dev, uint8_t media_tier, const char *label,
			uint16_t *disk_id);
/* Fills up to max entries (member order, Tier 0 first, removed members included); returns the number of members. */
int nvx_pool_list_disks(const struct nvx_pool *p, struct nvx_disk_info *out, int max);

/*
 * Disk drain and removal (spec 11.1 applied to evacuation; Phase 2 M4.5c).
 *
 * nvx_pool_drain_disk stops new extents on a member and marks it draining (durable:
 * checkpoint). nvx_pool_drain_step then moves the data of up to `max` extents off it,
 * one at a time, while volumes stay online; call it between I/O batches on the owner
 * thread until nvx_pool_drain_pending is 0. An extent keeps its id: only its ETT
 * location changes, so volume maps, snapshots and clones are untouched. Each move:
 * copy the owned grains (verified against the source BIR) to a free slot of another
 * disk of the same tier (or back to the extent's own slot), flush that disk, journal a
 * MOVE record and flush the journal; only then do reads and writes go to the copy. A
 * crash before the record leaves the extent where it was; after it, recovery replays the
 * move and rescans the copied grains. Destination: the extent's home disk if it is not
 * draining, else the same-tier disk with the most free space, else (any_tier) any disk.
 *
 * -ENOENT no such member (or removed), -EBUSY the Tier 0 disk or the metadata mirror
 * (they hold the journal and checkpoints), -ENOSPC the other disks of its tier (any
 * tier with any_tier) cannot hold its data. Draining again is a no-op.
 * nvx_pool_undrain_disk cancels: extents already moved stay where they are.
 *
 * nvx_pool_remove_disk drops a drained member (-EINVAL not draining, -EBUSY data left):
 * one checkpoint, after which the pool no longer needs the device and never touches it
 * again (the caller may close and wipe it). The member keeps its place and its slot
 * range in the table (extents that lived there keep their ids), so it still counts
 * towards NVX_POOL_MAX_DISKS.
 */
int nvx_pool_drain_disk(struct nvx_pool *p, uint16_t disk_id, int any_tier);
int nvx_pool_undrain_disk(struct nvx_pool *p, uint16_t disk_id);
/* Extents still to move off draining members. */
uint32_t nvx_pool_drain_pending(const struct nvx_pool *p);
/* Moves up to max extents (*moved). Not inside a batch. -ENOSPC no destination left, -EIO a source block failed its CRC. */
int nvx_pool_drain_step(struct nvx_pool *p, uint32_t max, uint32_t *moved);
int nvx_pool_remove_disk(struct nvx_pool *p, uint16_t disk_id);

/*
 * Failed disks (Phase 2 M4.5d). A member that hits an I/O or CRC error on the data path
 * is marked failed: the pool stops all I/O to it and never allocates there, but keeps
 * its slots and the extents that map to them. The failure is persisted by the next
 * checkpoint (nvx_pool_failure_dirty reports an auto-detected failure not yet
 * checkpointed); a failed Tier 0 disk or metadata mirror fails the whole pool (-EIO).
 *
 * nvx_pool_mark_disk_failed marks a member explicitly (health check / RPC) and writes a
 * checkpoint. Reopening a pool with a persisted failed member opens degraded: the member
 * is absent, its extents read/write -EIO, and no device matching its old uuid is used.
 *
 * nvx_pool_replace_disk formats dev into the failed (or missing) member's slot: same
 * disk_id, pool UUID, tier, extent-slot geometry and base slot, a fresh disk UUID, and
 * the state flags cleared. dev must be at least as large as the old disk; its data
 * region keeps the old geometry so extent ids stay valid. The new member starts empty:
 * extents mapped to it still hold their ids but their data is gone until the higher
 * layer rebuilds the member (the whole PG member). Durable on return (checkpoint).
 * Errors: -ENOENT no such member, -EINVAL not failed/missing or not a data member,
 * -EBUSY a metadata member or dev is already a member, -ENOSPC device too small.
 */
int nvx_pool_mark_disk_failed(struct nvx_pool *p, uint16_t disk_id);
int nvx_pool_failure_dirty(const struct nvx_pool *p);
int nvx_pool_replace_disk(struct nvx_pool *p, uint16_t disk_id, struct nvx_blkdev *dev, const char *label);

/*
 * Background flattening: flattens up to max extents (*done), between I/O batches on the
 * owner thread (not inside a batch: -EINVAL). Each one copies the grains it still reads
 * from its parent chain (first-write rule), then drops the parent. -EIO a parent block
 * failed its CRC (the scan goes on past it next time).
 */
int nvx_pool_flatten_step(struct nvx_pool *p, uint32_t max, uint32_t *done);
/* Extents the background flattener would flatten now (a scan of the extent table). */
uint32_t nvx_pool_flatten_pending(const struct nvx_pool *p);

/* Checkpoint (unless failed) and free. The device is not closed. */
int nvx_pool_close(struct nvx_pool *p);

/* Free without writing anything (simulated power cut in tests). */
void nvx_pool_abandon(struct nvx_pool *p);

int nvx_pool_checkpoint(struct nvx_pool *p);
void nvx_pool_get_stats(const struct nvx_pool *p, struct nvx_pool_stats *st);
void nvx_pool_get_uuid(const struct nvx_pool *p, uint8_t uuid[16]);

/* Volumes. size is rounded up to a whole number of 4 KB blocks. */
int nvx_vol_create(struct nvx_pool *p, const char *name, uint64_t size_bytes, uint64_t *vol_id);
/* With a preferred media tier (enum nvx_media_tier or NVX_TIER_ANY). */
int nvx_vol_create_tier(struct nvx_pool *p, const char *name, uint64_t size_bytes, uint8_t tier, uint64_t *vol_id);
/*
 * Extended create: with thick != 0 every extent covering the volume's logical size is
 * allocated at creation (spec 4.1), so the pool reserves the space up front; the volume
 * still reads as zeroes until written. -ENOSPC leaves no volume behind.
 */
int nvx_vol_create_ex(struct nvx_pool *p, const char *name, uint64_t size_bytes, uint8_t tier, int thick,
		      uint64_t *vol_id);
/* Deleting a volume or snapshot never affects the others: shared extents stay until unused. */
int nvx_vol_delete(struct nvx_pool *p, uint64_t vol_id);
/*
 * Grow a volume online (spec 4.4). size_bytes must be larger than the current size
 * (shrink is not supported online); snapshots cannot grow. A thick volume reserves the
 * newly covered extents (-ENOSPC, unchanged, if the pool cannot). The grown range reads
 * as zeroes. Durable on return (checkpoint). *new_size_blocks (may be NULL) gets the
 * new size. A grown volume can no longer be restored from an older, smaller snapshot.
 */
int nvx_vol_grow(struct nvx_pool *p, uint64_t vol_id, uint64_t size_bytes, uint64_t *new_size_blocks);
/*
 * Read-only point-in-time copy of a volume (not of a snapshot: -EINVAL). Writes a
 * checkpoint, so it is durable on return and holds everything acknowledged before it.
 * Writes to a snapshot fail with -EROFS.
 */
int nvx_vol_snapshot(struct nvx_pool *p, uint64_t vol_id, const char *name, uint64_t *snap_id);
/* Writable volume that starts as a copy of a snapshot (-EINVAL if src is not one). */
int nvx_vol_clone(struct nvx_pool *p, uint64_t snap_id, const char *name, uint64_t *clone_id);
/*
 * Roll volume vol_id back to snapshot snap_id (any snapshot of the same size, e.g. one of
 * the volume itself or of its origin). Durable on return (checkpoint). The snapshot and
 * every other volume are unchanged; data only the volume held is freed. -EINVAL if vol_id
 * is a snapshot, snap_id is not one, or the sizes differ. The caller stops I/O to the
 * volume first: its contents change at once, under any cache a host may hold.
 */
int nvx_vol_restore(struct nvx_pool *p, uint64_t vol_id, uint64_t snap_id);
int nvx_vol_find(struct nvx_pool *p, const char *name, uint64_t *vol_id);
/* Fills up to max entries; returns the number of volumes. */
int nvx_vol_list(struct nvx_pool *p, struct nvx_vol_info *out, int max);
int nvx_vol_info(struct nvx_pool *p, uint64_t vol_id, struct nvx_vol_info *out);

/* I/O in 4 KB blocks. Unwritten blocks read as zeroes. */
int nvx_vol_read(struct nvx_pool *p, uint64_t vol_id, uint64_t lba, uint32_t nblocks, void *buf);
int nvx_vol_write(struct nvx_pool *p, uint64_t vol_id, uint64_t lba, uint32_t nblocks, const void *buf,
		  unsigned flags);
/* Everything acknowledged before this call is durable when it returns 0. */
int nvx_vol_flush(struct nvx_pool *p);
/*
 * TRIM (spec 4.5, see above): [lba, lba + nblocks) reads as zeroes afterwards; whole
 * unused extents of a thin volume go back to the pool. -EROFS on a snapshot.
 */
int nvx_vol_unmap(struct nvx_pool *p, uint64_t vol_id, uint64_t lba, uint32_t nblocks);

/*
 * Parallel reads. nvx_vol_read_plan resolves a read on the owner thread into disk
 * segments (blocks that read as zeroes are cleared in buf at once); nvx_read_seg_run then
 * reads and verifies one segment, on any thread. Segments stay valid until the owner calls
 * anything else on the pool: run them all, then hand each result to nvx_pool_read_done on
 * the owner thread. nvx_vol_read is plan + run in one call.
 */
struct nvx_read_seg {
	struct nvx_blkdev *dev;
	uint64_t phys;          /* first block on dev */
	uint32_t n;             /* blocks */
	const uint32_t *crc;    /* expected CRC32C of each block */
	void *buf;
	uint16_t disk_id;       /* pool member the segment lives on (for failure accounting) */
};
/* Upper bound of the segments of a read of nblocks blocks. */
#define NVX_READ_SEGS_MAX(nblocks) ((nblocks) / 16u + 2u)
/* Appends to segs[*nsegs..max); -ENOSPC when max is too small. */
int nvx_vol_read_plan(struct nvx_pool *p, uint64_t vol_id, uint64_t lba, uint32_t nblocks, void *buf,
		      struct nvx_read_seg *segs, uint32_t max, uint32_t *nsegs);
/* Thread-safe. -EBADMSG: a block does not match its CRC. */
int nvx_read_seg_run(const struct nvx_read_seg *s);
/* Owner thread: counts CRC errors; returns the error to give the client (0, -EIO, ...). */
int nvx_pool_read_done(struct nvx_pool *p, int rc);

/*
 * Group commit for a server that has many requests at once (bdev_nvxvol worker):
 *
 *   nvx_pool_batch_begin(p);
 *   for each queued write: nvx_vol_prepare_write(...)   allocate + DIRTY marks
 *   nvx_pool_sync_marks(p);                             one journal flush for all marks
 *   run the requests in order (reads, writes, flushes)
 *   nvx_pool_batch_end(p);                              end of the batch
 *
 * Without a batch every write does this on its own. A write acknowledged inside a batch
 * is durable after the next nvx_vol_flush, as always.
 */
void nvx_pool_batch_begin(struct nvx_pool *p);
int nvx_pool_batch_end(struct nvx_pool *p);
int nvx_vol_prepare_write(struct nvx_pool *p, uint64_t vol_id, uint64_t lba, uint32_t nblocks);
int nvx_pool_sync_marks(struct nvx_pool *p);

/*
 * Structural self-check (tests): maps reference valid extents, no extent mapped twice
 * by one volume, every refcount equals its map + child references (no leaks), parent
 * chains are at most NVX_COW_MAX_DEPTH long, every extent's disk and HOME location
 * match its slot.
 */
int nvx_pool_check(struct nvx_pool *p);

#endif
