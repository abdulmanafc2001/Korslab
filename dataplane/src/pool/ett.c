#include "korslab/ett.h"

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

static uint64_t
slot_lba(const struct nvx_ett *t, uint32_t slot)
{
	const struct nvx_ett_disk *d = &t->d[nvx_ett_slot_disk(t, slot)];

	return d->data_start + (uint64_t)(slot - d->base) * NVX_EXTENT_BLOCKS;
}

int
nvx_ett_disk_index(const struct nvx_ett *t, uint16_t disk_id)
{
	for (uint32_t i = 0; i < t->ndisks; i++) {
		if (t->d[i].disk_id == disk_id) {
			return (int)i;
		}
	}
	return -1;
}

int
nvx_ett_at_home(const struct nvx_ett *t, const nvx_ett_entry_t *e)
{
	uint32_t slot = (uint32_t)(e->extent_id - 1);

	return e->disk_id == t->d[nvx_ett_slot_disk(t, slot)].disk_id && e->phys_ref == slot_lba(t, slot);
}

uint32_t
nvx_ett_data_disk(const struct nvx_ett *t, const nvx_ett_entry_t *e)
{
	uint32_t home = nvx_ett_slot_disk(t, (uint32_t)(e->extent_id - 1));
	int i;

	if (t->d[home].disk_id == e->disk_id) {
		return home;
	}
	i = nvx_ett_disk_index(t, e->disk_id);
	return i < 0 ? home : (uint32_t)i;
}

int64_t
nvx_ett_slot_at(const struct nvx_ett *t, uint32_t disk, uint64_t lba)
{
	const struct nvx_ett_disk *d;
	uint64_t off;

	if (disk >= t->ndisks) {
		return -1;
	}
	d = &t->d[disk];
	if (lba < d->data_start || (lba - d->data_start) % NVX_EXTENT_BLOCKS) {
		return -1;
	}
	off = (lba - d->data_start) / NVX_EXTENT_BLOCKS;
	return off < d->n ? (int64_t)(d->base + off) : -1;
}

/* Slot holding a valid entry's data (its own slot when at home), or -1. */
static int64_t
data_slot(const struct nvx_ett *t, const nvx_ett_entry_t *e)
{
	int i;

	if (nvx_ett_at_home(t, e)) {
		return (int64_t)(e->extent_id - 1);
	}
	i = nvx_ett_disk_index(t, e->disk_id);
	return i < 0 ? -1 : nvx_ett_slot_at(t, (uint32_t)i, e->phys_ref);
}

/* A HOSTED slot gives up its guest's data: reusable after the next checkpoint. */
static void
release_hosted(struct nvx_ett *t, uint32_t slot)
{
	memset(&t->e[slot], 0, sizeof(t->e[slot]));
	t->deferred[t->ndeferred++] = slot;
	t->d[nvx_ett_slot_disk(t, slot)].nhosted--;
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

	int64_t at;

	if (e->extent_id != (uint64_t)slot + 1 || e->refcount < 1 || e->parent_extent_id == e->extent_id ||
	    e->parent_extent_id > t->n || (e->owned_grains & e->zeroed_grains) != 0 ||
	    (e->flags & NVX_ETT_HOSTED)) {
		return 0;
	}
	if (nvx_ett_at_home(t, e)) {
		return e->media_tier == d->media_tier;
	}
	/* Moved: its data slot is HOSTED for it, on a disk of the tier it records. */
	at = data_slot(t, e);
	return at >= 0 && t->e[at].flags == NVX_ETT_HOSTED && t->e[at].extent_id == e->extent_id &&
	       e->media_tier == t->d[nvx_ett_slot_disk(t, (uint32_t)at)].media_tier;
}

int
nvx_ett_hosted_consistent(const struct nvx_ett *t, uint32_t slot)
{
	const nvx_ett_entry_t *h = &t->e[slot], *g;

	if (h->flags != NVX_ETT_HOSTED || h->extent_id == 0 || h->extent_id > t->n || h->extent_id == (uint64_t)slot + 1) {
		return 0;
	}
	g = &t->e[h->extent_id - 1];
	return (g->flags & NVX_ETT_VALID) && !nvx_ett_at_home(t, g) && data_slot(t, g) == (int64_t)slot;
}

