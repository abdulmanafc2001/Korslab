#include "sds/pool.h"
#include "sds/bptree.h"
#include "sds/ett.h"
#include "sds/journal.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ---------------------------------------------------------------- on-disk structures */
enum {
	J_MAP_NEW = 1,   /* a=vol_id u32=logical extent b=extent_id: allocate + map, atomically */
	J_OWN     = 2,   /* a=extent_id u16=grain: grain data is durable on disk */
	J_DIRTY   = 3,   /* a=extent_id u16=grain: grain may be overwritten in place this epoch */
};

typedef struct __attribute__((packed)) {
	uint64_t magic;
	uint64_t generation;
	uint64_t journal_start_seq;
	uint8_t  pool_uuid[16];
	uint32_t slot;
	uint32_t ett_slots;
	uint32_t ett_blocks;
	uint32_t vol_blocks;
	uint32_t nvols;
	uint32_t tree_pages;
	uint64_t next_vol_id;
	uint64_t image_blocks;
	uint32_t image_crc;
	uint32_t pad;
	uint8_t  reserved[SDS_BLOCK_SIZE - 92];
	uint32_t crc32c;
} ckpt_hdr_t;
_Static_assert(sizeof(ckpt_hdr_t) == SDS_BLOCK_SIZE, "checkpoint header is 4 KB");

typedef struct __attribute__((packed)) {
	uint64_t id;
	uint64_t size_blocks;
	uint64_t root_page;      /* page index inside the image's tree area */
	uint32_t npages;
	uint32_t pad;
	uint64_t nentries;
	char     name[64];
	uint8_t  reserved[24];
} vol_rec_t;
_Static_assert(sizeof(vol_rec_t) == 128, "volume record is 128 bytes");
#define VOLS_PER_BLOCK (SDS_BLOCK_SIZE / sizeof(vol_rec_t))

/* ---------------------------------------------------------------- in-memory state */
struct vol {
	int used;
	uint64_t id;
	char name[SDS_VOL_NAME_MAX + 1];
	uint64_t size_blocks;
	struct sds_bptree map;
};

struct sds_pool {
	struct sds_blkdev *dev;
	sds_superblock_t sb;
	struct sds_layout l;
	struct sds_ett ett;
	uint64_t *dirty;          /* per ETT slot: grains marked DIRTY/OWN this epoch */
	uint32_t *bir;            /* CRC32C per disk block */
	uint8_t *bir_dirty;       /* bit per BIR page */
	struct sds_journal j;
	struct vol vols[SDS_MAX_VOLUMES];
	uint32_t nvols;
	uint64_t next_vol_id;
	uint64_t generation;
	uint32_t cur_slot;
	uint64_t area_blocks;
	uint64_t ckpt_thresh;
	uint8_t *grain;           /* 64 KB scratch */
	struct { uint64_t extent_id; uint16_t grain; } *pend; /* first writes awaiting OWN */
	uint32_t npend, cappend;
	int batch;                /* inside sds_pool_batch_begin/end */
	int marks_unsynced;       /* DIRTY records appended but not yet flushed */
	int failed;
	struct sds_pool_stats st;
};

static uint64_t
div_up(uint64_t a, uint64_t b)
{
	return (a + b - 1) / b;
}

static uint32_t
pool_tag(const sds_superblock_t *sb)
{
	return sds_crc32c(sb->pool_uuid, sizeof(sb->pool_uuid));
}

static uint32_t
hdr_crc(ckpt_hdr_t *h)
{
	uint32_t saved = h->crc32c, crc;

	h->crc32c = 0;
	crc = sds_crc32c(h, sizeof(*h));
	h->crc32c = saved;
	return crc;
}

static uint64_t
hdr_lba(const struct sds_layout *l, uint32_t slot)
{
	return l->meta_start + slot;
}

static uint64_t
area_lba(const struct sds_layout *l, uint64_t area_blocks, uint32_t slot)
{
	return l->meta_start + 2 + (uint64_t)slot * area_blocks;
}

static int
read_mounted(struct sds_blkdev *dev, sds_superblock_t *sb, struct sds_layout *l)
{
	struct sds_mount_info mi;
	int rc = sds_mount(dev, sb, &mi);

	if (rc) {
		return rc;
	}
	if (!(sb->flags & SDS_SB_TIER0) || sb->journal_blocks == 0 || sb->reactors == 0 || sb->meta_blocks < 8) {
		return -EMEDIUMTYPE; /* pool disks need the Tier 0 journal and metadata regions */
	}
	sds_sb_to_layout(sb, l);
	return 0;
}

/* Valid header in slot s for this pool, or -EUCLEAN. */
static int
read_hdr(struct sds_blkdev *dev, const sds_superblock_t *sb, const struct sds_layout *l, uint32_t s,
	 ckpt_hdr_t *h)
{
	uint64_t area = (l->meta_blocks - 2) / 2;
	int rc = dev->read(dev->ctx, hdr_lba(l, s), 1, h);

	if (rc) {
		return rc;
	}
	if (h->magic != SDS_CKPT_MAGIC || hdr_crc(h) != h->crc32c || h->slot != s ||
	    memcmp(h->pool_uuid, sb->pool_uuid, 16) != 0 || h->image_blocks > area ||
	    h->ett_slots != sb->nslabs * SDS_EXTENTS_PER_SLAB) {
		return -EUCLEAN;
	}
	return 0;
}

/* ---------------------------------------------------------------- volumes */
static struct vol *
vol_get(struct sds_pool *p, uint64_t id)
{
	for (uint32_t i = 0; i < SDS_MAX_VOLUMES; i++) {
		if (p->vols[i].used && p->vols[i].id == id) {
			return &p->vols[i];
		}
	}
	return NULL;
}

