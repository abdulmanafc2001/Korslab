#include "korslab/pool.h"
#include "korslab/bptree.h"
#include "korslab/ett.h"
#include "korslab/journal.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ---------------------------------------------------------------- on-disk structures */
enum {
	J_MAP_NEW = 1,   /* a=vol_id u32=logical extent b=extent_id: allocate + map, atomically */
	J_OWN     = 2,   /* a=extent_id u16=grain: grain data is durable on disk */
	J_DIRTY   = 3,   /* a=extent_id u16=grain: grain may be overwritten in place this epoch */
	J_COW     = 4,   /* a=vol_id u32=logical extent b=child c=parent: allocate child of parent, remap */
	J_UNPARENT = 5,  /* a=extent_id b=parent: every grain is owned, drop the parent reference */
	J_DIRTY_EXT = 6, /* a=extent_id b=grain mask: those grains may be overwritten in place this epoch */
	J_MOVE    = 7,   /* a=extent_id u16=disk_id b=first block: its data now lives there (copied, flushed) */
	J_ZERO    = 8,   /* a=extent_id b=grains no longer owned c=of those, grains that now read as zeroes */
	J_UNMAP   = 9,   /* a=vol_id u32=logical extent b=extent_id: the volume no longer maps it (TRIM) */
};

/* Member state in disk_rec_t.flags, next to the superblock flags (enum nvx_sb_flags). */
enum {
	DREC_FAILED    = 0x10,  /* failed member: no device I/O, data needs a replacement + rebuild */
	DREC_DRAIN_ANY = 0x20,  /* draining may move extents to another tier */
	DREC_DRAINING  = 0x40,  /* no new extents; the drain moves its data to other disks */
	DREC_REMOVED   = 0x80,  /* drained and removed: no device, ids kept (data elsewhere) */
	DREC_STATE     = 0xf0,
};
#define MOVE_CKPT 256u   /* checkpoint after this many moves: bounds the recovery rescan (1 GiB) */

/* Pool member, in slot order (the Tier 0 disk is member 0). */
typedef struct __attribute__((packed)) {
	uint8_t  disk_uuid[16];
	uint64_t data_start;
	uint64_t disk_blocks;
	uint32_t nslabs;
	uint32_t base_slot;
	uint16_t disk_id;
	uint8_t  media_tier;
	uint8_t  flags;
	uint8_t  reserved[20];
} disk_rec_t;
_Static_assert(sizeof(disk_rec_t) == 64, "disk record is 64 bytes");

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
	uint32_t ndisks;
	disk_rec_t disks[NVX_POOL_MAX_DISKS];
	uint32_t carry_entries;  /* carried dirty grains: carry_rec_t at the end of the image */
	uint32_t carry_blocks;
	uint8_t  reserved[NVX_BLOCK_SIZE - 92 - NVX_POOL_MAX_DISKS * sizeof(disk_rec_t) - 8 - 4];
	uint32_t crc32c;
} ckpt_hdr_t;
_Static_assert(sizeof(ckpt_hdr_t) == NVX_BLOCK_SIZE, "checkpoint header is 4 KB");

typedef struct __attribute__((packed)) {
	uint64_t id;
	uint64_t size_blocks;
	uint64_t root_page;      /* page index inside the image's tree area */
	uint32_t npages;
	uint32_t pad;
	uint64_t nentries;
	char     name[64];
	uint8_t  tier;           /* preferred media tier or NVX_TIER_ANY */
	uint8_t  vflags;         /* VOL_SNAPSHOT */
	uint64_t origin_id;      /* snapshot: source volume; clone: source snapshot */
	uint8_t  reserved[14];
} vol_rec_t;
_Static_assert(sizeof(vol_rec_t) == 128, "volume record is 128 bytes");
#define VOLS_PER_BLOCK (NVX_BLOCK_SIZE / sizeof(vol_rec_t))

/*
 * Carried dirty grains: grains written in place during the epoch a checkpoint closes
 * may be overwritten in the next epoch without a new DIRTY record. Recovery rescans them.
 */
typedef struct __attribute__((packed)) {
	uint32_t slot;           /* ETT slot (extent_id - 1) */
	uint32_t pad;
	uint64_t grains;
} carry_rec_t;
_Static_assert(sizeof(carry_rec_t) == 16, "carry record is 16 bytes");
#define CARRY_PER_BLOCK (NVX_BLOCK_SIZE / sizeof(carry_rec_t))
#define VOL_SNAPSHOT 1u
#define VOL_THICK    2u
#define FLATTEN_OWNED (NVX_GRAINS_PER_EXT * 3 / 4)  /* flatten a child once it owns 75% */
#define CARRY_MAX_DEFAULT 16384u /* 1 GiB of grains: bounds the recovery rescan */
#define DIRTY_EXT_MAX_DEFAULT 2048u /* whole-extent DIRTY marks per epoch (8 GiB to rescan) */
#define PEND_MAX 4096u  /* first-written grains (256 MiB) that may wait for the next flush */

/* ---------------------------------------------------------------- in-memory state */
struct vol {
	int used;
	uint64_t id;
	char name[NVX_VOL_NAME_MAX + 1];
	uint64_t size_blocks;
	uint8_t tier;
	uint8_t snap;             /* read-only snapshot */
	uint8_t thick;            /* all extents allocated at creation */
	uint64_t origin;
	struct nvx_bptree map;
};

struct pdisk {
	struct nvx_blkdev *dev;
	nvx_superblock_t sb;
	struct nvx_layout l;
	uint32_t *bir;            /* CRC32C per disk block */
	uint8_t *bir_dirty;       /* bit per BIR page */
	int unflushed;            /* data written since this disk's last flush */
	uint64_t read_ios, write_ios, flushes;
	uint8_t state;            /* 0, DREC_FAILED, DREC_DRAINING or DREC_REMOVED (| DREC_DRAIN_ANY) */
	uint8_t missing;          /* degraded open: a member that was not passed in (no device, no BIR) */
	uint8_t failed;           /* I/O error or health check: no device use until replaced */
};

struct nvx_pool {
	struct pdisk d[NVX_POOL_MAX_DISKS]; /* member order = ETT disk order; d[0] is Tier 0 */
	uint32_t ndisks;
	struct nvx_ett ett;
	/*
	 * Per ETT slot. dirty: grains that may be written in place without a DIRTY record
	 * (journaled DIRTY/OWN this epoch, or carried by the checkpoint). touched: grains
	 * written this epoch; the next checkpoint carries them.
	 */
	uint64_t *dirty;
	uint64_t *touched;
	/*
	 * Per ETT slot, degraded open: grains on a missing member that recovery could not
	 * rescan. Every checkpoint carries them, so the open that finds the member again
	 * rescans them.
	 */
	uint64_t *stale;
	uint32_t nmissing;        /* members that are missing (degraded) */
	uint32_t nfailed;         /* members marked failed (no I/O, until replaced) */
	int fail_dirty;           /* a failure was auto-detected and not yet checkpointed */
	struct nvx_journal j;
	struct vol vols[NVX_MAX_VOLUMES];
	uint32_t nvols;
	uint64_t next_vol_id;
	uint64_t generation;
	uint32_t cur_slot;
	uint64_t area_blocks;
	uint64_t ckpt_thresh;
	uint32_t carry_max;       /* grains a checkpoint may carry */
	uint32_t dirty_ext_max;   /* whole-extent DIRTY marks allowed per epoch */
	uint32_t dirty_ext_used;  /* whole-extent DIRTY marks this epoch */
	uint8_t *grain;           /* 64 KB scratch */
	uint32_t crc_zero;        /* CRC32C of a zero block */
	struct { uint64_t extent_id; uint16_t grain; } *pend; /* first writes awaiting OWN */
	uint32_t npend, cappend;
	int batch;                /* inside nvx_pool_batch_begin/end */
	int marks_unsynced;       /* DIRTY records appended but not yet flushed */
	int failed;
	struct nvx_pool_stats st;
	/*
	 * Members holding the journal ring and the checkpoints (spec 3.4: "mirrored on 2
	 * Tier 0 disks when available"): meta[0] = 0, the primary; meta[1], if any, the
	 * mirror. Every journal and checkpoint write goes to each; the journal writes through
	 * jdev, which fans out to the ring of every metadata member.
	 */
	uint32_t meta[2];
	uint32_t nmeta;
	struct nvx_blkdev jdev;
	uint32_t drain_cursor;    /* next ETT slot the drain looks at */
	uint32_t flatten_cursor;  /* next ETT slot the background flattener looks at */
	uint32_t moves_since_ckpt;
};

#define T0(p) (&(p)->d[0])
#define META(p, m) (&(p)->d[(p)->meta[m]])

static uint64_t
div_up(uint64_t a, uint64_t b)
{
	return (a + b - 1) / b;
}

static uint32_t
pool_tag(const nvx_superblock_t *sb)
{
	return nvx_crc32c(sb->pool_uuid, sizeof(sb->pool_uuid));
}

static uint32_t
hdr_crc(ckpt_hdr_t *h)
{
	uint32_t saved = h->crc32c, crc;

	h->crc32c = 0;
	crc = nvx_crc32c(h, sizeof(*h));
	h->crc32c = saved;
	return crc;
}

static uint64_t
hdr_lba(const struct nvx_layout *l, uint32_t slot)
{
	return l->meta_start + slot;
}

static uint64_t
area_lba(const struct nvx_layout *l, uint64_t area_blocks, uint32_t slot)
{
	return l->meta_start + 2 + (uint64_t)slot * area_blocks;
}

static int
is_tier0(const nvx_superblock_t *sb)
{
	return (sb->flags & NVX_SB_TIER0) && sb->journal_blocks != 0 && sb->reactors != 0 && sb->meta_blocks >= 8;
}

static int
read_mounted(struct nvx_blkdev *dev, nvx_superblock_t *sb, struct nvx_layout *l)
{
	struct nvx_mount_info mi;
	int rc = nvx_mount(dev, sb, &mi);

	if (rc) {
		return rc;
	}
	if (!is_tier0(sb)) {
		return -EMEDIUMTYPE; /* a pool starts on a disk with the Tier 0 journal and metadata regions */
	}
	nvx_sb_to_layout(sb, l);
	return 0;
}

/* Valid header in slot s of this Tier 0 disk, with a sane member table, or -EUCLEAN. */
static int
read_hdr(struct nvx_blkdev *dev, const nvx_superblock_t *sb, const struct nvx_layout *l, uint32_t s,
	 ckpt_hdr_t *h)
{
	uint64_t area = (l->meta_blocks - 2) / 2, slots = 0;
	int self = 0, mirrors = 0;
	int rc = dev->read(dev->ctx, hdr_lba(l, s), 1, h);

	if (rc) {
		return rc;
	}
	if (h->magic != NVX_CKPT_MAGIC || hdr_crc(h) != h->crc32c || h->slot != s ||
	    memcmp(h->pool_uuid, sb->pool_uuid, 16) != 0 || h->image_blocks > area || h->ndisks == 0 ||
	    h->ndisks > NVX_POOL_MAX_DISKS) {
		return -EUCLEAN;
	}
	for (uint32_t i = 0; i < h->ndisks; i++) {
		const disk_rec_t *r = &h->disks[i];

		if (r->base_slot != slots || r->nslabs == 0) {
			return -EUCLEAN;
		}
		for (uint32_t k = 0; k < i; k++) {
			if (h->disks[k].disk_id == r->disk_id || memcmp(h->disks[k].disk_uuid, r->disk_uuid, 16) == 0) {
				return -EUCLEAN;
			}
		}
		slots += (uint64_t)r->nslabs * NVX_EXTENTS_PER_SLAB;
	}
	/*
	 * The disk it was read from must be the primary (member 0) or the one metadata
	 * mirror named by the member table, with the same slab geometry.
	 */
	for (uint32_t i = 0; i < h->ndisks; i++) {
		const disk_rec_t *r = &h->disks[i];

		if (i > 0 && (r->flags & NVX_SB_TIER0)) {
			mirrors++;
		}
		if (memcmp(r->disk_uuid, sb->disk_uuid, 16) == 0) {
			self = (i == 0 || (r->flags & NVX_SB_TIER0)) && r->nslabs == sb->nslabs &&
			       r->data_start == sb->data_start;
		}
	}
	return slots == h->ett_slots && self && mirrors <= 1 ? 0 : -EUCLEAN;
}

/* ---------------------------------------------------------------- disks */
/* Member holding a valid extent's data: its home disk, or where it was moved. */
static struct pdisk *
ext_disk(struct nvx_pool *p, const nvx_ett_entry_t *e)
{
	return &p->d[nvx_ett_data_disk(&p->ett, e)];
}

/* Device of a removed member: it holds no data, so nothing reads or writes it. */
static int
removed_rw(void *ctx, uint64_t lba, uint32_t n, void *buf)
{
	(void)ctx;
	(void)lba;
	(void)n;
	(void)buf;
	return -ENODEV;
}

static int
removed_wr(void *ctx, uint64_t lba, uint32_t n, const void *buf)
{
	(void)ctx;
	(void)lba;
	(void)n;
	(void)buf;
	return -ENODEV;
}

static int
removed_flush(void *ctx)
{
	(void)ctx;
	return 0;
}

static struct nvx_blkdev removed_dev = { .read = removed_rw, .write = removed_wr, .flush = removed_flush };

static int
disk_flush(struct pdisk *d)
{
	int rc = d->dev->flush(d->dev->ctx);

	if (!rc) {
		d->unflushed = 0;
		d->flushes++;
	}
	return rc;
}

static int
disk_index(const struct nvx_pool *p, const struct pdisk *d)
{
	for (uint32_t i = 0; i < p->ndisks; i++) {
		if (&p->d[i] == d) {
			return (int)i;
		}
	}
	return -1;
}

static int
disk_is_meta(const struct nvx_pool *p, uint32_t i)
{
	return i == 0 || (p->d[i].sb.flags & NVX_SB_TIER0) != 0;
}

/*
 * Mark a member failed: stop all I/O to it, never allocate there again, and remember
 * that the member table must be checkpointed. The Tier 0 disk and the metadata mirror
 * stay fatal (-EIO): losing either loses the checkpoints or journal.
 */
static int
mark_failed_internal(struct nvx_pool *p, uint32_t i)
{
	struct pdisk *d = &p->d[i];

	if (disk_is_meta(p, i)) {
		p->failed = 1;
		return -EIO;
	}
	if (d->failed) {
		return 0;
	}
	d->failed = 1;
	d->state = (uint8_t)((d->state & ~(DREC_DRAINING | DREC_DRAIN_ANY)) | DREC_FAILED);
	p->ett.d[i].noalloc = 1;
	p->nfailed++;
	p->fail_dirty = 1;
	return 0;
}

static void
io_failed(struct nvx_pool *p, struct pdisk *d)
{
	int i = disk_index(p, d);

	if (i < 0 || mark_failed_internal(p, (uint32_t)i)) {
		p->failed = 1;
	}
}

/* ---------------------------------------------------------------- metadata members */
/* Flush every member that holds the journal and checkpoints. */
static int
meta_flush(struct nvx_pool *p)
{
	int rc = 0;

	for (uint32_t m = 0; m < p->nmeta && !rc; m++) {
		rc = disk_flush(META(p, m));
	}
	return rc;
}

/* jdev: the journal ring as one device; lba is relative to the ring region. */
static int
jdev_write(void *ctx, uint64_t lba, uint32_t n, const void *buf)
{
	struct nvx_pool *p = ctx;
	int rc = 0;

	for (uint32_t m = 0; m < p->nmeta && !rc; m++) {
		struct pdisk *d = META(p, m);

		rc = d->dev->write(d->dev->ctx, d->l.journal_start + lba, n, buf);
	}
	return rc;
}

static int
jdev_read(void *ctx, uint64_t lba, uint32_t n, void *buf)
{
	struct nvx_pool *p = ctx;
	struct pdisk *d = META(p, 0);

	return d->dev->read(d->dev->ctx, d->l.journal_start + lba, n, buf);
}

static int
jdev_flush(void *ctx)
{
	return meta_flush(ctx);
}

/* Write the same blocks at the same offset of every metadata member's meta region. */
static int
meta_write(struct nvx_pool *p, uint64_t off, uint32_t n, const void *buf)
{
	int rc = 0;

	for (uint32_t m = 0; m < p->nmeta && !rc; m++) {
		struct pdisk *d = META(p, m);

		rc = d->dev->write(d->dev->ctx, d->l.meta_start + off, n, buf);
	}
	return rc;
}

/* A mirror must have exactly the primary's journal ring and metadata area. */
static int
mirror_layout_ok(const struct nvx_layout *t0, const struct nvx_layout *m)
{
	return m->journal_blocks == t0->journal_blocks && m->reactors == t0->reactors &&
	       m->meta_blocks == t0->meta_blocks;
}

/* After the members are attached: find the metadata mirror (a Tier 0 member other than 0). */
static int
setup_meta(struct nvx_pool *p)
{
	p->meta[0] = 0;
	p->nmeta = 1;
	for (uint32_t i = 1; i < p->ndisks; i++) {
		if (!(p->d[i].sb.flags & NVX_SB_TIER0)) {
			continue;
		}
		if (p->nmeta == 2 || !mirror_layout_ok(&T0(p)->l, &p->d[i].l)) {
			return -EUCLEAN;
		}
		p->meta[p->nmeta++] = i;
	}
	return 0;
}

