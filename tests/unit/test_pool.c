/*
 * Pool engine: intent journal, B+ tree volume map, ETT, multi-disk pools, and the
 * crash-recovery torture test (acceptance: 10,000 random power cuts, zero lost
 * acknowledged-and-flushed data). Cycle count: NVX_POOL_CRASH_CYCLES (default 10000).
 */
#include "korslab/ackcheck.h"
#include "korslab/blkdev.h"
#include "korslab/bptree.h"
#include "korslab/crashsim.h"
#include "korslab/ett.h"
#include "korslab/format.h"
#include "korslab/journal.h"
#include "korslab/pool.h"
#include "korslab/rng.h"

#include <CUnit/Basic.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define BS NVX_BLOCK_SIZE
#define MB_BLOCKS ((1u << 20) / BS)
/* 64 MB-aligned data start + 4 slabs (64 extents) + backup superblock. */
#define DISK_BLOCKS (5ull * NVX_SLAB_BLOCKS + 1)

static const struct nvx_format_opts g_fmt = {
	.disk_id = 1, .media_tier = NVX_TIER_NVME, .tier0 = 1, .reactors = 1,
	.ring_blocks = 64, .meta_blocks = 256, .label = "pooltest",
};

/* Open a single-disk pool. */
static int
open1(struct nvx_blkdev *dev, const struct nvx_pool_opts *o, struct nvx_pool **p, struct nvx_recovery_stats *rs)
{
	return nvx_pool_open(&dev, 1, o, p, rs);
}

static struct nvx_crashsim *
new_pool_disk(struct nvx_blkdev *dev)
{
	struct nvx_crashsim *cs = nvx_crashsim_create(DISK_BLOCKS);

	CU_ASSERT_PTR_NOT_NULL_FATAL(cs);
	nvx_blkdev_from_crashsim(dev, cs);
	CU_ASSERT_EQUAL_FATAL(nvx_format(dev, &g_fmt, NULL), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_pool_create(dev), 0);
	return cs;
}

static void
fill_random(struct nvx_rng *r, void *buf, size_t len)
{
	uint64_t *w = buf;

	for (size_t i = 0; i < len / 8; i++) {
		w[i] = nvx_rng_next(r);
	}
}

static int
is_zero(const void *buf, size_t len)
{
	const uint8_t *b = buf;

	for (size_t i = 0; i < len; i++) {
		if (b[i]) {
			return 0;
		}
	}
	return 1;
}

/* ================================================================ B+ tree */
#define BPT_KEYSPACE 200000u

static int
bpt_put_mem(void *ctx, uint64_t page_no, const void *page)
{
	memcpy((uint8_t *)ctx + page_no * BS, page, BS);
	return 0;
}

static int
bpt_get_mem(void *ctx, uint64_t page_no, void *page)
{
	memcpy(page, (uint8_t *)ctx + page_no * BS, BS);
	return 0;
}

struct walk_ctx {
	const uint64_t *ref;
	uint32_t last;
	uint64_t n;
	int bad;
};

static int
walk_cb(void *ctx, uint32_t key, uint64_t val)
{
	struct walk_ctx *w = ctx;

	if ((w->n && key <= w->last) || w->ref[key] != val) {
		w->bad = 1;
	}
	w->last = key;
	w->n++;
	return 0;
}

static void
bpt_compare(const struct nvx_bptree *t, const uint64_t *ref)
{
	struct walk_ctx w = { .ref = ref };
	uint64_t expect = 0;

	for (uint32_t k = 0; k < BPT_KEYSPACE; k++) {
		expect += ref[k] != 0;
	}
	CU_ASSERT_EQUAL(nvx_bpt_check(t), 0);
	CU_ASSERT_EQUAL(t->nentries, expect);
	nvx_bpt_walk(t, walk_cb, &w);
	CU_ASSERT_EQUAL(w.bad, 0);
	CU_ASSERT_EQUAL(w.n, expect);
}

static void
test_bptree_random(void)
{
	uint64_t *ref = calloc(BPT_KEYSPACE, sizeof(uint64_t)), v;
	struct nvx_bptree t, t2;
	struct nvx_rng r;
	uint64_t root = 0;
	uint8_t *pages;

	CU_ASSERT_PTR_NOT_NULL_FATAL(ref);
	nvx_rng_seed(&r, 7);
	CU_ASSERT_EQUAL_FATAL(nvx_bpt_init(&t), 0);
	CU_ASSERT_EQUAL(nvx_bpt_lookup(&t, 5, &v), -ENOENT);

	/* Sequential fill (the common case for a volume being written front to back). */
	for (uint32_t k = 0; k < 100000; k++) {
		CU_ASSERT_EQUAL_FATAL(nvx_bpt_insert(&t, k, (uint64_t)k + 1), 0);
		ref[k] = (uint64_t)k + 1;
	}
	bpt_compare(&t, ref);
	CU_ASSERT(t.height >= 3);

	/* 300,000 random inserts, replacements and removals against a reference array. */
	for (int i = 0; i < 300000; i++) {
		uint32_t k = (uint32_t)(nvx_rng_next(&r) % BPT_KEYSPACE);
		uint64_t val = nvx_rng_next(&r) | 1;

		if (nvx_rng_next(&r) % 3 == 0) {
			int rc = nvx_bpt_remove(&t, k, &v);

			CU_ASSERT_EQUAL(rc, ref[k] ? 0 : -ENOENT);
			if (rc == 0) {
				CU_ASSERT_EQUAL(v, ref[k]);
			}
			ref[k] = 0;
		} else {
			CU_ASSERT_EQUAL(nvx_bpt_insert(&t, k, val), 0);
			ref[k] = val;
		}
	}
	bpt_compare(&t, ref);
	for (uint32_t k = 0; k < BPT_KEYSPACE; k++) {
		int rc = nvx_bpt_lookup(&t, k, &v);

		if (ref[k]) {
			CU_ASSERT_EQUAL(rc, 0);
			CU_ASSERT_EQUAL(v, ref[k]);
		} else {
			CU_ASSERT_EQUAL(rc, -ENOENT);
		}
	}

	/* Save / load round trip in the on-disk page format. */
	pages = aligned_alloc(BS, (size_t)nvx_bpt_pages(&t) * BS);
	CU_ASSERT_PTR_NOT_NULL_FATAL(pages);
	CU_ASSERT_EQUAL(nvx_bpt_save(&t, 42, 9, 0, bpt_put_mem, pages, &root), 0);
	CU_ASSERT_EQUAL(root, nvx_bpt_pages(&t) - 1);
	CU_ASSERT_EQUAL(nvx_bpt_load(&t2, 42, 0, nvx_bpt_pages(&t), root, bpt_get_mem, pages), 0);
	bpt_compare(&t2, ref);
	nvx_bpt_destroy(&t2);
	/* Wrong volume id and a flipped bit are both rejected. */
	CU_ASSERT_EQUAL(nvx_bpt_load(&t2, 43, 0, nvx_bpt_pages(&t), root, bpt_get_mem, pages), -EUCLEAN);
	pages[BS * 3 + 100] ^= 1;
	CU_ASSERT_EQUAL(nvx_bpt_load(&t2, 42, 0, nvx_bpt_pages(&t), root, bpt_get_mem, pages), -EUCLEAN);
	free(pages);

	/* Remove everything: the tree collapses back to one empty leaf. */
	for (uint32_t k = 0; k < BPT_KEYSPACE; k++) {
		if (ref[k]) {
			CU_ASSERT_EQUAL(nvx_bpt_remove(&t, k, NULL), 0);
			ref[k] = 0;
		}
	}
	bpt_compare(&t, ref);
	CU_ASSERT_EQUAL(t.height, 1);
	CU_ASSERT_EQUAL(t.nnodes, 1);
	nvx_bpt_destroy(&t);
	free(ref);
}

/* ================================================================ journal */
struct jcollect {
	uint64_t n, next_expected;
	int bad;
};

static int
jcollect_cb(void *ctx, const nvx_jrec_t *r)
{
	struct jcollect *c = ctx;

	if (r->a != c->next_expected || r->b != ~r->a) {
		c->bad = 1;
	}
	c->next_expected++;
	c->n++;
	return 0;
}

static void
test_journal(void)
{
	struct nvx_crashsim *cs = nvx_crashsim_create(128);
	struct nvx_jreplay_stats st;
	struct nvx_journal j;
	struct nvx_blkdev dev;
	struct jcollect c;
	nvx_jrec_t rec = { .type = 1 };
	uint64_t n;

	CU_ASSERT_PTR_NOT_NULL_FATAL(cs);
	nvx_blkdev_from_crashsim(&dev, cs);
	CU_ASSERT_EQUAL_FATAL(nvx_journal_init(&j, &dev, 10, 32, 0, 0xabcd), 0);
	nvx_journal_reset(&j, 5, 100);

	/* 1,000 records = 7 full blocks + a partial one. */
	for (n = 0; n < 1000; n++) {
		rec.a = n;
		rec.b = ~n;
		CU_ASSERT_EQUAL_FATAL(nvx_journal_append(&j, &rec), 0);
	}
	CU_ASSERT_EQUAL(nvx_journal_commit(&j), 0);
	CU_ASSERT_EQUAL(nvx_journal_used(&j), 8);
	memset(&c, 0, sizeof(c));
	CU_ASSERT_EQUAL(nvx_journal_replay(&dev, 10, 32, 0, 0xabcd, 5, 100, jcollect_cb, &c, &st), 0);
	CU_ASSERT_EQUAL(c.n, 1000);
	CU_ASSERT_EQUAL(c.bad, 0);
	CU_ASSERT_EQUAL(st.blocks, 8);
	CU_ASSERT_EQUAL(st.stop_reason, 0);
	CU_ASSERT_EQUAL(st.last_seq, 107);

	/* Wrong epoch or pool tag: nothing replays. */
	memset(&c, 0, sizeof(c));
	nvx_journal_replay(&dev, 10, 32, 0, 0xabcd, 6, 100, jcollect_cb, &c, &st);
	CU_ASSERT_EQUAL(c.n, 0);
	nvx_journal_replay(&dev, 10, 32, 0, 0x1234, 5, 100, jcollect_cb, &c, &st);
	CU_ASSERT_EQUAL(c.n, 0);

	/* A block that reached media after a lost one is ignored: the result is a prefix. */
	{
		uint8_t zero[BS] = { 0 };

		CU_ASSERT_EQUAL(dev.write(dev.ctx, 10 + 103 % 32, 1, zero), 0);
		memset(&c, 0, sizeof(c));
		nvx_journal_replay(&dev, 10, 32, 0, 0xabcd, 5, 100, jcollect_cb, &c, &st);
		CU_ASSERT_EQUAL(c.n, 3 * NVX_JRNL_RECS_PER_BLOCK);
		CU_ASSERT_EQUAL(c.bad, 0);
		CU_ASSERT_EQUAL(st.stop_reason, 1);
	}

	/* Ring full: 32 blocks of one epoch, then -ENOSPC. */
	nvx_journal_reset(&j, 7, 1000);
	for (n = 0;; n++) {
		int rc;

		rec.a = n;
		rec.b = ~n;
		rc = nvx_journal_append(&j, &rec);
		if (rc) {
			CU_ASSERT_EQUAL(rc, -ENOSPC);
			break;
		}
	}
	CU_ASSERT_EQUAL(n, 32ull * NVX_JRNL_RECS_PER_BLOCK);
	memset(&c, 0, sizeof(c));
	nvx_journal_replay(&dev, 10, 32, 0, 0xabcd, 7, 1000, jcollect_cb, &c, &st);
	CU_ASSERT_EQUAL(c.n, n);
	CU_ASSERT_EQUAL(st.stop_reason, 3);
	nvx_journal_fini(&j);
	nvx_crashsim_destroy(cs);
}

/* ================================================================ ETT */
static void
test_ett(void)
{
	struct nvx_ett t;
	uint64_t id, ids[40];

	nvx_ett_init(&t);
	CU_ASSERT_EQUAL_FATAL(nvx_ett_add_disk(&t, 32, 16384, 1, NVX_TIER_NVME), 0);
	CU_ASSERT_EQUAL(nvx_ett_alloc(&t, 0, &id), 0);
	CU_ASSERT_EQUAL(id, 1); /* lowest first */
	CU_ASSERT_EQUAL(nvx_ett_get(&t, 1)->phys_ref, 16384);
	CU_ASSERT_EQUAL(nvx_ett_home_lba(&t, 17), 16384 + 16 * NVX_EXTENT_BLOCKS);
	CU_ASSERT_EQUAL(nvx_ett_slabs_used(&t), 1);
	CU_ASSERT_EQUAL(nvx_ett_free(&t, 1), 0);
	CU_ASSERT_PTR_NULL(nvx_ett_get(&t, 1));
	CU_ASSERT_EQUAL(nvx_ett_free(&t, 1), -EINVAL);
	/* Deferred: slot 1 is not handed out again before the checkpoint. */
	for (int i = 0; i < 31; i++) {
		CU_ASSERT_EQUAL(nvx_ett_alloc(&t, 0, &ids[i]), 0);
		CU_ASSERT_NOT_EQUAL(ids[i], 1);
	}
	CU_ASSERT_EQUAL(nvx_ett_alloc(&t, 0, &id), -ENOSPC);
	nvx_ett_release_deferred(&t);
	CU_ASSERT_EQUAL(nvx_ett_alloc(&t, 0, &id), 0);
	CU_ASSERT_EQUAL(id, 1);
	CU_ASSERT_EQUAL(t.nvalid, 32);
	CU_ASSERT_EQUAL(nvx_ett_slabs_used(&t), 2);

	/* A second disk appends slots 33..48 with its own HOME locations; ids 1..32 are unchanged. */
	CU_ASSERT_EQUAL_FATAL(nvx_ett_add_disk(&t, 16, 16384, 7, NVX_TIER_HDD), 1);
	CU_ASSERT_EQUAL(t.n, 48);
	CU_ASSERT_EQUAL(nvx_ett_get(&t, 1)->phys_ref, 16384);
	CU_ASSERT_EQUAL(nvx_ett_alloc(&t, 1, &id), 0);
	CU_ASSERT_EQUAL(id, 33);
	CU_ASSERT_EQUAL(nvx_ett_get(&t, 33)->disk_id, 7);
	CU_ASSERT_EQUAL(nvx_ett_get(&t, 33)->media_tier, NVX_TIER_HDD);
	CU_ASSERT_EQUAL(nvx_ett_get(&t, 33)->phys_ref, 16384);
	CU_ASSERT_EQUAL(nvx_ett_home_lba(&t, 48), 16384 + 15 * NVX_EXTENT_BLOCKS);
	CU_ASSERT_EQUAL(nvx_ett_slot_disk(&t, 31), 0);
	CU_ASSERT_EQUAL(nvx_ett_slot_disk(&t, 32), 1);
	CU_ASSERT(nvx_ett_entry_consistent(&t, 32));
	CU_ASSERT_EQUAL(nvx_ett_alloc(&t, 0, &id), -ENOSPC); /* disk 0 is full */
	CU_ASSERT_EQUAL(nvx_ett_alloc(&t, 2, &id), -ENOSPC); /* no such disk */
	CU_ASSERT_EQUAL(t.d[1].nvalid, 1);
	CU_ASSERT_EQUAL(nvx_ett_disk_slabs_used(&t, 1), 1);
	CU_ASSERT_EQUAL(nvx_ett_slabs_used(&t), 3);
	nvx_ett_rebuild_free(&t);
	CU_ASSERT_EQUAL(t.d[1].nfree, 15);
	CU_ASSERT_EQUAL(t.nvalid, 33);
	nvx_ett_fini(&t);
}

/* ================================================================ pool: functional */
static void
test_pool_basic(void)
{
	struct nvx_blkdev dev;
	struct nvx_crashsim *cs = new_pool_disk(&dev);
	struct nvx_recovery_stats rs;
	struct nvx_pool_stats st;
	struct nvx_vol_info vi[4];
	struct nvx_pool *p;
	struct nvx_rng r;
	uint64_t a, b, id;
	uint8_t *w = aligned_alloc(BS, 64 * BS), *rd = aligned_alloc(BS, 64 * BS);

	nvx_rng_seed(&r, 11);
	CU_ASSERT_EQUAL_FATAL(open1(&dev, NULL, &p, &rs), 0);
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);
	CU_ASSERT_EQUAL(nvx_vol_create(p, "alpha", 100ull << 20, &a), 0);
	CU_ASSERT_EQUAL(nvx_vol_create(p, "beta", 8ull << 20, &b), 0);
	CU_ASSERT_EQUAL(nvx_vol_create(p, "alpha", 1 << 20, &id), -EEXIST);
	CU_ASSERT_EQUAL(nvx_vol_create(p, "", 1 << 20, &id), -EINVAL);
	CU_ASSERT_EQUAL(nvx_vol_create(p, "zero", 0, &id), -EINVAL);
	CU_ASSERT_EQUAL(nvx_vol_find(p, "beta", &id), 0);
	CU_ASSERT_EQUAL(id, b);
	CU_ASSERT_EQUAL(nvx_vol_list(p, vi, 4), 2);

	/* Thin: nothing allocated yet, unwritten data reads as zeroes. */
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.extents_used, 0);
	CU_ASSERT_EQUAL(nvx_vol_read(p, a, 1000, 64, rd), 0);
	CU_ASSERT(is_zero(rd, 64 * BS));

	/* A 3-block write in the middle of a grain: the rest of the grain stays zero. */
	fill_random(&r, w, 3 * BS);
	CU_ASSERT_EQUAL(nvx_vol_write(p, a, 5, 3, w, 0), 0);
	CU_ASSERT_EQUAL(nvx_vol_read(p, a, 0, 16, rd), 0);
	CU_ASSERT(is_zero(rd, 5 * BS));
	CU_ASSERT_EQUAL(memcmp(rd + 5 * BS, w, 3 * BS), 0);
	CU_ASSERT(is_zero(rd + 8 * BS, 8 * BS));
	/* Cross-extent write (blocks 1020..1083 span extents 0 and 1). */
	fill_random(&r, w, 64 * BS);
	CU_ASSERT_EQUAL(nvx_vol_write(p, a, 1020, 64, w, NVX_IO_FUA), 0);
	CU_ASSERT_EQUAL(nvx_vol_read(p, a, 1020, 64, rd), 0);
	CU_ASSERT_EQUAL(memcmp(rd, w, 64 * BS), 0);
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.extents_used, 2);
	CU_ASSERT_EQUAL(nvx_vol_info(p, a, &vi[0]), 0);
	CU_ASSERT_EQUAL(vi[0].mapped_extents, 2);

	/* Bounds. */
	CU_ASSERT_EQUAL(nvx_vol_write(p, b, 2048, 1, w, 0), -EINVAL);
	CU_ASSERT_EQUAL(nvx_vol_write(p, b, 2047, 2, w, 0), -EINVAL);
	CU_ASSERT_EQUAL(nvx_vol_write(p, 999, 0, 1, w, 0), -ENOENT);
	CU_ASSERT_EQUAL(nvx_vol_write(p, b, 2047, 1, w, 0), 0);
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);

	/* Clean close and reopen: everything is there, nothing to replay. */
	CU_ASSERT_EQUAL(nvx_pool_close(p), 0);
	CU_ASSERT_EQUAL_FATAL(open1(&dev, NULL, &p, &rs), 0);
	CU_ASSERT_EQUAL(rs.journal_records, 0);
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);
	CU_ASSERT_EQUAL(nvx_vol_read(p, a, 1020, 64, rd), 0);
	CU_ASSERT_EQUAL(memcmp(rd, w, 64 * BS), 0);
	CU_ASSERT_EQUAL(nvx_vol_find(p, "alpha", &id), 0);

	/* Delete frees the extents (after the delete's checkpoint). */
	CU_ASSERT_EQUAL(nvx_vol_delete(p, a), 0);
	CU_ASSERT_EQUAL(nvx_vol_find(p, "alpha", &id), -ENOENT);
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.extents_used, 1);
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);
	CU_ASSERT_EQUAL(nvx_pool_close(p), 0);
	free(w);
	free(rd);
	nvx_crashsim_destroy(cs);
}