static struct vol *
vol_slot(struct sds_pool *p)
{
	for (uint32_t i = 0; i < SDS_MAX_VOLUMES; i++) {
		if (!p->vols[i].used) {
			return &p->vols[i];
		}
	}
	return NULL;
}

/* ---------------------------------------------------------------- BIR */
static void
bir_set(struct sds_pool *p, uint64_t lba, uint32_t crc)
{
	uint64_t page = lba * 4 / SDS_BLOCK_SIZE;

	p->bir[lba] = crc;
	p->bir_dirty[page / 8] |= (uint8_t)(1u << (page % 8));
}

static int
bir_flush_pages(struct sds_pool *p)
{
	uint64_t npages = p->l.bir_blocks;

	for (uint64_t pg = 0; pg < npages;) {
		uint64_t run = 0;
		int rc;

		while (pg + run < npages && (p->bir_dirty[(pg + run) / 8] & (1u << ((pg + run) % 8)))) {
			run++;
		}
		if (run == 0) {
			pg++;
			continue;
		}
		rc = p->dev->write(p->dev->ctx, p->l.bir_start + pg, (uint32_t)run,
				   (const uint8_t *)p->bir + pg * SDS_BLOCK_SIZE);
		if (rc) {
			return rc;
		}
		pg += run;
	}
	return 0;
}

/* ---------------------------------------------------------------- checkpoint */
struct img_put {
	uint8_t *img;
	uint64_t tree_off;
};

static int
img_put_page(void *ctx, uint64_t page_no, const void *page)
{
	struct img_put *ip = ctx;

	memcpy(ip->img + (ip->tree_off + page_no) * SDS_BLOCK_SIZE, page, SDS_BLOCK_SIZE);
	return 0;
}

static int
write_checkpoint(struct sds_pool *p, uint64_t gen, uint32_t slot, uint64_t jstart)
{
	uint64_t ett_blocks = div_up(p->ett.n, SDS_ETT_PER_BLOCK);
	uint64_t vol_blocks = div_up(p->nvols, VOLS_PER_BLOCK), tree_pages = 0, img_blocks, page = 0;
	struct img_put ip;
	ckpt_hdr_t *h = NULL;
	vol_rec_t *vr;
	uint8_t *img;
	uint32_t vi = 0;
	int rc;

	for (uint32_t i = 0; i < SDS_MAX_VOLUMES; i++) {
		if (p->vols[i].used) {
			tree_pages += sds_bpt_pages(&p->vols[i].map);
		}
	}
	img_blocks = ett_blocks + vol_blocks + tree_pages;
	if (img_blocks > p->area_blocks) {
		return -ENOSPC; /* metadata area too small for this pool */
	}
	img = aligned_alloc(SDS_BLOCK_SIZE, img_blocks * SDS_BLOCK_SIZE);
	h = aligned_alloc(SDS_BLOCK_SIZE, SDS_BLOCK_SIZE);
	if (!img || !h) {
		rc = -ENOMEM;
		goto out;
	}
	memset(img, 0, img_blocks * SDS_BLOCK_SIZE);
	for (uint64_t b = 0; b < ett_blocks; b++) {
		uint64_t first = b * SDS_ETT_PER_BLOCK, cnt = p->ett.n - first;

		if (cnt > SDS_ETT_PER_BLOCK) {
			cnt = SDS_ETT_PER_BLOCK;
		}
		memcpy(img + b * SDS_BLOCK_SIZE, &p->ett.e[first], cnt * sizeof(sds_ett_entry_t));
	}
	vr = (vol_rec_t *)(img + ett_blocks * SDS_BLOCK_SIZE);
	ip.img = img;
	ip.tree_off = ett_blocks + vol_blocks;
	for (uint32_t i = 0; i < SDS_MAX_VOLUMES; i++) {
		struct vol *v = &p->vols[i];

		if (!v->used) {
			continue;
		}
		vr[vi].id = v->id;
		vr[vi].size_blocks = v->size_blocks;
		vr[vi].npages = sds_bpt_pages(&v->map);
		vr[vi].nentries = v->map.nentries;
		memcpy(vr[vi].name, v->name, sizeof(v->name));
		{
			uint64_t root_page;

			rc = sds_bpt_save(&v->map, v->id, gen, page, img_put_page, &ip, &root_page);
			if (rc) {
				goto out;
			}
			vr[vi].root_page = root_page;
		}
		page += vr[vi].npages;
		vi++;
	}

	rc = p->dev->write(p->dev->ctx, area_lba(&p->l, p->area_blocks, slot), (uint32_t)img_blocks, img);
	if (!rc) {
		rc = p->dev->flush(p->dev->ctx);
	}
	if (rc) {
		goto out;
	}
	memset(h, 0, sizeof(*h));
	h->magic = SDS_CKPT_MAGIC;
	h->generation = gen;
	h->journal_start_seq = jstart;
	memcpy(h->pool_uuid, p->sb.pool_uuid, 16);
	h->slot = slot;
	h->ett_slots = p->ett.n;
	h->ett_blocks = (uint32_t)ett_blocks;
	h->vol_blocks = (uint32_t)vol_blocks;
	h->nvols = p->nvols;
	h->tree_pages = (uint32_t)tree_pages;
	h->next_vol_id = p->next_vol_id;
	h->image_blocks = img_blocks;
	h->image_crc = sds_crc32c(img, img_blocks * SDS_BLOCK_SIZE);
	h->crc32c = hdr_crc(h);
	rc = p->dev->write(p->dev->ctx, hdr_lba(&p->l, slot), 1, h);
	if (!rc) {
		rc = p->dev->flush(p->dev->ctx);
	}
out:
	free(img);
	free(h);
	return rc;
}

