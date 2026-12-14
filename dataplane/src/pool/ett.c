#include "sds/ett.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

int
sds_ett_init(struct sds_ett *t, uint32_t nslots, uint64_t data_start, uint16_t disk_id, uint8_t tier)
{
	memset(t, 0, sizeof(*t));
	t->n = nslots;
	t->data_start = data_start;
	t->disk_id = disk_id;
	t->media_tier = tier;
	t->e = calloc(nslots ? nslots : 1, sizeof(*t->e));
	t->free = calloc(nslots ? nslots : 1, sizeof(uint32_t));
	t->deferred = calloc(nslots ? nslots : 1, sizeof(uint32_t));
	if (!t->e || !t->free || !t->deferred) {
		sds_ett_fini(t);
		return -ENOMEM;
	}
	sds_ett_rebuild_free(t);
	return 0;
}

void
sds_ett_fini(struct sds_ett *t)
{
	free(t->e);
	free(t->free);
	free(t->deferred);
	memset(t, 0, sizeof(*t));
}

sds_ett_entry_t *
sds_ett_get(struct sds_ett *t, uint64_t id)
{
	if (id == 0 || id > t->n || !(t->e[id - 1].flags & SDS_ETT_VALID)) {
		return NULL;
	}
	return &t->e[id - 1];
}

static void
fill(struct sds_ett *t, uint32_t slot)
{
	sds_ett_entry_t *e = &t->e[slot];

	memset(e, 0, sizeof(*e));
	e->extent_id = (uint64_t)slot + 1;
	e->phys_ref = sds_ett_home_lba(t, e->extent_id);
	e->refcount = 1;
	e->disk_id = t->disk_id;
	e->media_tier = t->media_tier;
	e->flags = SDS_ETT_VALID;
}

int
sds_ett_alloc(struct sds_ett *t, uint64_t *id)
{
	uint32_t slot;

	if (t->nfree == 0) {
		return -ENOSPC;
	}
	slot = t->free[--t->nfree];
	fill(t, slot);
	t->nvalid++;
	*id = (uint64_t)slot + 1;
	return 0;
}

int
sds_ett_set_alloc(struct sds_ett *t, uint64_t id)
{
	if (id == 0 || id > t->n) {
		return -EINVAL;
	}
	if (!(t->e[id - 1].flags & SDS_ETT_VALID)) {
		fill(t, (uint32_t)(id - 1));
		t->nvalid++;
	}
	return 0;
}

int
sds_ett_free(struct sds_ett *t, uint64_t id)
{
	if (!sds_ett_get(t, id)) {
		return -EINVAL;
	}
	memset(&t->e[id - 1], 0, sizeof(sds_ett_entry_t));
	t->deferred[t->ndeferred++] = (uint32_t)(id - 1);
	t->nvalid--;
	return 0;
}

void
sds_ett_release_deferred(struct sds_ett *t)
{
	if (t->ndeferred) {
		t->ndeferred = 0;
		sds_ett_rebuild_free(t);
	}
}

void
sds_ett_rebuild_free(struct sds_ett *t)
{
	/* Push highest first so the lowest free slot is allocated first (packs slabs). */
	t->nfree = 0;
	t->nvalid = 0;
	t->ndeferred = 0;
	for (uint32_t i = t->n; i-- > 0;) {
		if (t->e[i].flags & SDS_ETT_VALID) {
			t->nvalid++;
		} else {
			t->free[t->nfree++] = i;
		}
	}
}

uint32_t
sds_ett_slabs_used(const struct sds_ett *t)
{
	uint32_t used = 0;

	for (uint32_t s = 0; s * SDS_EXTENTS_PER_SLAB < t->n; s++) {
		for (uint32_t k = 0; k < SDS_EXTENTS_PER_SLAB && s * SDS_EXTENTS_PER_SLAB + k < t->n; k++) {
			if (t->e[s * SDS_EXTENTS_PER_SLAB + k].flags & SDS_ETT_VALID) {
				used++;
				break;
			}
		}
	}
	return used;
}