static void
test_pool_thick(void)
{
	struct nvx_blkdev dev;
	struct nvx_crashsim *cs = new_pool_disk(&dev);
	struct nvx_recovery_stats rs;
	struct nvx_pool_stats st, base;
	struct nvx_vol_info vi;
	struct nvx_pool *p;
	struct nvx_rng r;
	uint64_t thick, thin, snap, id;
	uint8_t *w = aligned_alloc(BS, 16 * BS), *rd = aligned_alloc(BS, 16 * BS);

	CU_ASSERT_PTR_NOT_NULL_FATAL(w);
	CU_ASSERT_PTR_NOT_NULL_FATAL(rd);
	nvx_rng_seed(&r, 17);
	CU_ASSERT_EQUAL_FATAL(open1(&dev, NULL, &p, &rs), 0);
	nvx_pool_get_stats(p, &base);

	/* 64 MiB is 16 extents and one 64 MB slab: all reserved at creation (spec 4.1). */
	CU_ASSERT_EQUAL(nvx_vol_create_ex(p, "thick", 64ull << 20, NVX_TIER_ANY, 1, &thick), 0);
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.extents_used - base.extents_used, 16);
	CU_ASSERT_EQUAL(st.slabs_used - base.slabs_used, 1);
	CU_ASSERT_EQUAL(nvx_vol_info(p, thick, &vi), 0);
	CU_ASSERT(vi.thick && !vi.snapshot && vi.origin_id == 0);
	CU_ASSERT_EQUAL(vi.mapped_extents, 16);
	CU_ASSERT_EQUAL(vi.size_blocks, (64ull << 20) / BS);
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);

	/* Reserved space reads as zeroes and writes do not allocate anything new. */
	CU_ASSERT_EQUAL(nvx_vol_read(p, thick, 0, 16, rd), 0);
	CU_ASSERT(is_zero(rd, 16 * BS));
	fill_random(&r, w, 16 * BS);
	CU_ASSERT_EQUAL(nvx_vol_write(p, thick, 32, 16, w, NVX_IO_FUA), 0);
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.extents_used - base.extents_used, 16);
	CU_ASSERT_EQUAL(nvx_vol_read(p, thick, 32, 16, rd), 0);
	CU_ASSERT_EQUAL(memcmp(rd, w, 16 * BS), 0);

	/* A snapshot shares the already-mapped extents but is not itself preallocated. */
	CU_ASSERT_EQUAL(nvx_vol_snapshot(p, thick, "thick-snap", &snap), 0);
	CU_ASSERT_EQUAL(nvx_vol_info(p, snap, &vi), 0);
	CU_ASSERT(vi.snapshot && !vi.thick && vi.mapped_extents == 16 && vi.shared_extents == 16);

	/* Thin volumes keep their lazy allocation. */
	CU_ASSERT_EQUAL(nvx_vol_create(p, "thin", 8ull << 20, &thin), 0);
	CU_ASSERT_EQUAL(nvx_vol_info(p, thin, &vi), 0);
	CU_ASSERT(!vi.thick && vi.mapped_extents == 0);

	/* Reopen: the flag, the full map and the data are durable. */
	CU_ASSERT_EQUAL(nvx_pool_close(p), 0);
	CU_ASSERT_EQUAL_FATAL(open1(&dev, NULL, &p, &rs), 0);
	CU_ASSERT_EQUAL(nvx_vol_info(p, thick, &vi), 0);
	CU_ASSERT(vi.thick && vi.mapped_extents == 16);
	CU_ASSERT_EQUAL(nvx_vol_read(p, thick, 32, 16, rd), 0);
	CU_ASSERT_EQUAL(memcmp(rd, w, 16 * BS), 0);
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);

	/* A failed thick create leaves no volume and no reserved capacity behind. */
	CU_ASSERT_EQUAL(nvx_vol_delete(p, snap), 0);
	CU_ASSERT_EQUAL(nvx_vol_delete(p, thin), 0);
	CU_ASSERT_EQUAL(nvx_vol_delete(p, thick), 0);
	nvx_pool_get_stats(p, &base);
	CU_ASSERT_EQUAL(nvx_vol_create_ex(p, "toobig", 1ull << 30, NVX_TIER_ANY, 1, &id), -ENOSPC);
	CU_ASSERT_EQUAL(nvx_vol_find(p, "toobig", &id), -ENOENT);
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.extents_used, base.extents_used);
	CU_ASSERT_EQUAL(nvx_vol_create_ex(p, "fits", 64ull << 20, NVX_TIER_ANY, 1, &id), 0);
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);
	CU_ASSERT_EQUAL(nvx_pool_close(p), 0);
	free(w);
	free(rd);
	nvx_crashsim_destroy(cs);
}

static void
test_pool_enospc_and_crc(void)
{
	struct nvx_blkdev dev;
	struct nvx_crashsim *cs = new_pool_disk(&dev);
	struct nvx_pool_stats st;
	struct nvx_pool *p;
	uint64_t big, small, lext;
	uint8_t *w = aligned_alloc(BS, BS), *rd = aligned_alloc(BS, BS);
	int rc = 0;

	memset(w, 0x5a, BS);
	CU_ASSERT_EQUAL_FATAL(open1(&dev, NULL, &p, NULL), 0);
	/* Thin over-provisioning: 1 GiB volume on a 256 MB pool. */
	CU_ASSERT_EQUAL(nvx_vol_create(p, "big", 1ull << 30, &big), 0);
	CU_ASSERT_EQUAL(nvx_vol_create(p, "small", 4ull << 20, &small), 0);
	CU_ASSERT_EQUAL(nvx_vol_write(p, small, 0, 1, w, 0), 0);
	for (lext = 0; lext < 256; lext++) {
		rc = nvx_vol_write(p, big, lext * NVX_EXTENT_BLOCKS, 1, w, 0);
		if (rc) {
			break;
		}
	}
	CU_ASSERT_EQUAL(rc, -ENOSPC);
	CU_ASSERT_EQUAL(lext, 63);
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.extents_used, st.extents_total);
	CU_ASSERT_EQUAL(st.slabs_used, st.slabs_total);
	/* Writes into already-allocated extents still work when the pool is full. */
	CU_ASSERT_EQUAL(nvx_vol_write(p, big, 7, 1, w, 0), 0);
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);
	/* Deleting "small" makes room for exactly one more extent. */
	CU_ASSERT_EQUAL(nvx_vol_delete(p, small), 0);
	CU_ASSERT_EQUAL(nvx_vol_write(p, big, 63 * NVX_EXTENT_BLOCKS, 1, w, 0), 0);
	CU_ASSERT_EQUAL(nvx_vol_write(p, big, 64 * NVX_EXTENT_BLOCKS, 1, w, 0), -ENOSPC);
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);
	CU_ASSERT_EQUAL(nvx_pool_close(p), 0);

	/* Silent corruption of a data block is caught on read (single replica: -EIO). */
	CU_ASSERT_EQUAL_FATAL(open1(&dev, NULL, &p, NULL), 0);
	CU_ASSERT_EQUAL(nvx_vol_read(p, big, 7, 1, rd), 0);
	CU_ASSERT_EQUAL(memcmp(rd, w, BS), 0);
	{
		uint8_t junk[BS];
		uint64_t lba = 0;

		/* Find big's block 7 on disk by its pattern, then flip one byte behind the engine's back. */
		for (uint64_t x = 16384; x < DISK_BLOCKS - 1 && !lba; x += NVX_EXTENT_BLOCKS) {
			CU_ASSERT_EQUAL(dev.read(dev.ctx, x + 7, 1, junk), 0);
			if (memcmp(junk, w, BS) == 0) {
				lba = x + 7;
			}
		}
		CU_ASSERT_FATAL(lba != 0);
		junk[100] ^= 0x01;
		CU_ASSERT_EQUAL(dev.write(dev.ctx, lba, 1, junk), 0);
	}
	CU_ASSERT_EQUAL(nvx_vol_read(p, big, 7, 1, rd), -EIO);
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.crc_errors, 1);
	/* Rewriting the block (the Nexus read repair path) replaces both data and BIR CRC. */
	CU_ASSERT_EQUAL(nvx_vol_write(p, big, 7, 1, w, 0), 0);
	memset(rd, 0, BS);
	CU_ASSERT_EQUAL(nvx_vol_read(p, big, 7, 1, rd), 0);
	CU_ASSERT_EQUAL(memcmp(rd, w, BS), 0);
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.crc_errors, 1);
	nvx_pool_abandon(p);
	free(w);
	free(rd);
	nvx_crashsim_destroy(cs);
}

static void
test_pool_journal_wrap(void)
{
	struct nvx_blkdev dev;
	struct nvx_crashsim *cs = new_pool_disk(&dev);
	/* One DIRTY record per grain: whole-extent marks would leave too few records to wrap. */
	struct nvx_pool_opts o = { .ckpt_journal_blocks = 4, .dirty_extent_max = NVX_DIRTY_EXTENT_NONE };
	struct nvx_recovery_stats rs;
	struct nvx_pool_stats st;
	struct nvx_pool *p;
	struct nvx_rng r;
	uint64_t v;
	uint8_t *w = aligned_alloc(BS, BS), *rd = aligned_alloc(BS, BS);
	uint32_t *crc = calloc(32768, sizeof(uint32_t));

	nvx_rng_seed(&r, 3);
	CU_ASSERT_EQUAL_FATAL(open1(&dev, &o, &p, NULL), 0);
	CU_ASSERT_EQUAL(nvx_vol_create(p, "v", 128ull << 20, &v), 0);
	/*
	 * 20,000 single-block writes: many DIRTY/OWN records, many epochs, ring wraps. A flush
	 * every 100 writes journals the OWN records of first writes (otherwise they wait for
	 * the next flush), and grains not written in an epoch lose their carried mark.
	 */
	for (int i = 0; i < 20000; i++) {
		uint64_t lba = nvx_rng_next(&r) % 32768;

		fill_random(&r, w, BS);
		CU_ASSERT_EQUAL_FATAL(nvx_vol_write(p, v, lba, 1, w, 0), 0);
		crc[lba] = nvx_crc32c_block(w);
		if (i % 100 == 99) {
			CU_ASSERT_EQUAL_FATAL(nvx_vol_flush(p), 0);
		}
	}
	nvx_pool_get_stats(p, &st);
	CU_ASSERT(st.checkpoints > 20);
	CU_ASSERT(st.journal_used_blocks <= 5);
	CU_ASSERT_EQUAL(nvx_vol_flush(p), 0);
	nvx_pool_abandon(p);       /* power cut right after the flush */
	nvx_crashsim_crash(cs, 1, 0, 0);
	CU_ASSERT_EQUAL_FATAL(open1(&dev, &o, &p, &rs), 0);
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);
	for (uint64_t lba = 0; lba < 32768; lba++) {
		CU_ASSERT_EQUAL_FATAL(nvx_vol_read(p, v, lba, 1, rd), 0);
		if (crc[lba]) {
			CU_ASSERT_EQUAL_FATAL(nvx_crc32c_block(rd), crc[lba]);
		} else {
			CU_ASSERT_FATAL(is_zero(rd, BS));
		}
	}
	printf("\n    wrap: %lu checkpoints, recovery replayed %lu records, rescanned %lu grains ",
	       (unsigned long)st.checkpoints, (unsigned long)rs.journal_records, (unsigned long)rs.grains_rescanned);
	CU_ASSERT_EQUAL(nvx_pool_close(p), 0);
	free(crc);
	free(w);
	free(rd);
	nvx_crashsim_destroy(cs);
}

/* ================================================================ pool: multiple disks */
static void
disk_used(struct nvx_pool *p, uint32_t used[4])
{
	struct nvx_disk_info di[4];
	int n = nvx_pool_list_disks(p, di, 4);

	for (int i = 0; i < 4; i++) {
		used[i] = i < n ? di[i].extents_used : 0;
	}
}

/* Write one block into each of the first n logical extents of a volume. */
static void
touch_extents(struct nvx_pool *p, uint64_t vol, uint32_t n, uint8_t *w, uint32_t *crc)
{
	for (uint32_t x = 0; x < n; x++) {
		memset(w, (int)(x * 7 + 3), BS);
		((uint64_t *)w)[0] = vol * 1000 + x;
		CU_ASSERT_EQUAL_FATAL(nvx_vol_write(p, vol, (uint64_t)x * NVX_EXTENT_BLOCKS + 5, 1, w, 0), 0);
		crc[x] = nvx_crc32c_block(w);
	}
}

static void
verify_extents(struct nvx_pool *p, uint64_t vol, uint32_t n, uint8_t *rd, const uint32_t *crc)
{
	for (uint32_t x = 0; x < n; x++) {
		CU_ASSERT_EQUAL_FATAL(nvx_vol_read(p, vol, (uint64_t)x * NVX_EXTENT_BLOCKS + 5, 1, rd), 0);
		CU_ASSERT_EQUAL_FATAL(nvx_crc32c_block(rd), crc[x]);
	}
}

static void
test_pool_multidisk(void)
{
	/* Tier 0 NVMe: 4 slabs = 64 extents; SSD: 1 slab = 16; HDD: 2 slabs = 32. Total 112. */
	struct nvx_crashsim *cs[6];
	struct nvx_blkdev dev[6], *devs[6];
	struct nvx_recovery_stats rs;
	struct nvx_pool_stats st;
	struct nvx_disk_info di[4];
	struct nvx_format_opts fo = g_fmt;
	struct nvx_pool *p;
	uint64_t any, fast, cold, late, id;
	uint32_t used[4], crc_any[16], crc_fast[10], crc_cold[40], crc_late[4];
	uint16_t did;
	uint8_t *w = aligned_alloc(BS, BS), *rd = aligned_alloc(BS, BS);
	static const uint64_t blocks[6] = { DISK_BLOCKS, 2ull * NVX_SLAB_BLOCKS + 1, 3ull * NVX_SLAB_BLOCKS + 1,
					    2ull * NVX_SLAB_BLOCKS + 1, 2ull * NVX_SLAB_BLOCKS + 1, 100 };

	for (int i = 0; i < 6; i++) {
		cs[i] = nvx_crashsim_create(blocks[i]);
		CU_ASSERT_PTR_NOT_NULL_FATAL(cs[i]);
		nvx_blkdev_from_crashsim(&dev[i], cs[i]);
	}
	CU_ASSERT_EQUAL_FATAL(nvx_format(&dev[0], &g_fmt, NULL), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_pool_create(&dev[0]), 0);
	CU_ASSERT_EQUAL_FATAL(open1(&dev[0], NULL, &p, NULL), 0);

	/* Add an SSD and an HDD: ids continue after the Tier 0 disk's id 1. */
	CU_ASSERT_EQUAL(nvx_pool_add_disk(p, &dev[1], NVX_TIER_SSD, "ssd0", &did), 0);
	CU_ASSERT_EQUAL(did, 2);
	CU_ASSERT_EQUAL(nvx_pool_add_disk(p, &dev[2], NVX_TIER_HDD, "hdd0", &did), 0);
	CU_ASSERT_EQUAL(did, 3);
	CU_ASSERT_EQUAL(nvx_pool_add_disk(p, &dev[1], NVX_TIER_SSD, "again", NULL), -EBUSY);
	CU_ASSERT_EQUAL(nvx_pool_add_disk(p, &dev[0], NVX_TIER_SSD, "tier0", NULL), -EBUSY);
	CU_ASSERT_EQUAL(nvx_pool_add_disk(p, &dev[3], 9, "badtier", NULL), -EINVAL);
	CU_ASSERT_EQUAL(nvx_pool_add_disk(p, &dev[5], NVX_TIER_SSD, "tiny", NULL), -ENOSPC);
	CU_ASSERT_EQUAL(nvx_pool_list_disks(p, di, 4), 3);
	CU_ASSERT_EQUAL(di[0].tier0, 1);
	CU_ASSERT_EQUAL(di[0].extents_total, 64);
	CU_ASSERT_EQUAL(di[1].extents_total, 16);
	CU_ASSERT_EQUAL(di[1].media_tier, NVX_TIER_SSD);
	CU_ASSERT_EQUAL(di[2].extents_total, 32);
	CU_ASSERT_STRING_EQUAL(di[2].label, "hdd0");
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.disks, 3);
	CU_ASSERT_EQUAL(st.extents_total, 112);
	CU_ASSERT_EQUAL(st.slabs_total, 7);

	/* No preference: 16 extents spread by free fraction (64:16:32 -> about 9:2:5). */
	CU_ASSERT_EQUAL(nvx_vol_create(p, "any", 64ull << 20, &any), 0);
	touch_extents(p, any, 16, w, crc_any);
	disk_used(p, used);
	printf("\n    no tier preference, 16 extents over 64/16/32-extent disks: %u / %u / %u ", used[0], used[1],
	       used[2]);
	CU_ASSERT(used[0] >= 8 && used[0] <= 10);
	CU_ASSERT(used[1] >= 1 && used[1] <= 3);
	CU_ASSERT(used[2] >= 4 && used[2] <= 6);
	/* Consecutive extents of one volume land on different disks (I/O spreads). */
	{
		uint32_t before[4], after[4], hit[4] = { 0 }, distinct = 0;

		CU_ASSERT_EQUAL(nvx_vol_create(p, "spread", 16ull << 20, &id), 0);
		disk_used(p, before);
		for (uint32_t x = 0; x < 4; x++) {
			CU_ASSERT_EQUAL(nvx_vol_write(p, id, (uint64_t)x * NVX_EXTENT_BLOCKS, 1, w, 0), 0);
			disk_used(p, after);
			for (int k = 0; k < 3; k++) {
				if (after[k] != before[k]) {
					hit[k] = 1;
				}
			}
			memcpy(before, after, sizeof(before));
		}
		for (int k = 0; k < 3; k++) {
			distinct += hit[k];
		}
		CU_ASSERT(distinct >= 2);
		CU_ASSERT_EQUAL(nvx_vol_delete(p, id), 0);
	}

	/* Tier preference: NVMe volume stays on Tier 0; HDD volume fills the HDD, then falls back. */
	disk_used(p, used);
	{
		uint32_t base0 = used[0], base1 = used[1], base2 = used[2];

		CU_ASSERT_EQUAL(nvx_vol_create_tier(p, "fast", 40ull << 20, NVX_TIER_NVME, &fast), 0);
		touch_extents(p, fast, 10, w, crc_fast);
		disk_used(p, used);
		CU_ASSERT_EQUAL(used[0], base0 + 10);
		CU_ASSERT_EQUAL(used[1], base1);
		CU_ASSERT_EQUAL(used[2], base2);
		CU_ASSERT_EQUAL(nvx_vol_create_tier(p, "cold", 160ull << 20, NVX_TIER_HDD, &cold), 0);
		touch_extents(p, cold, 40, w, crc_cold);
		disk_used(p, used);
		CU_ASSERT_EQUAL(used[2], 32); /* HDD full */
		nvx_pool_get_stats(p, &st);
		CU_ASSERT_EQUAL(st.tier_fallbacks, 40 - (32 - base2));
		CU_ASSERT_EQUAL(used[0] + used[1], base0 + 10 + base1 + st.tier_fallbacks);
	}
	CU_ASSERT_EQUAL(nvx_vol_info(p, cold, &(struct nvx_vol_info){ 0 }), 0);
	{
		struct nvx_vol_info vi;

		CU_ASSERT_EQUAL(nvx_vol_info(p, cold, &vi), 0);
		CU_ASSERT_EQUAL(vi.tier, NVX_TIER_HDD);
	}
	CU_ASSERT_EQUAL(nvx_vol_create_tier(p, "bad", 1 << 20, 7, &id), -EINVAL);
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);
	CU_ASSERT_EQUAL(nvx_pool_list_disks(p, di, 4), 3);
	CU_ASSERT(di[1].write_ios > 0 && di[2].write_ios > 0 && di[2].flushes > 0);
	CU_ASSERT_EQUAL(nvx_pool_close(p), 0);

	/* Reopen with the members in another order: everything is where it was. */
	devs[0] = &dev[2];
	devs[1] = &dev[0];
	devs[2] = &dev[1];
	CU_ASSERT_EQUAL_FATAL(nvx_pool_open(devs, 3, NULL, &p, &rs), 0);
	CU_ASSERT_EQUAL(rs.disks, 3);
	CU_ASSERT_EQUAL(rs.disks_ignored, 0);
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);
	verify_extents(p, any, 16, rd, crc_any);
	verify_extents(p, fast, 10, rd, crc_fast);
	verify_extents(p, cold, 40, rd, crc_cold);
	CU_ASSERT_EQUAL(nvx_vol_info(p, cold, &(struct nvx_vol_info){ 0 }), 0);
	CU_ASSERT_EQUAL(nvx_pool_close(p), 0);

	/* A missing member is an error, never a silent hole in the volumes. */
	devs[0] = &dev[0];
	devs[1] = &dev[1];
	CU_ASSERT_EQUAL(nvx_pool_open(devs, 2, NULL, &p, &rs), -ENODEV);
	CU_ASSERT_EQUAL(rs.missing_disk_id, 3);
	/* Only data disks, no Tier 0 disk. */
	devs[0] = &dev[1];
	devs[1] = &dev[2];
	CU_ASSERT_EQUAL(nvx_pool_open(devs, 2, NULL, &p, &rs), -EMEDIUMTYPE);
	/* A disk of another pool mixed in. */
	CU_ASSERT_EQUAL_FATAL(nvx_format(&dev[4], &g_fmt, NULL), 0);
	devs[0] = &dev[0];
	devs[1] = &dev[1];
	devs[2] = &dev[2];
	devs[3] = &dev[4];
	CU_ASSERT_EQUAL(nvx_pool_open(devs, 4, NULL, &p, &rs), -EINVAL);
	/* A disk formatted for this pool whose add never reached a checkpoint (crash mid-add): ignored. */
	{
		uint8_t uuid[16];

		CU_ASSERT_EQUAL_FATAL(nvx_pool_open(devs, 3, NULL, &p, NULL), 0);
		nvx_pool_get_uuid(p, uuid);
		nvx_pool_abandon(p);
		memcpy(fo.pool_uuid, uuid, 16);
		fo.tier0 = 0;
		fo.disk_id = 4;
		CU_ASSERT_EQUAL_FATAL(nvx_format(&dev[3], &fo, NULL), 0);
	}
	devs[3] = &dev[3];
	CU_ASSERT_EQUAL_FATAL(nvx_pool_open(devs, 4, NULL, &p, &rs), 0);
	CU_ASSERT_EQUAL(rs.disks, 3);
	CU_ASSERT_EQUAL(rs.disks_ignored, 1);

	/* Adding it for real works; new extents go there; a power cut after flush keeps them. */
	CU_ASSERT_EQUAL(nvx_pool_add_disk(p, &dev[3], NVX_TIER_SSD, "ssd1", &did), 0);
	CU_ASSERT_EQUAL(did, 4);
	CU_ASSERT_EQUAL(nvx_vol_create_tier(p, "late", 16ull << 20, NVX_TIER_SSD, &late), 0);
	touch_extents(p, late, 4, w, crc_late);
	disk_used(p, used);
	CU_ASSERT_EQUAL(used[3], 4); /* the old SSD is full, the new one is empty */
	CU_ASSERT_EQUAL(nvx_vol_flush(p), 0);
	nvx_pool_abandon(p);
	for (int i = 0; i < 4; i++) {
		nvx_crashsim_crash(cs[i], 100 + (uint64_t)i, 0, 0);
	}
	devs[0] = &dev[3];
	devs[1] = &dev[1];
	devs[2] = &dev[0];
	devs[3] = &dev[2];
	CU_ASSERT_EQUAL_FATAL(nvx_pool_open(devs, 4, NULL, &p, &rs), 0);
	CU_ASSERT_EQUAL(rs.disks, 4);
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);
	verify_extents(p, late, 4, rd, crc_late);
	verify_extents(p, cold, 40, rd, crc_cold);

	/* Silent corruption on a data disk (the HDD) is caught by that disk's CRCs. */
	{
		uint8_t junk[BS];
		uint64_t lba = 0;

		memset(w, (int)(0 * 7 + 3), BS);
		((uint64_t *)w)[0] = cold * 1000 + 0;
		for (uint64_t x = NVX_SLAB_BLOCKS; x < 3ull * NVX_SLAB_BLOCKS && !lba; x += NVX_EXTENT_BLOCKS) {
			CU_ASSERT_EQUAL(dev[2].read(dev[2].ctx, x + 5, 1, junk), 0);
			if (memcmp(junk, w, BS) == 0) {
				lba = x + 5;
			}
		}
		CU_ASSERT_FATAL(lba != 0);
		junk[7] ^= 0x80;
		CU_ASSERT_EQUAL(dev[2].write(dev[2].ctx, lba, 1, junk), 0);
		CU_ASSERT_EQUAL(nvx_vol_read(p, cold, 5, 1, rd), -EIO);
		verify_extents(p, fast, 10, rd, crc_fast);
	}
	CU_ASSERT_EQUAL(nvx_pool_close(p), 0);
	for (int i = 0; i < 6; i++) {
		nvx_crashsim_destroy(cs[i]);
	}
	free(w);
	free(rd);
}