int
sds_pool_checkpoint(struct sds_pool *p)
{
	uint32_t slot = 1 - p->cur_slot;
	uint64_t jstart = sds_journal_next_seq(&p->j);
	int rc;

	if (p->failed) {
		return -EIO;
	}
	/* 1. Everything acknowledged so far, data and journal, becomes durable. */
	rc = sds_journal_commit(&p->j);
	if (!rc) {
		rc = p->dev->flush(p->dev->ctx);
	}
	/* 2. BIR pages now match the data on disk (written in place; flushed in 3). */
	if (!rc) {
		rc = bir_flush_pages(p);
	}
	/* 3. Image to the inactive slot, flush, header, flush. */
	if (!rc) {
		rc = write_checkpoint(p, p->generation + 1, slot, jstart);
	}
	if (rc) {
		/* On-disk state is still the previous checkpoint plus its journal. */
		if (rc != -ENOSPC) {
			p->failed = 1;
		}
		return rc;
	}
	p->generation++;
	p->cur_slot = slot;
	p->npend = 0;          /* the image records those grains as owned */
	p->marks_unsynced = 0; /* step 1 flushed them */
	sds_journal_reset(&p->j, p->generation, jstart);
	memset(p->dirty, 0, (size_t)p->ett.n * sizeof(uint64_t));
	memset(p->bir_dirty, 0, div_up(p->l.bir_blocks, 8));
	sds_ett_release_deferred(&p->ett);
	p->st.checkpoints++;
	return 0;
}

static int
jappend(struct sds_pool *p, uint8_t type, uint64_t a, uint32_t u32, uint16_t u16, uint64_t b)
{
	sds_jrec_t r = { .type = type, .u16 = u16, .u32 = u32, .a = a, .b = b };
	int rc = sds_journal_append(&p->j, &r);

	if (rc == -ENOSPC) {
		/*
		 * Ring full: checkpoint (it covers all in-memory state), then log the record
		 * again in the new epoch. Records are idempotent, and a DIRTY mark must be in
		 * the epoch whose recovery will rescan the grain.
		 */
		rc = sds_pool_checkpoint(p);
		if (!rc) {
			rc = sds_journal_append(&p->j, &r);
		}
	}
	if (rc) {
		p->failed = 1;
	}
	return rc;
}

/* ---------------------------------------------------------------- create / open / close */
static int
pool_alloc(struct sds_blkdev *dev, const sds_superblock_t *sb, const struct sds_layout *l, struct sds_pool **out)
{
	struct sds_pool *p = calloc(1, sizeof(*p));
	uint64_t ring_blocks = l->journal_blocks / l->reactors;
	int rc;

	if (!p) {
		return -ENOMEM;
	}
	p->dev = dev;
	p->sb = *sb;
	p->l = *l;
	p->area_blocks = (l->meta_blocks - 2) / 2;
	rc = sds_ett_init(&p->ett, l->nslabs * SDS_EXTENTS_PER_SLAB, l->data_start, sb->disk_id, sb->media_tier);
	if (rc) {
		free(p);
		return rc;
	}
	p->dirty = calloc(p->ett.n, sizeof(uint64_t));
	p->bir = aligned_alloc(SDS_BLOCK_SIZE, l->bir_blocks * SDS_BLOCK_SIZE);
	p->bir_dirty = calloc(div_up(l->bir_blocks, 8), 1);
	p->grain = aligned_alloc(SDS_BLOCK_SIZE, SDS_GRAIN_BLOCKS * SDS_BLOCK_SIZE);
	rc = (!p->dirty || !p->bir || !p->bir_dirty || !p->grain) ? -ENOMEM : 0;
	if (!rc) {
		rc = sds_journal_init(&p->j, dev, l->journal_start, ring_blocks, 0, pool_tag(sb));
	}
	if (rc) {
		sds_pool_abandon(p);
		return rc;
	}
	p->ckpt_thresh = ring_blocks / 2;
	*out = p;
	return 0;
}

int
sds_pool_create(struct sds_blkdev *dev)
{
	sds_superblock_t sb;
	struct sds_layout l;
	struct sds_pool *p;
	ckpt_hdr_t *old;
	uint64_t gen = 0;
	int rc = read_mounted(dev, &sb, &l);

	if (rc) {
		return rc;
	}
	rc = pool_alloc(dev, &sb, &l, &p);
	if (rc) {
		return rc;
	}
	/* Continue past any earlier pool's generations so its journal blocks never replay. */
	old = aligned_alloc(SDS_BLOCK_SIZE, SDS_BLOCK_SIZE);
	if (!old) {
		sds_pool_abandon(p);
		return -ENOMEM;
	}
	for (uint32_t s = 0; s < 2; s++) {
		if (read_hdr(dev, &sb, &l, s, old) == 0 && old->generation > gen) {
			gen = old->generation;
		}
	}
	free(old);
	p->next_vol_id = 1;
	p->generation = gen;
	p->cur_slot = 1;
	memset(p->bir, 0, l.bir_blocks * SDS_BLOCK_SIZE);
	rc = write_checkpoint(p, gen + 1, 0, 1);
	if (!rc) {
		/* Invalidate slot 1 so an old header there cannot win. */
		memset(p->grain, 0, SDS_BLOCK_SIZE);
		rc = dev->write(dev->ctx, hdr_lba(&l, 1), 1, p->grain);
	}
	if (!rc) {
		rc = dev->flush(dev->ctx);
	}
	sds_pool_abandon(p);
	return rc;
}

