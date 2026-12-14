/*
 * Pool-level Extent Translation Table (spec Section 3.2).
 *
 * One 48-byte entry per 4 MB extent slot. In this single-disk build an extent's id is
 * its slot number + 1 (0 means "none"), and a slot's HOME location is fixed:
 * data_start + (id - 1) * 1024 blocks. Tiering (Phase 4) will change phys_ref, never id.
 *
 * Freed extents are not reusable until the next checkpoint (deferred free). Otherwise a
 * crash could resurrect the freeing volume (its free record lost) while its blocks were
 * already overwritten by the new owner.
 */
#ifndef SDS_ETT_H
#define SDS_ETT_H

#include "sds/format.h"

#include <stdint.h>

#define SDS_EXTENT_BLOCKS  1024u  /* 4 MB */
#define SDS_GRAIN_BLOCKS   16u    /* 64 KB */
#define SDS_GRAINS_PER_EXT 64u
#define SDS_EXTENTS_PER_SLAB (SDS_SLAB_BLOCKS / SDS_EXTENT_BLOCKS)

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

struct sds_ett {
	uint32_t n;                /* slots */
	uint64_t data_start;
	uint16_t disk_id;
	uint8_t media_tier;
	sds_ett_entry_t *e;        /* n entries */
	uint32_t *free;            /* stack of free slots, lowest on top */
	uint32_t nfree;
	uint32_t *deferred;        /* freed this epoch, reusable after checkpoint */
	uint32_t ndeferred;
	uint32_t nvalid;
};

int sds_ett_init(struct sds_ett *t, uint32_t nslots, uint64_t data_start, uint16_t disk_id, uint8_t tier);
void sds_ett_fini(struct sds_ett *t);

static inline uint64_t
sds_ett_home_lba(const struct sds_ett *t, uint64_t extent_id)
{
	return t->data_start + (extent_id - 1) * SDS_EXTENT_BLOCKS;
}

/* Entry for a valid extent id, else NULL. */
sds_ett_entry_t *sds_ett_get(struct sds_ett *t, uint64_t extent_id);

/* Allocate a fresh HOME extent (refcount 1, no grains). -ENOSPC when full. */
int sds_ett_alloc(struct sds_ett *t, uint64_t *extent_id);

/* Mark a specific id allocated (journal replay). Idempotent. -EINVAL if out of range. */
int sds_ett_set_alloc(struct sds_ett *t, uint64_t extent_id);

/* Free: the slot becomes reusable after sds_ett_release_deferred(). */
int sds_ett_free(struct sds_ett *t, uint64_t extent_id);
void sds_ett_release_deferred(struct sds_ett *t);

/* Recompute free list and counters from the entries (after load and replay). */
void sds_ett_rebuild_free(struct sds_ett *t);

/* Slabs that hold at least one valid extent. */
uint32_t sds_ett_slabs_used(const struct sds_ett *t);

#endif