/* ================================================================ pool: snapshots and clones */
#define SV_BLOCKS (16ull * MB_BLOCKS) /* 4 extents */

/* Write to the volume and to its model image. */
static void
sv_write(struct nvx_pool *p, uint64_t id, uint8_t *model, struct nvx_rng *r, uint64_t lba, uint32_t n)
{
	uint8_t *w = aligned_alloc(BS, (size_t)n * BS);

	CU_ASSERT_PTR_NOT_NULL_FATAL(w);
	fill_random(r, w, (size_t)n * BS);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_write(p, id, lba, n, w, 0), 0);
	memcpy(model + lba * BS, w, (size_t)n * BS);
	free(w);
}

/* Blocks [lba, lba + n) of the volume equal the model's. */
static int
sv_same(struct nvx_pool *p, uint64_t id, const uint8_t *model, uint64_t lba, uint64_t n)
{
	uint8_t *rd = aligned_alloc(BS, 256 * BS);
	int same = 1;

	for (uint64_t b = lba; b < lba + n && same; b += 256) {
		uint32_t cnt = lba + n - b < 256 ? (uint32_t)(lba + n - b) : 256;

		same = nvx_vol_read(p, id, b, cnt, rd) == 0 && memcmp(rd, model + b * BS, (size_t)cnt * BS) == 0;
	}
	free(rd);
	return same;
}

static void
test_pool_snapshots(void)
{
	struct nvx_blkdev dev;
	struct nvx_crashsim *cs = new_pool_disk(&dev);
	size_t img = SV_BLOCKS * BS;
	uint8_t *mv = calloc(1, img), *ms = malloc(img), *mc = malloc(img), *md[5];
	struct nvx_pool_stats st0, st;
	struct nvx_vol_info vi;
	struct nvx_pool *p;
	struct nvx_rng r;
	uint64_t v, s1, c1, d[5], id, v2, s2;
	uint8_t one[BS];

	nvx_rng_seed(&r, 0x5a95);
	CU_ASSERT_FATAL(mv && ms && mc);
	CU_ASSERT_EQUAL_FATAL(open1(&dev, NULL, &p, NULL), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_create(p, "vol", SV_BLOCKS * BS, &v), 0);
	/* Extent 0: blocks 100..699 (grains 6..43, partial at both ends); extent 2: all of it. */
	sv_write(p, v, mv, &r, 100, 600);
	sv_write(p, v, mv, &r, 2048, 1024);

	/* Snapshot: same data, shares both extents, costs no space. */
	nvx_pool_get_stats(p, &st0);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_snapshot(p, v, "s1", &s1), 0);
	memcpy(ms, mv, img);
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.extents_used, st0.extents_used);
	CU_ASSERT(sv_same(p, s1, ms, 0, SV_BLOCKS));
	CU_ASSERT_EQUAL(nvx_vol_info(p, s1, &vi), 0);
	CU_ASSERT(vi.snapshot && vi.origin_id == v && vi.shared_extents == 2 && vi.mapped_extents == 2);
	CU_ASSERT_EQUAL(nvx_vol_info(p, v, &vi), 0);
	CU_ASSERT(!vi.snapshot && vi.origin_id == 0 && vi.shared_extents == 2);

	/* Read-only, no snapshot of a snapshot, clones only from snapshots, unique names. */
	memset(one, 0x11, BS);
	CU_ASSERT_EQUAL(nvx_vol_write(p, s1, 0, 1, one, 0), -EROFS);
	CU_ASSERT_EQUAL(nvx_vol_prepare_write(p, s1, 0, 1), -EROFS);
	CU_ASSERT_EQUAL(nvx_vol_snapshot(p, s1, "ss", &id), -EINVAL);
	CU_ASSERT_EQUAL(nvx_vol_clone(p, v, "cc", &id), -EINVAL);
	CU_ASSERT_EQUAL(nvx_vol_snapshot(p, v, "s1", &id), -EEXIST);
	CU_ASSERT_EQUAL(nvx_vol_snapshot(p, 999, "x", &id), -ENOENT);
	CU_ASSERT_EQUAL(nvx_vol_snapshot(p, v, "", &id), -EINVAL);

	/* A 4 KB write into a shared extent: one child extent, one 64 KB grain merged. */
	nvx_pool_get_stats(p, &st0);
	sv_write(p, v, mv, &r, 103, 1);
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.cow_extents - st0.cow_extents, 1);
	CU_ASSERT_EQUAL(st.cow_grain_copies - st0.cow_grain_copies, 1);
	CU_ASSERT_EQUAL(st.extents_used - st0.extents_used, 1);
	CU_ASSERT(sv_same(p, v, mv, 0, SV_BLOCKS));
	CU_ASSERT(sv_same(p, s1, ms, 0, SV_BLOCKS));
	/* A grain-aligned 64 KB write: copy-on-write without reading the parent. */
	nvx_pool_get_stats(p, &st0);
	sv_write(p, v, mv, &r, 2048 + 64, 16);
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.cow_extents - st0.cow_extents, 1);
	CU_ASSERT_EQUAL(st.cow_grain_copies, st0.cow_grain_copies);
	/* An unmapped extent is a normal allocation. */
	sv_write(p, v, mv, &r, 1024 + 7, 30);
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.cow_extents - st0.cow_extents, 1);
	CU_ASSERT_EQUAL(nvx_vol_info(p, v, &vi), 0);
	CU_ASSERT_EQUAL(vi.shared_extents, 0);

	/* Clone: writable, starts as the snapshot, diverges on its own. */
	CU_ASSERT_EQUAL_FATAL(nvx_vol_clone(p, s1, "c1", &c1), 0);
	memcpy(mc, ms, img);
	CU_ASSERT(sv_same(p, c1, mc, 0, SV_BLOCKS));
	sv_write(p, c1, mc, &r, 50, 300);
	sv_write(p, c1, mc, &r, 3000, 5);
	CU_ASSERT_EQUAL(nvx_vol_info(p, c1, &vi), 0);
	CU_ASSERT(!vi.snapshot && vi.origin_id == s1);
	CU_ASSERT(sv_same(p, v, mv, 0, SV_BLOCKS));
	CU_ASSERT(sv_same(p, s1, ms, 0, SV_BLOCKS));
	CU_ASSERT(sv_same(p, c1, mc, 0, SV_BLOCKS));
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);

	/* Durable across close/open. */
	CU_ASSERT_EQUAL_FATAL(nvx_pool_close(p), 0);
	CU_ASSERT_EQUAL_FATAL(open1(&dev, NULL, &p, NULL), 0);
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);
	CU_ASSERT(sv_same(p, v, mv, 0, SV_BLOCKS));
	CU_ASSERT(sv_same(p, s1, ms, 0, SV_BLOCKS));
	CU_ASSERT(sv_same(p, c1, mc, 0, SV_BLOCKS));

	/*
	 * Flattener, 75% rule: v's extent 0 is a child that owns grain 6. Writing one block
	 * into each of grains 16..63 makes it own 49 grains; the 48th write copies the
	 * grains still read from the parent (6..15 minus 6 = 9) and drops the parent.
	 */
	nvx_pool_get_stats(p, &st0);
	for (uint32_t g = 16; g < 64; g++) {
		sv_write(p, v, mv, &r, (uint64_t)g * NVX_GRAIN_BLOCKS + 1, 1);
	}
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.flattens - st0.flattens, 1);
	CU_ASSERT_EQUAL(st.flatten_grains - st0.flatten_grains, 9);
	CU_ASSERT(sv_same(p, v, mv, 0, SV_BLOCKS));
	CU_ASSERT(sv_same(p, s1, ms, 0, SV_BLOCKS));
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);

	/*
	 * Depth bound: snapshot + 4 KB write five times on extent 3 (unmapped in v until the
	 * first write). Chains grow E1->E0, E2->E1->E0; the 4th copy-on-write would make
	 * 3 hops, so E2 is flattened first (E3->E2), and the 5th makes E4->E3->E2.
	 */
	nvx_pool_get_stats(p, &st0);
	for (int i = 0; i < 5; i++) {
		char name[8];

		snprintf(name, sizeof(name), "d%d", i);
		CU_ASSERT_EQUAL_FATAL(nvx_vol_snapshot(p, v, name, &d[i]), 0);
		md[i] = malloc(img);
		CU_ASSERT_PTR_NOT_NULL_FATAL(md[i]);
		memcpy(md[i], mv, img);
		sv_write(p, v, mv, &r, 3072 + 40 * (uint64_t)i + 3, 2);
		CU_ASSERT_EQUAL(nvx_pool_check(p), 0);
	}
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.flattens - st0.flattens, 1);
	for (int i = 0; i < 5; i++) {
		CU_ASSERT(sv_same(p, d[i], md[i], 0, SV_BLOCKS));
	}
	CU_ASSERT(sv_same(p, v, mv, 0, SV_BLOCKS));

	/* Deletes in any order leave the others intact; the last one returns every extent. */
	CU_ASSERT_EQUAL(nvx_vol_delete(p, s1), 0);
	CU_ASSERT(sv_same(p, c1, mc, 0, SV_BLOCKS));
	CU_ASSERT(sv_same(p, v, mv, 0, SV_BLOCKS));
	CU_ASSERT_EQUAL(nvx_vol_delete(p, d[2]), 0);
	CU_ASSERT_EQUAL(nvx_vol_delete(p, v), 0);
	for (int i = 0; i < 5; i++) {
		if (i != 2) {
			CU_ASSERT(sv_same(p, d[i], md[i], 0, SV_BLOCKS));
		}
	}
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);
	CU_ASSERT_EQUAL(nvx_vol_delete(p, c1), 0);
	for (int i = 0; i < 5; i++) {
		if (i != 2) {
			CU_ASSERT_EQUAL(nvx_vol_delete(p, d[i]), 0);
		}
		free(md[i]);
	}
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.extents_used, 0);
	CU_ASSERT_EQUAL(st.volumes, 0);
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);

	/* A snapshot is durable when it returns, even with no flush before it. */
	memset(mv, 0, img);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_create(p, "v2", SV_BLOCKS * BS, &v2), 0);
	sv_write(p, v2, mv, &r, 10, 200);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_snapshot(p, v2, "s2", &s2), 0);
	memcpy(ms, mv, img);
	sv_write(p, v2, mv, &r, 12, 4); /* copy-on-write, never flushed */
	nvx_pool_abandon(p);
	nvx_crashsim_crash(cs, 77, 50, 0);
	CU_ASSERT_EQUAL_FATAL(open1(&dev, NULL, &p, NULL), 0);
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_find(p, "s2", &s2), 0);
	CU_ASSERT(sv_same(p, s2, ms, 0, SV_BLOCKS));
	CU_ASSERT_EQUAL(nvx_pool_close(p), 0);
	nvx_crashsim_destroy(cs);
	free(mv);
	free(ms);
	free(mc);
}

/*
 * Restore: roll a volume back to a snapshot. Data only the volume held is freed, the
 * snapshot keeps working, writes after it copy-on-write again, and it is durable at once.
 */
static void
test_pool_restore(void)
{
	struct nvx_blkdev dev;
	struct nvx_crashsim *cs = new_pool_disk(&dev);
	size_t img = SV_BLOCKS * BS;
	uint8_t *mv = calloc(1, img), *m0 = malloc(img), *m1 = malloc(img), *mc = malloc(img);
	struct nvx_pool_stats st0, st;
	struct nvx_pool *p;
	struct nvx_rng r;
	uint64_t v, s0, s1, c1, small, ssmall;
	uint8_t one[BS];

	nvx_rng_seed(&r, 0x7e57);
	CU_ASSERT_FATAL(mv && m0 && m1 && mc);
	CU_ASSERT_EQUAL_FATAL(open1(&dev, NULL, &p, NULL), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_create(p, "vol", SV_BLOCKS * BS, &v), 0);
	sv_write(p, v, mv, &r, 100, 600);                   /* extent 0 */
	CU_ASSERT_EQUAL_FATAL(nvx_vol_snapshot(p, v, "s0", &s0), 0);
	memcpy(m0, mv, img);
	sv_write(p, v, mv, &r, 2048, 1024);                 /* extent 2, new */
	sv_write(p, v, mv, &r, 300, 10);                    /* extent 0: copy-on-write */
	CU_ASSERT_EQUAL_FATAL(nvx_vol_snapshot(p, v, "s1", &s1), 0);
	memcpy(m1, mv, img);
	nvx_pool_get_stats(p, &st0);                        /* s1 holds 3 extents, v shares them */

	/* After s1: change everything, including a new extent only v holds. */
	sv_write(p, v, mv, &r, 0, 64);
	sv_write(p, v, mv, &r, 2048 + 500, 40);
	sv_write(p, v, mv, &r, 3072, 1024);                 /* extent 3 */
	nvx_pool_get_stats(p, &st);
	CU_ASSERT(st.extents_used > st0.extents_used);

	/* Errors: target must be a volume, source a snapshot of the same size. */
	CU_ASSERT_EQUAL(nvx_vol_restore(p, s0, s1), -EINVAL);
	CU_ASSERT_EQUAL(nvx_vol_restore(p, v, v), -EINVAL);
	CU_ASSERT_EQUAL(nvx_vol_restore(p, v, 999), -ENOENT);
	CU_ASSERT_EQUAL(nvx_vol_restore(p, 999, s1), -ENOENT);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_create(p, "small", 4 * MB_BLOCKS * BS, &small), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_snapshot(p, small, "ssmall", &ssmall), 0);
	CU_ASSERT_EQUAL(nvx_vol_restore(p, v, ssmall), -EINVAL);
	CU_ASSERT(sv_same(p, v, mv, 0, SV_BLOCKS));

	/* Restore to s1: exactly s1's data; v's own extents are freed (back to st0). */
	CU_ASSERT_EQUAL_FATAL(nvx_vol_restore(p, v, s1), 0);
	memcpy(mv, m1, img);
	CU_ASSERT(sv_same(p, v, mv, 0, SV_BLOCKS));
	CU_ASSERT(sv_same(p, s1, m1, 0, SV_BLOCKS));
	CU_ASSERT(sv_same(p, s0, m0, 0, SV_BLOCKS));
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.extents_used, st0.extents_used);
	CU_ASSERT_EQUAL(st.restores, 1);
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);

	/* Writes after a restore copy-on-write again: the snapshot does not change. */
	sv_write(p, v, mv, &r, 310, 3);
	CU_ASSERT(sv_same(p, v, mv, 0, SV_BLOCKS));
	CU_ASSERT(sv_same(p, s1, m1, 0, SV_BLOCKS));

	/* Further back, to s0 (an older snapshot), then forward again to s1. */
	CU_ASSERT_EQUAL_FATAL(nvx_vol_restore(p, v, s0), 0);
	CU_ASSERT(sv_same(p, v, m0, 0, SV_BLOCKS));
	CU_ASSERT_EQUAL_FATAL(nvx_vol_restore(p, v, s1), 0);
	memcpy(mv, m1, img);
	CU_ASSERT(sv_same(p, v, mv, 0, SV_BLOCKS));
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);

	/* A clone can be rolled back to its snapshot too. */
	CU_ASSERT_EQUAL_FATAL(nvx_vol_clone(p, s0, "c1", &c1), 0);
	memcpy(mc, m0, img);
	sv_write(p, c1, mc, &r, 5, 700);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_restore(p, c1, s0), 0);
	CU_ASSERT(sv_same(p, c1, m0, 0, SV_BLOCKS));
	CU_ASSERT(sv_same(p, v, mv, 0, SV_BLOCKS));

	/*
	 * Inside a group-commit batch, as the server runs it: a write prepared before the
	 * restore runs after it, on the restored data.
	 */
	memset(one, 0x5c, BS);
	nvx_pool_batch_begin(p);
	CU_ASSERT_EQUAL(nvx_vol_prepare_write(p, v, 2048 + 7, 1), 0);
	CU_ASSERT_EQUAL(nvx_vol_prepare_write(p, v, 3500, 1), 0); /* allocates extent 3 */
	CU_ASSERT_EQUAL(nvx_pool_sync_marks(p), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_restore(p, v, s0), 0);
	memcpy(mv, m0, img);
	CU_ASSERT_EQUAL(nvx_vol_write(p, v, 2048 + 7, 1, one, 0), 0);
	memcpy(mv + (2048 + 7) * BS, one, BS);
	CU_ASSERT_EQUAL(nvx_pool_batch_end(p), 0);
	CU_ASSERT(sv_same(p, v, mv, 0, SV_BLOCKS)); /* block 3500: zeroes again, as in s0 */
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);

	/*
	 * Durable on return: everything before is flushed (so the state to lose is v as it
	 * is now, s0 plus one block), then a power cut right after a restore.
	 */
	CU_ASSERT_EQUAL_FATAL(nvx_vol_flush(p), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_restore(p, v, s1), 0);
	memcpy(mv, m1, img);
	nvx_pool_abandon(p);
	nvx_crashsim_crash(cs, 91, 50, 0);
	CU_ASSERT_EQUAL_FATAL(open1(&dev, NULL, &p, NULL), 0);
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_find(p, "vol", &v), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_find(p, "s0", &s0), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_find(p, "s1", &s1), 0);
	CU_ASSERT(sv_same(p, v, mv, 0, SV_BLOCKS));
	CU_ASSERT(sv_same(p, s0, m0, 0, SV_BLOCKS));
	CU_ASSERT(sv_same(p, s1, m1, 0, SV_BLOCKS));

	/* The snapshot can go afterwards; the restored volume keeps the data. */
	CU_ASSERT_EQUAL(nvx_vol_delete(p, s1), 0);
	CU_ASSERT(sv_same(p, v, mv, 0, SV_BLOCKS));
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);
	CU_ASSERT_EQUAL(nvx_pool_close(p), 0);
	nvx_crashsim_destroy(cs);
	free(mv);
	free(m0);
	free(m1);
	free(mc);
}

/* ================================================================ pool: online grow */
/*
 * Planned reads (for asynchronous readers): segments run in any order give the same
 * data as nvx_vol_read, across holes, grain and extent edges and copy-on-write chains;
 * a too-small segment array fails cleanly; a corrupt block fails its segment only.
 */