struct img_get {
	const uint8_t *img;
	uint64_t tree_off;
};

static int
img_get_page(void *ctx, uint64_t page_no, void *page)
{
	struct img_get *ig = ctx;

	memcpy(page, ig->img + (ig->tree_off + page_no) * SDS_BLOCK_SIZE, SDS_BLOCK_SIZE);
	return 0;
}

static int
load_image(struct sds_pool *p, const ckpt_hdr_t *h)
{
	uint8_t *img = aligned_alloc(SDS_BLOCK_SIZE, (h->image_blocks ? h->image_blocks : 1) * SDS_BLOCK_SIZE);
	const vol_rec_t *vr;
	struct img_get ig;
	uint64_t pages_seen = 0;
	int rc;

	if (!img) {
		return -ENOMEM;
	}
	rc = p->dev->read(p->dev->ctx, area_lba(&p->l, p->area_blocks, h->slot), (uint32_t)h->image_blocks, img);
	if (rc) {
		goto out;
	}
	rc = -EUCLEAN;
	if (sds_crc32c(img, h->image_blocks * SDS_BLOCK_SIZE) != h->image_crc ||
	    h->ett_blocks != div_up(p->ett.n, SDS_ETT_PER_BLOCK) || h->nvols > SDS_MAX_VOLUMES ||
	    h->vol_blocks != div_up(h->nvols, VOLS_PER_BLOCK) ||
	    (uint64_t)h->ett_blocks + h->vol_blocks + h->tree_pages != h->image_blocks) {
		goto out;
	}
	for (uint64_t b = 0; b < h->ett_blocks; b++) {
		uint64_t first = b * SDS_ETT_PER_BLOCK, cnt = p->ett.n - first;

		if (cnt > SDS_ETT_PER_BLOCK) {
			cnt = SDS_ETT_PER_BLOCK;
		}
		memcpy(&p->ett.e[first], img + b * SDS_BLOCK_SIZE, cnt * sizeof(sds_ett_entry_t));
	}
	for (uint32_t i = 0; i < p->ett.n; i++) {
		const sds_ett_entry_t *e = &p->ett.e[i];

		if ((e->flags & SDS_ETT_VALID) && e->extent_id != (uint64_t)i + 1) {
			goto out;
		}
	}
	sds_ett_rebuild_free(&p->ett);
	vr = (const vol_rec_t *)(img + (uint64_t)h->ett_blocks * SDS_BLOCK_SIZE);
	ig.img = img;
	ig.tree_off = (uint64_t)h->ett_blocks + h->vol_blocks;
	for (uint32_t i = 0; i < h->nvols; i++) {
		struct vol *v = &p->vols[i];

		if (vr[i].id == 0 || vr[i].id >= h->next_vol_id || vr[i].name[sizeof(vr[i].name) - 1] != '\0' ||
		    vr[i].npages == 0 || pages_seen + vr[i].npages > h->tree_pages || vol_get(p, vr[i].id)) {
			goto out;
		}
		rc = sds_bpt_load(&v->map, vr[i].id, pages_seen, vr[i].npages, vr[i].root_page, img_get_page, &ig);
		if (rc) {
			goto out;
		}
		rc = -EUCLEAN;
		v->used = 1;
		v->id = vr[i].id;
		v->size_blocks = vr[i].size_blocks;
		memcpy(v->name, vr[i].name, sizeof(v->name));
		pages_seen += vr[i].npages;
		p->nvols++;
	}
	p->next_vol_id = h->next_vol_id;
	p->generation = h->generation;
	p->cur_slot = h->slot;
	rc = 0;
out:
	free(img);
	return rc;
}

static int
replay_rec(void *ctx, const sds_jrec_t *r)
{
	struct sds_pool *p = ctx;
	sds_ett_entry_t *e;
	struct vol *v;

	switch (r->type) {
	case J_MAP_NEW:
		v = vol_get(p, r->a);
		if (!v || (uint64_t)r->u32 >= div_up(v->size_blocks, SDS_EXTENT_BLOCKS) ||
		    sds_ett_set_alloc(&p->ett, r->b)) {
			return -EUCLEAN;
		}
		return sds_bpt_insert(&v->map, r->u32, r->b);
	case J_OWN:
	case J_DIRTY:
		e = sds_ett_get(&p->ett, r->a);
		if (!e || r->u16 >= SDS_GRAINS_PER_EXT) {
			return -EUCLEAN;
		}
		if (r->type == J_OWN) {
			e->owned_grains |= 1ull << r->u16;
		}
		p->dirty[r->a - 1] |= 1ull << r->u16;
		return 0;
	default:
		return -EUCLEAN;
	}
}

/* Recompute the CRC of every block in grains that may have changed since the checkpoint. */
static int
rescan_dirty(struct sds_pool *p, uint64_t *grains)
{
	*grains = 0;
	for (uint32_t i = 0; i < p->ett.n; i++) {
		sds_ett_entry_t *e = &p->ett.e[i];
		uint64_t m = p->dirty[i] & e->owned_grains;

		if (!(e->flags & SDS_ETT_VALID)) {
			continue;
		}
		for (uint32_t g = 0; m; g++, m >>= 1) {
			uint64_t lba = e->phys_ref + (uint64_t)g * SDS_GRAIN_BLOCKS;
			int rc;

			if (!(m & 1)) {
				continue;
			}
			rc = p->dev->read(p->dev->ctx, lba, SDS_GRAIN_BLOCKS, p->grain);
			if (rc) {
				return rc;
			}
			for (uint32_t b = 0; b < SDS_GRAIN_BLOCKS; b++) {
				bir_set(p, lba + b, sds_crc32c(p->grain + (size_t)b * SDS_BLOCK_SIZE, SDS_BLOCK_SIZE));
			}
			(*grains)++;
		}
	}
	return 0;
}

