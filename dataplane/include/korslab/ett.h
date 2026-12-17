/*
 * Pool-level Extent Translation Table (spec Section 3.2).
 *
 * One 48-byte entry per 4 MB extent slot. Every pool disk owns a contiguous range of
 * slots, in the order the disks joined the pool (the Tier 0 disk first). An extent's id
 * is its slot number + 1 (0 means "none"), and a slot's HOME location is fixed: the
 * owning disk's data_start + (slot - disk base) * 1024 blocks. Adding a disk appends
 * slots, so existing ids never change.
 *
 * Moving an extent (draining a disk, later tiering) changes phys_ref/disk_id, never id:
 * volume maps and parent pointers are untouched. Its data then lives in a slot of
 * another disk, which is marked HOSTED (extent_id = the guest's id, not valid as an id
 * of its own). An extent away from home keeps its own slot as its id; the slot holds
 * no data. A HOSTED slot that is released is reusable only after the next checkpoint,
 * like a freed one.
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
#ifndef NVX_ETT_H
#define NVX_ETT_H

#include "korslab/format.h"

#include <stdint.h>

#define NVX_EXTENT_BLOCKS  1024u  /* 4 MB */
#define NVX_GRAIN_BLOCKS   16u    /* 64 KB */
#define NVX_GRAINS_PER_EXT 64u
#define NVX_EXTENTS_PER_SLAB (NVX_SLAB_BLOCKS / NVX_EXTENT_BLOCKS)
#define NVX_COW_MAX_DEPTH  2u     /* parent hops a read may follow (spec 4.2) */

enum nvx_ett_flags {
	NVX_ETT_VALID      = 1u << 0,
	NVX_ETT_MIGRATING  = 1u << 1,
	NVX_ETT_PINNED     = 1u << 2,
	NVX_ETT_LOG_BACKED = 1u << 3,
	NVX_ETT_FROZEN     = 1u << 4,
	NVX_ETT_HOSTED     = 1u << 5,  /* slot holds the data of extent `extent_id` (moved here) */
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
} nvx_ett_entry_t;

_Static_assert(sizeof(nvx_ett_entry_t) == 48, "ETT entry is 48 bytes (spec 3.2)");

#define NVX_ETT_PER_BLOCK (NVX_BLOCK_SIZE / sizeof(nvx_ett_entry_t)) /* 85 */

/* One pool disk's slot range and free list. */
struct nvx_ett_disk {
	uint32_t base, n;          /* slots [base, base + n) */
	uint64_t data_start;
	uint16_t disk_id;
	uint8_t media_tier;
	uint32_t *free;            /* stack of free slots, lowest on top */
	uint32_t nfree;
	uint32_t nvalid;           /* valid ids in this range (at home or away) */
	uint32_t naway;            /* of those, with their data on another disk */
	uint32_t nhosted;          /* slots holding another disk's extent */
	uint8_t noalloc;           /* draining or removed: never allocate here */
};

/* Extents whose data is on this disk. */
static inline uint32_t
nvx_ett_disk_data(const struct nvx_ett_disk *d)
{
	return d->nvalid - d->naway + d->nhosted;
}

struct nvx_ett {
	uint32_t n;                /* slots, all disks */
	nvx_ett_entry_t *e;        /* n entries */
	uint32_t ndisks;
	struct nvx_ett_disk d[NVX_POOL_MAX_DISKS];
	uint32_t *deferred;        /* freed this epoch, reusable after checkpoint */
	uint32_t ndeferred;
	uint32_t taken;            /* slot + 1 taken by nvx_ett_take_slot, not yet published */
	uint32_t nvalid;
};

/* Empty table; add disks with nvx_ett_add_disk. */
void nvx_ett_init(struct nvx_ett *t);
void nvx_ett_fini(struct nvx_ett *t);

/* Append a disk's slots. Returns its index (0..) or -E2BIG / -ENOMEM. */
int nvx_ett_add_disk(struct nvx_ett *t, uint32_t nslots, uint64_t data_start, uint16_t disk_id, uint8_t tier);
/* Undo the last nvx_ett_add_disk (its slots must all be free). */
void nvx_ett_remove_last_disk(struct nvx_ett *t);