static void
test_pool_read_plan(void)
{
	struct nvx_blkdev dev;
	struct nvx_crashsim *cs = new_pool_disk(&dev);
	size_t img = SV_BLOCKS * BS;
	uint8_t *mv = calloc(1, img), *ms = malloc(img), *buf = malloc(img);
	struct nvx_read_seg segs[NVX_READ_SEGS_MAX(SV_BLOCKS)];
	struct nvx_pool_stats st;
	struct nvx_pool *p;
	struct nvx_rng r;
	uint64_t v, s1;
	uint32_t n;

	nvx_rng_seed(&r, 0x9ead);
	CU_ASSERT_FATAL(mv && ms && buf);
	CU_ASSERT_EQUAL_FATAL(open1(&dev, NULL, &p, NULL), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_create(p, "vol", SV_BLOCKS * BS, &v), 0);
	sv_write(p, v, mv, &r, 100, 600);
	sv_write(p, v, mv, &r, 2048, 1024);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_snapshot(p, v, "s1", &s1), 0);
	memcpy(ms, mv, img);
	sv_write(p, v, mv, &r, 103, 1);         /* child extent, one grain copied */
	sv_write(p, v, mv, &r, 2048 + 64, 16);  /* child extent, grain-aligned */
	sv_write(p, v, mv, &r, 3000, 40);

	for (int it = 0; it < 400; it++) {
		uint64_t lba = nvx_rng_next(&r) % SV_BLOCKS;
		uint32_t cnt = 1 + (uint32_t)(nvx_rng_next(&r) % (it < 200 ? 64 : 2048));
		uint64_t id = it % 3 == 2 ? s1 : v;
		const uint8_t *model = id == s1 ? ms : mv;

		if (cnt > SV_BLOCKS - lba) {
			cnt = (uint32_t)(SV_BLOCKS - lba);
		}
		memset(buf, 0xee, (size_t)cnt * BS);
		n = 0;
		CU_ASSERT_EQUAL_FATAL(nvx_vol_read_plan(p, id, lba, cnt, buf, segs, NVX_READ_SEGS_MAX(cnt), &n), 0);
		CU_ASSERT(n <= NVX_READ_SEGS_MAX(cnt));
		for (uint32_t i = n; i-- > 0;) {
			CU_ASSERT_EQUAL(nvx_pool_read_done(p, nvx_read_seg_run(&segs[i])), 0);
		}
		CU_ASSERT_EQUAL(memcmp(buf, model + lba * BS, (size_t)cnt * BS), 0);
	}

	/* Errors: range, and a segment array too small (block 100..699 needs several). */
	n = 0;
	CU_ASSERT_EQUAL(nvx_vol_read_plan(p, v, SV_BLOCKS - 1, 2, buf, segs, 8, &n), -EINVAL);
	CU_ASSERT_EQUAL(nvx_vol_read_plan(p, v, 96, 32, buf, segs, 1, &n), -ENOSPC);
	/* Contiguous grains of one extent are merged: blocks 2048..3071 minus the copied grain. */
	n = 0;
	CU_ASSERT_EQUAL(nvx_vol_read_plan(p, s1, 2048, 1024, buf, segs, NVX_READ_SEGS_MAX(1024), &n), 0);
	CU_ASSERT_EQUAL(n, 1);

	/* Corrupt block 2048 of the shared parent extent (v reads it through the chain too). */
	{
		uint8_t junk[BS];

		n = 0;
		CU_ASSERT_EQUAL_FATAL(nvx_vol_read_plan(p, s1, 2048, 1, buf, segs, 3, &n), 0);
		CU_ASSERT_EQUAL_FATAL(n, 1);
		CU_ASSERT_EQUAL(dev.read(dev.ctx, segs[0].phys, 1, junk), 0);
		junk[7] ^= 0x80;
		CU_ASSERT_EQUAL(dev.write(dev.ctx, segs[0].phys, 1, junk), 0);
	}
	/* One read, two segments: block 100 (extent 0) is fine, block 2048 is not. */
	n = 0;
	CU_ASSERT_EQUAL(nvx_vol_read_plan(p, s1, 100, 1, buf, segs, 3, &n), 0);
	CU_ASSERT_EQUAL(nvx_vol_read_plan(p, s1, 2048, 16, buf + BS, segs, 3, &n), 0);
	CU_ASSERT_EQUAL(n, 2);
	CU_ASSERT_EQUAL(nvx_read_seg_run(&segs[0]), 0);
	CU_ASSERT_EQUAL(nvx_read_seg_run(&segs[1]), -EBADMSG);
	CU_ASSERT_EQUAL(nvx_pool_read_done(p, -EBADMSG), -EIO);
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.crc_errors, 1);
	CU_ASSERT_EQUAL(nvx_vol_read(p, s1, 2048, 1, buf), -EIO);
	nvx_pool_abandon(p);
	free(mv);
	free(ms);
	free(buf);
	nvx_crashsim_destroy(cs);
}

/*
 * A small first write into a fresh grain writes its blocks and zeroes the rest (the
 * device's write_zeroes, not a 64 KB buffer). Reused space must still read as zeroes
 * around it: fill a volume, delete it, then write one block per grain of a new one.
 */
static void
test_pool_zero_fill(void)
{
	struct nvx_blkdev dev;
	struct nvx_crashsim *cs = new_pool_disk(&dev);
	size_t img = SV_BLOCKS * BS;
	uint8_t *mv = calloc(1, img), *rd = malloc(img);
	struct nvx_pool_stats st0, st;
	struct nvx_pool *p;
	struct nvx_rng r;
	uint64_t old, v;

	nvx_rng_seed(&r, 0x2e40);
	CU_ASSERT_FATAL(mv && rd);
	CU_ASSERT_EQUAL_FATAL(open1(&dev, NULL, &p, NULL), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_create(p, "old", SV_BLOCKS * BS, &old), 0);
	fill_random(&r, rd, img);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_write(p, old, 0, (uint32_t)SV_BLOCKS, rd, 0), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_flush(p), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_delete(p, old), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_pool_checkpoint(p), 0); /* frees the extents for reuse */

	CU_ASSERT_EQUAL_FATAL(nvx_vol_create(p, "new", SV_BLOCKS * BS, &v), 0);
	nvx_pool_get_stats(p, &st0);
	for (uint64_t g = 0; g < SV_BLOCKS / NVX_GRAIN_BLOCKS; g++) {
		uint32_t b = (uint32_t)(nvx_rng_next(&r) % NVX_GRAIN_BLOCKS);
		uint32_t cnt = 1 + (uint32_t)(nvx_rng_next(&r) % (NVX_GRAIN_BLOCKS - b));

		if (cnt == NVX_GRAIN_BLOCKS) {
			cnt--; /* keep it partial */
		}
		sv_write(p, v, mv, &r, g * NVX_GRAIN_BLOCKS + b, cnt);
	}
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.grain_zero_fills - st0.grain_zero_fills, SV_BLOCKS / NVX_GRAIN_BLOCKS);
	CU_ASSERT(sv_same(p, v, mv, 0, SV_BLOCKS));
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);
	/* And after a clean reopen (BIR from the checkpoint). */
	CU_ASSERT_EQUAL_FATAL(nvx_pool_close(p), 0);
	CU_ASSERT_EQUAL_FATAL(open1(&dev, NULL, &p, NULL), 0);
	CU_ASSERT(sv_same(p, v, mv, 0, SV_BLOCKS));
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.crc_errors, 0);
	CU_ASSERT_EQUAL(nvx_pool_close(p), 0);
	free(mv);
	free(rd);
	nvx_crashsim_destroy(cs);
}

/*
 * Overwrites journal one whole-extent DIRTY mark per extent until the epoch's budget is
 * spent, then one per grain; a power cut after the flush rescans exactly the owned grains
 * those marks cover.
 */
static void
test_pool_dirty_extent(void)
{
	struct nvx_blkdev dev;
	struct nvx_crashsim *cs = new_pool_disk(&dev);
	struct nvx_pool_opts o = { .dirty_extent_max = 2 };
	const uint64_t grains = SV_BLOCKS / NVX_GRAIN_BLOCKS, per_ext = NVX_GRAINS_PER_EXT;
	uint8_t *mv = calloc(1, SV_BLOCKS * BS);
	struct nvx_recovery_stats rs;
	struct nvx_pool_stats st0, st;
	struct nvx_pool *p;
	struct nvx_rng r;
	uint64_t v;

	nvx_rng_seed(&r, 0xd17e);
	CU_ASSERT_FATAL(mv != NULL);
	CU_ASSERT_EQUAL_FATAL(open1(&dev, &o, &p, NULL), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_create(p, "v", SV_BLOCKS * BS, &v), 0);
	for (uint64_t lba = 0; lba < SV_BLOCKS; lba += 256) {
		sv_write(p, v, mv, &r, lba, 256);
	}
	CU_ASSERT_EQUAL_FATAL(nvx_vol_flush(p), 0);
	/* Two checkpoints: the first carries the grains just written, the second nothing. */
	CU_ASSERT_EQUAL_FATAL(nvx_pool_checkpoint(p), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_pool_checkpoint(p), 0);

	nvx_pool_get_stats(p, &st0);
	for (uint64_t g = 0; g < grains; g++) {
		sv_write(p, v, mv, &r, g * NVX_GRAIN_BLOCKS + nvx_rng_next(&r) % NVX_GRAIN_BLOCKS, 1);
	}
	nvx_pool_get_stats(p, &st);
	/* Extents 0 and 1: one mark each; extents 2 and 3: one per grain. */
	CU_ASSERT_EQUAL(st.dirty_extent_marks - st0.dirty_extent_marks, 2);
	CU_ASSERT_EQUAL(st.dirty_marks - st0.dirty_marks, 2 + (grains - 2 * per_ext));
	CU_ASSERT(sv_same(p, v, mv, 0, SV_BLOCKS));

	CU_ASSERT_EQUAL_FATAL(nvx_vol_flush(p), 0);
	nvx_pool_abandon(p); /* power cut right after the flush */
	nvx_crashsim_crash(cs, 1, 0, 0);
	CU_ASSERT_EQUAL_FATAL(open1(&dev, &o, &p, &rs), 0);
	CU_ASSERT_EQUAL(rs.grains_rescanned, grains);
	CU_ASSERT(sv_same(p, v, mv, 0, SV_BLOCKS));
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.crc_errors, 0);
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);
	CU_ASSERT_EQUAL(nvx_pool_close(p), 0);
	free(mv);
	nvx_crashsim_destroy(cs);
}

static void
test_pool_grow(void)
{
	struct nvx_blkdev dev;
	struct nvx_crashsim *cs = new_pool_disk(&dev);
	struct nvx_recovery_stats rs;
	struct nvx_pool_stats st, base;
	struct nvx_vol_info vi;
	struct nvx_pool *p;
	struct nvx_rng r;
	const uint64_t EB = NVX_EXTENT_BLOCKS;
	uint64_t g, odd, tk, snap, cl, nb, id;
	uint8_t *w = aligned_alloc(BS, 16 * BS), *w2 = aligned_alloc(BS, 16 * BS);
	uint8_t *rd = aligned_alloc(BS, 16 * BS);

	CU_ASSERT_PTR_NOT_NULL_FATAL(w);
	CU_ASSERT_PTR_NOT_NULL_FATAL(w2);
	CU_ASSERT_PTR_NOT_NULL_FATAL(rd);
	nvx_rng_seed(&r, 44);
	CU_ASSERT_EQUAL_FATAL(open1(&dev, NULL, &p, &rs), 0);

	/* Thin: 2 extents with data at the very end, snapshot taken before the grow. */
	CU_ASSERT_EQUAL(nvx_vol_create(p, "g", 2 * EB * BS, &g), 0);
	fill_random(&r, w, 16 * BS);
	CU_ASSERT_EQUAL(nvx_vol_write(p, g, 2 * EB - 16, 16, w, 0), 0);
	CU_ASSERT_EQUAL(nvx_vol_snapshot(p, g, "g-snap", &snap), 0);
	nvx_pool_get_stats(p, &base);

	/* Errors leave everything as it was. */
	CU_ASSERT_EQUAL(nvx_vol_grow(p, g, 2 * EB * BS, &nb), -EINVAL);     /* same size */
	CU_ASSERT_EQUAL(nvx_vol_grow(p, g, EB * BS, &nb), -EINVAL);         /* shrink */
	CU_ASSERT_EQUAL(nvx_vol_grow(p, snap, 4 * EB * BS, &nb), -EINVAL);  /* snapshot */
	CU_ASSERT_EQUAL(nvx_vol_grow(p, 999, 4 * EB * BS, &nb), -ENOENT);
	CU_ASSERT_EQUAL(nvx_vol_info(p, g, &vi), 0);
	CU_ASSERT_EQUAL(vi.size_blocks, 2 * EB);

	/* Grow to 4.5 extents: no allocation, old data kept, the new range reads as zeroes. */
	CU_ASSERT_EQUAL(nvx_vol_grow(p, g, (4 * EB + EB / 2) * BS, &nb), 0);
	CU_ASSERT_EQUAL(nb, 4 * EB + EB / 2);
	CU_ASSERT_EQUAL(nvx_vol_info(p, g, &vi), 0);
	CU_ASSERT_EQUAL(vi.size_blocks, nb);
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.extents_used, base.extents_used);
	CU_ASSERT_EQUAL(st.grows, base.grows + 1);
	CU_ASSERT_EQUAL(nvx_vol_read(p, g, 2 * EB - 16, 16, rd), 0);
	CU_ASSERT_EQUAL(memcmp(rd, w, 16 * BS), 0);
	CU_ASSERT_EQUAL(nvx_vol_read(p, g, 2 * EB, 16, rd), 0);
	CU_ASSERT(is_zero(rd, 16 * BS));
	CU_ASSERT_EQUAL(nvx_vol_read(p, g, nb - 16, 16, rd), 0);
	CU_ASSERT(is_zero(rd, 16 * BS));
	/* The new last block is writable (copy-on-write from nothing), one past it is not. */
	fill_random(&r, w2, 16 * BS);
	CU_ASSERT_EQUAL(nvx_vol_write(p, g, nb - 16, 16, w2, 0), 0);
	CU_ASSERT_EQUAL(nvx_vol_write(p, g, nb, 1, w2, 0), -EINVAL);
	/* The old snapshot is untouched; restoring from it needs the same size. */
	CU_ASSERT_EQUAL(nvx_vol_info(p, snap, &vi), 0);
	CU_ASSERT_EQUAL(vi.size_blocks, 2 * EB);
	CU_ASSERT_EQUAL(nvx_vol_restore(p, g, snap), -EINVAL);

	/* Old size inside a grain: the grain's tail past the old end reads as zeroes. */
	CU_ASSERT_EQUAL(nvx_vol_create(p, "odd", 3 * BS, &odd), 0);
	CU_ASSERT_EQUAL(nvx_vol_write(p, odd, 0, 3, w, 0), 0);
	CU_ASSERT_EQUAL(nvx_vol_grow(p, odd, 1 << 20, NULL), 0);
	CU_ASSERT_EQUAL(nvx_vol_read(p, odd, 0, 16, rd), 0);
	CU_ASSERT_EQUAL(memcmp(rd, w, 3 * BS), 0);
	CU_ASSERT(is_zero(rd + 3 * BS, 13 * BS));

	/* A clone grows; its snapshot source does not change. */
	CU_ASSERT_EQUAL(nvx_vol_clone(p, snap, "g-clone", &cl), 0);
	CU_ASSERT_EQUAL(nvx_vol_grow(p, cl, 3 * EB * BS, NULL), 0);
	CU_ASSERT_EQUAL(nvx_vol_read(p, cl, 2 * EB - 16, 16, rd), 0);
	CU_ASSERT_EQUAL(memcmp(rd, w, 16 * BS), 0);
	CU_ASSERT_EQUAL(nvx_vol_read(p, cl, 2 * EB, 16, rd), 0);
	CU_ASSERT(is_zero(rd, 16 * BS));

	/* Thick: the newly covered extents are reserved at once. */
	CU_ASSERT_EQUAL(nvx_vol_create_ex(p, "tk", 2 * EB * BS, NVX_TIER_ANY, 1, &tk), 0);
	CU_ASSERT_EQUAL(nvx_vol_write(p, tk, 0, 16, w, 0), 0);
	nvx_pool_get_stats(p, &base);
	CU_ASSERT_EQUAL(nvx_vol_grow(p, tk, 5 * EB * BS, NULL), 0);
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.extents_used - base.extents_used, 3);
	CU_ASSERT_EQUAL(nvx_vol_info(p, tk, &vi), 0);
	CU_ASSERT(vi.thick && vi.mapped_extents == 5);
	CU_ASSERT_EQUAL(nvx_vol_read(p, tk, 4 * EB, 16, rd), 0);
	CU_ASSERT(is_zero(rd, 16 * BS));
	/* No room: -ENOSPC, nothing reserved, the size unchanged (after a reopen too). */
	nvx_pool_get_stats(p, &base);
	CU_ASSERT_EQUAL(nvx_vol_grow(p, tk, 1ull << 30, NULL), -ENOSPC);
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.extents_used, base.extents_used);
	CU_ASSERT_EQUAL(nvx_vol_info(p, tk, &vi), 0);
	CU_ASSERT(vi.size_blocks == 5 * EB && vi.mapped_extents == 5);
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);

	/*
	 * Durable on return: unflushed writes into the grown range, then a power cut that
	 * keeps half of the unflushed blocks. Recovery replays the new extents of the
	 * grown range (their journal records must pass the bounds check).
	 */
	CU_ASSERT_EQUAL(nvx_vol_grow(p, g, 6 * EB * BS, &nb), 0);
	CU_ASSERT_EQUAL(nvx_vol_write(p, g, 5 * EB + 32, 16, w2, NVX_IO_FUA), 0);
	CU_ASSERT_EQUAL(nvx_vol_write(p, g, 5 * EB + 64, 16, w, 0), 0);
	nvx_pool_abandon(p);
	nvx_crashsim_crash(cs, 45, 50, 0);
	CU_ASSERT_EQUAL_FATAL(open1(&dev, NULL, &p, &rs), 0);
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);
	CU_ASSERT_EQUAL(nvx_vol_info(p, g, &vi), 0);
	CU_ASSERT_EQUAL(vi.size_blocks, 6 * EB);
	CU_ASSERT_EQUAL(nvx_vol_read(p, g, 5 * EB + 32, 16, rd), 0);
	CU_ASSERT_EQUAL(memcmp(rd, w2, 16 * BS), 0);
	CU_ASSERT_EQUAL(nvx_vol_read(p, g, 2 * EB - 16, 16, rd), 0);
	CU_ASSERT_EQUAL(memcmp(rd, w, 16 * BS), 0);
	CU_ASSERT_EQUAL(nvx_vol_info(p, tk, &vi), 0);
	CU_ASSERT(vi.thick && vi.size_blocks == 5 * EB && vi.mapped_extents == 5);
	CU_ASSERT_EQUAL(nvx_vol_info(p, odd, &vi), 0);
	CU_ASSERT_EQUAL(vi.size_blocks, (1u << 20) / BS);
	CU_ASSERT_EQUAL(nvx_vol_find(p, "g-clone", &id), 0);
	CU_ASSERT_EQUAL(nvx_vol_info(p, cl, &vi), 0);
	CU_ASSERT_EQUAL(vi.size_blocks, 3 * EB);
	CU_ASSERT_EQUAL(nvx_pool_close(p), 0);
	free(w);
	free(w2);
	free(rd);
	nvx_crashsim_destroy(cs);
}

/* ================================================================ pool: metadata mirror */
/* Overwrite blocks [lba, lba + n) of dev with garbage, durably. */
static void
smash(struct nvx_blkdev *dev, uint64_t lba, uint64_t n, struct nvx_rng *r)
{
	uint8_t *junk = aligned_alloc(BS, BS);

	CU_ASSERT_PTR_NOT_NULL_FATAL(junk);
	for (uint64_t i = 0; i < n; i++) {
		fill_random(r, junk, BS);
		CU_ASSERT_EQUAL_FATAL(dev->write(dev->ctx, lba + i, 1, junk), 0);
	}
	CU_ASSERT_EQUAL_FATAL(dev->flush(dev->ctx), 0);
	free(junk);
}

static void
disk_layout(struct nvx_blkdev *dev, struct nvx_layout *l)
{
	nvx_superblock_t sb;

	CU_ASSERT_EQUAL_FATAL(nvx_mount(dev, &sb, NULL), 0);
	nvx_sb_to_layout(&sb, l);
}

/* Open the 3-disk mirror pool with the members in the order given. */
static int
open3(struct nvx_blkdev *a, struct nvx_blkdev *b, struct nvx_blkdev *c, struct nvx_pool **p,
      struct nvx_recovery_stats *rs)
{
	struct nvx_blkdev *devs[3] = { a, b, c };

	return nvx_pool_open(devs, c ? 3 : 2, NULL, p, rs);
}