static uint64_t
now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

int
sds_pool_open(struct sds_blkdev *dev, const struct sds_pool_opts *opts, struct sds_pool **out,
	      struct sds_recovery_stats *rs)
{
	uint64_t t0 = now_ms();
	struct sds_recovery_stats local;
	struct sds_jreplay_stats js;
	sds_superblock_t sb;
	struct sds_layout l;
	struct sds_pool *p;
	ckpt_hdr_t *h[2];
	int valid[2], order[2], rc;

	if (!rs) {
		rs = &local;
	}
	memset(rs, 0, sizeof(*rs));
	rc = read_mounted(dev, &sb, &l);
	if (rc) {
		return rc;
	}
	rc = pool_alloc(dev, &sb, &l, &p);
	if (rc) {
		return rc;
	}
	if (opts && opts->ckpt_journal_blocks) {
		p->ckpt_thresh = opts->ckpt_journal_blocks;
	}
	h[0] = aligned_alloc(SDS_BLOCK_SIZE, SDS_BLOCK_SIZE);
	h[1] = aligned_alloc(SDS_BLOCK_SIZE, SDS_BLOCK_SIZE);
	if (!h[0] || !h[1]) {
		rc = -ENOMEM;
		goto fail;
	}
	/* 1. Newest valid checkpoint; fall back to the other one if its image is bad. */
	for (uint32_t s = 0; s < 2; s++) {
		valid[s] = read_hdr(dev, &sb, &l, s, h[s]) == 0;
	}
	if (!valid[0] && !valid[1]) {
		rc = -ENOENT; /* no pool on this disk: sds_pool_create first */
		goto fail;
	}
	order[0] = (valid[1] && (!valid[0] || h[1]->generation > h[0]->generation)) ? 1 : 0;
	order[1] = 1 - order[0];
	rc = -EUCLEAN;
	for (int k = 0; k < 2 && rc; k++) {
		if (!valid[order[k]]) {
			continue;
		}
		if (k == 1) {
			/* Reset what the failed attempt may have loaded. */
			for (uint32_t i = 0; i < SDS_MAX_VOLUMES; i++) {
				if (p->vols[i].used) {
					sds_bpt_destroy(&p->vols[i].map);
				}
			}
			memset(p->vols, 0, sizeof(p->vols));
			p->nvols = 0;
			memset(p->ett.e, 0, (size_t)p->ett.n * sizeof(sds_ett_entry_t));
		}
		rc = load_image(p, h[order[k]]);
	}
	if (rc) {
		goto fail;
	}
	rs->checkpoint_generation = p->generation;

	/* 2. BIR as of that checkpoint. */
	rc = dev->read(dev->ctx, l.bir_start, (uint32_t)l.bir_blocks, p->bir);
	if (rc) {
		goto fail;
	}

	/* 3. Redo the journal epoch that follows the checkpoint. */
	rc = sds_journal_replay(dev, l.journal_start, p->j.ring_blocks, 0, pool_tag(&sb), p->generation,
				h[p->cur_slot]->journal_start_seq, replay_rec, p, &js);
	if (rc) {
		goto fail;
	}
	rs->journal_blocks = js.blocks;
	rs->journal_records = js.records;
	rs->journal_stop_reason = js.stop_reason;
	sds_ett_rebuild_free(&p->ett);

	/* 4. Grains written since the checkpoint: the CRCs on disk are the truth. */
	rc = rescan_dirty(p, &rs->grains_rescanned);
	if (rc) {
		goto fail;
	}

	/* 5. Fresh checkpoint; the new epoch starts after anything replay looked at. */
	sds_journal_reset(&p->j, p->generation, js.last_seq + 1);
	rc = sds_pool_checkpoint(p);
	if (rc) {
		goto fail;
	}
	p->st.checkpoints = 0;
	free(h[0]);
	free(h[1]);
	rs->ms = now_ms() - t0;
	*out = p;
	return 0;
fail:
	free(h[0]);
	free(h[1]);
	sds_pool_abandon(p);
	return rc;
}

void
sds_pool_abandon(struct sds_pool *p)
{
	if (!p) {
		return;
	}
	for (uint32_t i = 0; i < SDS_MAX_VOLUMES; i++) {
		if (p->vols[i].used) {
			sds_bpt_destroy(&p->vols[i].map);
		}
	}
	sds_journal_fini(&p->j);
	sds_ett_fini(&p->ett);
	free(p->dirty);
	free(p->bir);
	free(p->bir_dirty);
	free(p->grain);
	free(p->pend);
	free(p);
}

int
sds_pool_close(struct sds_pool *p)
{
	int rc = p->failed ? -EIO : sds_pool_checkpoint(p);

	sds_pool_abandon(p);
	return rc;
}

void
sds_pool_get_uuid(const struct sds_pool *p, uint8_t uuid[16])
{
	memcpy(uuid, p->sb.pool_uuid, 16);
}

void
sds_pool_get_stats(const struct sds_pool *p, struct sds_pool_stats *st)
{
	*st = p->st;
	st->generation = p->generation;
	st->volumes = p->nvols;
	st->extents_total = p->ett.n;
	st->extents_used = p->ett.nvalid;
	st->slabs_total = p->l.nslabs;
	st->slabs_used = sds_ett_slabs_used(&p->ett);
	st->journal_records = p->j.st.records;
	st->journal_block_writes = p->j.st.block_writes;
	st->journal_used_blocks = sds_journal_used(&p->j);
	st->journal_ring_blocks = p->j.ring_blocks;
}

