#include "sds/ett.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

void
sds_ett_init(struct sds_ett *t)
{
	memset(t, 0, sizeof(*t));
}

void
sds_ett_fini(struct sds_ett *t)
{
	for (uint32_t i = 0; i < t->ndisks; i++) {
		free(t->d[i].free);
	}
	free(t->e);
	free(t->deferred);
	memset(t, 0, sizeof(*t));
}

int
sds_ett_add_disk(struct sds_ett *t, uint32_t nslots, uint64_t data_start, uint16_t disk_id, uint8_t tier)
{
	uint32_t n = t->n + nslots;
	struct sds_ett_disk *d;
	sds_ett_entry_t *e;
	uint32_t *def, *fr;

	if (t->ndisks == SDS_POOL_MAX_DISKS || nslots == 0 || n < t->n) {
		return -E2BIG;
	}
	fr = calloc(nslots, sizeof(uint32_t));
	e = realloc(t->e, (size_t)n * sizeof(*e));
	if (e) {
		t->e = e;
	}
	def = realloc(t->deferred, (size_t)n * sizeof(uint32_t));
	if (def) {
		t->deferred = def;
	}
	if (!fr || !e || !def) {
		free(fr);
		return -ENOMEM; /* the table is unchanged (n still describes it) */
	}
	memset(&t->e[t->n], 0, (size_t)nslots * sizeof(*e));
	d = &t->d[t->ndisks];
	memset(d, 0, sizeof(*d));
	d->base = t->n;
	d->n = nslots;
	d->data_start = data_start;
	d->disk_id = disk_id;
	d->media_tier = tier;
	d->free = fr;
	t->n = n;
	t->ndisks++;
	sds_ett_rebuild_free(t);
	return (int)(t->ndisks - 1);
}

void
sds_ett_remove_last_disk(struct sds_ett *t)
{
	struct sds_ett_disk *d;

	if (t->ndisks == 0) {
		return;
	}
	d = &t->d[--t->ndisks];
	t->n = d->base;
	free(d->free);
	memset(d, 0, sizeof(*d));
	sds_ett_rebuild_free(t);
}

uint32_t
sds_ett_slot_disk(const struct sds_ett *t, uint32_t slot)
{
	uint32_t i = t->ndisks - 1;

	while (i > 0 && slot < t->d[i].base) {
		i--;
	}
	return i;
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
	const struct sds_ett_disk *d = &t->d[sds_ett_slot_disk(t, slot)];
	sds_ett_entry_t *e = &t->e[slot];

	memset(e, 0, sizeof(*e));
	e->extent_id = (uint64_t)slot + 1;
	e->phys_ref = d->data_start + (uint64_t)(slot - d->base) * SDS_EXTENT_BLOCKS;
	e->refcount = 1;
	e->disk_id = d->disk_id;
	e->media_tier = d->media_tier;
	e->flags = SDS_ETT_VALID;
}

int
sds_ett_entry_consistent(const struct sds_ett *t, uint32_t slot)
{
	const struct sds_ett_disk *d = &t->d[sds_ett_slot_disk(t, slot)];
	const sds_ett_entry_t *e = &t->e[slot];

	return e->extent_id == (uint64_t)slot + 1 && e->disk_id == d->disk_id && e->media_tier == d->media_tier &&
	       e->phys_ref == d->data_start + (uint64_t)(slot - d->base) * SDS_EXTENT_BLOCKS && e->refcount >= 1 &&
	       e->parent_extent_id != e->extent_id && e->parent_extent_id <= t->n &&
	       (e->owned_grains & e->zeroed_grains) == 0;
}

int
sds_ett_alloc(struct sds_ett *t, uint32_t disk, uint64_t *id)
{
	struct sds_ett_disk *d;
	uint32_t slot;

	if (disk >= t->ndisks || t->d[disk].nfree == 0) {
		return -ENOSPC;
	}
	d = &t->d[disk];
	slot = d->free[--d->nfree];
	fill(t, slot);
	d->nvalid++;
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
		t->d[sds_ett_slot_disk(t, (uint32_t)(id - 1))].nvalid++;
		t->nvalid++;
	}
	return 0;
}

int
sds_ett_set_alloc_child(struct sds_ett *t, uint64_t id, uint64_t parent)
{
	if (id == 0 || id > t->n || parent == 0 || parent > t->n || parent == id) {
		return -EINVAL;
	}
	if (t->e[id - 1].flags & SDS_ETT_VALID) {
		return t->e[id - 1].parent_extent_id == parent ? 0 : -EINVAL;
	}
	sds_ett_set_alloc(t, id);
	t->e[id - 1].parent_extent_id = parent;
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
	t->d[sds_ett_slot_disk(t, (uint32_t)(id - 1))].nvalid--;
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
	t->nvalid = 0;
	t->ndeferred = 0;
	for (uint32_t k = 0; k < t->ndisks; k++) {
		struct sds_ett_disk *d = &t->d[k];

		/* Push highest first so the lowest free slot is allocated first (packs slabs). */
		d->nfree = 0;
		d->nvalid = 0;
		for (uint32_t i = d->base + d->n; i-- > d->base;) {
			if (t->e[i].flags & SDS_ETT_VALID) {
				d->nvalid++;
			} else {
				d->free[d->nfree++] = i;
			}
		}
		t->nvalid += d->nvalid;
	}
}

uint32_t
sds_ett_disk_slabs_used(const struct sds_ett *t, uint32_t disk)
{
	const struct sds_ett_disk *d = &t->d[disk];
	uint32_t used = 0;

	for (uint32_t s = 0; s * SDS_EXTENTS_PER_SLAB < d->n; s++) {
		for (uint32_t k = 0; k < SDS_EXTENTS_PER_SLAB && s * SDS_EXTENTS_PER_SLAB + k < d->n; k++) {
			if (t->e[d->base + s * SDS_EXTENTS_PER_SLAB + k].flags & SDS_ETT_VALID) {
				used++;
				break;
			}
		}
	}
	return used;
}

uint32_t
sds_ett_slabs_used(const struct sds_ett *t)
{
	uint32_t used = 0;

	for (uint32_t k = 0; k < t->ndisks; k++) {
		used += sds_ett_disk_slabs_used(t, k);
	}
	return used;
}