static void
test_pool_mirror(void)
{
	struct nvx_crashsim *cs[3];
	struct nvx_blkdev dev[3], *A = &dev[0], *B = &dev[1], *C = &dev[2];
	struct nvx_recovery_stats rs;
	struct nvx_disk_info di[4];
	struct nvx_layout la, lb;
	struct nvx_pool *p;
	struct nvx_rng r;
	uint16_t mid, hid;
	uint64_t v, id;
	uint8_t *w = aligned_alloc(BS, 16 * BS), *w2 = aligned_alloc(BS, 16 * BS);
	uint8_t *rd = aligned_alloc(BS, 16 * BS);

	CU_ASSERT_PTR_NOT_NULL_FATAL(w);
	CU_ASSERT_PTR_NOT_NULL_FATAL(w2);
	CU_ASSERT_PTR_NOT_NULL_FATAL(rd);
	nvx_rng_seed(&r, 0x31770);
	cs[0] = new_pool_disk(A);
	for (int i = 1; i < 3; i++) {
		cs[i] = nvx_crashsim_create(2ull * NVX_SLAB_BLOCKS + 1);
		CU_ASSERT_PTR_NOT_NULL_FATAL(cs[i]);
		nvx_blkdev_from_crashsim(&dev[i], cs[i]);
	}

	/* A (NVMe, Tier 0) + B (NVMe, metadata mirror) + C (HDD, data only). */
	CU_ASSERT_EQUAL_FATAL(open1(A, NULL, &p, &rs), 0);
	CU_ASSERT_EQUAL(rs.meta_copies, 1);
	CU_ASSERT_EQUAL(nvx_pool_add_mirror(p, B, NVX_TIER_NVME, "mirror", &mid), 0);
	CU_ASSERT_EQUAL(nvx_pool_add_mirror(p, C, NVX_TIER_HDD, "second", NULL), -EEXIST);
	CU_ASSERT_EQUAL(nvx_pool_add_disk(p, C, NVX_TIER_HDD, "hdd", &hid), 0);
	CU_ASSERT_EQUAL(nvx_pool_list_disks(p, di, 4), 3);
	CU_ASSERT(di[0].tier0 && !di[0].meta_mirror);
	CU_ASSERT(di[1].tier0 && di[1].meta_mirror && di[1].disk_id == mid && di[1].slabs_total == 1);
	CU_ASSERT(!di[2].tier0 && !di[2].meta_mirror);
	CU_ASSERT_EQUAL(nvx_vol_create(p, "m", 16ull << 20, &v), 0);
	fill_random(&r, w, 16 * BS);
	CU_ASSERT_EQUAL(nvx_vol_write(p, v, 100, 16, w, NVX_IO_FUA), 0);
	CU_ASSERT_EQUAL(nvx_pool_close(p), 0);

	/* Members in any order; both copies are there. */
	CU_ASSERT_EQUAL_FATAL(open3(C, B, A, &p, &rs), 0);
	CU_ASSERT_EQUAL(rs.meta_copies, 2);
	CU_ASSERT_EQUAL(rs.checkpoint_disk_id, g_fmt.disk_id);
	CU_ASSERT_EQUAL(nvx_pool_close(p), 0);
	disk_layout(A, &la);
	disk_layout(B, &lb);

	/* Both checkpoint headers of the primary destroyed: open from the mirror's copy. */
	smash(A, la.meta_start, 2, &r);
	CU_ASSERT_EQUAL_FATAL(open3(A, B, C, &p, &rs), 0);
	CU_ASSERT_EQUAL(rs.checkpoint_disk_id, mid);
	CU_ASSERT_EQUAL(nvx_vol_find(p, "m", &id), 0);
	CU_ASSERT_EQUAL(nvx_vol_read(p, v, 100, 16, rd), 0);
	CU_ASSERT_EQUAL(memcmp(rd, w, 16 * BS), 0);
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);
	CU_ASSERT_EQUAL(nvx_pool_close(p), 0);
	/* The open and close checkpoints rewrote both slots of the primary: now lose the mirror's. */
	smash(B, lb.meta_start, 2, &r);
	CU_ASSERT_EQUAL_FATAL(open3(A, B, C, &p, &rs), 0);
	CU_ASSERT_EQUAL(rs.checkpoint_disk_id, g_fmt.disk_id);
	CU_ASSERT_EQUAL(nvx_pool_close(p), 0);

	/* The primary's checkpoint images (both slots) destroyed: same generation from the mirror. */
	smash(A, la.meta_start + 2, la.meta_blocks - 2, &r);
	CU_ASSERT_EQUAL_FATAL(open3(B, C, A, &p, &rs), 0);
	CU_ASSERT_EQUAL(rs.checkpoint_disk_id, mid);
	CU_ASSERT_EQUAL(rs.meta_fallbacks, 1);
	CU_ASSERT_EQUAL(nvx_vol_read(p, v, 100, 16, rd), 0);
	CU_ASSERT_EQUAL(memcmp(rd, w, 16 * BS), 0);
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);

	/*
	 * Journal: acknowledged writes after the last checkpoint, then a power cut, then the
	 * primary's whole journal ring destroyed. Replay must come from the mirror's ring.
	 */
	fill_random(&r, w2, 16 * BS);
	CU_ASSERT_EQUAL(nvx_vol_write(p, v, 2048, 16, w2, NVX_IO_FUA), 0);   /* new grain: OWN record */
	CU_ASSERT_EQUAL(nvx_vol_write(p, v, 100, 16, w2, 0), 0);             /* overwrite: DIRTY mark */
	CU_ASSERT_EQUAL(nvx_vol_flush(p), 0);
	nvx_pool_abandon(p);
	for (int i = 0; i < 3; i++) {
		nvx_crashsim_crash(cs[i], 7 + (uint64_t)i, 0, 0);
	}
	smash(A, la.journal_start, la.journal_blocks, &r);
	CU_ASSERT_EQUAL_FATAL(open3(A, B, C, &p, &rs), 0);
	CU_ASSERT_EQUAL(rs.journal_disk_id, mid);
	CU_ASSERT(rs.journal_records > 0);
	CU_ASSERT_EQUAL(nvx_vol_read(p, v, 2048, 16, rd), 0);
	CU_ASSERT_EQUAL(memcmp(rd, w2, 16 * BS), 0);
	CU_ASSERT_EQUAL(nvx_vol_read(p, v, 100, 16, rd), 0);
	CU_ASSERT_EQUAL(memcmp(rd, w2, 16 * BS), 0);
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);
	CU_ASSERT_EQUAL(nvx_pool_close(p), 0);

	/* Every member is still required: its data slabs are not mirrored. */
	CU_ASSERT_EQUAL(open3(B, C, NULL, &p, &rs), -ENODEV);
	CU_ASSERT_EQUAL(rs.missing_disk_id, g_fmt.disk_id);
	CU_ASSERT_EQUAL(open3(A, C, NULL, &p, &rs), -ENODEV);
	CU_ASSERT_EQUAL(rs.missing_disk_id, mid);

	/* Both copies of the headers gone: no pool. */
	smash(A, la.meta_start, 2, &r);
	smash(B, lb.meta_start, 2, &r);
	CU_ASSERT_NOT_EQUAL(open3(A, B, C, &p, &rs), 0);

	for (int i = 0; i < 3; i++) {
		nvx_crashsim_destroy(cs[i]);
	}
	free(w);
	free(w2);
	free(rd);
}

/* ================================================================ pool: drain and remove */
static int
disk_get(struct nvx_pool *p, uint16_t id, struct nvx_disk_info *out)
{
	struct nvx_disk_info di[NVX_POOL_MAX_DISKS];
	int n = nvx_pool_list_disks(p, di, NVX_POOL_MAX_DISKS);

	for (int i = 0; i < n; i++) {
		if (di[i].disk_id == id) {
			*out = di[i];
			return 0;
		}
	}
	return -1;
}

static uint32_t
disk_data(struct nvx_pool *p, uint16_t id)
{
	struct nvx_disk_info d;

	CU_ASSERT_EQUAL_FATAL(disk_get(p, id, &d), 0);
	return d.data_extents;
}

/* Drain until nothing is left; returns the extents moved. */
static uint32_t
drain_all(struct nvx_pool *p)
{
	uint32_t total = 0;

	for (int guard = 0; nvx_pool_drain_pending(p) && guard < 10000; guard++) {
		uint32_t moved;

		CU_ASSERT_EQUAL_FATAL(nvx_pool_drain_step(p, 3, &moved), 0);
		CU_ASSERT_FATAL(moved > 0);
		total += moved;
	}
	CU_ASSERT_EQUAL(nvx_pool_drain_pending(p), 0);
	return total;
}

#define DR_A (6ull * NVX_EXTENT_BLOCKS)   /* volume a and its clone c: 6 extents */
#define DR_N (2ull * NVX_EXTENT_BLOCKS)   /* volumes n (SSD) and h (HDD): 2 extents */

struct drv {
	uint64_t a, s, c, n, h;
	uint8_t *ma, *ms, *mc, *mn, *mh;
};

static void
drv_find(struct nvx_pool *p, struct drv *v)
{
	CU_ASSERT_EQUAL_FATAL(nvx_vol_find(p, "a", &v->a), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_find(p, "s", &v->s), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_find(p, "c", &v->c), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_find(p, "n", &v->n), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_find(p, "h", &v->h), 0);
}

static int
drv_same(struct nvx_pool *p, struct drv *v)
{
	struct nvx_pool_stats st;

	nvx_pool_get_stats(p, &st);
	(void)st;
	return sv_same(p, v->a, v->ma, 0, DR_A) && sv_same(p, v->s, v->ms, 0, DR_A) && sv_same(p, v->c, v->mc, 0, DR_A) &&
	       sv_same(p, v->n, v->mn, 0, DR_N) && sv_same(p, v->h, v->mh, 0, DR_N) && nvx_pool_check(p) == 0;
}

/* Some grains of every extent of a volume (partial extents: unowned grains stay unowned). */
static void
drv_scribble(struct nvx_pool *p, uint64_t id, uint8_t *m, uint64_t blocks, struct nvx_rng *r)
{
	for (uint64_t x = 0; x < blocks; x += NVX_EXTENT_BLOCKS) {
		uint64_t off = nvx_rng_next(r) % (NVX_EXTENT_BLOCKS - 300);

		sv_write(p, id, m, r, x + off, 1 + (uint32_t)(nvx_rng_next(r) % 300));
	}
}

/*
 * Four disks: NVMe Tier 0, SSD A and B (32 extents each), HDD (16). Volumes on the
 * SSDs with a snapshot and a clone (shared and child extents), one on the HDD. Drain A
 * within its tier, remove it, reopen without it; drain B across tiers past a bad block;
 * cancel a drain; power cut in the middle of one; remove; re-add a removed disk.
 */
static void
test_pool_drain(void)
{
	/* SSDs of 32 slots: B must hold A's share of a, s, c and n (about 10 of 20 extents). */
	static const uint64_t blocks[4] = { 3ull * NVX_SLAB_BLOCKS + 1, 3ull * NVX_SLAB_BLOCKS + 1,
					    3ull * NVX_SLAB_BLOCKS + 1, 2ull * NVX_SLAB_BLOCKS + 1 };
	static const uint8_t tiers[4] = { NVX_TIER_NVME, NVX_TIER_SSD, NVX_TIER_SSD, NVX_TIER_HDD };
	struct nvx_crashsim *cs[4];
	struct nvx_blkdev dev[4], *devs[4];
	struct nvx_recovery_stats rs;
	struct nvx_pool_stats st;
	struct nvx_disk_info di;
	struct nvx_pool *p;
	struct nvx_rng r;
	struct drv v;
	uint16_t id[4], hdd2;
	uint32_t moved;
	int rc;

	nvx_rng_seed(&r, 0xd4a1);
	v.ma = calloc(1, DR_A * BS);
	v.ms = calloc(1, DR_A * BS);
	v.mc = calloc(1, DR_A * BS);
	v.mn = calloc(1, DR_N * BS);
	v.mh = calloc(1, DR_N * BS);
	CU_ASSERT_FATAL(v.ma && v.ms && v.mc && v.mn && v.mh);
	for (int i = 0; i < 4; i++) {
		cs[i] = nvx_crashsim_create(blocks[i]);
		CU_ASSERT_PTR_NOT_NULL_FATAL(cs[i]);
		nvx_blkdev_from_crashsim(&dev[i], cs[i]);
		devs[i] = &dev[i];
	}
	CU_ASSERT_EQUAL_FATAL(nvx_format(&dev[0], &g_fmt, NULL), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_pool_create(&dev[0]), 0);
	CU_ASSERT_EQUAL_FATAL(open1(&dev[0], NULL, &p, NULL), 0);
	id[0] = g_fmt.disk_id;
	for (int i = 1; i < 4; i++) {
		CU_ASSERT_EQUAL_FATAL(nvx_pool_add_disk(p, &dev[i], tiers[i], "d", &id[i]), 0);
	}

	/* 1. Data: a (SSD), snapshot s, clone c, each written after: shared and child extents. */
	CU_ASSERT_EQUAL_FATAL(nvx_vol_create_tier(p, "a", DR_A * BS, NVX_TIER_SSD, &v.a), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_create_tier(p, "n", DR_N * BS, NVX_TIER_SSD, &v.n), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_create_tier(p, "h", DR_N * BS, NVX_TIER_HDD, &v.h), 0);
	drv_scribble(p, v.a, v.ma, DR_A, &r);
	drv_scribble(p, v.h, v.mh, DR_N, &r);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_snapshot(p, v.a, "s", &v.s), 0);
	memcpy(v.ms, v.ma, DR_A * BS);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_clone(p, v.s, "c", &v.c), 0);
	memcpy(v.mc, v.ms, DR_A * BS);
	drv_scribble(p, v.a, v.ma, DR_A, &r);
	drv_scribble(p, v.c, v.mc, DR_A, &r);
	CU_ASSERT(disk_data(p, id[1]) > 0 && disk_data(p, id[2]) > 0);
	CU_ASSERT(drv_same(p, &v));

	/* 2. Refusals. */
	CU_ASSERT_EQUAL(nvx_pool_drain_disk(p, id[0], 0), -EBUSY);   /* Tier 0: journal + checkpoints */
	CU_ASSERT_EQUAL(nvx_pool_drain_disk(p, 999, 0), -ENOENT);
	CU_ASSERT_EQUAL(nvx_pool_remove_disk(p, id[1]), -EINVAL);   /* not drained */
	CU_ASSERT_EQUAL(nvx_pool_drain_pending(p), 0);

	/* 3. Drain SSD A within the SSD tier, while writes go on; new extents avoid it. */
	CU_ASSERT_EQUAL_FATAL(nvx_pool_drain_disk(p, id[1], 0), 0);
	CU_ASSERT_EQUAL(nvx_pool_drain_disk(p, id[1], 0), 0);       /* again: no-op */
	CU_ASSERT_EQUAL(nvx_pool_drain_pending(p), disk_data(p, id[1]));
	CU_ASSERT_EQUAL(nvx_pool_remove_disk(p, id[1]), -EBUSY);    /* data left */
	nvx_pool_batch_begin(p);
	CU_ASSERT_EQUAL(nvx_pool_drain_step(p, 1, &moved), -EINVAL); /* not inside a batch */
	CU_ASSERT_EQUAL_FATAL(nvx_pool_batch_end(p), 0);
	{
		uint32_t before = disk_data(p, id[1]);

		drv_scribble(p, v.n, v.mn, DR_N, &r);               /* new SSD extents: all on B */
		CU_ASSERT_EQUAL(disk_data(p, id[1]), before);
		CU_ASSERT_EQUAL_FATAL(nvx_pool_drain_step(p, 2, &moved), 0);
		CU_ASSERT_EQUAL(moved, 2);
		drv_scribble(p, v.a, v.ma, DR_A, &r);
		CU_ASSERT(drv_same(p, &v));
		moved = drain_all(p);
		CU_ASSERT(moved + 2 >= before);
	}
	CU_ASSERT_EQUAL(disk_data(p, id[1]), 0);
	CU_ASSERT(drv_same(p, &v));
	nvx_pool_get_stats(p, &st);
	CU_ASSERT(st.extents_moved > 0);

	/* 4. Remove A; the pool runs and reopens without it. */
	CU_ASSERT_EQUAL_FATAL(nvx_pool_remove_disk(p, id[1]), 0);
	CU_ASSERT_EQUAL_FATAL(disk_get(p, id[1], &di), 0);
	CU_ASSERT(di.removed && di.dev == NULL && di.data_extents == 0);
	CU_ASSERT_EQUAL(nvx_pool_remove_disk(p, id[1]), -ENOENT);
	CU_ASSERT_EQUAL(nvx_pool_drain_disk(p, id[1], 0), -ENOENT);
	drv_scribble(p, v.c, v.mc, DR_A, &r);
	CU_ASSERT(drv_same(p, &v));
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.disks, 3);
	CU_ASSERT_EQUAL_FATAL(nvx_pool_close(p), 0);
	devs[0] = &dev[3];
	devs[1] = &dev[0];
	devs[2] = &dev[2];
	CU_ASSERT_EQUAL_FATAL(nvx_pool_open(devs, 3, NULL, &p, &rs), 0);
	CU_ASSERT_EQUAL(rs.disks, 3);
	CU_ASSERT_EQUAL(rs.disks_ignored, 0);
	drv_find(p, &v);
	CU_ASSERT(drv_same(p, &v));
	CU_ASSERT_EQUAL_FATAL(nvx_pool_close(p), 0);
	devs[3] = &dev[1];                                          /* the removed disk too: ignored */
	CU_ASSERT_EQUAL_FATAL(nvx_pool_open(devs, 4, NULL, &p, &rs), 0);
	CU_ASSERT_EQUAL(rs.disks, 3);
	CU_ASSERT_EQUAL(rs.disks_ignored, 1);
	drv_find(p, &v);
	CU_ASSERT(drv_same(p, &v));

	/* 5. B: no other SSD is left, so only a cross-tier drain fits. A bad block stops it. */
	CU_ASSERT(disk_data(p, id[2]) > 0);
	CU_ASSERT_EQUAL(nvx_pool_drain_disk(p, id[2], 0), -ENOSPC);
	{
		struct nvx_read_seg seg[NVX_READ_SEGS_MAX(1)];
		uint8_t *junk = aligned_alloc(BS, BS), *buf = aligned_alloc(BS, BS);
		uint64_t bad = UINT64_MAX;
		uint32_t ns;

		CU_ASSERT_FATAL(junk && buf);
		CU_ASSERT_EQUAL_FATAL(nvx_vol_flush(p), 0);
		for (uint64_t lba = 0; lba < DR_N && bad == UINT64_MAX; lba++) {
			ns = 0;
			CU_ASSERT_EQUAL_FATAL(nvx_vol_read_plan(p, v.n, lba, 1, buf, seg, NVX_READ_SEGS_MAX(1), &ns), 0);
			if (ns == 1 && seg[0].dev == &dev[2]) {
				bad = lba;
				fill_random(&r, junk, BS);
				CU_ASSERT_EQUAL_FATAL(dev[2].write(dev[2].ctx, seg[0].phys, 1, junk), 0);
			}
		}
		CU_ASSERT_FATAL(bad != UINT64_MAX);
		CU_ASSERT_EQUAL_FATAL(nvx_pool_drain_disk(p, id[2], 1), 0);
		for (rc = 0; rc == 0 && nvx_pool_drain_pending(p);) {
			rc = nvx_pool_drain_step(p, 1, &moved);
		}
		CU_ASSERT_EQUAL(rc, -EIO);                          /* that extent stays on B */
		CU_ASSERT(nvx_pool_drain_pending(p) > 0);
		/* Rewriting the block repairs it (the replicas' job in a cluster); the drain goes on. */
		sv_write(p, v.n, v.mn, &r, bad, 1);
		drain_all(p);
		free(junk);
		free(buf);
	}
	CU_ASSERT(drv_same(p, &v));
	CU_ASSERT_EQUAL_FATAL(nvx_pool_remove_disk(p, id[2]), 0);

	/* 6. Cancel a drain half way: moved extents stay moved, the HDD takes new extents again. */
	CU_ASSERT_EQUAL_FATAL(nvx_pool_drain_disk(p, id[3], 1), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_pool_drain_step(p, 1, &moved), 0);
	CU_ASSERT_EQUAL(moved, 1);
	CU_ASSERT_EQUAL_FATAL(nvx_pool_undrain_disk(p, id[3]), 0);
	CU_ASSERT_EQUAL(nvx_pool_drain_pending(p), 0);
	CU_ASSERT_EQUAL_FATAL(disk_get(p, id[3], &di), 0);
	CU_ASSERT(!di.draining && di.data_extents > 0);
	CU_ASSERT(drv_same(p, &v));

	/* 7. Power cut in the middle of a drain: the moves that were journaled hold. */
	CU_ASSERT_EQUAL_FATAL(nvx_pool_drain_disk(p, id[3], 1), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_flush(p), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_pool_drain_step(p, 2, &moved), 0);
	CU_ASSERT_EQUAL(moved, 2);
	nvx_pool_abandon(p);
	for (int i = 0; i < 4; i++) {
		nvx_crashsim_crash(cs[i], nvx_rng_next(&r), 50, 0);
	}
	devs[0] = &dev[3];
	devs[1] = &dev[0];
	CU_ASSERT_EQUAL_FATAL(nvx_pool_open(devs, 2, NULL, &p, &rs), 0);
	CU_ASSERT_EQUAL(rs.disks, 2);
	CU_ASSERT(rs.grains_rescanned > 0);
	drv_find(p, &v);
	CU_ASSERT(drv_same(p, &v));
	CU_ASSERT_EQUAL_FATAL(disk_get(p, id[3], &di), 0);
	CU_ASSERT(di.draining);
	drain_all(p);
	CU_ASSERT_EQUAL_FATAL(nvx_pool_remove_disk(p, id[3]), 0);
	CU_ASSERT(drv_same(p, &v));

	/* 8. A removed disk can join again (formatted: a new member). */
	CU_ASSERT_EQUAL_FATAL(nvx_pool_add_disk(p, &dev[3], NVX_TIER_HDD, "hdd2", &hdd2), 0);
	CU_ASSERT(hdd2 != id[3]);
	drv_scribble(p, v.h, v.mh, DR_N, &r);
	CU_ASSERT(drv_same(p, &v));
	CU_ASSERT_EQUAL_FATAL(nvx_pool_close(p), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_pool_open(devs, 2, NULL, &p, &rs), 0);
	CU_ASSERT_EQUAL(rs.disks, 2);
	drv_find(p, &v);
	CU_ASSERT(drv_same(p, &v));
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.disks, 2);
	CU_ASSERT_EQUAL(nvx_pool_close(p), 0);

	for (int i = 0; i < 4; i++) {
		nvx_crashsim_destroy(cs[i]);
	}
	free(v.ma);
	free(v.ms);
	free(v.mc);
	free(v.mn);
	free(v.mh);
}