/* ---------------------------------------------------------------- volume admin */
int
sds_vol_create(struct sds_pool *p, const char *name, uint64_t size_bytes, uint64_t *vol_id)
{
	uint64_t blocks = div_up(size_bytes, SDS_BLOCK_SIZE);
	size_t len = name ? strlen(name) : 0;
	struct vol *v;
	int rc;

	if (p->failed) {
		return -EIO;
	}
	if (len == 0 || len > SDS_VOL_NAME_MAX || blocks == 0 ||
	    div_up(blocks, SDS_EXTENT_BLOCKS) > UINT32_MAX) {
		return -EINVAL;
	}
	if (sds_vol_find(p, name, vol_id) == 0) {
		return -EEXIST;
	}
	v = vol_slot(p);
	if (!v) {
		return -ENOSPC;
	}
	rc = sds_bpt_init(&v->map);
	if (rc) {
		return rc;
	}
	v->used = 1;
	v->id = p->next_vol_id++;
	v->size_blocks = blocks;
	memset(v->name, 0, sizeof(v->name));
	memcpy(v->name, name, len);
	p->nvols++;
	rc = sds_pool_checkpoint(p);
	if (rc) {
		/* Not durable: forget it again. */
		sds_bpt_destroy(&v->map);
		v->used = 0;
		p->nvols--;
		return rc;
	}
	*vol_id = v->id;
	return 0;
}

static int
free_extent(void *ctx, uint32_t key, uint64_t extent_id)
{
	struct sds_pool *p = ctx;

	(void)key;
	p->dirty[extent_id - 1] = 0;
	return sds_ett_free(&p->ett, extent_id);
}

int
sds_vol_delete(struct sds_pool *p, uint64_t vol_id)
{
	struct vol *v = vol_get(p, vol_id);
	int rc;

	if (p->failed) {
		return -EIO;
	}
	if (!v) {
		return -ENOENT;
	}
	rc = sds_bpt_walk(&v->map, free_extent, p);
	sds_bpt_destroy(&v->map);
	v->used = 0;
	p->nvols--;
	if (rc) {
		p->failed = 1;
		return rc;
	}
	/* The checkpoint makes the delete durable; only then do the extents become reusable. */
	return sds_pool_checkpoint(p);
}

int
sds_vol_find(struct sds_pool *p, const char *name, uint64_t *vol_id)
{
	for (uint32_t i = 0; i < SDS_MAX_VOLUMES; i++) {
		if (p->vols[i].used && strcmp(p->vols[i].name, name) == 0) {
			*vol_id = p->vols[i].id;
			return 0;
		}
	}
	return -ENOENT;
}

static void
fill_info(const struct vol *v, struct sds_vol_info *o)
{
	memset(o, 0, sizeof(*o));
	o->id = v->id;
	memcpy(o->name, v->name, sizeof(o->name));
	o->size_blocks = v->size_blocks;
	o->mapped_extents = v->map.nentries;
}

int
sds_vol_list(struct sds_pool *p, struct sds_vol_info *out, int max)
{
	int n = 0;

	for (uint32_t i = 0; i < SDS_MAX_VOLUMES; i++) {
		if (p->vols[i].used) {
			if (n < max) {
				fill_info(&p->vols[i], &out[n]);
			}
			n++;
		}
	}
	return n;
}

int
sds_vol_info(struct sds_pool *p, uint64_t vol_id, struct sds_vol_info *out)
{
	struct vol *v = vol_get(p, vol_id);

	if (!v) {
		return -ENOENT;
	}
	fill_info(v, out);
	return 0;
}

/* ---------------------------------------------------------------- I/O */
static int
check_io(struct sds_pool *p, uint64_t vol_id, uint64_t lba, uint32_t n, struct vol **v)
{
	if (p->failed) {
		return -EIO;
	}
	*v = vol_get(p, vol_id);
	if (!*v) {
		return -ENOENT;
	}
	if (n == 0 || lba >= (*v)->size_blocks || n > (*v)->size_blocks - lba) {
		return -EINVAL;
	}
	return 0;
}

int
sds_vol_read(struct sds_pool *p, uint64_t vol_id, uint64_t lba, uint32_t n, void *buf)
{
	uint8_t *out = buf;
	struct vol *v;
	int rc = check_io(p, vol_id, lba, n, &v);

	if (rc) {
		return rc;
	}
	p->st.reads++;
	while (n) {
		uint64_t off = lba % SDS_EXTENT_BLOCKS, extent_id;
		uint32_t g = (uint32_t)(off / SDS_GRAIN_BLOCKS);
		uint32_t cnt = SDS_GRAIN_BLOCKS - (uint32_t)(off % SDS_GRAIN_BLOCKS);
		sds_ett_entry_t *e = NULL;

		if (cnt > n) {
			cnt = n;
		}
		if (sds_bpt_lookup(&v->map, (uint32_t)(lba / SDS_EXTENT_BLOCKS), &extent_id) == 0) {
			e = sds_ett_get(&p->ett, extent_id);
		}
		if (!e || !(e->owned_grains & (1ull << g))) {
			memset(out, 0, (size_t)cnt * SDS_BLOCK_SIZE);
		} else {
			uint64_t phys = e->phys_ref + off;

			rc = p->dev->read(p->dev->ctx, phys, cnt, out);
			if (rc) {
				return rc;
			}
			for (uint32_t b = 0; b < cnt; b++) {
				if (sds_crc32c(out + (size_t)b * SDS_BLOCK_SIZE, SDS_BLOCK_SIZE) != p->bir[phys + b]) {
					p->st.crc_errors++;
					return -EIO;
				}
			}
		}
		out += (size_t)cnt * SDS_BLOCK_SIZE;
		lba += cnt;
		n -= cnt;
	}
	return 0;
}

