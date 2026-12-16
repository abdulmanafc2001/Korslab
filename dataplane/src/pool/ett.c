#include "nuvex/ett.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

void
nvx_ett_init(struct nvx_ett *t)
{
	memset(t, 0, sizeof(*t));
}

void
nvx_ett_fini(struct nvx_ett *t)
{
	for (uint32_t i = 0; i < t->ndisks; i++) {
		free(t->d[i].free);
	}
	free(t->e);
	free(t->deferred);
	memset(t, 0, sizeof(*t));
}

int
nvx_ett_add_disk(struct nvx_ett *t, uint32_t nslots, uint64_t data_start, uint16_t disk_id, uint8_t tier)
{
	uint32_t n = t->n + nslots;
	struct nvx_ett_disk *d;
	nvx_ett_entry_t *e;
	uint32_t *def, *fr;

	if (t->ndisks == NVX_POOL_MAX_DISKS || nslots == 0 || n < t->n) {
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
	nvx_ett_rebuild_free(t);
	return (int)(t->ndisks - 1);
}

void
nvx_ett_remove_last_disk(struct nvx_ett *t)
{
	struct nvx_ett_disk *d;

	if (t->ndisks == 0) {
		return;
	}
	d = &t->d[--t->ndisks];
	t->n = d->base;
	free(d->free);
	memset(d, 0, sizeof(*d));
	nvx_ett_rebuild_free(t);
}

uint32_t
nvx_ett_slot_disk(const struct nvx_ett *t, uint32_t slot)
{
	uint32_t i = t->ndisks - 1;

	while (i > 0 && slot < t->d[i].base) {
		i--;
	}
	return i;
}

nvx_ett_entry_t *
nvx_ett_get(struct nvx_ett *t, uint64_t id)
{
	if (id == 0 || id > t->n || !(t->e[id - 1].flags & NVX_ETT_VALID)) {
		return NULL;
	}
	return &t->e[id - 1];
}

static void
fill(struct nvx_ett *t, uint32_t slot)
{
	const struct nvx_ett_disk *d = &t->d[nvx_ett_slot_disk(t, slot)];
	nvx_ett_entry_t *e = &t->e[slot];

	memset(e, 0, sizeof(*e));
	e->extent_id = (uint64_t)slot + 1;
	e->phys_ref = d->data_start + (uint64_t)(slot - d->base) * NVX_EXTENT_BLOCKS;
	e->refcount = 1;
	e->disk_id = d->disk_id;
	e->media_tier = d->media_tier;
	e->flags = NVX_ETT_VALID;
}

int
nvx_ett_entry_consistent(const struct nvx_ett *t, uint32_t slot)
{
	const struct nvx_ett_disk *d = &t->d[nvx_ett_slot_disk(t, slot)];
	const nvx_ett_entry_t *e = &t->e[slot];

	return e->extent_id == (uint64_t)slot + 1 && e->disk_id == d->disk_id && e->media_tier == d->media_tier &&
	       e->phys_ref == d->data_start + (uint64_t)(slot - d->base) * NVX_EXTENT_BLOCKS && e->refcount >= 1 &&
	       e->parent_extent_id != e->extent_id && e->parent_extent_id <= t->n &&
	       (e->owned_grains & e->zeroed_grains) == 0;
}

int
nvx_ett_alloc(struct nvx_ett *t, uint32_t disk, uint64_t *id)
{
	struct nvx_ett_disk *d;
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
nvx_ett_set_alloc(struct nvx_ett *t, uint64_t id)
{
	if (id == 0 || id > t->n) {
		return -EINVAL;
	}
	if (!(t->e[id - 1].flags & NVX_ETT_VALID)) {
		fill(t, (uint32_t)(id - 1));
		t->d[nvx_ett_slot_disk(t, (uint32_t)(id - 1))].nvalid++;
		t->nvalid++;
	}
	return 0;
}

int
nvx_ett_set_alloc_child(struct nvx_ett *t, uint64_t id, uint64_t parent)
{
	if (id == 0 || id > t->n || parent == 0 || parent > t->n || parent == id) {
		return -EINVAL;
	}
	if (t->e[id - 1].flags & NVX_ETT_VALID) {
		return t->e[id - 1].parent_extent_id == parent ? 0 : -EINVAL;
	}
	nvx_ett_set_alloc(t, id);
	t->e[id - 1].parent_extent_id = parent;
	return 0;
}

int
nvx_ett_free(struct nvx_ett *t, uint64_t id)
{
	if (!nvx_ett_get(t, id)) {
		return -EINVAL;
	}
	memset(&t->e[id - 1], 0, sizeof(nvx_ett_entry_t));
	t->deferred[t->ndeferred++] = (uint32_t)(id - 1);
	t->d[nvx_ett_slot_disk(t, (uint32_t)(id - 1))].nvalid--;
	t->nvalid--;
	return 0;
}

void
nvx_ett_release_deferred(struct nvx_ett *t)
{
	if (t->ndeferred) {
		t->ndeferred = 0;
		nvx_ett_rebuild_free(t);
	}
}

void
nvx_ett_rebuild_free(struct nvx_ett *t)
{
	t->nvalid = 0;
	t->ndeferred = 0;
	for (uint32_t k = 0; k < t->ndisks; k++) {
		struct nvx_ett_disk *d = &t->d[k];

		/* Push highest first so the lowest free slot is allocated first (packs slabs). */
		d->nfree = 0;
		d->nvalid = 0;
		for (uint32_t i = d->base + d->n; i-- > d->base;) {
			if (t->e[i].flags & NVX_ETT_VALID) {
				d->nvalid++;
			} else {
				d->free[d->nfree++] = i;
			}
		}
		t->nvalid += d->nvalid;
	}
}

uint32_t
nvx_ett_disk_slabs_used(const struct nvx_ett *t, uint32_t disk)
{
	const struct nvx_ett_disk *d = &t->d[disk];
	uint32_t used = 0;

	for (uint32_t s = 0; s * NVX_EXTENTS_PER_SLAB < d->n; s++) {
		for (uint32_t k = 0; k < NVX_EXTENTS_PER_SLAB && s * NVX_EXTENTS_PER_SLAB + k < d->n; k++) {
			if (t->e[d->base + s * NVX_EXTENTS_PER_SLAB + k].flags & NVX_ETT_VALID) {
				used++;
				break;
			}
		}
	}
	return used;
}

uint32_t
nvx_ett_slabs_used(const struct nvx_ett *t)
{
	uint32_t used = 0;

	for (uint32_t k = 0; k < t->ndisks; k++) {
		used += nvx_ett_disk_slabs_used(t, k);
	}
	return used;
}