int
nvx_ett_alloc(struct nvx_ett *t, uint32_t disk, uint64_t *id)
{
	struct nvx_ett_disk *d;
	uint32_t slot;

	if (disk >= t->ndisks || t->d[disk].nfree == 0 || t->d[disk].noalloc) {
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
	if (id == 0 || id > t->n || (t->e[id - 1].flags & NVX_ETT_HOSTED)) {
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
	if (nvx_ett_set_alloc(t, id)) {
		return -EINVAL;
	}
	t->e[id - 1].parent_extent_id = parent;
	return 0;
}

int
nvx_ett_free(struct nvx_ett *t, uint64_t id)
{
	nvx_ett_entry_t *e = nvx_ett_get(t, id);
	struct nvx_ett_disk *home;

	if (!e) {
		return -EINVAL;
	}
	home = &t->d[nvx_ett_slot_disk(t, (uint32_t)(id - 1))];
	if (!nvx_ett_at_home(t, e)) {
		int64_t at = data_slot(t, e);

		if (at >= 0 && (t->e[at].flags & NVX_ETT_HOSTED) && t->e[at].extent_id == id) {
			release_hosted(t, (uint32_t)at);
		}
		home->naway--;
	}
	memset(e, 0, sizeof(nvx_ett_entry_t));
	t->deferred[t->ndeferred++] = (uint32_t)(id - 1);
	home->nvalid--;
	t->nvalid--;
	return 0;
}

int
nvx_ett_take_slot(struct nvx_ett *t, uint32_t disk, uint32_t *slot)
{
	struct nvx_ett_disk *d;

	if (disk >= t->ndisks || t->d[disk].nfree == 0 || t->taken) {
		return -ENOSPC;
	}
	d = &t->d[disk];
	*slot = d->free[--d->nfree];
	t->taken = *slot + 1;
	return 0;
}

void
nvx_ett_put_slot(struct nvx_ett *t, uint32_t slot)
{
	struct nvx_ett_disk *d = &t->d[nvx_ett_slot_disk(t, slot)];

	if (t->taken == slot + 1) {
		t->taken = 0;
		d->free[d->nfree++] = slot;
	}
}

int
nvx_ett_set_location(struct nvx_ett *t, uint64_t id, uint32_t slot)
{
	nvx_ett_entry_t *e = nvx_ett_get(t, id);
	uint32_t home = (uint32_t)(id - 1);
	struct nvx_ett_disk *hd, *sd;
	int64_t cur;
	int away, to_away = slot != home;

	if (!e || slot >= t->n) {
		return -EINVAL;
	}
	cur = data_slot(t, e);
	if (cur < 0) {
		return -EINVAL;
	}
	if (cur == (int64_t)slot) {
		if (t->taken == slot + 1) {
			t->taken = 0;
		}
		return 0; /* already there (replay after a checkpoint that included it) */
	}
	if (to_away && (t->e[slot].flags & NVX_ETT_VALID)) {
		return -EINVAL;
	}
	if (to_away && (t->e[slot].flags & NVX_ETT_HOSTED) && t->e[slot].extent_id != id) {
		return -EINVAL;
	}
	away = cur != (int64_t)home;
	hd = &t->d[nvx_ett_slot_disk(t, home)];
	sd = &t->d[nvx_ett_slot_disk(t, slot)];
	if (away) {
		release_hosted(t, (uint32_t)cur);
	}
	if (to_away) {
		memset(&t->e[slot], 0, sizeof(t->e[slot]));
		t->e[slot].extent_id = id;
		t->e[slot].flags = NVX_ETT_HOSTED;
		sd->nhosted++;
	}
	e->disk_id = sd->disk_id;
	e->media_tier = sd->media_tier;
	e->phys_ref = slot_lba(t, slot);
	hd->naway += (uint32_t)(to_away && !away);
	hd->naway -= (uint32_t)(!to_away && away);
	if (t->taken == slot + 1) {
		t->taken = 0;
	}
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
		d->naway = 0;
		d->nhosted = 0;
		for (uint32_t i = d->base + d->n; i-- > d->base;) {
			if (t->e[i].flags & NVX_ETT_VALID) {
				d->nvalid++;
				d->naway += (uint32_t)!nvx_ett_at_home(t, &t->e[i]);
			} else if (t->e[i].flags & NVX_ETT_HOSTED) {
				d->nhosted++;
			} else if (t->taken != i + 1) {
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
			const nvx_ett_entry_t *e = &t->e[d->base + s * NVX_EXTENTS_PER_SLAB + k];

			if ((e->flags & NVX_ETT_HOSTED) || ((e->flags & NVX_ETT_VALID) && nvx_ett_at_home(t, e))) {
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