/* Extent backing logical extent lext, allocating (and journaling) it if needed. */
static int
map_extent(struct sds_pool *p, struct vol *v, uint32_t lext, sds_ett_entry_t **out)
{
	uint64_t extent_id;
	int rc;

	if (sds_bpt_lookup(&v->map, lext, &extent_id) == 0) {
		*out = sds_ett_get(&p->ett, extent_id);
		return *out ? 0 : -EUCLEAN;
	}
	rc = sds_ett_alloc(&p->ett, &extent_id);
	if (rc) {
		return rc;
	}
	rc = sds_bpt_insert(&v->map, lext, extent_id);
	if (rc) {
		sds_ett_free(&p->ett, extent_id);
		return rc;
	}
	rc = jappend(p, J_MAP_NEW, v->id, lext, 0, extent_id);
	if (rc) {
		return rc;
	}
	*out = sds_ett_get(&p->ett, extent_id);
	return 0;
}

/* Journal DIRTY for an owned grain not yet marked this epoch. Returns 1 if it appended. */
static int
mark_dirty(struct sds_pool *p, sds_ett_entry_t *e, uint32_t g)
{
	uint64_t bit = 1ull << g;
	int rc;

	if (!(e->owned_grains & bit) || (p->dirty[e->extent_id - 1] & bit)) {
		return 0;
	}
	rc = jappend(p, J_DIRTY, e->extent_id, 0, (uint16_t)g, 0);
	if (rc) {
		return rc;
	}
	p->dirty[e->extent_id - 1] |= bit;
	p->st.dirty_marks++;
	return 1;
}

static int
sync_journal(struct sds_pool *p)
{
	int rc = sds_journal_commit(&p->j);

	if (!rc) {
		rc = p->dev->flush(p->dev->ctx);
	}
	if (rc) {
		p->failed = 1;
	}
	p->marks_unsynced = 0;
	return rc;
}

/*
 * First writes to grains are issued as plain writes and queued here. One device flush
 * then makes all of them durable, and only after it are their OWN records journaled.
 * The in-memory owned bit is set at once (reads and later writes see the data); if the
 * power fails before the OWN record is durable the grain reverts to "never written",
 * which is allowed because no flush was acknowledged in between.
 */
static int
finalize_owned(struct sds_pool *p)
{
	int rc;

	if (p->npend == 0) {
		return 0;
	}
	rc = p->dev->flush(p->dev->ctx);
	if (rc) {
		p->failed = 1;
		return rc;
	}
	/* A checkpoint inside jappend clears the list: its image already covers the rest. */
	for (uint32_t i = 0; i < p->npend; i++) {
		rc = jappend(p, J_OWN, p->pend[i].extent_id, 0, p->pend[i].grain, 0);
		if (rc) {
			return rc;
		}
	}
	p->npend = 0;
	return 0;
}

static int
pend_owned(struct sds_pool *p, uint64_t extent_id, uint16_t g)
{
	if (p->npend == p->cappend) {
		uint32_t cap = p->cappend ? p->cappend * 2 : 256;
		void *n = realloc(p->pend, cap * sizeof(*p->pend));

		if (!n) {
			return -ENOMEM;
		}
		p->pend = n;
		p->cappend = cap;
	}
	p->pend[p->npend].extent_id = extent_id;
	p->pend[p->npend].grain = g;
	p->npend++;
	return 0;
}

void
sds_pool_batch_begin(struct sds_pool *p)
{
	p->batch = 1;
}

int
sds_pool_batch_end(struct sds_pool *p)
{
	p->batch = 0;
	return p->failed ? -EIO : finalize_owned(p);
}

/* Pass 1 of a write: allocate extents, journal DIRTY marks (not yet synced). */
static int
prepare(struct sds_pool *p, struct vol *v, uint64_t lba, uint64_t n)
{
	while (n) {
		uint64_t off = lba % SDS_EXTENT_BLOCKS;
		uint32_t cnt = SDS_GRAIN_BLOCKS - (uint32_t)(off % SDS_GRAIN_BLOCKS);
		sds_ett_entry_t *e;
		int rc;

		if (cnt > n) {
			cnt = (uint32_t)n;
		}
		rc = map_extent(p, v, (uint32_t)(lba / SDS_EXTENT_BLOCKS), &e);
		if (rc) {
			return rc;
		}
		rc = mark_dirty(p, e, (uint32_t)(off / SDS_GRAIN_BLOCKS));
		if (rc < 0) {
			return rc;
		}
		p->marks_unsynced |= rc;
		lba += cnt;
		n -= cnt;
	}
	return 0;
}

int
sds_vol_prepare_write(struct sds_pool *p, uint64_t vol_id, uint64_t lba, uint32_t n)
{
	struct vol *v;
	int rc = check_io(p, vol_id, lba, n, &v);

	if (rc) {
		return rc;
	}
	if (sds_journal_used(&p->j) >= p->ckpt_thresh) {
		rc = sds_pool_checkpoint(p);
		if (rc) {
			return rc;
		}
	}
	return prepare(p, v, lba, n);
}

int
sds_pool_sync_marks(struct sds_pool *p)
{
	if (p->failed) {
		return -EIO;
	}
	return p->marks_unsynced ? sync_journal(p) : 0;
}