/* ================================================================ pool: TRIM, background flattening, degraded open */
/* TRIM a range of the volume and of its model image. */
static void
sv_unmap(struct nvx_pool *p, uint64_t id, uint8_t *model, uint64_t lba, uint32_t n)
{
	CU_ASSERT_EQUAL_FATAL(nvx_vol_unmap(p, id, lba, n), 0);
	memset(model + lba * BS, 0, (size_t)n * BS);
}

static uint64_t
mapped_extents(struct nvx_pool *p, uint64_t id)
{
	struct nvx_vol_info vi;

	CU_ASSERT_EQUAL_FATAL(nvx_vol_info(p, id, &vi), 0);
	return vi.mapped_extents;
}

static void
test_pool_trim(void)
{
	struct nvx_blkdev dev;
	struct nvx_crashsim *cs = new_pool_disk(&dev);
	size_t img = SV_BLOCKS * BS, kimg = 2ull * NVX_EXTENT_BLOCKS * BS;
	uint8_t *mv = calloc(1, img), *ms = malloc(img), *mk = calloc(1, kimg), *me = calloc(1, img);
	struct nvx_pool_stats st0, st;
	struct nvx_recovery_stats rs;
	struct nvx_pool *p;
	struct nvx_rng r;
	uint64_t v, s1, k, e;

	nvx_rng_seed(&r, 0x7e1a);
	CU_ASSERT_FATAL(mv && ms && mk && me);
	CU_ASSERT_EQUAL_FATAL(open1(&dev, NULL, &p, NULL), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_create(p, "vol", SV_BLOCKS * BS, &v), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_create(p, "empty", SV_BLOCKS * BS, &e), 0);
	sv_write(p, v, mv, &r, 0, (uint32_t)SV_BLOCKS);
	CU_ASSERT_EQUAL(nvx_pool_checkpoint(p), 0);
	nvx_pool_get_stats(p, &st0);

	/* Argument checks; a never-written range needs nothing. */
	CU_ASSERT_EQUAL(nvx_vol_unmap(p, v, SV_BLOCKS, 1), -EINVAL);
	CU_ASSERT_EQUAL(nvx_vol_unmap(p, v, 0, 0), -EINVAL);
	CU_ASSERT_EQUAL(nvx_vol_unmap(p, 999, 0, 1), -ENOENT);
	sv_unmap(p, e, me, 0, (uint32_t)SV_BLOCKS);
	sv_unmap(p, e, me, 7, 100);
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.unmap_extents + st.unmap_grains + st.unmap_partial, 0);
	CU_ASSERT_EQUAL(st.extents_used, st0.extents_used);
	CU_ASSERT(sv_same(p, e, me, 0, SV_BLOCKS));

	/* A whole extent of a thin volume goes back to the pool. */
	sv_unmap(p, v, mv, 1024, 1024);
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.unmap_extents - st0.unmap_extents, 1);
	CU_ASSERT_EQUAL(st.extents_used, st0.extents_used - 1);
	CU_ASSERT_EQUAL(mapped_extents(p, v), 3);
	CU_ASSERT(sv_same(p, v, mv, 0, SV_BLOCKS));

	/* Whole grains stop being owned; the partial grains at both ends are written as zeroes. */
	st0 = st;
	sv_unmap(p, v, mv, 30, 60); /* grain 1 partial, grains 2..4 whole, grain 5 partial */
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.unmap_grains - st0.unmap_grains, 3);
	CU_ASSERT_EQUAL(st.unmap_partial - st0.unmap_partial, 2);
	CU_ASSERT_EQUAL(st.extents_used, st0.extents_used);
	/* Inside one grain; across the boundary of two grains without a whole one. */
	sv_unmap(p, v, mv, 200, 5);
	sv_unmap(p, v, mv, 250, 12);
	CU_ASSERT(sv_same(p, v, mv, 0, SV_BLOCKS));
	/* Already zero: nothing to do. */
	nvx_pool_get_stats(p, &st0);
	sv_unmap(p, v, mv, 30, 60);
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.unmap_grains, st0.unmap_grains);
	CU_ASSERT_EQUAL(st.unmap_partial, st0.unmap_partial);
	CU_ASSERT_EQUAL(st.writes, st0.writes);

	/* A snapshot never changes when its volume is trimmed. */
	CU_ASSERT_EQUAL_FATAL(nvx_vol_snapshot(p, v, "s1", &s1), 0);
	memcpy(ms, mv, img);
	CU_ASSERT_EQUAL(nvx_vol_unmap(p, s1, 0, 1), -EROFS);
	nvx_pool_get_stats(p, &st0);
	sv_unmap(p, v, mv, 2048, 1024); /* a whole shared extent: only the volume's reference goes */
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.extents_used, st0.extents_used);
	CU_ASSERT_EQUAL(mapped_extents(p, v), 2);
	CU_ASSERT_EQUAL(mapped_extents(p, s1), 3);
	sv_unmap(p, v, mv, 3072 + 64, 128); /* grains 4..11 of a shared extent: a child, zeroed grains */
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.cow_extents - st0.cow_extents, 1);
	CU_ASSERT_EQUAL(st.cow_grain_copies, st0.cow_grain_copies);
	CU_ASSERT(sv_same(p, v, mv, 0, SV_BLOCKS));
	CU_ASSERT(sv_same(p, s1, ms, 0, SV_BLOCKS));
	/* 48 of 64 grains zeroed: the child is flattened (the rest copied in, parent dropped). */
	sv_unmap(p, v, mv, 3072 + 192, 640); /* grains 12..51 */
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.flattens - st0.flattens, 1);
	CU_ASSERT_EQUAL(st.flatten_grains - st0.flatten_grains, 16);
	CU_ASSERT(sv_same(p, v, mv, 0, SV_BLOCKS));
	CU_ASSERT(sv_same(p, s1, ms, 0, SV_BLOCKS));
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);
	/* Trimmed grains take writes again. */
	sv_write(p, v, mv, &r, 40, 8);
	sv_write(p, v, mv, &r, 3072 + 100, 20);
	CU_ASSERT(sv_same(p, v, mv, 0, SV_BLOCKS));

	/* After a flush a power cut keeps it all: recovery replays the ZERO and UNMAP records. */
	sv_unmap(p, v, mv, 512, 256);
	sv_unmap(p, v, mv, 3072, 1024);
	CU_ASSERT_EQUAL(mapped_extents(p, v), 1);
	CU_ASSERT_EQUAL(nvx_vol_flush(p), 0);
	nvx_pool_abandon(p);
	nvx_crashsim_crash(cs, 7, 0, 0);
	CU_ASSERT_EQUAL_FATAL(open1(&dev, NULL, &p, &rs), 0);
	CU_ASSERT(rs.journal_records > 0);
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);
	CU_ASSERT(sv_same(p, v, mv, 0, SV_BLOCKS));
	CU_ASSERT(sv_same(p, s1, ms, 0, SV_BLOCKS));
	CU_ASSERT_EQUAL(mapped_extents(p, v), 1);

	/* Thick: TRIM reads as zeroes but the extents stay reserved. */
	CU_ASSERT_EQUAL_FATAL(nvx_vol_create_ex(p, "thick", kimg, NVX_TIER_ANY, 1, &k), 0);
	sv_write(p, k, mk, &r, 0, 2 * NVX_EXTENT_BLOCKS);
	nvx_pool_get_stats(p, &st0);
	sv_unmap(p, k, mk, 0, NVX_EXTENT_BLOCKS);
	sv_unmap(p, k, mk, NVX_EXTENT_BLOCKS + 7, 100);
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.extents_used, st0.extents_used);
	CU_ASSERT_EQUAL(st.unmap_extents, st0.unmap_extents);
	CU_ASSERT_EQUAL(mapped_extents(p, k), 2);
	CU_ASSERT(sv_same(p, k, mk, 0, 2 * NVX_EXTENT_BLOCKS));

	/* A thin extent whose grains are all trimmed, piece by piece, goes back to the pool too. */
	sv_write(p, v, mv, &r, 1024, 64);
	CU_ASSERT_EQUAL(mapped_extents(p, v), 2);
	sv_unmap(p, v, mv, 1024, 32);
	sv_unmap(p, v, mv, 1024 + 32, 32);
	CU_ASSERT_EQUAL(mapped_extents(p, v), 1);

	/* Reopen: everything as it was. */
	CU_ASSERT_EQUAL(nvx_pool_close(p), 0);
	CU_ASSERT_EQUAL_FATAL(open1(&dev, NULL, &p, NULL), 0);
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);
	CU_ASSERT(sv_same(p, v, mv, 0, SV_BLOCKS));
	CU_ASSERT(sv_same(p, s1, ms, 0, SV_BLOCKS));
	CU_ASSERT(sv_same(p, k, mk, 0, 2 * NVX_EXTENT_BLOCKS));
	CU_ASSERT_EQUAL(nvx_pool_close(p), 0);
	nvx_crashsim_destroy(cs);
	free(mv);
	free(ms);
	free(mk);
	free(me);
}

static void
test_pool_bg_flatten(void)
{
	struct nvx_blkdev dev;
	struct nvx_crashsim *cs = new_pool_disk(&dev);
	size_t img = SV_BLOCKS * BS;
	uint8_t *mv = calloc(1, img);
	struct nvx_pool_stats st0, st;
	struct nvx_pool *p;
	struct nvx_rng r;
	uint64_t v, s1;
	uint32_t done, left;

	nvx_rng_seed(&r, 0xf1a7);
	CU_ASSERT_FATAL(mv != NULL);
	CU_ASSERT_EQUAL_FATAL(open1(&dev, NULL, &p, NULL), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_create(p, "vol", SV_BLOCKS * BS, &v), 0);
	sv_write(p, v, mv, &r, 0, (uint32_t)SV_BLOCKS);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_snapshot(p, v, "s1", &s1), 0);
	/* One small write per extent: four children, their parents shared with the snapshot. */
	for (uint64_t x = 0; x < 4; x++) {
		sv_write(p, v, mv, &r, x * NVX_EXTENT_BLOCKS + 5, 1);
	}
	CU_ASSERT_EQUAL(nvx_pool_flatten_pending(p), 0);
	CU_ASSERT_EQUAL(nvx_pool_flatten_step(p, 8, &done), 0);
	CU_ASSERT_EQUAL(done, 0);

	/* The snapshot goes: each parent is used by its child alone, worth flattening. */
	CU_ASSERT_EQUAL_FATAL(nvx_vol_delete(p, s1), 0);
	nvx_pool_get_stats(p, &st0);
	CU_ASSERT_EQUAL(st0.extents_used, 8);
	CU_ASSERT_EQUAL(st0.flatten_pending, 4);
	nvx_pool_batch_begin(p);
	CU_ASSERT_EQUAL(nvx_pool_flatten_step(p, 1, &done), -EINVAL);
	CU_ASSERT_EQUAL(nvx_pool_batch_end(p), 0);
	CU_ASSERT_EQUAL(nvx_pool_flatten_step(p, 1, &done), 0);
	CU_ASSERT_EQUAL(done, 1);
	CU_ASSERT_EQUAL(nvx_pool_flatten_pending(p), 3);
	CU_ASSERT(sv_same(p, v, mv, 0, SV_BLOCKS));

	/* A power cut without a flush: either state is fine, the data is the same. */
	nvx_pool_abandon(p);
	nvx_crashsim_crash(cs, 11, 50, 0);
	CU_ASSERT_EQUAL_FATAL(open1(&dev, NULL, &p, NULL), 0);
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);
	CU_ASSERT(sv_same(p, v, mv, 0, SV_BLOCKS));
	left = nvx_pool_flatten_pending(p);
	CU_ASSERT(left == 3 || left == 4);

	/* The rest; parents are freed. */
	CU_ASSERT_EQUAL(nvx_pool_flatten_step(p, 10, &done), 0);
	CU_ASSERT_EQUAL(done, left);
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.flatten_pending, 0);
	CU_ASSERT_EQUAL(st.bg_flattens, left);
	CU_ASSERT_EQUAL(st.extents_used, 4);
	CU_ASSERT(sv_same(p, v, mv, 0, SV_BLOCKS));
	CU_ASSERT_EQUAL(nvx_vol_flush(p), 0);
	nvx_pool_abandon(p);
	nvx_crashsim_crash(cs, 12, 0, 0);
	CU_ASSERT_EQUAL_FATAL(open1(&dev, NULL, &p, NULL), 0);
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);
	CU_ASSERT_EQUAL(nvx_pool_flatten_pending(p), 0);
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.extents_used, 4);
	CU_ASSERT(sv_same(p, v, mv, 0, SV_BLOCKS));
	CU_ASSERT_EQUAL(nvx_pool_close(p), 0);
	nvx_crashsim_destroy(cs);
	free(mv);
}

/* Open the degraded-test pool from the devices given (NULL entries skipped). */
static int
open_some(struct nvx_blkdev **d, int n, int allow, struct nvx_pool **p, struct nvx_recovery_stats *rs)
{
	struct nvx_pool_opts o = { .allow_missing = (uint8_t)allow };
	struct nvx_blkdev *devs[4];
	uint32_t k = 0;

	for (int i = 0; i < n; i++) {
		if (d[i]) {
			devs[k++] = d[i];
		}
	}
	return nvx_pool_open(devs, k, &o, p, rs);
}

static void
test_pool_degraded(void)
{
	/* NVMe Tier 0 (4 slabs), SSD and HDD (1 slab each). */
	static const uint64_t blocks[3] = { DISK_BLOCKS, 2ull * NVX_SLAB_BLOCKS + 1, 2ull * NVX_SLAB_BLOCKS + 1 };
	size_t img = 2ull * NVX_EXTENT_BLOCKS * BS;
	uint8_t *mf = calloc(1, img), *mc = calloc(1, img), *mw = calloc(1, img), *mn = calloc(1, img);
	struct nvx_crashsim *cs[3];
	struct nvx_blkdev dev[3], *d[3];
	struct nvx_disk_info di[4];
	struct nvx_recovery_stats rs;
	struct nvx_pool_stats st;
	struct nvx_pool *p;
	struct nvx_rng r;
	uint64_t fast, cold, warm, newv, snap;
	uint16_t hdd;
	uint64_t stale;
	uint32_t moved;
	uint8_t one[BS];

	nvx_rng_seed(&r, 0xde9a);
	CU_ASSERT_FATAL(mf && mc && mw && mn);
	for (int i = 0; i < 3; i++) {
		cs[i] = nvx_crashsim_create(blocks[i]);
		CU_ASSERT_PTR_NOT_NULL_FATAL(cs[i]);
		nvx_blkdev_from_crashsim(&dev[i], cs[i]);
		d[i] = &dev[i];
	}
	CU_ASSERT_EQUAL_FATAL(nvx_format(&dev[0], &g_fmt, NULL), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_pool_create(&dev[0]), 0);
	CU_ASSERT_EQUAL_FATAL(open1(&dev[0], NULL, &p, NULL), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_pool_add_disk(p, &dev[1], NVX_TIER_SSD, "ssd", NULL), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_pool_add_disk(p, &dev[2], NVX_TIER_HDD, "hdd", &hdd), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_create_tier(p, "fast", img, NVX_TIER_NVME, &fast), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_create_tier(p, "cold", img, NVX_TIER_HDD, &cold), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_create_tier(p, "warm", img, NVX_TIER_SSD, &warm), 0);
	sv_write(p, fast, mf, &r, 0, 2 * NVX_EXTENT_BLOCKS);
	sv_write(p, cold, mc, &r, 0, 2 * NVX_EXTENT_BLOCKS);
	sv_write(p, warm, mw, &r, 0, 2 * NVX_EXTENT_BLOCKS);
	CU_ASSERT_EQUAL(nvx_pool_checkpoint(p), 0);
	/* Written after the checkpoint, flushed, then a power cut: the HDD's CRCs must be rescanned. */
	sv_write(p, cold, mc, &r, 100, 300);
	sv_write(p, cold, mc, &r, NVX_EXTENT_BLOCKS + 3, 1);
	CU_ASSERT_EQUAL(nvx_vol_flush(p), 0);
	nvx_pool_abandon(p);
	for (int i = 0; i < 3; i++) {
		nvx_crashsim_crash(cs[i], 20 + (uint64_t)i, 0, 0);
	}

	/* Without the HDD: refused, unless a degraded open is asked for. */
	d[2] = NULL;
	CU_ASSERT_EQUAL(open_some(d, 3, 0, &p, &rs), -ENODEV);
	CU_ASSERT_EQUAL(rs.missing_disk_id, hdd);
	CU_ASSERT_EQUAL_FATAL(open_some(d, 3, 1, &p, &rs), 0);
	CU_ASSERT_EQUAL(rs.disks, 2);
	CU_ASSERT_EQUAL(rs.disks_missing, 1);
	CU_ASSERT_EQUAL(rs.missing_disk_id, hdd);
	CU_ASSERT(rs.grains_stale > 0);
	stale = rs.grains_stale;
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);
	CU_ASSERT_EQUAL(nvx_pool_list_disks(p, di, 4), 3);
	CU_ASSERT(di[2].missing && di[2].dev == NULL && !di[2].removed && di[2].data_extents == 2);
	CU_ASSERT(!di[1].missing && di[1].dev == &dev[1]);
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.disks, 2);
	CU_ASSERT_EQUAL(st.disks_missing, 1);

	/* Volumes elsewhere work; the HDD's volume fails cleanly, and the pool stays up. */
	CU_ASSERT(sv_same(p, fast, mf, 0, 2 * NVX_EXTENT_BLOCKS));
	CU_ASSERT(sv_same(p, warm, mw, 0, 2 * NVX_EXTENT_BLOCKS));
	CU_ASSERT_EQUAL(nvx_vol_read(p, cold, 0, 1, one), -EIO);
	memset(one, 0x5a, BS);
	CU_ASSERT_EQUAL(nvx_vol_write(p, cold, 0, 1, one, 0), -EIO);
	CU_ASSERT_EQUAL(nvx_vol_prepare_write(p, cold, NVX_EXTENT_BLOCKS, 1), -EIO);
	CU_ASSERT_EQUAL(nvx_vol_unmap(p, cold, 0, NVX_EXTENT_BLOCKS), -EIO);
	sv_write(p, fast, mf, &r, 77, 300);
	sv_write(p, warm, mw, &r, 2000, 40);
	sv_unmap(p, warm, mw, 0, NVX_EXTENT_BLOCKS);
	CU_ASSERT_EQUAL(nvx_vol_flush(p), 0);
	/* New extents never go to the missing disk, whatever the volume prefers. */
	CU_ASSERT_EQUAL_FATAL(nvx_vol_create_tier(p, "new", img, NVX_TIER_HDD, &newv), 0);
	sv_write(p, newv, mn, &r, 0, 2 * NVX_EXTENT_BLOCKS);
	CU_ASSERT(sv_same(p, newv, mn, 0, 2 * NVX_EXTENT_BLOCKS));
	CU_ASSERT_EQUAL(nvx_pool_list_disks(p, di, 4), 3);
	CU_ASSERT_EQUAL(di[2].extents_used, 2);
	/* Metadata operations work: a snapshot of the cold volume (unreadable too), then gone. */
	CU_ASSERT_EQUAL(nvx_vol_snapshot(p, cold, "cs", &snap), 0);
	CU_ASSERT_EQUAL(nvx_vol_read(p, snap, 0, 1, one), -EIO);
	CU_ASSERT_EQUAL(nvx_vol_delete(p, snap), 0);
	/* A missing disk cannot be drained (its data cannot be read). */
	CU_ASSERT_EQUAL(nvx_pool_drain_disk(p, hdd, 1), -ENODEV);
	CU_ASSERT_EQUAL(nvx_pool_drain_pending(p), 0);
	CU_ASSERT_EQUAL(nvx_pool_drain_step(p, 4, &moved), 0);
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);
	CU_ASSERT_EQUAL(nvx_pool_close(p), 0);

	/* Degraded again: the grains to rescan were carried by the checkpoints. */
	CU_ASSERT_EQUAL_FATAL(open_some(d, 3, 1, &p, &rs), 0);
	CU_ASSERT_EQUAL(rs.grains_stale, stale);
	CU_ASSERT_EQUAL(nvx_pool_close(p), 0);
	/* The Tier 0 disk is always needed: without it there is no metadata at all. */
	d[2] = &dev[2];
	d[0] = NULL;
	CU_ASSERT_EQUAL(open_some(d, 3, 1, &p, &rs), -EMEDIUMTYPE);

	/* Every member back: the carried grains are rescanned, the cold volume is whole again. */
	d[0] = &dev[0];
	CU_ASSERT_EQUAL_FATAL(open_some(d, 3, 0, &p, &rs), 0);
	CU_ASSERT_EQUAL(rs.disks, 3);
	CU_ASSERT_EQUAL(rs.disks_missing, 0);
	CU_ASSERT_EQUAL(rs.grains_stale, 0);
	CU_ASSERT(rs.grains_rescanned >= stale);
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);
	CU_ASSERT(sv_same(p, cold, mc, 0, 2 * NVX_EXTENT_BLOCKS));
	CU_ASSERT(sv_same(p, fast, mf, 0, 2 * NVX_EXTENT_BLOCKS));
	CU_ASSERT(sv_same(p, warm, mw, 0, 2 * NVX_EXTENT_BLOCKS));
	CU_ASSERT(sv_same(p, newv, mn, 0, 2 * NVX_EXTENT_BLOCKS));
	sv_write(p, cold, mc, &r, 5, 40);
	CU_ASSERT(sv_same(p, cold, mc, 0, 2 * NVX_EXTENT_BLOCKS));
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.disks_missing, 0);
	CU_ASSERT_EQUAL(nvx_pool_close(p), 0);
	for (int i = 0; i < 3; i++) {
		nvx_crashsim_destroy(cs[i]);
	}
	free(mf);
	free(mc);
	free(mw);
	free(mn);
}