/* Flush every disk with data writes not yet flushed. A failed data disk is skipped. */
static int
flush_data(struct nvx_pool *p)
{
	int first = 0;

	for (uint32_t i = 0; i < p->ndisks; i++) {
		struct pdisk *d = &p->d[i];
		int rc;

		if (d->missing || d->failed || !d->unflushed) {
			continue;
		}
		rc = disk_flush(d);
		if (!rc) {
			continue;
		}
		if (disk_is_meta(p, i)) {
			p->failed = 1;
			return rc;
		}
		mark_failed_internal(p, i);
		first = first ? first : rc;
	}
	return first;
}

static int
data_write(struct nvx_pool *p, struct pdisk *d, uint64_t lba, uint32_t n, const void *buf)
{
	int rc;

	if (d->missing || d->failed) {
		return -EIO;
	}
	d->unflushed = 1;
	d->write_ios++;
	rc = d->dev->write(d->dev->ctx, lba, n, buf);
	if (rc) {
		io_failed(p, d);
	}
	return rc;
}

/* Zero data blocks: same durability as data_write (the next flush). */
static int
data_zero(struct nvx_pool *p, struct pdisk *d, uint64_t lba, uint32_t n)
{
	int rc;

	if (n == 0) {
		return 0;
	}
	if (d->missing || d->failed) {
		return -EIO;
	}
	d->unflushed = 1;
	d->write_ios++;
	rc = nvx_blkdev_write_zeroes(d->dev, lba, n);
	if (rc) {
		io_failed(p, d);
	}
	return rc;
}

/*
 * Add a mounted member to the in-memory pool: ETT slots, BIR, per-slot dirty bits.
 * On failure nothing changes.
 */
static int
attach_member(struct nvx_pool *p, struct nvx_blkdev *dev, const nvx_superblock_t *sb, uint8_t state)
{
	struct pdisk *d = &p->d[p->ndisks];
	uint64_t *dirty;
	int idx;

	if (p->ndisks == NVX_POOL_MAX_DISKS) {
		return -E2BIG;
	}
	memset(d, 0, sizeof(*d));
	d->dev = dev;
	d->sb = *sb;
	d->state = state;
	d->failed = (state & DREC_FAILED) != 0;
	nvx_sb_to_layout(sb, &d->l);
	if (!(state & (DREC_REMOVED | DREC_FAILED)) && dev != &removed_dev) {
		d->bir = aligned_alloc(NVX_BLOCK_SIZE, d->l.bir_blocks * NVX_BLOCK_SIZE);
		d->bir_dirty = calloc(div_up(d->l.bir_blocks, 8), 1);
		if (!d->bir || !d->bir_dirty) {
			goto nomem;
		}
		memset(d->bir, 0, d->l.bir_blocks * NVX_BLOCK_SIZE);
	}
	idx = nvx_ett_add_disk(&p->ett, sb->nslabs * NVX_EXTENTS_PER_SLAB, sb->data_start, sb->disk_id, sb->media_tier);
	if (idx < 0) {
		free(d->bir);
		free(d->bir_dirty);
		return idx;
	}
	dirty = realloc(p->dirty, (size_t)p->ett.n * sizeof(uint64_t));
	if (!dirty) {
		nvx_ett_remove_last_disk(&p->ett);
		goto nomem;
	}
	p->dirty = dirty;
	dirty = realloc(p->touched, (size_t)p->ett.n * sizeof(uint64_t));
	if (!dirty) {
		nvx_ett_remove_last_disk(&p->ett);
		goto nomem;
	}
	p->touched = dirty;
	dirty = realloc(p->stale, (size_t)p->ett.n * sizeof(uint64_t));
	if (!dirty) {
		nvx_ett_remove_last_disk(&p->ett);
		goto nomem;
	}
	p->stale = dirty;
	memset(&p->dirty[p->ett.d[idx].base], 0, (size_t)p->ett.d[idx].n * sizeof(uint64_t));
	memset(&p->touched[p->ett.d[idx].base], 0, (size_t)p->ett.d[idx].n * sizeof(uint64_t));
	memset(&p->stale[p->ett.d[idx].base], 0, (size_t)p->ett.d[idx].n * sizeof(uint64_t));
	d->missing = !(state & (DREC_REMOVED | DREC_FAILED)) && dev == &removed_dev;
	p->nmissing += d->missing;
	p->nfailed += d->failed;
	p->ett.d[idx].noalloc = (state & (DREC_DRAINING | DREC_REMOVED | DREC_FAILED)) != 0 || d->missing;
	p->ndisks++;
	return 0;
nomem:
	free(d->bir);
	free(d->bir_dirty);
	return -ENOMEM;
}

static int
attach_disk(struct nvx_pool *p, struct nvx_blkdev *dev, const nvx_superblock_t *sb)
{
	return attach_member(p, dev, sb, 0);
}

/*
 * A member without a device, from its record in the checkpoint header: removed, or (a
 * degraded open) missing. No BIR; nothing reads or writes it.
 */
static int
attach_absent(struct nvx_pool *p, const disk_rec_t *r)
{
	struct nvx_format_opts fo = { 0 };
	struct nvx_layout l;
	nvx_superblock_t sb;

	memset(&sb, 0, sizeof(sb));
	memcpy(sb.pool_uuid, T0(p)->sb.pool_uuid, 16);
	memcpy(sb.disk_uuid, r->disk_uuid, 16);
	sb.disk_id = r->disk_id;
	sb.media_tier = r->media_tier;
	sb.flags = r->flags & (uint8_t)~DREC_STATE;
	sb.block_size = NVX_BLOCK_SIZE;
	sb.slab_blocks = NVX_SLAB_BLOCKS;
	sb.disk_blocks = r->disk_blocks;
	sb.data_start = r->data_start;
	sb.nslabs = r->nslabs;
	/* Absent members are data disks: rebuild the full layout from their geometry. */
	if (nvx_layout_compute(r->disk_blocks, &fo, &l) == 0 && l.data_start == r->data_start &&
	    l.nslabs == r->nslabs) {
		sb.bir_start = l.bir_start;
		sb.bir_blocks = l.bir_blocks;
		sb.smap_a_start = l.smap_a_start;
		sb.smap_b_start = l.smap_b_start;
		sb.smap_blocks = l.smap_blocks;
		sb.journal_start = l.journal_start;
		sb.journal_blocks = l.journal_blocks;
		sb.meta_start = l.meta_start;
		sb.meta_blocks = l.meta_blocks;
		sb.reactors = l.reactors;
	}
	snprintf(sb.label, sizeof(sb.label), (r->flags & DREC_REMOVED) ? "(removed)" :
		 (r->flags & DREC_FAILED) ? "(failed)" : "(missing)");
	return attach_member(p, &removed_dev, &sb, r->flags & DREC_STATE);
}

static void
detach_last_disk(struct nvx_pool *p)
{
	struct pdisk *d = &p->d[p->ndisks - 1];

	if (p->nmeta > 1 && p->meta[p->nmeta - 1] == p->ndisks - 1) {
		p->nmeta--;
	}
	nvx_ett_remove_last_disk(&p->ett);
	free(d->bir);
	free(d->bir_dirty);
	p->nmissing -= d->missing;
	p->nfailed -= d->failed;
	memset(d, 0, sizeof(*d));
	p->ndisks--;
}

/* ---------------------------------------------------------------- volumes */
static struct vol *
vol_get(struct nvx_pool *p, uint64_t id)
{
	for (uint32_t i = 0; i < NVX_MAX_VOLUMES; i++) {
		if (p->vols[i].used && p->vols[i].id == id) {
			return &p->vols[i];
		}
	}
	return NULL;
}

static struct vol *
vol_slot(struct nvx_pool *p)
{
	for (uint32_t i = 0; i < NVX_MAX_VOLUMES; i++) {
		if (!p->vols[i].used) {
			return &p->vols[i];
		}
	}
	return NULL;
}

/* ---------------------------------------------------------------- sharing (spec 4.2) */
/*
 * Drop one reference. An extent that reaches zero is freed (reusable after the next
 * checkpoint) and releases its own parent, and so on up the chain.
 */
static int
unref(struct nvx_pool *p, uint64_t id)
{
	while (id) {
		nvx_ett_entry_t *e = nvx_ett_get(&p->ett, id);
		uint64_t parent;

		if (!e || e->refcount == 0) {
			return -EUCLEAN;
		}
		if (--e->refcount) {
			return 0;
		}
		parent = e->parent_extent_id;
		p->dirty[id - 1] = 0;
		p->touched[id - 1] = 0;
		nvx_ett_free(&p->ett, id);
		id = parent;
	}
	return 0;
}

/* Parent hops from e to the end of its chain; -EUCLEAN if broken or too long. */
static int
chain_depth(struct nvx_pool *p, const nvx_ett_entry_t *e)
{
	int d = 0;

	while (e->parent_extent_id) {
		if (++d > (int)NVX_COW_MAX_DEPTH || !(e = nvx_ett_get(&p->ett, e->parent_extent_id))) {
			return -EUCLEAN;
		}
	}
	return d;
}

/*
 * Extent whose blocks hold grain g as seen through e: e itself if it owns the grain,
 * else the nearest owning ancestor. NULL: the grain reads as zeroes (never written, or
 * deallocated at some level).
 */
static int
grain_src(struct nvx_pool *p, nvx_ett_entry_t *e, uint32_t g, nvx_ett_entry_t **src)
{
	uint64_t bit = 1ull << g;

	for (uint32_t hop = 0;; hop++) {
		if (e->zeroed_grains & bit) {
			break;
		}
		if (e->owned_grains & bit) {
			*src = e;
			return 0;
		}
		if (!e->parent_extent_id) {
			break;
		}
		if (hop == NVX_COW_MAX_DEPTH || !(e = nvx_ett_get(&p->ett, e->parent_extent_id))) {
			return -EUCLEAN;
		}
	}
	*src = NULL;
	return 0;
}

/* Degraded open: 1 if e or an extent of its parent chain has its data on an unavailable member. */
static int
chain_missing(struct nvx_pool *p, const nvx_ett_entry_t *e)
{
	for (uint32_t hop = 0; e && hop <= NVX_COW_MAX_DEPTH; hop++) {
		struct pdisk *d = ext_disk(p, e);

		if (d->missing || d->failed) {
			return 1;
		}
		e = e->parent_extent_id ? nvx_ett_get(&p->ett, e->parent_extent_id) : NULL;
	}
	return 0;
}

struct refcnt {
	struct nvx_pool *p;
	uint32_t *cnt;            /* references found, per slot */
	uint16_t *last;           /* index + 1 of the last volume that mapped the slot */
	uint16_t vi;
	uint32_t nlext;
	uint64_t mapped;
};

static int
refcnt_visit(void *ctx, uint32_t key, uint64_t extent_id)
{
	struct refcnt *c = ctx;

	if (key >= c->nlext || !nvx_ett_get(&c->p->ett, extent_id) || c->last[extent_id - 1] == c->vi) {
		return -EUCLEAN; /* outside the volume, dangling, or mapped twice by one volume */
	}
	c->last[extent_id - 1] = c->vi;
	c->cnt[extent_id - 1]++;
	c->mapped++;
	return 0;
}

/*
 * Every valid extent: HOME geometry, refcount = map references + children, chain depth
 * within bounds, and in use (refcount > 0 means referenced: no leaks).
 */
static int
check_refs(struct nvx_pool *p)
{
	struct refcnt c = { .p = p };
	int rc = 0;

	c.cnt = calloc(p->ett.n ? p->ett.n : 1, sizeof(*c.cnt));
	c.last = calloc(p->ett.n ? p->ett.n : 1, sizeof(*c.last));
	if (!c.cnt || !c.last) {
		rc = -ENOMEM;
		goto out;
	}
	for (uint32_t i = 0; i < NVX_MAX_VOLUMES && !rc; i++) {
		if (p->vols[i].used) {
			c.vi = (uint16_t)(i + 1);
			c.nlext = (uint32_t)div_up(p->vols[i].size_blocks, NVX_EXTENT_BLOCKS);
			rc = nvx_bpt_walk(&p->vols[i].map, refcnt_visit, &c);
		}
	}
	for (uint32_t i = 0; i < p->ett.n && !rc; i++) {
		const nvx_ett_entry_t *e = &p->ett.e[i];

		if (e->flags & NVX_ETT_HOSTED) {
			/* Data moved here from another disk; never on a removed member. */
			if (!nvx_ett_hosted_consistent(&p->ett, i) ||
			    (p->d[nvx_ett_slot_disk(&p->ett, i)].state & DREC_REMOVED)) {
				rc = -EUCLEAN;
			}
			continue;
		}
		if (!(e->flags & NVX_ETT_VALID)) {
			continue;
		}
		if (!nvx_ett_entry_consistent(&p->ett, i) || chain_depth(p, e) < 0 ||
		    (ext_disk(p, e)->state & DREC_REMOVED)) {
			rc = -EUCLEAN;
		} else if (e->parent_extent_id) {
			c.cnt[e->parent_extent_id - 1]++;
		}
	}
	for (uint32_t i = 0; i < p->ett.n && !rc; i++) {
		if ((p->ett.e[i].flags & NVX_ETT_VALID) && p->ett.e[i].refcount != c.cnt[i]) {
			rc = -EUCLEAN;
		}
	}
out:
	free(c.cnt);
	free(c.last);
	return rc;
}

/* ---------------------------------------------------------------- BIR */
static void
bir_set(struct pdisk *d, uint64_t lba, uint32_t crc)
{
	uint64_t page = lba * 4 / NVX_BLOCK_SIZE;

	d->bir[lba] = crc;
	d->bir_dirty[page / 8] |= (uint8_t)(1u << (page % 8));
}