int
sds_vol_write(struct sds_pool *p, uint64_t vol_id, uint64_t lba0, uint32_t n0, const void *buf, unsigned flags)
{
	const uint8_t *in = buf;
	struct vol *v;
	int rc = check_io(p, vol_id, lba0, n0, &v);

	if (rc) {
		return rc;
	}
	p->st.writes++;
	if (sds_journal_used(&p->j) >= p->ckpt_thresh) {
		rc = sds_pool_checkpoint(p);
		if (rc) {
			return rc;
		}
	}

	/* Pass 1: allocate extents and mark owned grains dirty; one journal flush for all marks. */
	rc = prepare(p, v, lba0, n0);
	if (!rc) {
		rc = sds_pool_sync_marks(p);
	}
	if (rc) {
		return rc;
	}

	/* Pass 2: data. */
	for (uint64_t lba = lba0, n = n0; n;) {
		uint64_t off = lba % SDS_EXTENT_BLOCKS, extent_id;
		uint32_t g = (uint32_t)(off / SDS_GRAIN_BLOCKS), boff = (uint32_t)(off % SDS_GRAIN_BLOCKS);
		uint32_t cnt = SDS_GRAIN_BLOCKS - boff;
		uint64_t bit = 1ull << g;
		sds_ett_entry_t *e;

		if (cnt > n) {
			cnt = (uint32_t)n;
		}
		if (sds_bpt_lookup(&v->map, (uint32_t)(lba / SDS_EXTENT_BLOCKS), &extent_id) ||
		    !(e = sds_ett_get(&p->ett, extent_id))) {
			p->failed = 1;
			return -EUCLEAN;
		}
		if (!(e->owned_grains & bit)) {
			/* First write: the whole grain (zero-filled around the data); OWN after the flush. */
			uint64_t glba = e->phys_ref + (uint64_t)g * SDS_GRAIN_BLOCKS;
			const uint8_t *src = in;

			if (cnt != SDS_GRAIN_BLOCKS) {
				memset(p->grain, 0, SDS_GRAIN_BLOCKS * SDS_BLOCK_SIZE);
				memcpy(p->grain + (size_t)boff * SDS_BLOCK_SIZE, in, (size_t)cnt * SDS_BLOCK_SIZE);
				src = p->grain;
			}
			rc = p->dev->write(p->dev->ctx, glba, SDS_GRAIN_BLOCKS, src);
			if (!rc) {
				rc = pend_owned(p, extent_id, (uint16_t)g);
			}
			if (rc) {
				p->failed = 1;
				return rc;
			}
			for (uint32_t b = 0; b < SDS_GRAIN_BLOCKS; b++) {
				bir_set(p, glba + b, sds_crc32c(src + (size_t)b * SDS_BLOCK_SIZE, SDS_BLOCK_SIZE));
			}
			e->owned_grains |= bit;
			p->dirty[extent_id - 1] |= bit;
			p->st.grain_first_writes++;
		} else {
			uint64_t phys = e->phys_ref + off;

			/* A checkpoint inside pass 1 or 2 clears the marks: mark again if so. */
			rc = mark_dirty(p, e, g);
			if (rc < 0 || (rc == 1 && (rc = sync_journal(p)) != 0)) {
				return rc;
			}
			rc = p->dev->write(p->dev->ctx, phys, cnt, in);
			if (rc) {
				p->failed = 1;
				return rc;
			}
			for (uint32_t b = 0; b < cnt; b++) {
				bir_set(p, phys + b, sds_crc32c(in + (size_t)b * SDS_BLOCK_SIZE, SDS_BLOCK_SIZE));
			}
		}
		in += (size_t)cnt * SDS_BLOCK_SIZE;
		lba += cnt;
		n -= cnt;
	}
	if (flags & SDS_IO_FUA) {
		return sds_vol_flush(p);
	}
	return p->batch ? 0 : finalize_owned(p);
}

int
sds_vol_flush(struct sds_pool *p)
{
	int rc;

	if (p->failed) {
		return -EIO;
	}
	p->st.flushes++;
	rc = finalize_owned(p);
	return rc ? rc : sync_journal(p);
}

/* ---------------------------------------------------------------- self-check */
struct chk {
	struct sds_pool *p;
	uint8_t *seen;
	uint64_t mapped;
	uint32_t nlext;
};

static int
chk_visit(void *ctx, uint32_t key, uint64_t extent_id)
{
	struct chk *c = ctx;

	if (key >= c->nlext || !sds_ett_get(&c->p->ett, extent_id) || c->seen[extent_id - 1]) {
		return -EUCLEAN;
	}
	c->seen[extent_id - 1] = 1;
	c->mapped++;
	return 0;
}

int
sds_pool_check(struct sds_pool *p)
{
	struct chk c = { .p = p, .seen = calloc(p->ett.n ? p->ett.n : 1, 1) };
	int rc = 0;

	if (!c.seen) {
		return -ENOMEM;
	}
	for (uint32_t i = 0; i < SDS_MAX_VOLUMES && rc == 0; i++) {
		if (p->vols[i].used) {
			c.nlext = (uint32_t)div_up(p->vols[i].size_blocks, SDS_EXTENT_BLOCKS);
			rc = sds_bpt_check(&p->vols[i].map);
			if (!rc) {
				rc = sds_bpt_walk(&p->vols[i].map, chk_visit, &c);
			}
		}
	}
	/* Every valid extent belongs to exactly one volume: no leaks. */
	if (rc == 0 && c.mapped != p->ett.nvalid) {
		rc = -EUCLEAN;
	}
	free(c.seen);
	return rc;
}