/* A failed member returns -EIO, is persisted, and is replaced in its slot by a new disk. */
static void
test_pool_dead_disk(void)
{
	/* NVMe Tier 0 (4 slabs), SSD and HDD (1 slab each). */
	static const uint64_t blocks[4] = { DISK_BLOCKS, 2ull * NVX_SLAB_BLOCKS + 1, 2ull * NVX_SLAB_BLOCKS + 1,
					    2ull * NVX_SLAB_BLOCKS + 1 };
	size_t img = 2ull * NVX_EXTENT_BLOCKS * BS;
	uint8_t *hc = calloc(1, img), *nc = calloc(1, img), one[BS];
	struct nvx_crashsim *cs[4];
	struct nvx_blkdev dev[4], *d[3];
	struct nvx_disk_info di[4];
	struct nvx_recovery_stats rs;
	struct nvx_pool_stats st;
	struct nvx_pool *p;
	struct nvx_rng r;
	uint64_t cold, newv;
	uint16_t hdd;

	nvx_rng_seed(&r, 0xdead);
	CU_ASSERT_FATAL(hc && nc);
	for (int i = 0; i < 4; i++) {
		cs[i] = nvx_crashsim_create(blocks[i]);
		CU_ASSERT_PTR_NOT_NULL_FATAL(cs[i]);
		nvx_blkdev_from_crashsim(&dev[i], cs[i]);
	}
	CU_ASSERT_EQUAL_FATAL(nvx_format(&dev[0], &g_fmt, NULL), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_pool_create(&dev[0]), 0);
	CU_ASSERT_EQUAL_FATAL(open1(&dev[0], NULL, &p, NULL), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_pool_add_disk(p, &dev[1], NVX_TIER_SSD, "ssd", NULL), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_pool_add_disk(p, &dev[2], NVX_TIER_HDD, "hdd", &hdd), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_vol_create_tier(p, "cold", img, NVX_TIER_HDD, &cold), 0);
	sv_write(p, cold, hc, &r, 0, 2 * NVX_EXTENT_BLOCKS);
	CU_ASSERT_EQUAL(nvx_pool_checkpoint(p), 0);

	/* Marking failed is durable and does not lose the pool. */
	CU_ASSERT_EQUAL(nvx_pool_mark_disk_failed(p, hdd), 0);
	CU_ASSERT_EQUAL(nvx_pool_failure_dirty(p), 0);
	CU_ASSERT_EQUAL(nvx_pool_mark_disk_failed(p, hdd), 0);
	CU_ASSERT_EQUAL(nvx_pool_list_disks(p, di, 4), 3);
	CU_ASSERT(di[2].failed && !di[2].missing && di[2].dev == &dev[2]);
	CU_ASSERT_EQUAL(nvx_vol_read(p, cold, 0, 1, one), -EIO);
	memset(one, 0x33, BS);
	CU_ASSERT_EQUAL(nvx_vol_write(p, cold, 0, 1, one, 0), -EIO);
	CU_ASSERT_EQUAL(nvx_pool_drain_disk(p, hdd, 0), -ENODEV);
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.disks, 2);
	CU_ASSERT_EQUAL(st.disks_failed, 1);
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);
	CU_ASSERT_EQUAL(nvx_pool_close(p), 0);

	/* Reopen without the failed disk and without allow_missing: a persisted failure is
	 * already degraded, so the pool opens. */
	d[0] = &dev[0];
	d[1] = &dev[1];
	d[2] = NULL;
	CU_ASSERT_EQUAL_FATAL(open_some(d, 3, 0, &p, &rs), 0);
	CU_ASSERT_EQUAL(rs.disks, 2);
	CU_ASSERT_EQUAL(rs.disks_failed, 1);
	CU_ASSERT_EQUAL(nvx_pool_list_disks(p, di, 4), 3);
	CU_ASSERT(di[2].failed && di[2].dev == NULL);

	/* Replace it with an empty disk: same slot, same tier, same geometry. */
	CU_ASSERT_EQUAL(nvx_pool_replace_disk(p, hdd, &dev[3], "hdd-new"), 0);
	CU_ASSERT_EQUAL(nvx_pool_list_disks(p, di, 4), 3);
	CU_ASSERT(di[2].disk_id == hdd && !di[2].failed && !di[2].missing && !di[2].removed);
	CU_ASSERT(di[2].dev == &dev[3] && di[2].media_tier == NVX_TIER_HDD);
	CU_ASSERT(di[2].extents_total > 0);
	nvx_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.disks, 3);
	CU_ASSERT_EQUAL(st.disks_failed, 0);
	CU_ASSERT_EQUAL(nvx_pool_check(p), 0);
	/* A healthy disk cannot be replaced again. */
	CU_ASSERT_EQUAL(nvx_pool_replace_disk(p, hdd, &dev[2], "old"), -EINVAL);

	/* New data on the replaced disk works and survives a reopen. */
	CU_ASSERT_EQUAL_FATAL(nvx_vol_create_tier(p, "fresh", img, NVX_TIER_HDD, &newv), 0);
	sv_write(p, newv, nc, &r, 0, 2 * NVX_EXTENT_BLOCKS);
	CU_ASSERT(sv_same(p, newv, nc, 0, 2 * NVX_EXTENT_BLOCKS));
	CU_ASSERT_EQUAL(nvx_pool_close(p), 0);

	d[2] = &dev[3];
	CU_ASSERT_EQUAL_FATAL(open_some(d, 3, 0, &p, &rs), 0);
	CU_ASSERT_EQUAL(rs.disks, 3);
	CU_ASSERT_EQUAL(rs.disks_failed, 0);
	CU_ASSERT(sv_same(p, newv, nc, 0, 2 * NVX_EXTENT_BLOCKS));
	CU_ASSERT_EQUAL(nvx_pool_close(p), 0);
	for (int i = 0; i < 4; i++) {
		nvx_crashsim_destroy(cs[i]);
	}
	free(hc);
	free(nc);
}

/* ================================================================ pool: crash torture */
struct vread {
	struct nvx_pool *p;
	uint64_t vol;
	uint32_t *shadow;     /* CRC of what the volume holds now, as far as the test knows */
	uint64_t eio;
};

static int
vread_fn(void *ctx, uint64_t lba, void *buf)
{
	struct vread *v = ctx;
	int rc = nvx_vol_read(v->p, v->vol, lba, 1, buf);

	if (rc == -EIO) {
		/* Count as a violation: a CRC failure after recovery means lost data. */
		v->eio++;
		memset(buf, 0xee, BS);
		rc = 0;
	}
	if (rc == 0) {
		v->shadow[lba] = nvx_crc32c_block(buf);
	}
	return rc;
}

struct tvol {
	char name[8];
	uint64_t blocks, id;
	uint8_t tier;
	struct nvx_ackcheck *ac;
	uint32_t *shadow;
};

struct crash_result {
	uint64_t cycles, ops, writes, flushes, checkpoints, reads_checked, read_mismatch;
	uint64_t violations, eio, grains_rescanned, records_replayed, recreates, batches;
	uint64_t recovery_ms_max;
	uint64_t snapshots, snap_deletes, clones, restores, snap_blocks_checked, snap_mismatch;
	uint64_t damaged, ckpt_from_mirror, journal_from_mirror, meta_fallbacks;
	uint64_t drains, undrains, moves, removes, readds;
	uint64_t unmaps, bg_flattens;
	struct nvx_pool_stats st;  /* copy-on-write counters, summed over every power cycle */
};

/* Snapshot under test: its content is frozen (CRC per block) when it is taken. */
#define NTS 3
struct tsnap {
	int used;
	char name[8];
	uint64_t id;
	uint32_t *crc;
};

/* Blocks of snapshot s that differ from its frozen content (CRC errors count too). */
static uint64_t
snap_check(struct nvx_pool *p, struct tsnap *s, uint64_t blocks, struct nvx_rng *r, uint64_t nsample,
	   uint64_t *checked)
{
	uint8_t *buf = aligned_alloc(BS, BS);
	uint64_t bad = 0;

	for (uint64_t i = 0; i < (nsample ? nsample : blocks); i++) {
		uint64_t lba = nsample ? nvx_rng_next(r) % blocks : i;

		if (nvx_vol_read(p, s->id, lba, 1, buf) != 0 || nvx_crc32c_block(buf) != s->crc[lba]) {
			bad++;
		}
		(*checked)++;
	}
	free(buf);
	return bad;
}

#define NTV 3
/* 3 x 80 MB = 60 of the pool's 64 extents: recreated volumes reuse freed extents that still hold old data. */
#define TV_BLOCKS (80ull * MB_BLOCKS)

/*
 * Test pool on 1 disk (4 slabs) or 3 disks: NVMe Tier 0 (2 slabs) + SSD (1 slab) +
 * HDD (1 slab), 64 extents either way. All disks lose power together; each drops its
 * own unflushed writes.
 */
struct tpool {
	int nd;
	struct nvx_crashsim *cs[3];
	struct nvx_blkdev dev[3];
};

static void
tpool_make(struct tpool *t, int nd, int mirror)
{
	static const uint64_t blocks[3] = { 3ull * NVX_SLAB_BLOCKS + 1, 2ull * NVX_SLAB_BLOCKS + 1,
					    2ull * NVX_SLAB_BLOCKS + 1 };
	struct nvx_pool *p;

	memset(t, 0, sizeof(*t));
	t->nd = nd;
	if (nd == 1) {
		t->cs[0] = new_pool_disk(&t->dev[0]);
		return;
	}
	for (int i = 0; i < nd; i++) {
		t->cs[i] = nvx_crashsim_create(blocks[i]);
		CU_ASSERT_PTR_NOT_NULL_FATAL(t->cs[i]);
		nvx_blkdev_from_crashsim(&t->dev[i], t->cs[i]);
	}
	CU_ASSERT_EQUAL_FATAL(nvx_format(&t->dev[0], &g_fmt, NULL), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_pool_create(&t->dev[0]), 0);
	CU_ASSERT_EQUAL_FATAL(open1(&t->dev[0], NULL, &p, NULL), 0);
	if (mirror) {
		/* The SSD also carries the second copy of the journal and checkpoints. */
		CU_ASSERT_EQUAL_FATAL(nvx_pool_add_mirror(p, &t->dev[1], NVX_TIER_SSD, "ssd", NULL), 0);
	} else {
		CU_ASSERT_EQUAL_FATAL(nvx_pool_add_disk(p, &t->dev[1], NVX_TIER_SSD, "ssd", NULL), 0);
	}
	CU_ASSERT_EQUAL_FATAL(nvx_pool_add_disk(p, &t->dev[2], NVX_TIER_HDD, "hdd", NULL), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_pool_close(p), 0);
}

/*
 * Damage one metadata copy after a power cut: 1-4 random blocks of the journal ring or
 * the metadata area (a quarter of them on a checkpoint header) of the primary (dev 0) or
 * the mirror (dev 1), written with garbage and flushed. Recovery must use the other copy.
 */
static void
tpool_damage(struct tpool *t, struct nvx_rng *r)
{
	struct nvx_blkdev *dev = &t->dev[nvx_rng_next(r) % 2];
	uint8_t *junk = aligned_alloc(BS, BS);
	nvx_superblock_t sb;
	struct nvx_layout l;
	int n = 1 + (int)(nvx_rng_next(r) % 4);

	CU_ASSERT_PTR_NOT_NULL_FATAL(junk);
	CU_ASSERT_EQUAL_FATAL(nvx_mount(dev, &sb, NULL), 0);
	nvx_sb_to_layout(&sb, &l);
	for (int i = 0; i < n; i++) {
		unsigned what = (unsigned)(nvx_rng_next(r) % 4);
		uint64_t lba = what == 0 ? l.meta_start + nvx_rng_next(r) % 2
			     : what == 1 ? l.meta_start + nvx_rng_next(r) % l.meta_blocks
					 : l.journal_start + nvx_rng_next(r) % l.journal_blocks;

		fill_random(r, junk, BS);
		CU_ASSERT_EQUAL_FATAL(dev->write(dev->ctx, lba, 1, junk), 0);
	}
	CU_ASSERT_EQUAL_FATAL(dev->flush(dev->ctx), 0);
	free(junk);
}

/* Open with the members in a random order. */
static int
tpool_open(struct tpool *t, struct nvx_rng *r, const struct nvx_pool_opts *o, struct nvx_pool **p,
	   struct nvx_recovery_stats *rs)
{
	struct nvx_blkdev *devs[3];

	for (int i = 0; i < t->nd; i++) {
		devs[i] = &t->dev[i];
	}
	for (int i = t->nd - 1; i > 0; i--) {
		int k = (int)(nvx_rng_next(r) % (uint64_t)(i + 1));
		struct nvx_blkdev *x = devs[i];

		devs[i] = devs[k];
		devs[k] = x;
	}
	return nvx_pool_open(devs, (uint32_t)t->nd, o, p, rs);
}

static void
tpool_crash(struct tpool *t, struct nvx_rng *r, unsigned flags)
{
	for (int i = 0; i < t->nd; i++) {
		nvx_crashsim_crash(t->cs[i], nvx_rng_next(r), (unsigned)(nvx_rng_next(r) % 101), flags);
	}
}

static void
tpool_destroy(struct tpool *t)
{
	for (int i = 0; i < t->nd; i++) {
		nvx_crashsim_destroy(t->cs[i]);
	}
}

static void
tvol_reset(struct tvol *t)
{
	uint8_t zero[BS] = { 0 };
	uint32_t zc = nvx_crc32c_block(zero);

	nvx_ackcheck_destroy(t->ac);
	t->ac = nvx_ackcheck_create(t->blocks);
	CU_ASSERT_PTR_NOT_NULL_FATAL(t->ac);
	for (uint64_t b = 0; b < t->blocks; b++) {
		t->shadow[b] = zc;
	}
}

/*
 * snaps: volumes of 3 extents (so snapshots, children and parents fit in 64 extents),
 * and the delete+recreate slot also takes snapshots, deletes them, and replaces a
 * volume with a clone of a snapshot. Snapshots are checked for exact content.
 */
#define TORT_SNAPS  1  /* snapshots, clones and restores */
#define TORT_MIRROR 2  /* metadata mirror on the SSD, one copy damaged after every power cut */
#define TORT_DRAIN  4  /* drain data disks (any tier), cancel, remove drained ones, re-add them */
#define TORT_TRIM   8  /* TRIM (blocks, grains, whole extents) and background flattening */

/*
 * Drain mode: start, advance or cancel a drain of a data disk, remove a drained one
 * (*out = its device, now not a member), or re-add that device as a new member.
 */
static void
tdrain_op(struct nvx_pool *p, struct tpool *tp, struct nvx_rng *r, struct crash_result *res, int *out)
{
	struct nvx_disk_info di[NVX_POOL_MAX_DISKS];
	int n = nvx_pool_list_disks(p, di, NVX_POOL_MAX_DISKS), dr = -1, rc;
	unsigned what = (unsigned)(nvx_rng_next(r) % 8);
	uint32_t moved;

	for (int i = 1; i < n; i++) {
		if (di[i].draining) {
			dr = i;
		}
	}
	if (*out >= 0 && what == 7) {
		if (n < (int)NVX_POOL_MAX_DISKS) {
			CU_ASSERT_EQUAL_FATAL(nvx_pool_add_disk(p, &tp->dev[*out], *out == 1 ? NVX_TIER_SSD : NVX_TIER_HDD,
								"again", NULL), 0);
			*out = -1;
			res->readds++;
		}
	} else if (dr < 0 && what < 2) {
		int i = 1 + (int)(nvx_rng_next(r) % (uint64_t)(n - 1));

		if (!di[i].removed) {
			rc = nvx_pool_drain_disk(p, di[i].disk_id, 1);
			CU_ASSERT_FATAL(rc == 0 || rc == -ENOSPC);
			res->drains += rc == 0;
		}
	} else if (dr >= 0 && what < 6) {
		rc = nvx_pool_drain_step(p, 1 + (uint32_t)(nvx_rng_next(r) % 4), &moved);
		CU_ASSERT_FATAL(rc == 0 || rc == -ENOSPC);
		res->moves += moved;
	} else if (dr >= 0 && what == 6 && di[dr].data_extents == 0 && *out < 0) {
		int x = 0;

		for (int k = 1; k < tp->nd; k++) {
			x = di[dr].dev == &tp->dev[k] ? k : x;
		}
		CU_ASSERT_FATAL(x > 0);
		CU_ASSERT_EQUAL_FATAL(nvx_pool_remove_disk(p, di[dr].disk_id), 0);
		*out = x;
		res->removes++;
	} else if (dr >= 0 && what == 7) {
		CU_ASSERT_EQUAL_FATAL(nvx_pool_undrain_disk(p, di[dr].disk_id), 0);
		res->undrains++;
	}
}

static void
run_crash_cycles(int ndisks, uint64_t cycles, uint64_t seed, unsigned crash_flags, int mode,
		 struct crash_result *res)
{
	int snaps = mode & TORT_SNAPS, mirror = mode & TORT_MIRROR, drain = mode & TORT_DRAIN, out = -1;
	int trim = mode & TORT_TRIM;
	uint8_t *zbuf = calloc(2 * NVX_EXTENT_BLOCKS, BS);
	struct tpool tp;
	/*
	 * A small carry limit: checkpoints both carry dirty grains and drop some. A small
	 * whole-extent mark budget: epochs use both kinds of DIRTY record.
	 */
	struct nvx_pool_opts o = { .ckpt_journal_blocks = 24, .carry_max_grains = 40, .dirty_extent_max = 3 };
	struct tvol tv[NTV];
	struct tsnap ts[NTS];
	uint8_t *w = aligned_alloc(BS, 256 * BS), *rd = aligned_alloc(BS, 256 * BS);
	struct nvx_recovery_stats rs;
	struct nvx_pool *p;
	struct nvx_rng r;

	memset(res, 0, sizeof(*res));
	memset(tv, 0, sizeof(tv));
	memset(ts, 0, sizeof(ts));
	nvx_rng_seed(&r, seed);
	tpool_make(&tp, ndisks, mirror);
	CU_ASSERT_EQUAL_FATAL(tpool_open(&tp, &r, &o, &p, NULL), 0);
	for (int i = 0; i < NTV; i++) {
		snprintf(tv[i].name, sizeof(tv[i].name), "v%d", i);
		tv[i].blocks = snaps ? 3ull * NVX_EXTENT_BLOCKS : TV_BLOCKS;
		/* Multi-disk: v1 prefers HDD (20 extents > the HDD's 16: placement falls back). */
		tv[i].tier = (ndisks > 1 && i == 1) ? NVX_TIER_HDD : NVX_TIER_ANY;
		tv[i].shadow = calloc(tv[i].blocks, sizeof(uint32_t));
		CU_ASSERT_PTR_NOT_NULL_FATAL(tv[i].shadow);
		tvol_reset(&tv[i]);
		CU_ASSERT_EQUAL_FATAL(nvx_vol_create_tier(p, tv[i].name, tv[i].blocks * BS, tv[i].tier, &tv[i].id), 0);
	}