static int
bir_flush_pages(struct pdisk *d)
{
	uint64_t npages = d->l.bir_blocks;

	for (uint64_t pg = 0; pg < npages;) {
		uint64_t run = 0;
		int rc;

		while (pg + run < npages && (d->bir_dirty[(pg + run) / 8] & (1u << ((pg + run) % 8)))) {
			run++;
		}
		if (run == 0) {
			pg++;
			continue;
		}
		rc = d->dev->write(d->dev->ctx, d->l.bir_start + pg, (uint32_t)run,
				   (const uint8_t *)d->bir + pg * NVX_BLOCK_SIZE);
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

	memcpy(ip->img + (ip->tree_off + page_no) * NVX_BLOCK_SIZE, page, NVX_BLOCK_SIZE);
	return 0;
}

/* Image size for an extent table of ett_n slots and the current volumes. */
static uint64_t
image_blocks(struct nvx_pool *p, uint64_t ett_n)
{
	uint64_t tree_pages = 0;

	for (uint32_t i = 0; i < NVX_MAX_VOLUMES; i++) {
		if (p->vols[i].used) {
			tree_pages += nvx_bpt_pages(&p->vols[i].map);
		}
	}
	return div_up(ett_n, NVX_ETT_PER_BLOCK) + div_up(p->nvols, VOLS_PER_BLOCK) + tree_pages;
}

/*
 * Grains of slot i the next checkpoint carries: written this epoch and still owned, plus
 * the stale grains of a missing member (always: they must be rescanned when it returns).
 */
static uint64_t
carry_bits(struct nvx_pool *p, uint32_t i)
{
	const nvx_ett_entry_t *e = &p->ett.e[i];

	return (e->flags & NVX_ETT_VALID) ? (p->touched[i] | p->stale[i]) & e->owned_grains : 0;
}

/*
 * Keep in touched only what the next checkpoint will carry: owned grains of live
 * extents, at most carry_max of them (in slot order). Dropping grains is always safe:
 * they just need a DIRTY record again before their next overwrite.
 */
static void
select_carry(struct nvx_pool *p)
{
	uint64_t budget = p->carry_max;

	for (uint32_t i = 0; i < p->ett.n; i++) {
		const nvx_ett_entry_t *e = &p->ett.e[i];
		uint64_t m = (e->flags & NVX_ETT_VALID) ? p->touched[i] & e->owned_grains : 0;
		uint32_t c = (uint32_t)__builtin_popcountll(m);

		if (c > budget) {
			/* Keep the lowest `budget` grains of this slot. */
			uint64_t keep = 0;

			for (uint64_t left = budget; left && m; left--) {
				uint64_t low = m & -m;

				keep |= low;
				m &= ~low;
			}
			m = keep;
			c = (uint32_t)budget;
		}
		p->touched[i] = m;
		budget -= c;
	}
}

static uint32_t
carry_count(struct nvx_pool *p)
{
	uint32_t n = 0;

	for (uint32_t i = 0; i < p->ett.n; i++) {
		n += carry_bits(p, i) != 0;
	}
	return n;
}

static int
write_checkpoint(struct nvx_pool *p, uint64_t gen, uint32_t slot, uint64_t jstart)
{
	struct pdisk *t0 = T0(p);
	uint64_t ett_blocks = div_up(p->ett.n, NVX_ETT_PER_BLOCK);
	uint64_t vol_blocks = div_up(p->nvols, VOLS_PER_BLOCK), img_blocks, page = 0;
	struct img_put ip;
	ckpt_hdr_t *h = NULL;
	vol_rec_t *vr;
	uint8_t *img;
	uint32_t vi = 0;
	int rc;

	uint32_t ncarry = carry_count(p), ci = 0;
	uint64_t carry_blocks = div_up(ncarry, CARRY_PER_BLOCK);
	carry_rec_t *cr;

	img_blocks = image_blocks(p, p->ett.n) + carry_blocks;
	if (img_blocks > p->area_blocks) {
		return -ENOSPC; /* metadata area too small for this pool */
	}
	img = aligned_alloc(NVX_BLOCK_SIZE, img_blocks * NVX_BLOCK_SIZE);
	h = aligned_alloc(NVX_BLOCK_SIZE, NVX_BLOCK_SIZE);
	if (!img || !h) {
		rc = -ENOMEM;
		goto out;
	}
	memset(img, 0, img_blocks * NVX_BLOCK_SIZE);
	for (uint64_t b = 0; b < ett_blocks; b++) {
		uint64_t first = b * NVX_ETT_PER_BLOCK, cnt = p->ett.n - first;

		if (cnt > NVX_ETT_PER_BLOCK) {
			cnt = NVX_ETT_PER_BLOCK;
		}
		memcpy(img + b * NVX_BLOCK_SIZE, &p->ett.e[first], cnt * sizeof(nvx_ett_entry_t));
	}
	vr = (vol_rec_t *)(img + ett_blocks * NVX_BLOCK_SIZE);
	ip.img = img;
	ip.tree_off = ett_blocks + vol_blocks;
	for (uint32_t i = 0; i < NVX_MAX_VOLUMES; i++) {
		struct vol *v = &p->vols[i];
		uint64_t root_page;

		if (!v->used) {
			continue;
		}
		vr[vi].id = v->id;
		vr[vi].size_blocks = v->size_blocks;
		vr[vi].npages = nvx_bpt_pages(&v->map);
		vr[vi].nentries = v->map.nentries;
		vr[vi].tier = v->tier;
		vr[vi].vflags = (v->snap ? VOL_SNAPSHOT : 0) | (v->thick ? VOL_THICK : 0);
		vr[vi].origin_id = v->origin;
		memcpy(vr[vi].name, v->name, sizeof(v->name));
		rc = nvx_bpt_save(&v->map, v->id, gen, page, img_put_page, &ip, &root_page);
		if (rc) {
			goto out;
		}
		vr[vi].root_page = root_page;
		page += vr[vi].npages;
		vi++;
	}
	cr = (carry_rec_t *)(img + (ett_blocks + vol_blocks + page) * NVX_BLOCK_SIZE);
	for (uint32_t i = 0; i < p->ett.n; i++) {
		uint64_t m = carry_bits(p, i);

		if (m) {
			cr[ci].slot = i;
			cr[ci].grains = m;
			ci++;
		}
	}

	/* Image on every metadata member and flushed there before any header names it. */
	rc = meta_write(p, area_lba(&t0->l, p->area_blocks, slot) - t0->l.meta_start, (uint32_t)img_blocks, img);
	if (!rc) {
		rc = meta_flush(p);
	}
	if (rc) {
		goto out;
	}
	memset(h, 0, sizeof(*h));
	h->magic = NVX_CKPT_MAGIC;
	h->generation = gen;
	h->journal_start_seq = jstart;
	memcpy(h->pool_uuid, t0->sb.pool_uuid, 16);
	h->slot = slot;
	h->ett_slots = p->ett.n;
	h->ett_blocks = (uint32_t)ett_blocks;
	h->vol_blocks = (uint32_t)vol_blocks;
	h->nvols = p->nvols;
	h->tree_pages = (uint32_t)page;
	h->next_vol_id = p->next_vol_id;
	h->image_blocks = img_blocks;
	h->carry_entries = ncarry;
	h->carry_blocks = (uint32_t)carry_blocks;
	h->image_crc = nvx_crc32c(img, img_blocks * NVX_BLOCK_SIZE);
	h->ndisks = p->ndisks;
	for (uint32_t i = 0; i < p->ndisks; i++) {
		disk_rec_t *r = &h->disks[i];
		const struct pdisk *d = &p->d[i];

		memcpy(r->disk_uuid, d->sb.disk_uuid, 16);
		r->data_start = d->sb.data_start;
		r->disk_blocks = d->sb.disk_blocks;
		r->nslabs = d->sb.nslabs;
		r->base_slot = p->ett.d[i].base;
		r->disk_id = d->sb.disk_id;
		r->media_tier = d->sb.media_tier;
		r->flags = (uint8_t)((d->sb.flags & ~DREC_STATE) | d->state);
	}
	h->crc32c = hdr_crc(h);
	/*
	 * The checkpoint commits when its header is durable on any metadata member: the
	 * images are already on all of them, so open may take whichever copy is newest.
	 */
	rc = meta_write(p, hdr_lba(&t0->l, slot) - t0->l.meta_start, 1, h);
	if (!rc) {
		rc = meta_flush(p);
	}
out:
	free(img);
	free(h);
	return rc;
}

int
nvx_pool_checkpoint(struct nvx_pool *p)
{
	uint32_t slot = 1 - p->cur_slot;
	uint64_t jstart = nvx_journal_next_seq(&p->j);
	int rc;

	if (p->failed) {
		return -EIO;
	}
	select_carry(p);
	/*
	 * 1. Everything acknowledged so far, data (all usable disks) and journal, becomes
	 * durable. A data disk that fails here is marked failed and skipped: the failure
	 * itself is what this checkpoint must persist.
	 */
	rc = nvx_journal_commit(&p->j);
	for (uint32_t i = 0; i < p->ndisks && !rc; i++) {
		struct pdisk *d = &p->d[i];
		int e;

		if (d->missing || d->failed) {
			continue;
		}
		e = disk_flush(d);
		if (e) {
			if (disk_is_meta(p, i)) {
				rc = e;
			} else {
				mark_failed_internal(p, i);
			}
		}
	}
	/* 2. BIR pages now match the data on disk (written in place on each disk). */
	for (uint32_t i = 0; i < p->ndisks && !rc; i++) {
		struct pdisk *d = &p->d[i];
		int e;

		if (!d->bir || d->missing || d->failed) {
			continue;
		}
		e = bir_flush_pages(d);
		/* The header (on Tier 0) must not become durable before other disks' BIR pages. */
		if (!e && i > 0) {
			e = disk_flush(d);
		}
		if (e) {
			if (disk_is_meta(p, i)) {
				rc = e;
			} else {
				mark_failed_internal(p, i);
			}
		}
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
	nvx_journal_reset(&p->j, p->generation, jstart);
	/* The new epoch may overwrite what the image carried without journaling again. */
	for (uint32_t i = 0; i < p->ett.n; i++) {
		p->dirty[i] = carry_bits(p, i);
	}
	memset(p->touched, 0, (size_t)p->ett.n * sizeof(uint64_t));
	p->dirty_ext_used = 0;
	for (uint32_t i = 0; i < p->ndisks; i++) {
		if (p->d[i].bir_dirty) {
			memset(p->d[i].bir_dirty, 0, div_up(p->d[i].l.bir_blocks, 8));
		}
	}
	nvx_ett_release_deferred(&p->ett);
	p->moves_since_ckpt = 0;
	p->fail_dirty = 0;
	p->st.checkpoints++;
	return 0;
}

static int
jappend(struct nvx_pool *p, uint8_t type, uint64_t a, uint32_t u32, uint16_t u16, uint64_t b, uint64_t c)
{
	nvx_jrec_t r = { .type = type, .u16 = u16, .u32 = u32, .a = a, .b = b, .c = c };
	int rc = nvx_journal_append(&p->j, &r);

	if (rc == -ENOSPC) {
		/*
		 * Ring full: checkpoint (it covers all in-memory state), then log the record
		 * again in the new epoch. Records are idempotent, and a DIRTY mark must be in
		 * the epoch whose recovery will rescan the grain.
		 */
		rc = nvx_pool_checkpoint(p);
		if (!rc) {
			rc = nvx_journal_append(&p->j, &r);
		}
	}
	if (rc) {
		p->failed = 1;
	}
	return rc;
}

/* ---------------------------------------------------------------- create / open / close */
static int
pool_alloc(struct nvx_blkdev *dev, const nvx_superblock_t *sb, struct nvx_pool **out)
{
	struct nvx_pool *p = calloc(1, sizeof(*p));
	uint64_t ring_blocks;
	int rc;

	if (!p) {
		return -ENOMEM;
	}
	nvx_ett_init(&p->ett);
	rc = attach_disk(p, dev, sb);
	if (rc) {
		free(p);
		return rc;
	}
	ring_blocks = T0(p)->l.journal_blocks / T0(p)->l.reactors;
	p->area_blocks = (T0(p)->l.meta_blocks - 2) / 2;
	p->grain = aligned_alloc(NVX_BLOCK_SIZE, NVX_GRAIN_BLOCKS * NVX_BLOCK_SIZE);
	{
		static const uint8_t zero_block[NVX_BLOCK_SIZE];

		p->crc_zero = nvx_crc32c(zero_block, NVX_BLOCK_SIZE);
	}
	p->meta[0] = 0;
	p->nmeta = 1;
	p->jdev = (struct nvx_blkdev) {
		.ctx = p, .num_blocks = T0(p)->l.journal_blocks,
		.read = jdev_read, .write = jdev_write, .flush = jdev_flush,
	};
	rc = !p->grain ? -ENOMEM : nvx_journal_init(&p->j, &p->jdev, 0, ring_blocks, 0, pool_tag(sb));
	if (rc) {
		nvx_pool_abandon(p);
		return rc;
	}
	p->ckpt_thresh = ring_blocks / 2;
	p->carry_max = CARRY_MAX_DEFAULT;
	p->dirty_ext_max = DIRTY_EXT_MAX_DEFAULT;
	*out = p;
	return 0;
}

int
nvx_pool_create(struct nvx_blkdev *dev)
{
	nvx_superblock_t sb;
	struct nvx_layout l;
	struct nvx_pool *p;
	ckpt_hdr_t *old;
	uint64_t gen = 0;
	int rc = read_mounted(dev, &sb, &l);

	if (rc) {
		return rc;
	}
	rc = pool_alloc(dev, &sb, &p);
	if (rc) {
		return rc;
	}
	/* Continue past any earlier pool's generations so its journal blocks never replay. */
	old = aligned_alloc(NVX_BLOCK_SIZE, NVX_BLOCK_SIZE);
	if (!old) {
		nvx_pool_abandon(p);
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
	rc = write_checkpoint(p, gen + 1, 0, 1);
	if (!rc) {
		/* Invalidate slot 1 so an old header there cannot win. */
		memset(p->grain, 0, NVX_BLOCK_SIZE);
		rc = dev->write(dev->ctx, hdr_lba(&l, 1), 1, p->grain);
	}
	if (!rc) {
		rc = dev->flush(dev->ctx);
	}
	nvx_pool_abandon(p);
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

	memcpy(page, ig->img + (ig->tree_off + page_no) * NVX_BLOCK_SIZE, NVX_BLOCK_SIZE);
	return 0;
}

static int
load_image(struct nvx_pool *p, const ckpt_hdr_t *h, uint32_t leg)
{
	struct pdisk *t0 = &p->d[leg];
	uint8_t *img = aligned_alloc(NVX_BLOCK_SIZE, (h->image_blocks ? h->image_blocks : 1) * NVX_BLOCK_SIZE);
	const vol_rec_t *vr;
	struct img_get ig;
	uint64_t pages_seen = 0;
	int rc;

	if (!img) {
		return -ENOMEM;
	}
	rc = t0->dev->read(t0->dev->ctx, area_lba(&t0->l, p->area_blocks, h->slot), (uint32_t)h->image_blocks, img);
	if (rc) {
		goto out;
	}
	rc = -EUCLEAN;
	if (nvx_crc32c(img, h->image_blocks * NVX_BLOCK_SIZE) != h->image_crc ||
	    h->ett_slots != p->ett.n || h->ett_blocks != div_up(p->ett.n, NVX_ETT_PER_BLOCK) ||
	    h->nvols > NVX_MAX_VOLUMES || h->vol_blocks != div_up(h->nvols, VOLS_PER_BLOCK) ||
	    h->carry_entries > p->ett.n || h->carry_blocks != div_up(h->carry_entries, CARRY_PER_BLOCK) ||
	    (uint64_t)h->ett_blocks + h->vol_blocks + h->tree_pages + h->carry_blocks != h->image_blocks) {
		goto out;
	}
	for (uint64_t b = 0; b < h->ett_blocks; b++) {
		uint64_t first = b * NVX_ETT_PER_BLOCK, cnt = p->ett.n - first;

		if (cnt > NVX_ETT_PER_BLOCK) {
			cnt = NVX_ETT_PER_BLOCK;
		}
		memcpy(&p->ett.e[first], img + b * NVX_BLOCK_SIZE, cnt * sizeof(nvx_ett_entry_t));
	}
	for (uint32_t i = 0; i < p->ett.n; i++) {
		if ((p->ett.e[i].flags & NVX_ETT_VALID) && !nvx_ett_entry_consistent(&p->ett, i)) {
			goto out;
		}
	}
	nvx_ett_rebuild_free(&p->ett);
	vr = (const vol_rec_t *)(img + (uint64_t)h->ett_blocks * NVX_BLOCK_SIZE);
	ig.img = img;
	ig.tree_off = (uint64_t)h->ett_blocks + h->vol_blocks;
	for (uint32_t i = 0; i < h->nvols; i++) {
		struct vol *v = &p->vols[i];

		if (vr[i].id == 0 || vr[i].id >= h->next_vol_id || vr[i].name[sizeof(vr[i].name) - 1] != '\0' ||
		    vr[i].npages == 0 || pages_seen + vr[i].npages > h->tree_pages || vol_get(p, vr[i].id) ||
		    (vr[i].tier > NVX_TIER_HDD && vr[i].tier != NVX_TIER_ANY) ||
		    (vr[i].vflags & ~(VOL_SNAPSHOT | VOL_THICK)) || vr[i].origin_id >= h->next_vol_id) {
			goto out;
		}
		rc = nvx_bpt_load(&v->map, vr[i].id, pages_seen, vr[i].npages, vr[i].root_page, img_get_page, &ig);
		if (rc) {
			goto out;
		}
		rc = -EUCLEAN;
		v->used = 1;
		v->id = vr[i].id;
		v->size_blocks = vr[i].size_blocks;
		v->tier = vr[i].tier;
		v->snap = (vr[i].vflags & VOL_SNAPSHOT) != 0;
		v->thick = (vr[i].vflags & VOL_THICK) != 0;
		v->origin = vr[i].origin_id;
		memcpy(v->name, vr[i].name, sizeof(v->name));
		pages_seen += vr[i].npages;
		p->nvols++;
	}
	/* Refcounts, sharing and parent chains must agree with the volume maps. */
	rc = check_refs(p);
	if (rc) {
		rc = rc == -ENOMEM ? rc : -EUCLEAN;
		goto out;
	}
	rc = -EUCLEAN;
	memset(p->dirty, 0, (size_t)p->ett.n * sizeof(uint64_t));
	{
		const carry_rec_t *cr = (const carry_rec_t *)(img + ((uint64_t)h->ett_blocks + h->vol_blocks +
								       h->tree_pages) * NVX_BLOCK_SIZE);

		for (uint32_t i = 0; i < h->carry_entries; i++) {
			const nvx_ett_entry_t *e;

			if (cr[i].slot >= p->ett.n) {
				goto out;
			}
			e = &p->ett.e[cr[i].slot];
			if (!(e->flags & NVX_ETT_VALID) || (cr[i].grains & ~e->owned_grains) || !cr[i].grains) {
				goto out;
			}
			p->dirty[cr[i].slot] = cr[i].grains;
		}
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
replay_rec(void *ctx, const nvx_jrec_t *r)
{
	struct nvx_pool *p = ctx;
	nvx_ett_entry_t *e;
	struct vol *v;
	uint64_t cur;

	switch (r->type) {
	case J_MAP_NEW:
		v = vol_get(p, r->a);
		if (!v || v->snap || (uint64_t)r->u32 >= div_up(v->size_blocks, NVX_EXTENT_BLOCKS) ||
		    (nvx_bpt_lookup(&v->map, r->u32, &cur) == 0 && cur != r->b) || nvx_ett_set_alloc(&p->ett, r->b)) {
			return -EUCLEAN;
		}
		return nvx_bpt_insert(&v->map, r->u32, r->b);
	case J_COW:
		/*
		 * The parent loses this map reference and gains the child's: its refcount is
		 * unchanged. Idempotent: the map may already point at the child.
		 */
		v = vol_get(p, r->a);
		if (!v || v->snap || (uint64_t)r->u32 >= div_up(v->size_blocks, NVX_EXTENT_BLOCKS) ||
		    nvx_bpt_lookup(&v->map, r->u32, &cur) != 0 || (cur != r->b && cur != r->c) ||
		    !nvx_ett_get(&p->ett, r->c) || nvx_ett_set_alloc_child(&p->ett, r->b, r->c)) {
			return -EUCLEAN;
		}
		return nvx_bpt_insert(&v->map, r->u32, r->b);
	case J_UNPARENT:
		e = nvx_ett_get(&p->ett, r->a);
		if (!e || (e->parent_extent_id != r->b && e->parent_extent_id != 0)) {
			return -EUCLEAN;
		}
		if (e->parent_extent_id == 0) {
			return 0; /* already in the checkpoint image */
		}
		e->parent_extent_id = 0;
		return unref(p, r->b);
	case J_OWN:
	case J_DIRTY:
		e = nvx_ett_get(&p->ett, r->a);
		if (!e || r->u16 >= NVX_GRAINS_PER_EXT) {
			return -EUCLEAN;
		}
		if (r->type == J_OWN) {
			e->owned_grains |= 1ull << r->u16;
			e->zeroed_grains &= ~(1ull << r->u16); /* written again after a TRIM */
		}
		p->dirty[r->a - 1] |= 1ull << r->u16;
		return 0;
	case J_ZERO:
		/* Idempotent: the bits may already be in the checkpoint image. */
		e = nvx_ett_get(&p->ett, r->a);
		if (!e || (r->c & ~r->b)) {
			return -EUCLEAN;
		}
		e->owned_grains &= ~r->b;
		e->zeroed_grains |= r->c;
		return 0;
	case J_UNMAP:
		v = vol_get(p, r->a);
		if (!v || v->snap || (uint64_t)r->u32 >= div_up(v->size_blocks, NVX_EXTENT_BLOCKS)) {
			return -EUCLEAN;
		}
		if (nvx_bpt_lookup(&v->map, r->u32, &cur) != 0) {
			return 0; /* already unmapped in the checkpoint image */
		}
		if (cur != r->b || nvx_bpt_remove(&v->map, r->u32, &cur) != 0) {
			return -EUCLEAN;
		}
		return unref(p, r->b);
	case J_DIRTY_EXT:
		if (!nvx_ett_get(&p->ett, r->a)) {
			return -EUCLEAN;
		}
		p->dirty[r->a - 1] |= r->b;
		return 0;
	case J_MOVE: {
		/*
		 * The copy was flushed before this record; the destination's BIR pages were not
		 * (they wait for a checkpoint): rescan the moved grains to rebuild them.
		 */
		int di = nvx_ett_disk_index(&p->ett, r->u16);
		int64_t slot = di < 0 ? -1 : nvx_ett_slot_at(&p->ett, (uint32_t)di, r->b);

		e = nvx_ett_get(&p->ett, r->a);
		if (!e || slot < 0 || (p->d[di].state & DREC_REMOVED) ||
		    nvx_ett_set_location(&p->ett, r->a, (uint32_t)slot)) {
			return -EUCLEAN;
		}
		p->dirty[r->a - 1] |= e->owned_grains;
		return 0;
	}
	default:
		return -EUCLEAN;
	}
}

/* Recompute the CRC of every block in grains that may have changed since the checkpoint. */
static int
rescan_dirty(struct nvx_pool *p, uint64_t *grains)
{
	*grains = 0;
	for (uint32_t i = 0; i < p->ett.n; i++) {
		nvx_ett_entry_t *e = &p->ett.e[i];
		uint64_t m = p->dirty[i] & e->owned_grains;
		struct pdisk *d;

		if (!(e->flags & NVX_ETT_VALID) || !m) {
			continue;
		}
		d = ext_disk(p, e);
		if (d->missing || d->failed) {
			/* Its BIR cannot be fixed now: carried until the member is back. */
			p->stale[i] |= m;
			continue;
		}
		for (uint32_t g = 0; m; g++, m >>= 1) {
			uint64_t lba = e->phys_ref + (uint64_t)g * NVX_GRAIN_BLOCKS;
			int rc;

			if (!(m & 1)) {
				continue;
			}
			rc = d->dev->read(d->dev->ctx, lba, NVX_GRAIN_BLOCKS, p->grain);
			if (rc) {
				return rc;
			}
			for (uint32_t b = 0; b < NVX_GRAIN_BLOCKS; b++) {
				bir_set(d, lba + b, nvx_crc32c(p->grain + (size_t)b * NVX_BLOCK_SIZE, NVX_BLOCK_SIZE));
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

struct candidate {
	struct nvx_blkdev *dev;
	nvx_superblock_t sb;
	int member;
};

/*
 * Build the pool from one checkpoint header: attach its members (matched by disk uuid),
 * load the image from candidate `leg` (the metadata member the header was read from).
 * *bad_image is set when that copy of the image is unusable (corrupt or unreadable), so
 * the caller may try the next copy.
 */
static int
open_from_hdr(struct candidate *c, uint32_t nc, uint32_t t0, uint32_t leg, const ckpt_hdr_t *h, int allow_missing,
	      struct nvx_pool **out, struct nvx_recovery_stats *rs, int *bad_image)
{
	struct nvx_pool *p;
	uint32_t legidx = 0;
	int rc;

	*bad_image = 0;
	rs->missing_disk_id = 0;
	rs->disks_missing = 0;
	rs->disks_failed = 0;
	for (uint32_t i = 0; i < nc; i++) {
		c[i].member = 0;
	}
	rc = pool_alloc(c[t0].dev, &c[t0].sb, &p);
	if (rc) {
		return rc;
	}
	c[t0].member = 1;
	p->d[0].state = h->disks[0].flags & DREC_STATE;
	if (p->d[0].state) {
		/* The Tier 0 disk is never drained, removed or failed. */
		rc = (h->disks[0].flags & DREC_FAILED) ? -ENODEV : -EUCLEAN;
		goto fail;
	}
	for (uint32_t k = 1; k < h->ndisks; k++) {
		const disk_rec_t *r = &h->disks[k];
		uint32_t i;

		if (r->flags & DREC_REMOVED) {
			if (r->flags & NVX_SB_TIER0) {
				rc = -EUCLEAN;
				goto fail;
			}
			rc = attach_absent(p, r);
			if (rc) {
				goto fail;
			}
			continue;
		}
		if (r->flags & DREC_FAILED) {
			/* A metadata copy cannot be failed: the pool needs it. */
			if (r->flags & NVX_SB_TIER0) {
				rc = -ENODEV;
				goto fail;
			}
			rc = attach_absent(p, r);
			if (rc) {
				goto fail;
			}
			rs->disks_failed++;
			continue;
		}
		for (i = 0; i < nc; i++) {
			if (!c[i].member && memcmp(c[i].sb.disk_uuid, r->disk_uuid, 16) == 0) {
				break;
			}
		}
		if (i == nc) {
			if (!rs->disks_missing) {
				rs->missing_disk_id = r->disk_id;
			}
			/* Degraded open: a data disk may be missing, never a metadata copy. */
			if (!allow_missing || (r->flags & NVX_SB_TIER0)) {
				rc = -ENODEV;
				goto fail;
			}
			rc = attach_absent(p, r);
			if (rc) {
				goto fail;
			}
			rs->disks_missing++;
			continue;
		}
		if (c[i].sb.nslabs != r->nslabs || c[i].sb.data_start != r->data_start ||
		    c[i].sb.disk_id != r->disk_id || c[i].sb.media_tier != r->media_tier ||
		    (c[i].sb.flags & NVX_SB_TIER0) != (r->flags & NVX_SB_TIER0)) {
			rc = -EUCLEAN;
			goto fail;
		}
		rc = attach_member(p, c[i].dev, &c[i].sb, r->flags & DREC_STATE);
		if (rc) {
			goto fail;
		}
		c[i].member = 1;
		if (i == leg) {
			legidx = k;
		}
	}
	rc = setup_meta(p);
	if (rc) {
		goto fail;
	}
	rc = load_image(p, h, legidx);
	if (rc) {
		*bad_image = rc != -ENOMEM;
		goto fail;
	}
	rs->checkpoint_disk_id = p->d[legidx].sb.disk_id;
	*out = p;
	return 0;
fail:
	nvx_pool_abandon(p);
	return rc;
}

/* A valid checkpoint header found on a metadata member. */
struct hcopy {
	uint32_t ci;             /* candidate it was read from */
	int primary;             /* that candidate is member 0 of the header */
	ckpt_hdr_t *h;
};

static int
jcount(void *ctx, const nvx_jrec_t *r)
{
	(void)ctx;
	(void)r;
	return 0;
}

/*
 * The journal copy to replay: the metadata member whose ring has the longest valid
 * prefix of this epoch. Every acknowledged record was flushed to all members, so the
 * longest prefix holds all of them; a copy that is shorter lost blocks (torn or corrupt).
 */
static uint32_t
pick_journal(struct nvx_pool *p, uint64_t start_seq)
{
	uint32_t best = 0;
	uint64_t best_seq = 0;

	for (uint32_t m = 0; m < p->nmeta; m++) {
		struct pdisk *d = META(p, m);
		struct nvx_jreplay_stats js;

		if (nvx_journal_replay(d->dev, d->l.journal_start, p->j.ring_blocks, 0, pool_tag(&T0(p)->sb),
				       p->generation, start_seq, jcount, NULL, &js) != 0) {
			continue;
		}
		if (m == 0 || js.last_seq > best_seq) {
			best = m;
			best_seq = js.last_seq;
		}
	}
	return best;
}

int
nvx_pool_open(struct nvx_blkdev *const *devs, uint32_t ndevs, const struct nvx_pool_opts *opts,
	      struct nvx_pool **out, struct nvx_recovery_stats *rs)
{
	uint64_t t0ms = now_ms();
	struct nvx_recovery_stats local;
	struct nvx_jreplay_stats js;
	struct candidate *c = NULL;
	struct nvx_pool *p = NULL;
	struct hcopy *hc = NULL;
	const ckpt_hdr_t *hsel = NULL;
	uint8_t *hbuf = NULL;
	uint32_t nh = 0, ntier0 = 0, jleg;
	int rc;

	if (!rs) {
		rs = &local;
	}
	memset(rs, 0, sizeof(*rs));
	if (ndevs == 0) {
		return -EINVAL;
	}
	c = calloc(ndevs, sizeof(*c));
	hc = calloc(2 * (size_t)ndevs, sizeof(*hc));
	hbuf = aligned_alloc(NVX_BLOCK_SIZE, 2 * (size_t)ndevs * NVX_BLOCK_SIZE);
	if (!c || !hc || !hbuf) {
		rc = -ENOMEM;
		goto out;
	}
	/* 1. Mount every device; all must belong to one pool. */
	for (uint32_t i = 0; i < ndevs; i++) {
		c[i].dev = devs[i];
		rc = nvx_mount(devs[i], &c[i].sb, NULL);
		if (rc) {
			goto out;
		}
		if (i > 0 && memcmp(c[i].sb.pool_uuid, c[0].sb.pool_uuid, 16) != 0) {
			rc = -EINVAL;
			goto out;
		}
	}
	/* 2. Every valid checkpoint header on every Tier 0 disk (primary and mirror copies). */
	for (uint32_t i = 0; i < ndevs; i++) {
		struct nvx_layout l;

		if (!is_tier0(&c[i].sb)) {
			continue;
		}
		ntier0++;
		nvx_sb_to_layout(&c[i].sb, &l);
		for (uint32_t s = 0; s < 2; s++) {
			ckpt_hdr_t *h = (ckpt_hdr_t *)(hbuf + (size_t)nh * NVX_BLOCK_SIZE);

			if (read_hdr(devs[i], &c[i].sb, &l, s, h) == 0) {
				hc[nh].ci = i;
				hc[nh].h = h;
				hc[nh].primary = memcmp(h->disks[0].disk_uuid, c[i].sb.disk_uuid, 16) == 0;
				nh++;
			}
		}
	}
	if (nh == 0) {
		rc = ntier0 ? -ENOENT : -EMEDIUMTYPE; /* -ENOENT: run nvx_pool_create first */
		goto out;
	}
	/* Newest generation first; at equal generation the primary's copy first. */
	for (uint32_t i = 1; i < nh; i++) {
		for (uint32_t k = i; k > 0; k--) {
			struct hcopy *x = &hc[k - 1], *y = &hc[k];

			if (y->h->generation > x->h->generation ||
			    (y->h->generation == x->h->generation && y->primary && !x->primary)) {
				struct hcopy t = *x;

				*x = *y;
				*y = t;
			}
		}
	}
	/* 3. Load the newest checkpoint; fall back to another copy if this one's image is bad. */
	rc = -EUCLEAN;
	for (uint32_t k = 0; k < nh; k++) {
		const ckpt_hdr_t *h = hc[k].h;
		uint32_t t0;
		int bad_image;

		for (t0 = 0; t0 < ndevs; t0++) {
			if (memcmp(c[t0].sb.disk_uuid, h->disks[0].disk_uuid, 16) == 0 && is_tier0(&c[t0].sb)) {
				break;
			}
		}
		if (t0 == ndevs) {
			rs->missing_disk_id = h->disks[0].disk_id;
			rc = -ENODEV; /* the primary Tier 0 disk was not passed in */
			break;
		}
		rc = open_from_hdr(c, ndevs, t0, hc[k].ci, h, opts && opts->allow_missing, &p, rs, &bad_image);
		if (rc == 0) {
			hsel = h;
			break;
		}
		if (!bad_image) {
			break;
		}
		rs->meta_fallbacks++;
	}
	if (rc) {
		goto out;
	}
	if (opts && opts->ckpt_journal_blocks) {
		p->ckpt_thresh = opts->ckpt_journal_blocks;
	}
	if (opts && opts->carry_max_grains) {
		p->carry_max = opts->carry_max_grains;
	}
	if (opts && opts->dirty_extent_max) {
		p->dirty_ext_max = opts->dirty_extent_max == NVX_DIRTY_EXTENT_NONE ? 0 : opts->dirty_extent_max;
	}
	rs->checkpoint_generation = p->generation;
	rs->disks = 0;
	for (uint32_t i = 0; i < p->ndisks; i++) {
		rs->disks += !(p->d[i].state & DREC_REMOVED) && !p->d[i].missing && !p->d[i].failed;
	}
	rs->disks_ignored = ndevs - rs->disks;

	/* 3. BIR of every member as of that checkpoint. */
	for (uint32_t i = 0; i < p->ndisks; i++) {
		struct pdisk *d = &p->d[i];

		if (!d->bir) {
			continue; /* removed or missing */
		}
		rc = d->dev->read(d->dev->ctx, d->l.bir_start, (uint32_t)d->l.bir_blocks, d->bir);
		if (rc) {
			goto out;
		}
	}

	/* 4. Redo the journal epoch that follows the checkpoint, from its longest copy. */
	jleg = pick_journal(p, hsel->journal_start_seq);
	rs->journal_disk_id = META(p, jleg)->sb.disk_id;
	rs->meta_copies = p->nmeta;
	rc = nvx_journal_replay(META(p, jleg)->dev, META(p, jleg)->l.journal_start, p->j.ring_blocks, 0,
				pool_tag(&T0(p)->sb), p->generation, hsel->journal_start_seq, replay_rec, p, &js);
	if (rc) {
		goto out;
	}
	rs->journal_blocks = js.blocks;
	rs->journal_records = js.records;
	rs->journal_stop_reason = js.stop_reason;
	nvx_ett_rebuild_free(&p->ett);

	/* 5. Grains written since the checkpoint: the CRCs on disk are the truth. */
	rc = rescan_dirty(p, &rs->grains_rescanned);
	if (rc) {
		goto out;
	}
	for (uint32_t i = 0; i < p->ett.n; i++) {
		rs->grains_stale += (uint64_t)__builtin_popcountll(p->stale[i]);
	}

	/* 6. Fresh checkpoint; the new epoch starts after anything replay looked at. */
	nvx_journal_reset(&p->j, p->generation, js.last_seq + 1);
	rc = nvx_pool_checkpoint(p);
	if (rc) {
		goto out;
	}
	p->st.checkpoints = 0;
	rs->ms = now_ms() - t0ms;
	*out = p;
	p = NULL;
out:
	nvx_pool_abandon(p);
	free(c);
	free(hc);
	free(hbuf);
	return rc;
}

void
nvx_pool_abandon(struct nvx_pool *p)
{
	if (!p) {
		return;
	}
	for (uint32_t i = 0; i < NVX_MAX_VOLUMES; i++) {
		if (p->vols[i].used) {
			nvx_bpt_destroy(&p->vols[i].map);
		}
	}
	nvx_journal_fini(&p->j);
	nvx_ett_fini(&p->ett);
	for (uint32_t i = 0; i < p->ndisks; i++) {
		free(p->d[i].bir);
		free(p->d[i].bir_dirty);
	}
	free(p->dirty);
	free(p->touched);
	free(p->stale);
	free(p->grain);
	free(p->pend);
	free(p);
}

int
nvx_pool_close(struct nvx_pool *p)
{
	int rc = p->failed ? -EIO : nvx_pool_checkpoint(p);

	nvx_pool_abandon(p);
	return rc;
}

void
nvx_pool_get_uuid(const struct nvx_pool *p, uint8_t uuid[16])
{
	memcpy(uuid, p->d[0].sb.pool_uuid, 16);
}

void
nvx_pool_get_stats(const struct nvx_pool *p, struct nvx_pool_stats *st)
{
	*st = p->st;
	st->generation = p->generation;
	st->volumes = p->nvols;
	st->extents_total = p->ett.n;
	st->extents_used = p->ett.nvalid;
	st->slabs_total = p->ett.n / NVX_EXTENTS_PER_SLAB;
	st->slabs_used = nvx_ett_slabs_used(&p->ett);
	st->journal_records = p->j.st.records;
	st->journal_block_writes = p->j.st.block_writes;
	st->journal_used_blocks = nvx_journal_used(&p->j);
	st->journal_ring_blocks = p->j.ring_blocks;
	st->disks = 0;
	for (uint32_t i = 0; i < p->ndisks; i++) {
		st->disks += !(p->d[i].state & DREC_REMOVED) && !p->d[i].missing && !p->d[i].failed;
	}
	st->disks_missing = p->nmissing;
	st->disks_failed = p->nfailed;
	st->flatten_pending = nvx_pool_flatten_pending(p);
}

/* ---------------------------------------------------------------- disks: add, list */
static int
add_member(struct nvx_pool *p, struct nvx_blkdev *dev, uint8_t media_tier, const char *label, int mirror,
	   uint16_t *disk_id)
{
	struct nvx_format_opts o = { .media_tier = media_tier, .label = label };
	nvx_superblock_t sb;
	struct nvx_layout l;
	uint32_t id = 0;
	int rc;

	if (p->failed) {
		return -EIO;
	}
	if (p->batch || media_tier > NVX_TIER_HDD) {
		return -EINVAL;
	}
	if (p->ndisks == NVX_POOL_MAX_DISKS) {
		return -E2BIG;
	}
	if (mirror && p->nmeta > 1) {
		return -EEXIST; /* metadata lives on at most 2 Tier 0 disks (spec 3.4) */
	}
	/* Refuse a member: formatting it would destroy pool data. */
	if (nvx_mount(dev, &sb, NULL) == 0 && memcmp(sb.pool_uuid, T0(p)->sb.pool_uuid, 16) == 0) {
		for (uint32_t i = 0; i < p->ndisks; i++) {
			if (!(p->d[i].state & DREC_REMOVED) && memcmp(p->d[i].sb.disk_uuid, sb.disk_uuid, 16) == 0) {
				return -EBUSY;
			}
		}
	}
	for (uint32_t i = 0; i < p->ndisks; i++) {
		if (p->d[i].dev == dev) {
			return -EBUSY;
		}
		if (p->d[i].sb.disk_id >= id) {
			id = p->d[i].sb.disk_id + 1u;
		}
	}
	if (id > UINT16_MAX) {
		return -E2BIG;
	}
	memcpy(o.pool_uuid, T0(p)->sb.pool_uuid, 16);
	o.disk_id = (uint16_t)id;
	if (mirror) {
		/* The same journal ring and metadata area as the primary, at its own offsets. */
		o.tier0 = 1;
		o.reactors = T0(p)->l.reactors;
		o.ring_blocks = T0(p)->l.journal_blocks / T0(p)->l.reactors;
		o.meta_blocks = T0(p)->l.meta_blocks;
	}
	rc = nvx_layout_compute(dev->num_blocks, &o, &l);
	if (rc) {
		return rc;
	}
	if (mirror && !mirror_layout_ok(&T0(p)->l, &l)) {
		return -EINVAL;
	}
	/* The checkpoint image must still fit with the larger extent table. */
	if (image_blocks(p, (uint64_t)p->ett.n + (uint64_t)l.nslabs * NVX_EXTENTS_PER_SLAB) > p->area_blocks) {
		return -ENOSPC;
	}
	/* Durable before the checkpoint names it: a crash in between leaves a formatted non-member. */
	rc = nvx_format(dev, &o, &sb);
	if (rc) {
		return rc;
	}
	rc = attach_disk(p, dev, &sb);
	if (rc) {
		return rc;
	}
	if (mirror) {
		/*
		 * From this checkpoint on, every journal and checkpoint write also goes to the
		 * mirror. The checkpoint copies the whole metadata image there and starts a new
		 * journal epoch, so the mirror never needs the primary's older journal blocks.
		 */
		p->meta[p->nmeta++] = p->ndisks - 1;
	}
	rc = nvx_pool_checkpoint(p);
	if (rc) {
		if (rc == -ENOSPC) {
			detach_last_disk(p);
		}
		return rc;
	}
	if (disk_id) {
		*disk_id = (uint16_t)id;
	}
	return 0;
}

int
nvx_pool_add_disk(struct nvx_pool *p, struct nvx_blkdev *dev, uint8_t media_tier, const char *label,
		  uint16_t *disk_id)
{
	return add_member(p, dev, media_tier, label, 0, disk_id);
}

int
nvx_pool_add_mirror(struct nvx_pool *p, struct nvx_blkdev *dev, uint8_t media_tier, const char *label,
		    uint16_t *disk_id)
{
	return add_member(p, dev, media_tier, label, 1, disk_id);
}

int
nvx_pool_list_disks(const struct nvx_pool *p, struct nvx_disk_info *out, int max)
{
	for (uint32_t i = 0; i < p->ndisks && (int)i < max; i++) {
		const struct pdisk *d = &p->d[i];
		const struct nvx_ett_disk *ed = &p->ett.d[i];
		struct nvx_disk_info *o = &out[i];

		memset(o, 0, sizeof(*o));
		o->disk_id = d->sb.disk_id;
		o->media_tier = d->sb.media_tier;
		o->tier0 = i == 0 || (d->sb.flags & NVX_SB_TIER0) != 0;
		o->meta_mirror = i > 0 && (d->sb.flags & NVX_SB_TIER0) != 0;
		memcpy(o->disk_uuid, d->sb.disk_uuid, 16);
		memcpy(o->label, d->sb.label, sizeof(o->label) - 1);
		o->slabs_total = d->sb.nslabs;
		o->slabs_used = nvx_ett_disk_slabs_used(&p->ett, i);
		o->extents_total = ed->n;
		o->extents_used = ed->nvalid;
		o->read_ios = d->read_ios;
		o->write_ios = d->write_ios;
		o->flushes = d->flushes;
		o->dev = (d->state & DREC_REMOVED) || d->missing || d->dev == &removed_dev ? NULL : d->dev;
		o->missing = d->missing;
		o->failed = d->failed;
		o->draining = (d->state & DREC_DRAINING) != 0;
		o->removed = (d->state & DREC_REMOVED) != 0;
		o->data_extents = nvx_ett_disk_data(ed);
	}
	return (int)p->ndisks;
}

/* Disk for a new extent: largest free fraction within the preferred tier, else any. */
static int
choose_disk(struct nvx_pool *p, uint8_t tier)
{
	for (int pass = 0; pass < 2; pass++) {
		int best = -1;

		for (uint32_t i = 0; i < p->ett.ndisks; i++) {
			const struct nvx_ett_disk *d = &p->ett.d[i];

			if (d->nfree == 0 || d->noalloc || (pass == 0 && tier != NVX_TIER_ANY && d->media_tier != tier)) {
				continue;
			}
			if (best < 0 || (uint64_t)d->nfree * p->ett.d[best].n > (uint64_t)p->ett.d[best].nfree * d->n) {
				best = (int)i;
			}
		}
		if (best >= 0) {
			if (pass == 1) {
				p->st.tier_fallbacks++;
			}
			return best;
		}
		if (tier == NVX_TIER_ANY) {
			break;
		}
	}
	return -ENOSPC;
}

/* ---------------------------------------------------------------- volume admin */
/*
 * Undo an extent allocation that was never made durable: the slot was allocated after
 * the last checkpoint and no journal record names it, so it can go straight back on the
 * free list (unlike nvx_ett_free, which defers until the next checkpoint).
 */
static int
unalloc_fresh(struct nvx_ett *t, uint64_t id)
{
	uint32_t slot;
	struct nvx_ett_disk *d;

	if (!id || id > t->n || !(t->e[id - 1].flags & NVX_ETT_VALID)) {
		return -EINVAL;
	}
	slot = (uint32_t)(id - 1);
	d = &t->d[nvx_ett_slot_disk(t, slot)];
	memset(&t->e[slot], 0, sizeof(t->e[slot]));
	d->free[d->nfree++] = slot;
	d->nvalid--;
	t->nvalid--;
	return 0;
}

static int
unalloc_fresh_cb(void *ctx, uint32_t key, uint64_t id)
{
	(void)key;
	return unalloc_fresh(ctx, id);
}

/* Thick volume: reserve every extent covering the logical size before the checkpoint. */
static int
prealloc_extents(struct nvx_pool *p, struct vol *v)
{
	uint64_t nlext = div_up(v->size_blocks, NVX_EXTENT_BLOCKS);

	if (nlext > p->ett.n) {
		return -ENOSPC;
	}
	for (uint32_t lext = 0; lext < (uint32_t)nlext; lext++) {
		uint64_t extent_id;
		int disk = choose_disk(p, v->tier);
		int rc;

		if (disk < 0) {
			return disk;
		}
		rc = nvx_ett_alloc(&p->ett, (uint32_t)disk, &extent_id);
		if (rc) {
			return rc;
		}
		rc = nvx_bpt_insert(&v->map, lext, extent_id);
		if (rc) {
			unalloc_fresh(&p->ett, extent_id);
			return rc;
		}
	}
	return 0;
}

int
nvx_vol_create_ex(struct nvx_pool *p, const char *name, uint64_t size_bytes, uint8_t tier, int thick,
		  uint64_t *vol_id)
{
	uint64_t blocks = div_up(size_bytes, NVX_BLOCK_SIZE);
	size_t len = name ? strlen(name) : 0;
	struct vol *v;
	int rc;

	if (p->failed) {
		return -EIO;
	}
	if (len == 0 || len > NVX_VOL_NAME_MAX || blocks == 0 ||
	    div_up(blocks, NVX_EXTENT_BLOCKS) > UINT32_MAX || (tier > NVX_TIER_HDD && tier != NVX_TIER_ANY)) {
		return -EINVAL;
	}
	if (nvx_vol_find(p, name, vol_id) == 0) {
		return -EEXIST;
	}
	v = vol_slot(p);
	if (!v) {
		return -ENOSPC;
	}
	rc = nvx_bpt_init(&v->map);
	if (rc) {
		return rc;
	}
	v->used = 1;
	v->id = p->next_vol_id++;
	v->size_blocks = blocks;
	v->tier = tier;
	v->snap = 0;
	v->thick = thick ? 1 : 0;
	v->origin = 0;
	memset(v->name, 0, sizeof(v->name));
	memcpy(v->name, name, len);
	p->nvols++;
	if (v->thick) {
		rc = prealloc_extents(p, v);
		if (rc) {
			goto undo;
		}
	}
	rc = nvx_pool_checkpoint(p);
	if (!rc) {
		*vol_id = v->id;
		return 0;
	}
undo:
	/* Not durable: return the fresh extents and forget the volume. */
	if (v->map.nentries && nvx_bpt_walk(&v->map, unalloc_fresh_cb, &p->ett)) {
		p->failed = 1;
	}
	nvx_bpt_destroy(&v->map);
	v->used = 0;
	p->nvols--;
	return rc;
}

int
nvx_vol_create_tier(struct nvx_pool *p, const char *name, uint64_t size_bytes, uint8_t tier, uint64_t *vol_id)
{
	return nvx_vol_create_ex(p, name, size_bytes, tier, 0, vol_id);
}

int
nvx_vol_create(struct nvx_pool *p, const char *name, uint64_t size_bytes, uint64_t *vol_id)
{
	return nvx_vol_create_tier(p, name, size_bytes, NVX_TIER_ANY, vol_id);
}

/*
 * Undo a thick grow that never became durable: give back the fresh extents of logical
 * extents [first, last). They were allocated after the last checkpoint and no journal
 * record names them (spec 4.4 never journals a grow; the checkpoint is the commit).
 */
static int
unprealloc_range(struct nvx_pool *p, struct vol *v, uint64_t first, uint64_t last)
{
	for (uint64_t lext = first; lext < last; lext++) {
		uint64_t id;

		if (nvx_bpt_remove(&v->map, (uint32_t)lext, &id) == 0 && unalloc_fresh(&p->ett, id)) {
			return -EIO;
		}
	}
	return 0;
}

/* Thick grow: reserve every extent of logical extents [first, last). */
static int
prealloc_range(struct nvx_pool *p, struct vol *v, uint64_t first, uint64_t last)
{
	if (last - first > p->ett.n - p->ett.nvalid) {
		return -ENOSPC;
	}
	for (uint64_t lext = first; lext < last; lext++) {
		uint64_t extent_id;
		int disk = choose_disk(p, v->tier);
		int rc;

		if (disk < 0) {
			return disk;
		}
		rc = nvx_ett_alloc(&p->ett, (uint32_t)disk, &extent_id);
		if (rc) {
			return rc;
		}
		rc = nvx_bpt_insert(&v->map, (uint32_t)lext, extent_id);
		if (rc) {
			unalloc_fresh(&p->ett, extent_id);
			return rc;
		}
	}
	return 0;
}

/*
 * Online grow (spec 4.4). The new size is committed by a checkpoint (no journal record):
 * a crash before it leaves the old size, a crash after it the new one. Thick volumes
 * reserve the newly covered extents first. The tail of the old last extent (if the old
 * size was not extent aligned) reads as zeroes: thin writes never reached it and a
 * thick extent was zero-initialised.
 */
int
nvx_vol_grow(struct nvx_pool *p, uint64_t vol_id, uint64_t size_bytes, uint64_t *new_size_blocks)
{
	uint64_t blocks = div_up(size_bytes, NVX_BLOCK_SIZE);
	uint64_t old_blocks, old_nlext, nlext;
	struct vol *v;
	int rc;

	if (p->failed) {
		return -EIO;
	}
	v = vol_get(p, vol_id);
	if (!v) {
		return -ENOENT;
	}
	if (v->snap || blocks <= v->size_blocks || div_up(blocks, NVX_EXTENT_BLOCKS) > UINT32_MAX) {
		return -EINVAL; /* snapshots are fixed; shrink is not supported online */
	}
	old_blocks = v->size_blocks;
	old_nlext = div_up(old_blocks, NVX_EXTENT_BLOCKS);
	nlext = div_up(blocks, NVX_EXTENT_BLOCKS);
	rc = v->thick ? prealloc_range(p, v, old_nlext, nlext) : 0;
	if (!rc) {
		v->size_blocks = blocks;
		rc = nvx_pool_checkpoint(p);
	}
	if (!rc) {
		p->st.grows++;
		if (new_size_blocks) {
			*new_size_blocks = blocks;
		}
		return 0;
	}
	/* Not durable: back to the old size, fresh extents back on the free list. */
	v->size_blocks = old_blocks;
	if (v->thick && unprealloc_range(p, v, old_nlext, nlext)) {
		p->failed = 1;
	}
	return rc;
}

static int
unref_extent(void *ctx, uint32_t key, uint64_t extent_id)
{
	(void)key;
	return unref(ctx, extent_id);
}

int
nvx_vol_delete(struct nvx_pool *p, uint64_t vol_id)
{
	struct vol *v = vol_get(p, vol_id);
	int rc;

	if (p->failed) {
		return -EIO;
	}
	if (!v) {
		return -ENOENT;
	}
	/* Extents shared with snapshots, clones or children only lose this reference. */
	rc = nvx_bpt_walk(&v->map, unref_extent, p);
	nvx_bpt_destroy(&v->map);
	v->used = 0;
	p->nvols--;
	if (rc) {
		p->failed = 1;
		return rc;
	}
	/* The checkpoint makes the delete durable; only then do the extents become reusable. */
	return nvx_pool_checkpoint(p);
}

struct copy_ctx {
	struct nvx_pool *p;
	struct nvx_bptree *dst;
};

static int
copy_ref(void *ctx, uint32_t key, uint64_t extent_id)
{
	struct copy_ctx *c = ctx;
	nvx_ett_entry_t *e = nvx_ett_get(&c->p->ett, extent_id);
	int rc;

	if (!e) {
		return -EUCLEAN;
	}
	rc = nvx_bpt_insert(c->dst, key, extent_id);
	if (!rc) {
		e->refcount++;
	}
	return rc;
}

static int
drop_ref(void *ctx, uint32_t key, uint64_t extent_id)
{
	struct copy_ctx *c = ctx;

	(void)key;
	nvx_ett_get(&c->p->ett, extent_id)->refcount--; /* never reaches 0: the source still maps it */
	return 0;
}

/* New volume sharing every extent of src (snapshot or clone), made durable by a checkpoint. */
static int
vol_copy(struct nvx_pool *p, struct vol *src, const char *name, int snap, uint64_t *vol_id)
{
	size_t len = name ? strlen(name) : 0;
	struct copy_ctx cc = { .p = p };
	uint64_t dummy;
	struct vol *v;
	int rc;

	if (p->failed) {
		return -EIO;
	}
	if (len == 0 || len > NVX_VOL_NAME_MAX) {
		return -EINVAL;
	}
	if (nvx_vol_find(p, name, &dummy) == 0) {
		return -EEXIST;
	}
	v = vol_slot(p);
	if (!v) {
		return -ENOSPC;
	}
	rc = nvx_bpt_init(&v->map);
	if (rc) {
		return rc;
	}
	cc.dst = &v->map;
	rc = nvx_bpt_walk(&src->map, copy_ref, &cc);
	if (rc) {
		goto undo;
	}
	v->used = 1;
	v->id = p->next_vol_id++;
	v->size_blocks = src->size_blocks;
	v->tier = src->tier;
	v->snap = (uint8_t)snap;
	v->thick = 0; /* snapshots and clones share extents; they are not preallocated */
	v->origin = src->id;
	memset(v->name, 0, sizeof(v->name));
	memcpy(v->name, name, len);
	p->nvols++;
	rc = nvx_pool_checkpoint(p);
	if (rc) {
		v->used = 0;
		p->nvols--;
		goto undo;
	}
	*vol_id = v->id;
	return 0;
undo:
	/* Not durable: forget it again (refcounts back to what the source alone holds). */
	nvx_bpt_walk(&v->map, drop_ref, &cc);
	nvx_bpt_destroy(&v->map);
	return rc;
}

int
nvx_vol_snapshot(struct nvx_pool *p, uint64_t vol_id, const char *name, uint64_t *snap_id)
{
	struct vol *src = vol_get(p, vol_id);

	if (!src) {
		return -ENOENT;
	}
	return src->snap ? -EINVAL : vol_copy(p, src, name, 1, snap_id);
}

int
nvx_vol_clone(struct nvx_pool *p, uint64_t snap_id, const char *name, uint64_t *clone_id)
{
	struct vol *src = vol_get(p, snap_id);

	if (!src) {
		return -ENOENT;
	}
	return src->snap ? vol_copy(p, src, name, 0, clone_id) : -EINVAL;
}

/*
 * Roll a volume back to a snapshot: the volume's map becomes a copy of the snapshot's
 * (refcount++ on each), then its old extents lose this volume's reference (freed if no
 * one else holds them), then a checkpoint. References are taken before they are dropped,
 * so data the two share is never freed. Writes after this re-run pass 1 on the new map,
 * so a batch's earlier prepare is harmless; the checkpoint drops its stale marks and OWNs.
 */
int
nvx_vol_restore(struct nvx_pool *p, uint64_t vol_id, uint64_t snap_id)
{
	struct vol *v = vol_get(p, vol_id), *s = vol_get(p, snap_id);
	struct nvx_bptree nm, old;
	struct copy_ctx cc = { .p = p, .dst = &nm };
	int rc;

	if (p->failed) {
		return -EIO;
	}
	if (!v || !s) {
		return -ENOENT;
	}
	if (v->snap || !s->snap || v->size_blocks != s->size_blocks) {
		return -EINVAL;
	}
	rc = nvx_bpt_init(&nm);
	if (rc) {
		return rc;
	}
	rc = nvx_bpt_walk(&s->map, copy_ref, &cc);
	if (rc) {
		nvx_bpt_walk(&nm, drop_ref, &cc);
		nvx_bpt_destroy(&nm);
		return rc;
	}
	old = v->map;
	v->map = nm;
	rc = nvx_bpt_walk(&old, unref_extent, p);
	nvx_bpt_destroy(&old);
	if (!rc) {
		rc = nvx_pool_checkpoint(p);
	}
	if (rc) {
		/* Memory no longer matches disk + journal: stop rather than journal on top. */
		p->failed = 1;
		return rc;
	}
	p->st.restores++;
	return 0;
}

int
nvx_vol_find(struct nvx_pool *p, const char *name, uint64_t *vol_id)
{
	for (uint32_t i = 0; i < NVX_MAX_VOLUMES; i++) {
		if (p->vols[i].used && strcmp(p->vols[i].name, name) == 0) {
			*vol_id = p->vols[i].id;
			return 0;
		}
	}
	return -ENOENT;
}

struct shared_ctx {
	struct nvx_pool *p;
	uint64_t n;
};

static int
count_shared(void *ctx, uint32_t key, uint64_t extent_id)
{
	struct shared_ctx *c = ctx;
	const nvx_ett_entry_t *e = nvx_ett_get(&c->p->ett, extent_id);

	(void)key;
	if (e && e->refcount > 1) {
		c->n++;
	}
	return 0;
}

static void
fill_info(struct nvx_pool *p, const struct vol *v, struct nvx_vol_info *o)
{
	struct shared_ctx sc = { .p = p };

	memset(o, 0, sizeof(*o));
	o->id = v->id;
	memcpy(o->name, v->name, sizeof(o->name));
	o->size_blocks = v->size_blocks;
	o->mapped_extents = v->map.nentries;
	o->tier = v->tier;
	o->snapshot = v->snap;
	o->thick = v->thick;
	o->origin_id = v->origin;
	nvx_bpt_walk(&v->map, count_shared, &sc);
	o->shared_extents = sc.n;
}

int
nvx_vol_list(struct nvx_pool *p, struct nvx_vol_info *out, int max)
{
	int n = 0;

	for (uint32_t i = 0; i < NVX_MAX_VOLUMES; i++) {
		if (p->vols[i].used) {
			if (n < max) {
				fill_info(p, &p->vols[i], &out[n]);
			}
			n++;
		}
	}
	return n;
}

int
nvx_vol_info(struct nvx_pool *p, uint64_t vol_id, struct nvx_vol_info *out)
{
	struct vol *v = vol_get(p, vol_id);

	if (!v) {
		return -ENOENT;
	}
	fill_info(p, v, out);
	return 0;
}

/* ---------------------------------------------------------------- I/O */
static int
check_io(struct nvx_pool *p, uint64_t vol_id, uint64_t lba, uint32_t n, struct vol **v)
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

/*
 * Degraded open: -EIO if a write (or TRIM) of [lba, lba + n) would touch an extent whose
 * data, or whose parent's data, is on a missing member. Checked before anything changes:
 * a write to a missing member would fail the whole pool.
 */
static int
range_missing(struct nvx_pool *p, struct vol *v, uint64_t lba, uint32_t n)
{
	if (!p->nmissing && !p->nfailed) {
		return 0;
	}
	for (uint64_t lext = lba / NVX_EXTENT_BLOCKS; lext <= (lba + n - 1) / NVX_EXTENT_BLOCKS; lext++) {
		uint64_t id;

		if (nvx_bpt_lookup(&v->map, (uint32_t)lext, &id) == 0 && chain_missing(p, nvx_ett_get(&p->ett, id))) {
			return -EIO;
		}
	}
	return 0;
}

_Static_assert(NVX_READ_SEGS_MAX(NVX_GRAIN_BLOCKS) == 3, "NVX_READ_SEGS_MAX assumes 16-block grains");

int
nvx_read_seg_run(const struct nvx_read_seg *s)
{
	int rc = s->dev->read(s->dev->ctx, s->phys, s->n, s->buf);

	if (rc) {
		return rc;
	}
	for (uint32_t b = 0; b < s->n; b++) {
		if (nvx_crc32c((const uint8_t *)s->buf + (size_t)b * NVX_BLOCK_SIZE, NVX_BLOCK_SIZE) != s->crc[b]) {
			return -EBADMSG;
		}
	}
	return 0;
}

int
nvx_pool_read_done(struct nvx_pool *p, int rc)
{
	if (rc == -EBADMSG) {
		p->st.crc_errors++;
		return -EIO;
	}
	return rc;
}

/*
 * Owner thread: account a segment result. A device read error on a data disk marks
 * that disk failed (the read still returns -EIO); a CRC mismatch means the data is
 * damaged, not that the disk is dead. The public nvx_pool_read_done stays disk-less.
 */
static int
read_seg_done(struct nvx_pool *p, const struct nvx_read_seg *s, int rc)
{
	int dev_err = rc == -EIO;

	if (rc == -EBADMSG) {
		p->st.crc_errors++;
		rc = -EIO;
	}
	if (dev_err && s->dev != &removed_dev) {
		int i = nvx_ett_disk_index(&p->ett, s->disk_id);

		if (i >= 0 && !p->d[i].failed && !p->d[i].missing) {
			mark_failed_internal(p, (uint32_t)i);
		}
	}
	return rc;
}

/* Blocks [off, off + n) of extent e (its own blocks), verified against the BIR. */
static int
read_checked(struct nvx_pool *p, const nvx_ett_entry_t *e, uint64_t off, uint32_t n, void *buf)
{
	struct pdisk *d = ext_disk(p, e);
	struct nvx_read_seg s;

	if (d->missing || d->failed) {
		return -EIO; /* its data is on a member that is not usable */
	}
	s = (struct nvx_read_seg){ d->dev, e->phys_ref + off, n, &d->bir[e->phys_ref + off], buf,
				   d->sb.disk_id };
	d->read_ios++;
	return read_seg_done(p, &s, nvx_read_seg_run(&s));
}

static int
read_plan(struct nvx_pool *p, struct vol *v, uint64_t lba, uint32_t n, void *buf, struct nvx_read_seg *segs,
	  uint32_t max, uint32_t *nsegs)
{
	uint8_t *out = buf;

	while (n) {
		uint64_t off = lba % NVX_EXTENT_BLOCKS, extent_id;
		uint32_t g = (uint32_t)(off / NVX_GRAIN_BLOCKS);
		uint32_t cnt = NVX_GRAIN_BLOCKS - (uint32_t)(off % NVX_GRAIN_BLOCKS);
		nvx_ett_entry_t *e = NULL;

		if (cnt > n) {
			cnt = n;
		}
		if (nvx_bpt_lookup(&v->map, (uint32_t)(lba / NVX_EXTENT_BLOCKS), &extent_id) == 0) {
			e = nvx_ett_get(&p->ett, extent_id);
			if (!e || grain_src(p, e, g, &e)) {
				return -EUCLEAN;
			}
		}
		if (!e) {
			memset(out, 0, (size_t)cnt * NVX_BLOCK_SIZE);
		} else {
			struct pdisk *d = ext_disk(p, e);
			uint64_t phys = e->phys_ref + off;
			struct nvx_read_seg *last = *nsegs ? &segs[*nsegs - 1] : NULL;

			if (d->missing || d->failed) {
				return -EIO; /* its data is on a member that is not usable */
			}
			if (last && last->dev == d->dev && last->phys + last->n == phys &&
			    (uint8_t *)last->buf + (size_t)last->n * NVX_BLOCK_SIZE == out) {
				last->n += cnt; /* contiguous on disk and in buf: one read */
			} else {
				if (*nsegs >= max) {
					return -ENOSPC;
				}
				segs[(*nsegs)++] = (struct nvx_read_seg){ d->dev, phys, cnt, &d->bir[phys], out,
									 d->sb.disk_id };
				d->read_ios++;
			}
		}
		out += (size_t)cnt * NVX_BLOCK_SIZE;
		lba += cnt;
		n -= cnt;
	}
	return 0;
}

int
nvx_vol_read_plan(struct nvx_pool *p, uint64_t vol_id, uint64_t lba, uint32_t n, void *buf,
		  struct nvx_read_seg *segs, uint32_t max, uint32_t *nsegs)
{
	struct vol *v;
	int rc = check_io(p, vol_id, lba, n, &v);

	if (rc) {
		return rc;
	}
	p->st.reads++;
	return read_plan(p, v, lba, n, buf, segs, max, nsegs);
}

int
nvx_vol_read(struct nvx_pool *p, uint64_t vol_id, uint64_t lba, uint32_t n, void *buf)
{
	uint8_t *out = buf;
	struct vol *v;
	int rc = check_io(p, vol_id, lba, n, &v);

	if (rc) {
		return rc;
	}
	p->st.reads++;
	/* In pieces of at most one extent, so the segment array stays small. */
	while (n) {
		struct nvx_read_seg segs[NVX_READ_SEGS_MAX(NVX_EXTENT_BLOCKS)];
		uint32_t cnt = n < NVX_EXTENT_BLOCKS ? n : NVX_EXTENT_BLOCKS, nsegs = 0;

		rc = read_plan(p, v, lba, cnt, out, segs, NVX_READ_SEGS_MAX(NVX_EXTENT_BLOCKS), &nsegs);
		for (uint32_t i = 0; rc == 0 && i < nsegs; i++) {
			rc = read_seg_done(p, &segs[i], nvx_read_seg_run(&segs[i]));
		}
		if (rc) {
			return rc;
		}
		out += (size_t)cnt * NVX_BLOCK_SIZE;
		lba += cnt;
		n -= cnt;
	}
	return 0;
}

static int finalize_owned(struct nvx_pool *p);
static int pend_owned(struct nvx_pool *p, uint64_t extent_id, uint16_t g);

/* Grain g of e (unowned) gets the data it currently reads as; first-write rule. */
static int
own_grain_from_chain(struct nvx_pool *p, nvx_ett_entry_t *e, uint32_t g, int *copied)
{
	struct pdisk *d = ext_disk(p, e);
	uint64_t glba = e->phys_ref + (uint64_t)g * NVX_GRAIN_BLOCKS;
	nvx_ett_entry_t *src;
	int rc = grain_src(p, e, g, &src);

	*copied = 0;
	if (rc || !src) {
		return rc; /* reads as zeroes: nothing to copy */
	}
	rc = read_checked(p, src, (uint64_t)g * NVX_GRAIN_BLOCKS, NVX_GRAIN_BLOCKS, p->grain);
	if (rc) {
		return rc;
	}
	rc = data_write(p, d, glba, NVX_GRAIN_BLOCKS, p->grain);
	if (!rc) {
		rc = pend_owned(p, e->extent_id, (uint16_t)g);
	}
	if (rc) {
		return rc;
	}
	for (uint32_t b = 0; b < NVX_GRAIN_BLOCKS; b++) {
		bir_set(d, glba + b, nvx_crc32c(p->grain + (size_t)b * NVX_BLOCK_SIZE, NVX_BLOCK_SIZE));
	}
	e->owned_grains |= 1ull << g;
	p->dirty[e->extent_id - 1] |= 1ull << g;
	p->touched[e->extent_id - 1] |= 1ull << g;
	*copied = 1;
	return 0;
}

/*
 * Copy every grain e still reads from its parent chain into e, make them durable (OWN
 * records after a flush), then drop the parent reference (UNPARENT after the OWN
 * records: the journal prefix rule means a recovered UNPARENT implies its grains). e may
 * be shared: copying what a grain already reads as does not change any reader's view.
 */
static int
flatten(struct nvx_pool *p, nvx_ett_entry_t *e)
{
	uint64_t id = e->extent_id, parent = e->parent_extent_id;
	int rc;

	if (!parent) {
		return 0;
	}
	for (uint32_t g = 0; g < NVX_GRAINS_PER_EXT; g++) {
		int copied;

		if ((e->owned_grains | e->zeroed_grains) & (1ull << g)) {
			continue;
		}
		rc = own_grain_from_chain(p, e, g, &copied);
		if (rc) {
			return rc;
		}
		p->st.flatten_grains += (uint64_t)copied;
	}
	rc = finalize_owned(p);
	if (rc) {
		return rc;
	}
	e->parent_extent_id = 0;
	rc = unref(p, parent);
	if (!rc) {
		rc = jappend(p, J_UNPARENT, id, 0, 0, parent, 0);
	}
	if (rc) {
		p->failed = 1;
		return rc;
	}
	p->st.flattens++;
	return 0;
}

/*
 * Copy-on-write (spec 4.2): v's logical extent lext maps to the shared extent e. Give v
 * a child extent of e that owns no grains yet; e's refcount is unchanged (one map
 * reference becomes one child reference).
 */
static int
cow(struct nvx_pool *p, struct vol *v, uint32_t lext, nvx_ett_entry_t *e, nvx_ett_entry_t **out)
{
	uint64_t parent = e->extent_id, child;
	int rc, disk, depth = chain_depth(p, e);

	if (depth < 0) {
		p->failed = 1;
		return -EUCLEAN;
	}
	/* The child would be depth + 1 hops from its oldest data: flatten e first. */
	if ((uint32_t)depth + 1 > NVX_COW_MAX_DEPTH) {
		rc = flatten(p, e);
		if (rc) {
			return rc;
		}
	}
	disk = choose_disk(p, v->tier);
	if (disk < 0) {
		return disk;
	}
	rc = nvx_ett_alloc(&p->ett, (uint32_t)disk, &child);
	if (rc) {
		return rc;
	}
	nvx_ett_get(&p->ett, child)->parent_extent_id = parent;
	rc = nvx_bpt_insert(&v->map, lext, child);
	if (rc) {
		nvx_ett_get(&p->ett, child)->parent_extent_id = 0;
		nvx_ett_free(&p->ett, child);
		return rc;
	}
	rc = jappend(p, J_COW, v->id, lext, 0, child, parent);
	if (rc) {
		return rc;
	}
	p->st.cow_extents++;
	*out = nvx_ett_get(&p->ett, child);
	return 0;
}

/*
 * Writable extent backing logical extent lext: allocates (and journals) it if unmapped,
 * copies on write if it is shared.
 */
static int
map_extent(struct nvx_pool *p, struct vol *v, uint32_t lext, nvx_ett_entry_t **out)
{
	uint64_t extent_id;
	int rc, disk;

	if (nvx_bpt_lookup(&v->map, lext, &extent_id) == 0) {
		nvx_ett_entry_t *e = nvx_ett_get(&p->ett, extent_id);

		if (!e) {
			p->failed = 1;
			return -EUCLEAN;
		}
		if (e->refcount > 1) {
			return cow(p, v, lext, e, out);
		}
		*out = e;
		return 0;
	}
	disk = choose_disk(p, v->tier);
	if (disk < 0) {
		return disk;
	}
	rc = nvx_ett_alloc(&p->ett, (uint32_t)disk, &extent_id);
	if (rc) {
		return rc;
	}
	rc = nvx_bpt_insert(&v->map, lext, extent_id);
	if (rc) {
		nvx_ett_free(&p->ett, extent_id);
		return rc;
	}
	rc = jappend(p, J_MAP_NEW, v->id, lext, 0, extent_id, 0);
	if (rc) {
		return rc;
	}
	*out = nvx_ett_get(&p->ett, extent_id);
	return 0;
}

/*
 * Journal DIRTY for an owned grain not yet marked this epoch. Returns 1 if it appended.
 * While the epoch's budget lasts the mark covers the whole extent (one record, and one
 * journal flush, per extent instead of per grain: random overwrites across a volume stop
 * paying a flush per batch once its extents are marked). Recovery rescans only the owned
 * grains of a marked extent, so the budget bounds that rescan.
 */
static int
mark_dirty(struct nvx_pool *p, nvx_ett_entry_t *e, uint32_t g)
{
	uint64_t bit = 1ull << g;
	int ext, rc;

	if (!(e->owned_grains & bit) || (p->dirty[e->extent_id - 1] & bit)) {
		return 0;
	}
	ext = p->dirty_ext_used < p->dirty_ext_max;
	rc = ext ? jappend(p, J_DIRTY_EXT, e->extent_id, 0, 0, ~0ull, 0)
		 : jappend(p, J_DIRTY, e->extent_id, 0, (uint16_t)g, 0, 0);
	if (rc) {
		return rc;
	}
	/* After jappend: a checkpoint inside it starts a new epoch (budget and marks reset). */
	if (ext) {
		p->dirty[e->extent_id - 1] = ~0ull;
		p->dirty_ext_used++;
		p->st.dirty_extent_marks++;
	} else {
		p->dirty[e->extent_id - 1] |= bit;
	}
	p->st.dirty_marks++;
	return 1;
}

/* Journal blocks to every metadata member, then flush them. */
static int
sync_journal(struct nvx_pool *p)
{
	int rc = nvx_journal_commit(&p->j);

	if (!rc) {
		rc = meta_flush(p);
	}
	if (rc) {
		p->failed = 1;
	}
	p->marks_unsynced = 0;
	return rc;
}

/*
 * First writes to grains are issued as plain writes and queued here. One flush of every
 * disk that received data then makes all of them durable, and only after it are their
 * OWN records journaled (on Tier 0). The in-memory owned bit is set at once (reads and
 * later writes see the data); if the power fails before the OWN record is durable the
 * grain reverts to "never written", which is allowed because no flush was acknowledged
 * in between.
 */
static int
finalize_owned(struct nvx_pool *p)
{
	int rc;

	if (p->npend == 0) {
		return 0;
	}
	rc = flush_data(p);
	if (rc) {
		return rc;
	}
	/* A checkpoint inside jappend clears the list: its image already covers the rest. */
	for (uint32_t i = 0; i < p->npend; i++) {
		nvx_ett_entry_t *e = nvx_ett_get(&p->ett, p->pend[i].extent_id);
		struct pdisk *d;

		if (!e) {
			continue;
		}
		d = ext_disk(p, e);
		if (d->missing || d->failed) {
			continue; /* data on an unavailable disk cannot be flushed */
		}
		rc = jappend(p, J_OWN, p->pend[i].extent_id, 0, p->pend[i].grain, 0, 0);
		if (rc) {
			return rc;
		}
	}
	p->npend = 0;
	return 0;
}

static int
pend_owned(struct nvx_pool *p, uint64_t extent_id, uint16_t g)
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
nvx_pool_batch_begin(struct nvx_pool *p)
{
	p->batch = 1;
}

int
nvx_pool_batch_end(struct nvx_pool *p)
{
	int rc;

	p->batch = 0;
	if (p->failed) {
		return -EIO;
	}
	if (p->fail_dirty) {
		rc = nvx_pool_checkpoint(p);
		if (rc) {
			return rc;
		}
	}
	return p->npend >= PEND_MAX ? finalize_owned(p) : 0;
}

/* Pass 1 of a write: allocate extents, journal DIRTY marks (not yet synced). */
static int
prepare(struct nvx_pool *p, struct vol *v, uint64_t lba, uint64_t n)
{
	while (n) {
		uint64_t off = lba % NVX_EXTENT_BLOCKS;
		uint32_t cnt = NVX_GRAIN_BLOCKS - (uint32_t)(off % NVX_GRAIN_BLOCKS);
		nvx_ett_entry_t *e;
		int rc;

		if (cnt > n) {
			cnt = (uint32_t)n;
		}
		rc = map_extent(p, v, (uint32_t)(lba / NVX_EXTENT_BLOCKS), &e);
		if (rc) {
			return rc;
		}
		rc = mark_dirty(p, e, (uint32_t)(off / NVX_GRAIN_BLOCKS));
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
nvx_vol_prepare_write(struct nvx_pool *p, uint64_t vol_id, uint64_t lba, uint32_t n)
{
	struct vol *v;
	int rc = check_io(p, vol_id, lba, n, &v);

	if (rc) {
		return rc;
	}
	if (v->snap) {
		return -EROFS;
	}
	rc = range_missing(p, v, lba, n);
	if (rc) {
		return rc;
	}
	if (nvx_journal_used(&p->j) >= p->ckpt_thresh) {
		rc = nvx_pool_checkpoint(p);
		if (rc) {
			return rc;
		}
	}
	return prepare(p, v, lba, n);
}

int
nvx_pool_sync_marks(struct nvx_pool *p)
{
	if (p->failed) {
		return -EIO;
	}
	return p->marks_unsynced ? sync_journal(p) : 0;
}

int
nvx_vol_write(struct nvx_pool *p, uint64_t vol_id, uint64_t lba0, uint32_t n0, const void *buf, unsigned flags)
{
	const uint8_t *in = buf;
	struct vol *v;
	int rc = check_io(p, vol_id, lba0, n0, &v);

	if (rc) {
		return rc;
	}
	if (v->snap) {
		return -EROFS;
	}
	rc = range_missing(p, v, lba0, n0);
	if (rc) {
		return rc;
	}
	p->st.writes++;
	if (nvx_journal_used(&p->j) >= p->ckpt_thresh) {
		rc = nvx_pool_checkpoint(p);
		if (rc) {
			return rc;
		}
	}

	/* Pass 1: allocate extents and mark owned grains dirty; one journal flush for all marks. */
	rc = prepare(p, v, lba0, n0);
	if (!rc) {
		rc = nvx_pool_sync_marks(p);
	}
	if (rc) {
		return rc;
	}

	/* Pass 2: data. */
	for (uint64_t lba = lba0, n = n0; n;) {
		uint64_t off = lba % NVX_EXTENT_BLOCKS, extent_id;
		uint32_t g = (uint32_t)(off / NVX_GRAIN_BLOCKS), boff = (uint32_t)(off % NVX_GRAIN_BLOCKS);
		nvx_ett_entry_t *src;
		uint32_t cnt = NVX_GRAIN_BLOCKS - boff;
		uint64_t bit = 1ull << g;
		nvx_ett_entry_t *e;
		struct pdisk *d;

		if (cnt > n) {
			cnt = (uint32_t)n;
		}
		/*
		 * Normally pass 1 already mapped it. Again here because a snapshot taken between
		 * a batch's prepare and this write may have made the extent shared.
		 */
		rc = map_extent(p, v, (uint32_t)(lba / NVX_EXTENT_BLOCKS), &e);
		if (rc) {
			return rc;
		}
		extent_id = e->extent_id;
		d = ext_disk(p, e);
		if (!(e->owned_grains & bit)) {
			/*
			 * First write: the whole grain, filled around the data with what it reads as
			 * now (zeroes, or the parent's grain after a copy-on-write); OWN after the flush.
			 */
			uint64_t glba = e->phys_ref + (uint64_t)g * NVX_GRAIN_BLOCKS;
			const uint8_t *data = in;
			int fresh = 0;

			if (cnt != NVX_GRAIN_BLOCKS) {
				rc = grain_src(p, e, g, &src);
				if (!rc && src) {
					rc = read_checked(p, src, (uint64_t)g * NVX_GRAIN_BLOCKS, NVX_GRAIN_BLOCKS, p->grain);
					p->st.cow_grain_copies++;
					memcpy(p->grain + (size_t)boff * NVX_BLOCK_SIZE, in, (size_t)cnt * NVX_BLOCK_SIZE);
					data = p->grain;
				} else if (!rc) {
					fresh = 1; /* reads as zeroes: write the data, zero the rest */
				}
				if (rc) {
					return rc;
				}
			}
			if (fresh) {
				rc = data_write(p, d, glba + boff, cnt, in);
				if (!rc) {
					rc = data_zero(p, d, glba, boff);
				}
				if (!rc) {
					rc = data_zero(p, d, glba + boff + cnt, NVX_GRAIN_BLOCKS - boff - cnt);
				}
				p->st.grain_zero_fills++;
			} else {
				rc = data_write(p, d, glba, NVX_GRAIN_BLOCKS, data);
			}
			if (!rc) {
				rc = pend_owned(p, extent_id, (uint16_t)g);
			}
			if (rc) {
				return rc;
			}
			for (uint32_t b = 0; b < NVX_GRAIN_BLOCKS; b++) {
				bir_set(d, glba + b, fresh && (b < boff || b >= boff + cnt)
						     ? p->crc_zero
						     : nvx_crc32c(fresh ? in + (size_t)(b - boff) * NVX_BLOCK_SIZE
									: data + (size_t)b * NVX_BLOCK_SIZE,
								  NVX_BLOCK_SIZE));
			}
			e->owned_grains |= bit;
			e->zeroed_grains &= ~bit;
			p->dirty[extent_id - 1] |= bit;
			p->touched[extent_id - 1] |= bit;
			p->st.grain_first_writes++;
			/* Mostly owned: copy the rest and release the parent (spec 4.2 flattener). */
			if (e->parent_extent_id &&
			    __builtin_popcountll(e->owned_grains | e->zeroed_grains) >= (int)FLATTEN_OWNED) {
				rc = flatten(p, e);
				if (rc) {
					return rc;
				}
			}
		} else {
			uint64_t phys = e->phys_ref + off;

			/* A checkpoint inside pass 1 or 2 clears the marks: mark again if so. */
			rc = mark_dirty(p, e, g);
			if (rc < 0 || (rc == 1 && (rc = sync_journal(p)) != 0)) {
				return rc;
			}
			rc = data_write(p, d, phys, cnt, in);
			if (rc) {
				return rc;
			}
			p->touched[extent_id - 1] |= bit;
			for (uint32_t b = 0; b < cnt; b++) {
				bir_set(d, phys + b, nvx_crc32c(in + (size_t)b * NVX_BLOCK_SIZE, NVX_BLOCK_SIZE));
			}
		}
		in += (size_t)cnt * NVX_BLOCK_SIZE;
		lba += cnt;
		n -= cnt;
	}
	if (flags & NVX_IO_FUA) {
		return nvx_vol_flush(p);
	}
	return p->batch || p->npend < PEND_MAX ? 0 : finalize_owned(p);
}

int
nvx_vol_flush(struct nvx_pool *p)
{
	int rc;

	if (p->failed) {
		return -EIO;
	}
	p->st.flushes++;
	/* First writes: data flush, then OWN records. Overwrites: just the data flush. */
	rc = finalize_owned(p);
	if (!rc) {
		rc = flush_data(p);
	}
	return rc ? rc : sync_journal(p);
}

/* ---------------------------------------------------------------- TRIM (spec 4.5) */
/* 1 if every grain of e in mask reads as zeroes. */
static int
reads_zero(struct nvx_pool *p, nvx_ett_entry_t *e, uint64_t mask, int *rc)
{
	for (uint32_t g = 0; mask; g++, mask >>= 1) {
		nvx_ett_entry_t *src;

		if (!(mask & 1)) {
			continue;
		}
		*rc = grain_src(p, e, g, &src);
		if (*rc) {
			p->failed = 1;
			return 0;
		}
		if (src) {
			return 0;
		}
	}
	return 1;
}

/* The volume stops mapping logical extent lext (extent id): space back to the pool. */
static int
drop_extent(struct nvx_pool *p, struct vol *v, uint32_t lext, uint64_t id)
{
	uint64_t cur;
	int rc = nvx_bpt_remove(&v->map, lext, &cur);

	if (!rc && cur != id) {
		rc = -EUCLEAN;
	}
	if (!rc) {
		rc = unref(p, id);
	}
	if (!rc) {
		rc = jappend(p, J_UNMAP, v->id, lext, 0, id, 0);
	}
	if (rc) {
		p->failed = 1;
		return rc;
	}
	p->st.unmap_extents++;
	return 0;
}

/*
 * Whole grains `mask` of logical extent lext read as zeroes from now on. Grains that
 * already do are left alone; otherwise the extent becomes writable (copy-on-write if
 * shared: snapshots keep their data) and the grains stop being owned. With a parent the
 * grains are marked zeroed, so reads stop at this extent instead of reaching the parent.
 */
static int
zero_grains(struct nvx_pool *p, struct vol *v, uint32_t lext, uint64_t mask, int *journaled)
{
	nvx_ett_entry_t *e;
	uint64_t id, zmask;
	int rc = 0;

	if (nvx_bpt_lookup(&v->map, lext, &id) != 0) {
		return 0; /* never written: reads as zeroes */
	}
	e = nvx_ett_get(&p->ett, id);
	if (!e) {
		p->failed = 1;
		return -EUCLEAN;
	}
	if (!v->thick && mask == ~0ull) {
		return drop_extent(p, v, lext, id); /* the whole extent: shared or not */
	}
	if (reads_zero(p, e, mask, &rc)) {
		return 0;
	}
	if (rc) {
		return rc;
	}
	rc = map_extent(p, v, lext, &e);
	if (rc) {
		return rc;
	}
	id = e->extent_id;
	zmask = e->parent_extent_id ? mask : 0;
	p->st.unmap_grains += (uint64_t)__builtin_popcountll(e->owned_grains & mask);
	e->owned_grains &= ~mask;
	e->zeroed_grains = (e->zeroed_grains | zmask) & ~e->owned_grains;
	p->dirty[id - 1] &= ~mask;
	p->touched[id - 1] &= ~mask;
	rc = jappend(p, J_ZERO, id, 0, 0, mask, zmask);
	if (rc) {
		return rc;
	}
	*journaled = 1;
	/* A thin extent that no longer holds anything goes back to the pool. */
	if (!v->thick && reads_zero(p, e, ~0ull, &rc)) {
		return drop_extent(p, v, lext, id);
	}
	if (rc) {
		return rc;
	}
	if (e->parent_extent_id && __builtin_popcountll(e->owned_grains | e->zeroed_grains) >= (int)FLATTEN_OWNED) {
		return flatten(p, e);
	}
	return 0;
}

/* Blocks [lba, lba + n) inside one grain: written as zeroes if they do not read as zeroes. */
static int
zero_part(struct nvx_pool *p, struct vol *v, uint64_t lba, uint32_t n)
{
	static const uint8_t zeroes[NVX_GRAIN_BLOCKS * NVX_BLOCK_SIZE];
	uint32_t g = (uint32_t)(lba % NVX_EXTENT_BLOCKS / NVX_GRAIN_BLOCKS);
	nvx_ett_entry_t *e;
	uint64_t id;
	int rc = 0;

	if (n == 0 || nvx_bpt_lookup(&v->map, (uint32_t)(lba / NVX_EXTENT_BLOCKS), &id) != 0) {
		return 0;
	}
	e = nvx_ett_get(&p->ett, id);
	if (!e) {
		p->failed = 1;
		return -EUCLEAN;
	}
	if (reads_zero(p, e, 1ull << g, &rc)) {
		return 0;
	}
	if (rc) {
		return rc;
	}
	/* Trimmed before (a second mkfs, a repeated discard): no write. A read error: write. */
	if (nvx_vol_read(p, v->id, lba, n, p->grain) == 0 &&
	    memcmp(p->grain, zeroes, (size_t)n * NVX_BLOCK_SIZE) == 0) {
		return 0;
	}
	p->st.unmap_partial++;
	return nvx_vol_write(p, v->id, lba, n, zeroes, 0);
}

int
nvx_vol_unmap(struct nvx_pool *p, uint64_t vol_id, uint64_t lba0, uint32_t n0)
{
	uint64_t end = lba0 + n0;
	int journaled = 0;
	struct vol *v;
	int rc = check_io(p, vol_id, lba0, n0, &v);

	if (rc) {
		return rc;
	}
	if (v->snap) {
		return -EROFS;
	}
	rc = range_missing(p, v, lba0, n0);
	if (rc) {
		return rc;
	}
	p->st.unmaps++;
	if (nvx_journal_used(&p->j) >= p->ckpt_thresh) {
		rc = nvx_pool_checkpoint(p);
		if (rc) {
			return rc;
		}
	}
	for (uint64_t lba = lba0; lba < end && !rc;) {
		uint64_t base = lba - lba % NVX_EXTENT_BLOCKS;
		uint64_t first = lba - base, last = (end < base + NVX_EXTENT_BLOCKS ? end : base + NVX_EXTENT_BLOCKS) - base;
		uint64_t g0 = div_up(first, NVX_GRAIN_BLOCKS), g1 = last / NVX_GRAIN_BLOCKS;
		uint32_t lext = (uint32_t)(base / NVX_EXTENT_BLOCKS);

		if (g0 >= g1) {
			/* No whole grain: [first, last) lies in one or two partial grains. */
			uint64_t cut = g0 * NVX_GRAIN_BLOCKS < last ? g0 * NVX_GRAIN_BLOCKS : last;

			rc = zero_part(p, v, base + first, (uint32_t)(cut - first));
			if (!rc && cut < last) {
				rc = zero_part(p, v, base + cut, (uint32_t)(last - cut));
			}
		} else {
			uint64_t mask = (g1 - g0 == 64 ? ~0ull : ((1ull << (g1 - g0)) - 1)) << g0;

			/*
			 * A first write still waiting for its OWN record would own the grain again
			 * after this: those records go first. Whole grains before the partial ones,
			 * whose writes may queue more first writes in this extent.
			 */
			rc = finalize_owned(p);
			if (!rc) {
				rc = zero_grains(p, v, lext, mask, &journaled);
			}
			if (!rc && first < g0 * NVX_GRAIN_BLOCKS) {
				rc = zero_part(p, v, base + first, (uint32_t)(g0 * NVX_GRAIN_BLOCKS - first));
			}
			if (!rc && g1 * NVX_GRAIN_BLOCKS < last) {
				rc = zero_part(p, v, base + g1 * NVX_GRAIN_BLOCKS, (uint32_t)(last - g1 * NVX_GRAIN_BLOCKS));
			}
		}
		lba = base + last;
	}
	/*
	 * The next first write to a zeroed grain rewrites its blocks in place: the ZERO
	 * record must be durable before, or a crash would leave the old OWN state pointing at
	 * blocks that no longer match their CRCs. Freed extents need nothing (reused only
	 * after a checkpoint).
	 */
	if (!rc && journaled) {
		rc = sync_journal(p);
	}
	return rc;
}

/* ---------------------------------------------------------------- background flattening (spec 4.2) */
/*
 * Worth flattening in the background: a child whose parent nobody else uses any more
 * (its snapshot was deleted: flattening frees the parent), or that already owns most of
 * its grains. Never across a missing member.
 */
static int
flatten_candidate(struct nvx_pool *p, const nvx_ett_entry_t *e)
{
	const nvx_ett_entry_t *par;

	if (!(e->flags & NVX_ETT_VALID) || !e->parent_extent_id) {
		return 0;
	}
	par = nvx_ett_get(&p->ett, e->parent_extent_id);
	if (!par || ((p->nmissing || p->nfailed) && chain_missing(p, e))) {
		return 0;
	}
	return par->refcount == 1 || __builtin_popcountll(e->owned_grains | e->zeroed_grains) >= (int)FLATTEN_OWNED;
}

uint32_t
nvx_pool_flatten_pending(const struct nvx_pool *p)
{
	struct nvx_pool *q = (struct nvx_pool *)p; /* read-only use */
	uint32_t n = 0;

	for (uint32_t i = 0; i < q->ett.n; i++) {
		n += (uint32_t)flatten_candidate(q, &q->ett.e[i]);
	}
	return n;
}

int
nvx_pool_flatten_step(struct nvx_pool *p, uint32_t max, uint32_t *done)
{
	int rc = 0;

	*done = 0;
	if (p->failed) {
		return -EIO;
	}
	if (p->batch) {
		return -EINVAL;
	}
	if (nvx_journal_used(&p->j) >= p->ckpt_thresh) {
		rc = nvx_pool_checkpoint(p);
	}
	for (uint32_t seen = 0; !rc && seen < p->ett.n && *done < max; seen++) {
		uint32_t i = p->flatten_cursor;

		p->flatten_cursor = (i + 1) % p->ett.n;
		if (!flatten_candidate(p, &p->ett.e[i])) {
			continue;
		}
		rc = flatten(p, &p->ett.e[i]);
		if (!rc) {
			(*done)++;
			p->st.bg_flattens++;
		}
	}
	return rc;
}

/* ---------------------------------------------------------------- drain and remove */
static int
member_index(struct nvx_pool *p, uint16_t disk_id)
{
	int i = nvx_ett_disk_index(&p->ett, disk_id);

	return i < 0 || (p->d[i].state & DREC_REMOVED) ? -ENOENT : i;
}

int
nvx_pool_mark_disk_failed(struct nvx_pool *p, uint16_t disk_id)
{
	int i = member_index(p, disk_id);
	int rc;

	if (p->failed) {
		return -EIO;
	}
	if (p->batch) {
		return -EINVAL;
	}
	if (i < 0) {
		return i;
	}
	if (p->d[i].missing) {
		return -ENODEV;
	}
	if (p->d[i].failed) {
		return 0;
	}
	rc = mark_failed_internal(p, (uint32_t)i);
	if (rc) {
		return rc;
	}
	return nvx_pool_checkpoint(p);
}

int
nvx_pool_failure_dirty(const struct nvx_pool *p)
{
	return p->fail_dirty;
}

int
nvx_pool_replace_disk(struct nvx_pool *p, uint16_t disk_id, struct nvx_blkdev *dev, const char *label)
{
	int i = member_index(p, disk_id), was_failed, was_missing;
	struct pdisk *d;
	struct nvx_format_opts o = { 0 };
	nvx_superblock_t sb;
	struct nvx_layout l;
	uint32_t *bir;
	uint8_t *bir_dirty;
	int rc;

	if (p->failed) {
		return -EIO;
	}
	if (p->batch || !dev) {
		return -EINVAL;
	}
	if (i < 0) {
		return i;
	}
	d = &p->d[i];
	if (i == 0 || (d->sb.flags & NVX_SB_TIER0)) {
		return -EBUSY; /* metadata lives there */
	}
	if (!d->failed && !d->missing) {
		return -EINVAL;
	}
	if (dev->num_blocks < d->sb.disk_blocks) {
		return -ENOSPC;
	}
	for (uint32_t k = 0; k < p->ndisks; k++) {
		if (p->d[k].dev == dev) {
			return -EBUSY;
		}
	}
	memcpy(o.pool_uuid, T0(p)->sb.pool_uuid, 16);
	o.disk_id = disk_id;
	o.media_tier = d->sb.media_tier;
	o.label = label;
	o.geometry = &d->l;
	rc = nvx_format(dev, &o, &sb);
	if (rc) {
		return rc;
	}
	nvx_sb_to_layout(&sb, &l);
	bir = aligned_alloc(NVX_BLOCK_SIZE, l.bir_blocks * NVX_BLOCK_SIZE);
	bir_dirty = calloc(div_up(l.bir_blocks, 8), 1);
	if (!bir || !bir_dirty) {
		free(bir);
		free(bir_dirty);
		return -ENOMEM;
	}
	memset(bir, 0, l.bir_blocks * NVX_BLOCK_SIZE);
	was_failed = d->failed;
	was_missing = d->missing;
	free(d->bir);
	free(d->bir_dirty);
	d->bir = bir;
	d->bir_dirty = bir_dirty;
	d->dev = dev;
	d->sb = sb;
	d->l = l;
	d->state = 0;
	d->failed = 0;
	d->missing = 0;
	d->unflushed = 0;
	d->read_ios = d->write_ios = d->flushes = 0;
	p->nfailed -= (uint32_t)was_failed;
	p->nmissing -= (uint32_t)was_missing;
	p->ett.d[i].noalloc = 0;
	/* The old member's data is gone: forget its dirty/stale grains. */
	for (uint32_t s = 0; s < p->ett.n; s++) {
		const nvx_ett_entry_t *e = &p->ett.e[s];
		int hit = nvx_ett_slot_disk(&p->ett, s) == (uint32_t)i;

		if (!hit && (e->flags & NVX_ETT_VALID)) {
			hit = nvx_ett_data_disk(&p->ett, e) == (uint32_t)i;
		}
		if (hit) {
			p->dirty[s] = 0;
			p->touched[s] = 0;
			p->stale[s] = 0;
		}
	}
	return nvx_pool_checkpoint(p);
}

/* Write the member table (and everything else) with member i in state st; undone on failure. */
static int
set_state(struct nvx_pool *p, uint32_t i, uint8_t st)
{
	uint8_t old = p->d[i].state, oldna = p->ett.d[i].noalloc;
	int rc;

	p->d[i].state = st;
	p->ett.d[i].noalloc = (st & (DREC_DRAINING | DREC_REMOVED | DREC_FAILED)) != 0 ||
			      p->d[i].missing || p->d[i].failed;
	rc = nvx_pool_checkpoint(p);
	if (rc) {
		p->d[i].state = old;
		p->ett.d[i].noalloc = oldna;
	}
	return rc;
}

/* Disk to move extent e (data on draining member src) to, or -ENOSPC. */
static int
drain_dest(struct nvx_pool *p, const nvx_ett_entry_t *e, uint32_t src)
{
	uint32_t home = nvx_ett_slot_disk(&p->ett, (uint32_t)(e->extent_id - 1));
	uint8_t tier = p->ett.d[src].media_tier;

	if (home != src && !p->ett.d[home].noalloc) {
		return (int)home; /* its own slot is waiting for it */
	}
	for (int pass = 0; pass < 2; pass++) {
		int best = -1;

		if (pass == 1 && !(p->d[src].state & DREC_DRAIN_ANY)) {
			break;
		}
		for (uint32_t i = 0; i < p->ett.ndisks; i++) {
			const struct nvx_ett_disk *d = &p->ett.d[i];

			if (i == src || d->noalloc || d->nfree == 0 || (pass == 0 && d->media_tier != tier)) {
				continue;
			}
			if (best < 0 || (uint64_t)d->nfree * p->ett.d[best].n > (uint64_t)p->ett.d[best].nfree * d->n) {
				best = (int)i;
			}
		}
		if (best >= 0) {
			return best;
		}
	}
	return -ENOSPC;
}

/* Move extent id's data to member dest (see nvx_pool_drain_step). */
static int
move_extent(struct nvx_pool *p, uint64_t id, uint32_t dest)
{
	nvx_ett_entry_t *e = nvx_ett_get(&p->ett, id);
	uint32_t home = nvx_ett_slot_disk(&p->ett, (uint32_t)(id - 1)), slot = (uint32_t)(id - 1);
	struct pdisk *src = ext_disk(p, e), *dd = &p->d[dest];
	uint64_t to, from = e->phys_ref, m = e->owned_grains;
	int rc;

	if (dest != home) {
		rc = nvx_ett_take_slot(&p->ett, dest, &slot);
		if (rc) {
			return rc;
		}
	}
	to = p->ett.d[dest].data_start + (uint64_t)(slot - p->ett.d[dest].base) * NVX_EXTENT_BLOCKS;
	for (uint32_t g = 0; m; g++, m >>= 1) {
		uint64_t off = (uint64_t)g * NVX_GRAIN_BLOCKS;

		if (!(m & 1)) {
			continue;
		}
		rc = read_checked(p, e, off, NVX_GRAIN_BLOCKS, p->grain);
		if (rc) {
			goto undo; /* a bad block stays where it is: the drain stops here */
		}
		rc = data_write(p, dd, to + off, NVX_GRAIN_BLOCKS, p->grain);
		if (rc) {
			goto undo;
		}
		for (uint32_t b = 0; b < NVX_GRAIN_BLOCKS; b++) {
			bir_set(dd, to + off + b, src->bir[from + off + b]);
		}
	}
	/* The copy is durable before the record that points reads and writes at it. */
	rc = disk_flush(dd);
	if (rc) {
		io_failed(p, dd);
		goto undo;
	}
	rc = jappend(p, J_MOVE, id, 0, dd->sb.disk_id, to, 0);
	if (!rc) {
		rc = sync_journal(p);
	}
	if (rc) {
		goto undo;
	}
	e = nvx_ett_get(&p->ett, id);
	rc = nvx_ett_set_location(&p->ett, id, slot);
	if (rc) {
		p->failed = 1;
		return -EUCLEAN;
	}
	/* Recovery rescans them (J_MOVE): overwrites need no DIRTY record this epoch. */
	p->dirty[id - 1] |= e->owned_grains;
	p->st.extents_moved++;
	p->moves_since_ckpt++;
	return 0;
undo:
	if (dest != home) {
		nvx_ett_put_slot(&p->ett, slot);
	}
	return rc;
}

uint32_t
nvx_pool_drain_pending(const struct nvx_pool *p)
{
	uint32_t n = 0;

	for (uint32_t i = 0; i < p->ndisks; i++) {
		if ((p->d[i].state & DREC_DRAINING) && !p->d[i].missing && !p->d[i].failed) {
			n += nvx_ett_disk_data(&p->ett.d[i]);
		}
	}
	return n;
}

int
nvx_pool_drain_step(struct nvx_pool *p, uint32_t max, uint32_t *moved)
{
	int rc = 0;

	*moved = 0;
	if (p->failed) {
		return -EIO;
	}
	if (p->batch) {
		return -EINVAL;
	}
	if (nvx_pool_drain_pending(p) == 0) {
		return 0;
	}
	/* Pending first writes become OWN records first: the copy then sees settled state. */
	rc = finalize_owned(p);
	for (uint32_t seen = 0; !rc && seen < p->ett.n && *moved < max; seen++) {
		uint32_t i = p->drain_cursor;
		const nvx_ett_entry_t *e = &p->ett.e[i];
		uint32_t src;
		int dest;

		p->drain_cursor = (i + 1) % p->ett.n;
		if (!(e->flags & NVX_ETT_VALID)) {
			continue;
		}
		src = nvx_ett_data_disk(&p->ett, e);
		if (!(p->d[src].state & DREC_DRAINING) || p->d[src].missing || p->d[src].failed) {
			continue;
		}
		dest = drain_dest(p, e, src);
		rc = dest < 0 ? dest : move_extent(p, (uint64_t)i + 1, (uint32_t)dest);
		*moved += rc == 0;
	}
	if (!rc && p->moves_since_ckpt >= MOVE_CKPT) {
		rc = nvx_pool_checkpoint(p);
	}
	return rc;
}

int
nvx_pool_drain_disk(struct nvx_pool *p, uint16_t disk_id, int any_tier)
{
	int i = member_index(p, disk_id);
	uint64_t need = 0, avail = 0;
	uint8_t tier;

	if (p->failed) {
		return -EIO;
	}
	if (p->batch) {
		return -EINVAL;
	}
	if (i < 0) {
		return i;
	}
	if (i == 0 || (p->d[i].sb.flags & NVX_SB_TIER0)) {
		return -EBUSY; /* journal and checkpoints live there */
	}
	if (p->d[i].missing || p->d[i].failed) {
		return -ENODEV; /* its data cannot be read: replace it (M4.5d) */
	}
	if (p->d[i].state & DREC_DRAINING) {
		return 0;
	}
	/* Room for its data: extents going home need none; the rest need free slots. */
	tier = p->ett.d[i].media_tier;
	for (uint32_t s = 0; s < p->ett.n; s++) {
		const nvx_ett_entry_t *e = &p->ett.e[s];
		uint32_t home;

		if (!(e->flags & NVX_ETT_VALID) || nvx_ett_data_disk(&p->ett, e) != (uint32_t)i) {
			continue;
		}
		home = nvx_ett_slot_disk(&p->ett, s);
		need += home == (uint32_t)i || p->ett.d[home].noalloc;
	}
	for (uint32_t k = 0; k < p->ett.ndisks; k++) {
		const struct nvx_ett_disk *d = &p->ett.d[k];

		if (k != (uint32_t)i && !d->noalloc && (any_tier || d->media_tier == tier)) {
			avail += d->nfree;
		}
	}
	if (need > avail) {
		return -ENOSPC;
	}
	return set_state(p, (uint32_t)i, DREC_DRAINING | (any_tier ? DREC_DRAIN_ANY : 0));
}

int
nvx_pool_undrain_disk(struct nvx_pool *p, uint16_t disk_id)
{
	int i = member_index(p, disk_id);

	if (p->failed) {
		return -EIO;
	}
	if (p->batch) {
		return -EINVAL;
	}
	if (i < 0) {
		return i;
	}
	if (p->d[i].missing || p->d[i].failed) {
		return -ENODEV;
	}
	return (p->d[i].state & DREC_DRAINING) ? set_state(p, (uint32_t)i, 0) : 0;
}

int
nvx_pool_remove_disk(struct nvx_pool *p, uint16_t disk_id)
{
	int i = member_index(p, disk_id), rc;
	struct pdisk *d;

	if (p->failed) {
		return -EIO;
	}
	if (p->batch) {
		return -EINVAL;
	}
	if (i < 0) {
		return i;
	}
	d = &p->d[i];
	if (d->failed || d->missing) {
		return -ENODEV; /* replace it instead of removing it */
	}
	if (!(d->state & DREC_DRAINING)) {
		return -EINVAL; /* drain it first */
	}
	if (nvx_ett_disk_data(&p->ett.d[i])) {
		return -EBUSY;
	}
	rc = set_state(p, (uint32_t)i, DREC_REMOVED);
	if (rc) {
		return rc;
	}
	/* From here on the pool never touches the device. */
	p->nmissing -= d->missing;
	d->missing = 0;
	free(d->bir);
	free(d->bir_dirty);
	d->bir = NULL;
	d->bir_dirty = NULL;
	memset(&d->l, 0, sizeof(d->l));
	d->dev = &removed_dev;
	d->unflushed = 0;
	return 0;
}

/* ---------------------------------------------------------------- self-check */
int
nvx_pool_check(struct nvx_pool *p)
{
	uint32_t nvalid = 0;
	int rc = 0;

	for (uint32_t i = 0; i < NVX_MAX_VOLUMES && rc == 0; i++) {
		if (p->vols[i].used) {
			rc = nvx_bpt_check(&p->vols[i].map);
		}
	}
	if (rc == 0) {
		rc = check_refs(p);
	}
	/* Per-disk counters add up; removed members hold no data. */
	for (uint32_t k = 0; k < p->ett.ndisks; k++) {
		nvalid += p->ett.d[k].nvalid;
		if ((p->d[k].state & DREC_REMOVED) && nvx_ett_disk_data(&p->ett.d[k])) {
			rc = rc ? rc : -EUCLEAN;
		}
	}
	if (rc == 0 && nvalid != p->ett.nvalid) {
		rc = -EUCLEAN;
	}
	return rc;
}