/* Index of the disk that owns a slot (slot < n). */
uint32_t nvx_ett_slot_disk(const struct nvx_ett *t, uint32_t slot);
/* Index of the disk with this disk_id, or -1. */
int nvx_ett_disk_index(const struct nvx_ett *t, uint16_t disk_id);
/* Index of the disk holding a valid entry's data (its home disk unless moved). */
uint32_t nvx_ett_data_disk(const struct nvx_ett *t, const nvx_ett_entry_t *e);
/* 1 if a valid entry's data is in its own slot. */
int nvx_ett_at_home(const struct nvx_ett *t, const nvx_ett_entry_t *e);

static inline uint64_t
nvx_ett_home_lba(const struct nvx_ett *t, uint64_t extent_id)
{
	const struct nvx_ett_disk *d = &t->d[nvx_ett_slot_disk(t, (uint32_t)(extent_id - 1))];

	return d->data_start + (extent_id - 1 - d->base) * NVX_EXTENT_BLOCKS;
}

/* Entry for a valid extent id, else NULL. */
nvx_ett_entry_t *nvx_ett_get(struct nvx_ett *t, uint64_t extent_id);

/* Allocate a fresh HOME extent on disk `disk` (refcount 1, no grains). -ENOSPC when full. */
int nvx_ett_alloc(struct nvx_ett *t, uint32_t disk, uint64_t *extent_id);

/* Mark a specific id allocated (journal replay). Idempotent. -EINVAL if out of range. */
int nvx_ett_set_alloc(struct nvx_ett *t, uint64_t extent_id);
/*
 * Same, for a copy-on-write child of `parent` (no grains owned yet). Idempotent; -EINVAL
 * if the id is out of range or already valid with a different parent.
 */
int nvx_ett_set_alloc_child(struct nvx_ett *t, uint64_t extent_id, uint64_t parent);

/* Free: the slot becomes reusable after nvx_ett_release_deferred(). */
int nvx_ett_free(struct nvx_ett *t, uint64_t extent_id);
void nvx_ett_release_deferred(struct nvx_ett *t);

/*
 * Moving. nvx_ett_take_slot pops a free slot of disk `disk` for a copy (-ENOSPC; it
 * ignores noalloc, the caller chooses); nvx_ett_put_slot returns it if the move is
 * abandoned. nvx_ett_set_location publishes a move: extent id's data is now at slot
 * `slot` (HOSTED for it), or back in its own slot when slot == id - 1. The slot it
 * leaves, if HOSTED, is released (reusable after nvx_ett_release_deferred). Also used by
 * journal replay (free lists are rebuilt afterwards): idempotent, -EINVAL if id is not
 * valid or slot holds anything else.
 */
int nvx_ett_take_slot(struct nvx_ett *t, uint32_t disk, uint32_t *slot);
void nvx_ett_put_slot(struct nvx_ett *t, uint32_t slot);
int nvx_ett_set_location(struct nvx_ett *t, uint64_t id, uint32_t slot);
/* Slot index of the data location (disk index, first block), or -1 if not a slot start. */
int64_t nvx_ett_slot_at(const struct nvx_ett *t, uint32_t disk, uint64_t lba);

/* Recompute free lists and counters from the entries (after load and replay). */
void nvx_ett_rebuild_free(struct nvx_ett *t);

/*
 * 1 if valid entry i has the HOME geometry of slot i (id, disk, tier, location), a
 * refcount, and a parent that is another slot (load-time check; refcounts and depth
 * are checked against the volume maps by the pool).
 */
int nvx_ett_entry_consistent(const struct nvx_ett *t, uint32_t slot);
/* 1 if HOSTED slot `slot` names a valid extent whose data is in it. */
int nvx_ett_hosted_consistent(const struct nvx_ett *t, uint32_t slot);

/* Slabs that hold data of at least one extent (all disks, or one disk). */
uint32_t nvx_ett_slabs_used(const struct nvx_ett *t);
uint32_t nvx_ett_disk_slabs_used(const struct nvx_ett *t, uint32_t disk);

#endif