	for (uint64_t c = 0; c < cycles; c++) {
		int nops = 1 + (int)(nvx_rng_next(&r) % 40);
		/* Half the cycles use server-style group commit, as the bdev_nvxvol worker does. */
		int batch = (int)(nvx_rng_next(&r) % 2);

		if (batch) {
			nvx_pool_batch_begin(p);
			res->batches++;
		}
		for (int op = 0; op < nops; op++) {
			unsigned k = (unsigned)(nvx_rng_next(&r) % 100);
			struct tvol *t = &tv[nvx_rng_next(&r) % NTV];

			res->ops++;
			if (drain && !batch && nvx_rng_next(&r) % 6 == 0) {
				tdrain_op(p, &tp, &r, res, &out);
				continue;
			}
			if (trim && nvx_rng_next(&r) % 6 == 0) {
				/* TRIM a few blocks, whole grains or whole extents: like a write of zeroes. */
				unsigned what = (unsigned)(nvx_rng_next(&r) % 3);
				uint32_t n = what == 0 ? 1 + (uint32_t)(nvx_rng_next(&r) % 40)
					   : what == 1 ? NVX_GRAIN_BLOCKS * (1 + (uint32_t)(nvx_rng_next(&r) % 32))
						       : NVX_EXTENT_BLOCKS * (1 + (uint32_t)(nvx_rng_next(&r) % 2));
				uint64_t lba = nvx_rng_next(&r) % (t->blocks - n + 1);
				uint32_t zc = nvx_crc32c_block(zbuf);

				if (what) {
					lba &= ~(uint64_t)((what == 1 ? NVX_GRAIN_BLOCKS : NVX_EXTENT_BLOCKS) - 1);
				}
				CU_ASSERT_EQUAL_FATAL(nvx_vol_unmap(p, t->id, lba, n), 0);
				CU_ASSERT_EQUAL_FATAL(nvx_ackcheck_on_write_ack(t->ac, lba, n, zbuf, 0), 0);
				for (uint32_t b = 0; b < n; b++) {
					t->shadow[lba + b] = zc;
				}
				res->unmaps++;
				continue;
			}
			if (trim && !batch && nvx_rng_next(&r) % 12 == 0) {
				uint32_t done;

				CU_ASSERT_EQUAL_FATAL(nvx_pool_flatten_step(p, 1 + (uint32_t)(nvx_rng_next(&r) % 3), &done), 0);
				res->bg_flattens += done;
				continue;
			}
			if (batch && nvx_rng_next(&r) % 8 == 0) {
				/* Batch boundary: OWN records of the batch's first writes go to the journal. */
				CU_ASSERT_EQUAL_FATAL(nvx_pool_batch_end(p), 0);
				nvx_pool_batch_begin(p);
			}
			if (k < 72 || k >= 97) {
				/* Write: mostly small and unaligned, some large; 5% FUA. */
				uint32_t n = k >= 97 ? 64 + (uint32_t)(nvx_rng_next(&r) % 193)
						     : 1 + (uint32_t)(nvx_rng_next(&r) % 40);
				uint64_t lba = nvx_rng_next(&r) % (t->blocks - n + 1);
				unsigned fl = nvx_rng_next(&r) % 20 == 0 ? NVX_IO_FUA : 0;

				if (nvx_rng_next(&r) % 4 == 0) {
					lba &= ~(uint64_t)(NVX_GRAIN_BLOCKS - 1);
				}
				fill_random(&r, w, (size_t)n * BS);
				if (batch) {
					CU_ASSERT_EQUAL_FATAL(nvx_vol_prepare_write(p, t->id, lba, n), 0);
					if (nvx_rng_next(&r) % 2) {
						CU_ASSERT_EQUAL_FATAL(nvx_pool_sync_marks(p), 0);
					}
				}
				CU_ASSERT_EQUAL_FATAL(nvx_vol_write(p, t->id, lba, n, w, fl), 0);
				CU_ASSERT_EQUAL_FATAL(nvx_ackcheck_on_write_ack(t->ac, lba, n, w, fl != 0), 0);
				for (uint32_t b = 0; b < n; b++) {
					t->shadow[lba + b] = nvx_crc32c_block(w + (size_t)b * BS);
				}
				res->writes++;
			} else if (k < 82) {
				CU_ASSERT_EQUAL_FATAL(nvx_vol_flush(p), 0);
				for (int i = 0; i < NTV; i++) {
					nvx_ackcheck_on_flush_ack(tv[i].ac);
				}
				res->flushes++;
			} else if (k < 85) {
				CU_ASSERT_EQUAL_FATAL(nvx_pool_checkpoint(p), 0);
				/* A checkpoint flushes: everything acknowledged so far must survive. */
				for (int i = 0; i < NTV; i++) {
					nvx_ackcheck_on_flush_ack(tv[i].ac);
				}
				res->checkpoints++;
			} else if (k < 93 && snaps && nvx_rng_next(&r) % 3 == 0) {
				/* Snapshots read their frozen content while volumes change around them. */
				struct tsnap *s = &ts[nvx_rng_next(&r) % NTS];

				if (s->used) {
					res->snap_mismatch += snap_check(p, s, t->blocks, &r, 16, &res->reads_checked);
				}
			} else if (k < 93) {
				/* Read-your-writes while running. */
				uint32_t n = 1 + (uint32_t)(nvx_rng_next(&r) % 64);
				uint64_t lba = nvx_rng_next(&r) % (t->blocks - n + 1);

				CU_ASSERT_EQUAL_FATAL(nvx_vol_read(p, t->id, lba, n, rd), 0);
				for (uint32_t b = 0; b < n; b++) {
					if (nvx_crc32c_block(rd + (size_t)b * BS) != t->shadow[lba + b]) {
						res->read_mismatch++;
					}
				}
				res->reads_checked += n;
			} else if (k < 95 && snaps && nvx_rng_next(&r) % 4 != 0) {
				/*
				 * Snapshot, delete a snapshot, replace t by a clone, or roll t back to
				 * a snapshot (of any volume: all have the same size). All checkpoint.
				 */
				struct tsnap *s = &ts[nvx_rng_next(&r) % NTS];
				unsigned what = (unsigned)(nvx_rng_next(&r) % 4);
				int done = 1;

				if (!s->used && what < 2) {
					s->used = 1;
					snprintf(s->name, sizeof(s->name), "s%d", (int)(s - ts));
					CU_ASSERT_EQUAL_FATAL(nvx_vol_snapshot(p, t->id, s->name, &s->id), 0);
					s->crc = malloc(t->blocks * sizeof(uint32_t));
					CU_ASSERT_PTR_NOT_NULL_FATAL(s->crc);
					memcpy(s->crc, t->shadow, t->blocks * sizeof(uint32_t));
					res->snapshots++;
				} else if (s->used && what == 0) {
					CU_ASSERT_EQUAL_FATAL(nvx_vol_delete(p, s->id), 0);
					free(s->crc);
					memset(s, 0, sizeof(*s));
					res->snap_deletes++;
				} else if (s->used && what == 3) {
					CU_ASSERT_EQUAL_FATAL(nvx_vol_restore(p, t->id, s->id), 0);
					tvol_reset(t);
					for (uint64_t b = 0; b < t->blocks; b++) {
						t->shadow[b] = s->crc[b];
						nvx_ackcheck_set_durable(t->ac, b, s->crc[b]);
					}
					res->restores++;
				} else if (s->used) {
					CU_ASSERT_EQUAL_FATAL(nvx_vol_delete(p, t->id), 0);
					CU_ASSERT_EQUAL_FATAL(nvx_vol_clone(p, s->id, t->name, &t->id), 0);
					tvol_reset(t);
					for (uint64_t b = 0; b < t->blocks; b++) {
						t->shadow[b] = s->crc[b];
						nvx_ackcheck_set_durable(t->ac, b, s->crc[b]);
					}
					res->clones++;
				} else {
					done = 0; /* nothing to clone: no checkpoint either */
				}
				for (int i = 0; i < NTV && done; i++) {
					nvx_ackcheck_on_flush_ack(tv[i].ac);
				}
			} else if (k < 95) {
				/*
				 * Delete and recreate: the new volume must read all zeroes even though it
				 * gets extents whose blocks still hold the old volume's data. Both steps
				 * checkpoint, so the new, empty volume is the durable baseline.
				 */
				CU_ASSERT_EQUAL_FATAL(nvx_vol_delete(p, t->id), 0);
				CU_ASSERT_EQUAL_FATAL(nvx_vol_create_tier(p, t->name, t->blocks * BS, t->tier, &t->id), 0);
				tvol_reset(t);
				for (int i = 0; i < NTV; i++) {
					nvx_ackcheck_on_flush_ack(tv[i].ac);
				}
				res->recreates++;
			} else {
				/* Fill a whole extent of one volume so recreated volumes reach full allocation. */
				uint64_t lext = nvx_rng_next(&r) % (t->blocks / NVX_EXTENT_BLOCKS);

				fill_random(&r, w, 256 * BS);
				CU_ASSERT_EQUAL_FATAL(nvx_vol_write(p, t->id, lext * NVX_EXTENT_BLOCKS + 512, 256, w, 0), 0);
				CU_ASSERT_EQUAL_FATAL(nvx_ackcheck_on_write_ack(t->ac, lext * NVX_EXTENT_BLOCKS + 512, 256, w, 0), 0);
				for (uint32_t b = 0; b < 256; b++) {
					t->shadow[lext * NVX_EXTENT_BLOCKS + 512 + b] = nvx_crc32c_block(w + (size_t)b * BS);
				}
				res->writes++;
			}
		}

		/* Sometimes the power fails in the middle of a batch. */
		if (batch && nvx_rng_next(&r) % 2) {
			CU_ASSERT_EQUAL_FATAL(nvx_pool_batch_end(p), 0);
		}
		/* Power cut: each pending 4 KB unit survives or not, in any combination. */
		{
			struct nvx_pool_stats st;

			nvx_pool_get_stats(p, &st);
			res->st.cow_extents += st.cow_extents;
			res->st.cow_grain_copies += st.cow_grain_copies;
			res->st.flattens += st.flattens;
			res->st.flatten_grains += st.flatten_grains;
		}
		nvx_pool_abandon(p);
		tpool_crash(&tp, &r, crash_flags);
		if (mirror) {
			tpool_damage(&tp, &r);
			res->damaged++;
		}
		if (tpool_open(&tp, &r, &o, &p, &rs) != 0 || rs.disks != (uint32_t)ndisks - (out >= 0)) {
			CU_FAIL_FATAL("pool failed to recover");
		}
		if (mirror) {
			CU_ASSERT_EQUAL_FATAL(rs.meta_copies, 2);
			res->ckpt_from_mirror += rs.checkpoint_disk_id != g_fmt.disk_id;
			res->journal_from_mirror += rs.journal_disk_id != g_fmt.disk_id;
			res->meta_fallbacks += rs.meta_fallbacks;
		}
		CU_ASSERT_EQUAL_FATAL(nvx_pool_check(p), 0);
		res->grains_rescanned += rs.grains_rescanned;
		res->records_replayed += rs.journal_records;
		if (rs.ms > res->recovery_ms_max) {
			res->recovery_ms_max = rs.ms;
		}
		for (int i = 0; i < NTV; i++) {
			struct nvx_ackcheck_report rep;
			struct vread vr = { .p = p, .shadow = tv[i].shadow };

			CU_ASSERT_EQUAL_FATAL(nvx_vol_find(p, tv[i].name, &tv[i].id), 0);
			vr.vol = tv[i].id;
			nvx_ackcheck_verify(tv[i].ac, c % 500 == 499, vread_fn, &vr, &rep);
			res->violations += rep.violations;
			res->eio += vr.eio;
			if ((rep.violations || vr.eio) && crash_flags == 0 && res->violations + res->eio < 20) {
				fprintf(stderr, "\n    cycle %lu vol %s: %lu violations (first lba %lu), %lu EIO\n",
					(unsigned long)c, tv[i].name, (unsigned long)rep.violations,
					(unsigned long)rep.first_bad_lba, (unsigned long)vr.eio);
			}
		}
		for (int i = 0; i < NTS; i++) {
			if (ts[i].used) {
				CU_ASSERT_EQUAL_FATAL(nvx_vol_find(p, ts[i].name, &ts[i].id), 0);
				res->snap_mismatch += snap_check(p, &ts[i], tv[0].blocks, &r, c % 500 == 499 ? 0 : 64,
								 &res->snap_blocks_checked);
			}
		}
		res->cycles++;
	}
	nvx_pool_close(p);
	for (int i = 0; i < NTS; i++) {
		free(ts[i].crc);
	}
	for (int i = 0; i < NTV; i++) {
		nvx_ackcheck_destroy(tv[i].ac);
		free(tv[i].shadow);
	}
	free(w);
	free(rd);
	free(zbuf);
	tpool_destroy(&tp);
}

static void
crash_torture(int ndisks, uint64_t seed, int mode)
{
	int snaps = mode & TORT_SNAPS;
	const char *env = getenv("NVX_POOL_CRASH_CYCLES");
	uint64_t cycles = env ? strtoull(env, NULL, 10) : 10000;
	struct crash_result res;
	time_t t0 = time(NULL);

	run_crash_cycles(ndisks, cycles, seed, 0, mode, &res);
	printf("\n    %d disk%s, %lu power cuts, %lu ops (%lu writes, %lu flushes, %lu checkpoints, %lu volume delete+recreate)"
	       "\n    %lu cycles in group-commit batches"
	       "\n    recovery: %lu journal records replayed, %lu grains rescanned, slowest %lu ms"
	       "\n    reads checked while running: %lu blocks, %lu mismatches"
	       "\n    after recovery: %lu violations, %lu CRC errors  (%ld s) ",
	       ndisks, ndisks > 1 ? "s" : "", (unsigned long)res.cycles, (unsigned long)res.ops, (unsigned long)res.writes,
	       (unsigned long)res.flushes, (unsigned long)res.checkpoints, (unsigned long)res.recreates, (unsigned long)res.batches, (unsigned long)res.records_replayed,
	       (unsigned long)res.grains_rescanned, (unsigned long)res.recovery_ms_max,
	       (unsigned long)res.reads_checked, (unsigned long)res.read_mismatch, (unsigned long)res.violations,
	       (unsigned long)res.eio, (long)(time(NULL) - t0));
	if (snaps) {
		printf("\n    snapshots: %lu taken, %lu deleted, %lu clones, %lu restores; %lu snapshot blocks checked, %lu mismatches"
		       "\n    copy-on-write: %lu child extents, %lu grains merged, %lu flattens (%lu grains copied) ",
		       (unsigned long)res.snapshots, (unsigned long)res.snap_deletes, (unsigned long)res.clones,
		       (unsigned long)res.restores, (unsigned long)res.snap_blocks_checked, (unsigned long)res.snap_mismatch,
		       (unsigned long)res.st.cow_extents, (unsigned long)res.st.cow_grain_copies,
		       (unsigned long)res.st.flattens, (unsigned long)res.st.flatten_grains);
		CU_ASSERT(res.snapshots > 0 && res.clones > 0 && res.restores > 0 && res.st.cow_extents > 0 && res.st.flattens > 0);
	}
	if (mode & TORT_MIRROR) {
		printf("\n    metadata mirror: one copy damaged after each of %lu power cuts; recovery took the checkpoint"
		       "\n    from the mirror %lu times (%lu damaged images skipped), the journal from the mirror %lu times ",
		       (unsigned long)res.damaged, (unsigned long)res.ckpt_from_mirror, (unsigned long)res.meta_fallbacks,
		       (unsigned long)res.journal_from_mirror);
		CU_ASSERT(res.ckpt_from_mirror > 0 && res.journal_from_mirror > 0 && res.meta_fallbacks > 0);
	}
	if (mode & TORT_DRAIN) {
		printf("\n    drain: %lu drains started, %lu extents moved, %lu cancelled, %lu disks removed, %lu re-added ",
		       (unsigned long)res.drains, (unsigned long)res.moves, (unsigned long)res.undrains,
		       (unsigned long)res.removes, (unsigned long)res.readds);
		CU_ASSERT(res.drains > 0 && res.moves > 0 && res.undrains > 0 && res.removes > 0 && res.readds > 0);
	}
	if (mode & TORT_TRIM) {
		printf("\n    trim: %lu TRIMs; %lu background flattens ", (unsigned long)res.unmaps,
		       (unsigned long)res.bg_flattens);
		CU_ASSERT(res.unmaps > 0 && res.bg_flattens > 0);
	}
	CU_ASSERT_EQUAL(res.cycles, cycles);
	CU_ASSERT_EQUAL(res.snap_mismatch, 0);
	CU_ASSERT_EQUAL(res.read_mismatch, 0);
	CU_ASSERT_EQUAL(res.violations, 0);
	CU_ASSERT_EQUAL(res.eio, 0);
}

static void
test_pool_crash_torture(void)
{
	crash_torture(1, 0x5d5c0ffee, 0);
}

static void
test_pool_crash_torture_multidisk(void)
{
	crash_torture(3, 0x3d15c5, 0);
}

/* The oracle must be able to fail: drives that tear 4 KB writes break the 3.5 assumption. */
static void
test_pool_crash_torture_snapshots(void)
{
	crash_torture(3, 0x5ea9c10e, TORT_SNAPS);
}

static void
test_pool_crash_torture_mirror(void)
{
	crash_torture(3, 0x3e7a0c0b, TORT_SNAPS | TORT_MIRROR);
}

static void
test_pool_crash_torture_drain(void)
{
	crash_torture(3, 0xd7a1e5, TORT_SNAPS | TORT_DRAIN);
}

static void
test_pool_crash_torture_trim(void)
{
	crash_torture(3, 0x7213f1a7, TORT_SNAPS | TORT_TRIM);
}

static void
test_pool_crash_detects_tearing(void)
{
	struct crash_result res;

	run_crash_cycles(1, 300, 0x7ea5, NVX_CS_CRASH_TEAR_SECTORS, 0, &res);
	printf("\n    tear mode: %lu violations + %lu CRC errors in %lu cycles (expected > 0) ",
	       (unsigned long)res.violations, (unsigned long)res.eio, (unsigned long)res.cycles);
	CU_ASSERT(res.violations + res.eio > 0);
}

int
main(void)
{
	CU_pSuite s;
	unsigned failed;

	if (CU_initialize_registry() != CUE_SUCCESS) {
		return 1;
	}
	s = CU_add_suite("pool", NULL, NULL);
	CU_add_test(s, "B+ tree: random ops, save/load, corruption", test_bptree_random);
	CU_add_test(s, "journal: group commit, replay prefix, ring full", test_journal);
	CU_add_test(s, "ETT: alloc, deferred free", test_ett);
	CU_add_test(s, "pool: volumes, thin reads, reopen, delete", test_pool_basic);
	CU_add_test(s, "pool: thick volumes reserve every extent", test_pool_thick);
	CU_add_test(s, "pool: ENOSPC, CRC error on corruption", test_pool_enospc_and_crc);
	CU_add_test(s, "pool: journal wrap, many checkpoints", test_pool_journal_wrap);
	CU_add_test(s, "pool: multi-disk add, placement, tiers, member matching", test_pool_multidisk);
	CU_add_test(s, "pool: snapshots, clones, copy-on-write, flattening", test_pool_snapshots);
	CU_add_test(s, "pool: restore a volume or clone to a snapshot", test_pool_restore);
	CU_add_test(s, "pool: online grow of thin, thick and cloned volumes", test_pool_grow);
	CU_add_test(s, "pool: planned reads run in any order", test_pool_read_plan);
	CU_add_test(s, "pool: fresh grains zero-filled, reused space reads zero", test_pool_zero_fill);
	CU_add_test(s, "pool: whole-extent DIRTY marks, budget, recovery rescan", test_pool_dirty_extent);
	CU_add_test(s, "pool: metadata mirror survives a damaged copy", test_pool_mirror);
	CU_add_test(s, "pool: drain, remove and re-add disks under snapshots and clones", test_pool_drain);
	CU_add_test(s, "pool: TRIM of blocks, grains and extents; snapshots kept; replay", test_pool_trim);
	CU_add_test(s, "pool: background flattening frees parents after a snapshot delete", test_pool_bg_flatten);
	CU_add_test(s, "pool: degraded open without a data disk, then whole again", test_pool_degraded);
	CU_add_test(s, "pool: failed disk is isolated and replaced in its slot", test_pool_dead_disk);
	CU_add_test(s, "pool: crash torture (acceptance)", test_pool_crash_torture);
	CU_add_test(s, "pool: crash torture, 3 disks (NVMe + SSD + HDD)", test_pool_crash_torture_multidisk);
	CU_add_test(s, "pool: crash torture with snapshots and clones, 3 disks", test_pool_crash_torture_snapshots);
	CU_add_test(s, "pool: crash torture, metadata mirror with one copy damaged per power cut",
		    test_pool_crash_torture_mirror);
	CU_add_test(s, "pool: crash torture, drain / cancel / remove / re-add disks, 3 disks",
		    test_pool_crash_torture_drain);
	CU_add_test(s, "pool: crash torture, TRIM and background flattening with snapshots, 3 disks",
		    test_pool_crash_torture_trim);
	CU_add_test(s, "pool: crash oracle detects torn writes", test_pool_crash_detects_tearing);
	CU_basic_set_mode(CU_BRM_VERBOSE);
	CU_basic_run_tests();
	failed = CU_get_number_of_failures();
	CU_cleanup_registry();
	return failed ? 1 : 0;
}
