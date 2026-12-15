/*
 * Pool-level Extent Translation Table (spec Section 3.2).
 *
 * One 48-byte entry per 4 MB extent slot. Every pool disk owns a contiguous range of
 * slots, in the order the disks joined the pool (the Tier 0 disk first). An extent's id
 * is its slot number + 1 (0 means "none"), and a slot's HOME location is fixed: the
 * owning disk's data_start + (slot - disk base) * 1024 blocks. Adding a disk appends
 * slots, so existing ids never change. Tiering (Phase 4) will change phys_ref/disk_id,
 * never id.
 *
 * Freed extents are not reusable until the next checkpoint (deferred free). Otherwise a
 * crash could resurrect the freeing volume (its free record lost) while its blocks were
 * already overwritten by the new owner.
 *
 * Sharing (spec 4.2): refcount = volume maps that reference the extent + child extents
 * whose parent_extent_id names it. An extent with refcount > 1 is never written except
 * to copy its own parent's data into its unowned grains (flattening), which does not
 * change what it reads as.
 */
#ifndef SDS_ETT_H
#define SDS_ETT_H

#include "sds/format.h"

#include <stdint.h>

#define SDS_EXTENT_BLOCKS  1024u  /* 4 MB */
#define SDS_GRAIN_BLOCKS   16u    /* 64 KB */
#define SDS_GRAINS_PER_EXT 64u
#define SDS_EXTENTS_PER_SLAB (SDS_SLAB_BLOCKS / SDS_EXTENT_BLOCKS)
#define SDS_COW_MAX_DEPTH  2u     /* parent hops a read may follow (spec 4.2) */

enum sds_ett_flags {
	SDS_ETT_VALID      = 1u << 0,
	SDS_ETT_MIGRATING  = 1u << 1,
	SDS_ETT_PINNED     = 1u << 2,
	SDS_ETT_LOG_BACKED = 1u << 3,
	SDS_ETT_FROZEN     = 1u << 4,
};

typedef struct __attribute__((packed)) {
	uint64_t extent_id;
	uint64_t parent_extent_id;
	uint64_t owned_grains;     /* bit i: 64 KB grain i holds data on disk */
	uint64_t zeroed_grains;    /* bit i: grain i was deallocated (reads zero) */
	uint64_t phys_ref;         /* HOME: first 4 KB LBA on disk_id */
	uint32_t refcount;
	uint16_t disk_id;
	uint8_t  media_tier;
	uint8_t  flags;
} sds_ett_entry_t;

_Static_assert(sizeof(sds_ett_entry_t) == 48, "ETT entry is 48 bytes (spec 3.2)");

#define SDS_ETT_PER_BLOCK (SDS_BLOCK_SIZE / sizeof(sds_ett_entry_t)) /* 85 */

/* One pool disk's slot range and free list. */
struct sds_ett_disk {
	uint32_t base, n;          /* slots [base, base + n) */
	uint64_t data_start;
	uint16_t disk_id;
	uint8_t media_tier;
	uint32_t *free;            /* stack of free slots, lowest on top */
	uint32_t nfree;
	uint32_t nvalid;
};

struct sds_ett {
	uint32_t n;                /* slots, all disks */
	sds_ett_entry_t *e;        /* n entries */
	uint32_t ndisks;
	struct sds_ett_disk d[SDS_POOL_MAX_DISKS];
	uint32_t *deferred;        /* freed this epoch, reusable after checkpoint */
	uint32_t ndeferred;
	uint32_t nvalid;
};

/* Empty table; add disks with sds_ett_add_disk. */
void sds_ett_init(struct sds_ett *t);
void sds_ett_fini(struct sds_ett *t);

/* Append a disk's slots. Returns its index (0..) or -E2BIG / -ENOMEM. */
int sds_ett_add_disk(struct sds_ett *t, uint32_t nslots, uint64_t data_start, uint16_t disk_id, uint8_t tier);
/* Undo the last sds_ett_add_disk (its slots must all be free). */
void sds_ett_remove_last_disk(struct sds_ett *t);

/* Index of the disk that owns a slot (slot < n). */
uint32_t sds_ett_slot_disk(const struct sds_ett *t, uint32_t slot);

static inline uint64_t
sds_ett_home_lba(const struct sds_ett *t, uint64_t extent_id)
{
	const struct sds_ett_disk *d = &t->d[sds_ett_slot_disk(t, (uint32_t)(extent_id - 1))];

	return d->data_start + (extent_id - 1 - d->base) * SDS_EXTENT_BLOCKS;
}

/* Entry for a valid extent id, else NULL. */
sds_ett_entry_t *sds_ett_get(struct sds_ett *t, uint64_t extent_id);

/* Allocate a fresh HOME extent on disk `disk` (refcount 1, no grains). -ENOSPC when full. */
int sds_ett_alloc(struct sds_ett *t, uint32_t disk, uint64_t *extent_id);

/* Mark a specific id allocated (journal replay). Idempotent. -EINVAL if out of range. */
int sds_ett_set_alloc(struct sds_ett *t, uint64_t extent_id);
/*
 * Same, for a copy-on-write child of `parent` (no grains owned yet). Idempotent; -EINVAL
 * if the id is out of range or already valid with a different parent.
 */
int sds_ett_set_alloc_child(struct sds_ett *t, uint64_t extent_id, uint64_t parent);

/* Free: the slot becomes reusable after sds_ett_release_deferred(). */
int sds_ett_free(struct sds_ett *t, uint64_t extent_id);
void sds_ett_release_deferred(struct sds_ett *t);

/* Recompute free lists and counters from the entries (after load and replay). */
void sds_ett_rebuild_free(struct sds_ett *t);

/*
 * 1 if valid entry i has the HOME geometry of slot i (id, disk, tier, location), a
 * refcount, and a parent that is another slot (load-time check; refcounts and depth
 * are checked against the volume maps by the pool).
 */
int sds_ett_entry_consistent(const struct sds_ett *t, uint32_t slot);

/* Slabs that hold at least one valid extent (all disks, or one disk). */
uint32_t sds_ett_slabs_used(const struct sds_ett *t);
uint32_t sds_ett_disk_slabs_used(const struct sds_ett *t, uint32_t disk);

#endif
