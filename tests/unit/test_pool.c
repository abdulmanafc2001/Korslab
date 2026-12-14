/*
 * Weeks 7-12: intent journal, B+ tree volume map, ETT, pool engine, and the
 * crash-recovery torture test (acceptance: 10,000 random power cuts, zero lost
 * acknowledged-and-flushed data). Cycle count: SDS_POOL_CRASH_CYCLES (default 10000).
 */
#include "sds/ackcheck.h"
#include "sds/blkdev.h"
#include "sds/bptree.h"
#include "sds/crashsim.h"
#include "sds/ett.h"
#include "sds/format.h"
#include "sds/journal.h"
#include "sds/pool.h"
#include "sds/rng.h"

#include <CUnit/Basic.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define BS SDS_BLOCK_SIZE
#define MB_BLOCKS ((1u << 20) / BS)
/* 64 MB-aligned data start + 4 slabs (64 extents) + backup superblock. */
#define DISK_BLOCKS (5ull * SDS_SLAB_BLOCKS + 1)

static const struct sds_format_opts g_fmt = {
	.disk_id = 1, .media_tier = SDS_TIER_NVME, .tier0 = 1, .reactors = 1,
	.ring_blocks = 64, .meta_blocks = 256, .label = "pooltest",
};

static struct sds_crashsim *
new_pool_disk(struct sds_blkdev *dev)
{
	struct sds_crashsim *cs = sds_crashsim_create(DISK_BLOCKS);

	CU_ASSERT_PTR_NOT_NULL_FATAL(cs);
	sds_blkdev_from_crashsim(dev, cs);
	CU_ASSERT_EQUAL_FATAL(sds_format(dev, &g_fmt, NULL), 0);
	CU_ASSERT_EQUAL_FATAL(sds_pool_create(dev), 0);
	return cs;
}

static void
fill_random(struct sds_rng *r, void *buf, size_t len)
{
	uint64_t *w = buf;

	for (size_t i = 0; i < len / 8; i++) {
		w[i] = sds_rng_next(r);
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
bpt_compare(const struct sds_bptree *t, const uint64_t *ref)
{
	struct walk_ctx w = { .ref = ref };
	uint64_t expect = 0;

	for (uint32_t k = 0; k < BPT_KEYSPACE; k++) {
		expect += ref[k] != 0;
	}
	CU_ASSERT_EQUAL(sds_bpt_check(t), 0);
	CU_ASSERT_EQUAL(t->nentries, expect);
	sds_bpt_walk(t, walk_cb, &w);
	CU_ASSERT_EQUAL(w.bad, 0);
	CU_ASSERT_EQUAL(w.n, expect);
}

static void
test_bptree_random(void)
{
	uint64_t *ref = calloc(BPT_KEYSPACE, sizeof(uint64_t)), v;
	struct sds_bptree t, t2;
	struct sds_rng r;
	uint64_t root = 0;
	uint8_t *pages;

	CU_ASSERT_PTR_NOT_NULL_FATAL(ref);
	sds_rng_seed(&r, 7);
	CU_ASSERT_EQUAL_FATAL(sds_bpt_init(&t), 0);
	CU_ASSERT_EQUAL(sds_bpt_lookup(&t, 5, &v), -ENOENT);

	/* Sequential fill (the common case for a volume being written front to back). */
	for (uint32_t k = 0; k < 100000; k++) {
		CU_ASSERT_EQUAL_FATAL(sds_bpt_insert(&t, k, (uint64_t)k + 1), 0);
		ref[k] = (uint64_t)k + 1;
	}
	bpt_compare(&t, ref);
	CU_ASSERT(t.height >= 3);

	/* 300,000 random inserts, replacements and removals against a reference array. */
	for (int i = 0; i < 300000; i++) {
		uint32_t k = (uint32_t)(sds_rng_next(&r) % BPT_KEYSPACE);
		uint64_t val = sds_rng_next(&r) | 1;

		if (sds_rng_next(&r) % 3 == 0) {
			int rc = sds_bpt_remove(&t, k, &v);

			CU_ASSERT_EQUAL(rc, ref[k] ? 0 : -ENOENT);
			if (rc == 0) {
				CU_ASSERT_EQUAL(v, ref[k]);
			}
			ref[k] = 0;
		} else {
			CU_ASSERT_EQUAL(sds_bpt_insert(&t, k, val), 0);
			ref[k] = val;
		}
	}
	bpt_compare(&t, ref);
	for (uint32_t k = 0; k < BPT_KEYSPACE; k++) {
		int rc = sds_bpt_lookup(&t, k, &v);

		if (ref[k]) {
			CU_ASSERT_EQUAL(rc, 0);
			CU_ASSERT_EQUAL(v, ref[k]);
		} else {
			CU_ASSERT_EQUAL(rc, -ENOENT);
		}
	}

	/* Save / load round trip in the on-disk page format. */
	pages = aligned_alloc(BS, (size_t)sds_bpt_pages(&t) * BS);
	CU_ASSERT_PTR_NOT_NULL_FATAL(pages);
	CU_ASSERT_EQUAL(sds_bpt_save(&t, 42, 9, 0, bpt_put_mem, pages, &root), 0);
	CU_ASSERT_EQUAL(root, sds_bpt_pages(&t) - 1);
	CU_ASSERT_EQUAL(sds_bpt_load(&t2, 42, 0, sds_bpt_pages(&t), root, bpt_get_mem, pages), 0);
	bpt_compare(&t2, ref);
	sds_bpt_destroy(&t2);
	/* Wrong volume id and a flipped bit are both rejected. */
	CU_ASSERT_EQUAL(sds_bpt_load(&t2, 43, 0, sds_bpt_pages(&t), root, bpt_get_mem, pages), -EUCLEAN);
	pages[BS * 3 + 100] ^= 1;
	CU_ASSERT_EQUAL(sds_bpt_load(&t2, 42, 0, sds_bpt_pages(&t), root, bpt_get_mem, pages), -EUCLEAN);
	free(pages);

	/* Remove everything: the tree collapses back to one empty leaf. */
	for (uint32_t k = 0; k < BPT_KEYSPACE; k++) {
		if (ref[k]) {
			CU_ASSERT_EQUAL(sds_bpt_remove(&t, k, NULL), 0);
			ref[k] = 0;
		}
	}
	bpt_compare(&t, ref);
	CU_ASSERT_EQUAL(t.height, 1);
	CU_ASSERT_EQUAL(t.nnodes, 1);
	sds_bpt_destroy(&t);
	free(ref);
}

/* ================================================================ journal */
struct jcollect {
	uint64_t n, next_expected;
	int bad;
};

static int
jcollect_cb(void *ctx, const sds_jrec_t *r)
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
	struct sds_crashsim *cs = sds_crashsim_create(128);
	struct sds_jreplay_stats st;
	struct sds_journal j;
	struct sds_blkdev dev;
	struct jcollect c;
	sds_jrec_t rec = { .type = 1 };
	uint64_t n;

	CU_ASSERT_PTR_NOT_NULL_FATAL(cs);
	sds_blkdev_from_crashsim(&dev, cs);
	CU_ASSERT_EQUAL_FATAL(sds_journal_init(&j, &dev, 10, 32, 0, 0xabcd), 0);
	sds_journal_reset(&j, 5, 100);

	/* 1,000 records = 7 full blocks + a partial one. */
	for (n = 0; n < 1000; n++) {
		rec.a = n;
		rec.b = ~n;
		CU_ASSERT_EQUAL_FATAL(sds_journal_append(&j, &rec), 0);
	}
	CU_ASSERT_EQUAL(sds_journal_commit(&j), 0);
	CU_ASSERT_EQUAL(sds_journal_used(&j), 8);
	memset(&c, 0, sizeof(c));
	CU_ASSERT_EQUAL(sds_journal_replay(&dev, 10, 32, 0, 0xabcd, 5, 100, jcollect_cb, &c, &st), 0);
	CU_ASSERT_EQUAL(c.n, 1000);
	CU_ASSERT_EQUAL(c.bad, 0);
	CU_ASSERT_EQUAL(st.blocks, 8);
	CU_ASSERT_EQUAL(st.stop_reason, 0);
	CU_ASSERT_EQUAL(st.last_seq, 107);

	/* Wrong epoch or pool tag: nothing replays. */
	memset(&c, 0, sizeof(c));
	sds_journal_replay(&dev, 10, 32, 0, 0xabcd, 6, 100, jcollect_cb, &c, &st);
	CU_ASSERT_EQUAL(c.n, 0);
	sds_journal_replay(&dev, 10, 32, 0, 0x1234, 5, 100, jcollect_cb, &c, &st);
	CU_ASSERT_EQUAL(c.n, 0);

	/* A block that reached media after a lost one is ignored: the result is a prefix. */
	{
		uint8_t zero[BS] = { 0 };

		CU_ASSERT_EQUAL(dev.write(dev.ctx, 10 + 103 % 32, 1, zero), 0);
		memset(&c, 0, sizeof(c));
		sds_journal_replay(&dev, 10, 32, 0, 0xabcd, 5, 100, jcollect_cb, &c, &st);
		CU_ASSERT_EQUAL(c.n, 3 * SDS_JRNL_RECS_PER_BLOCK);
		CU_ASSERT_EQUAL(c.bad, 0);
		CU_ASSERT_EQUAL(st.stop_reason, 1);
	}

	/* Ring full: 32 blocks of one epoch, then -ENOSPC. */
	sds_journal_reset(&j, 7, 1000);
	for (n = 0;; n++) {
		int rc;

		rec.a = n;
		rec.b = ~n;
		rc = sds_journal_append(&j, &rec);
		if (rc) {
			CU_ASSERT_EQUAL(rc, -ENOSPC);
			break;
		}
	}
	CU_ASSERT_EQUAL(n, 32ull * SDS_JRNL_RECS_PER_BLOCK);
	memset(&c, 0, sizeof(c));
	sds_journal_replay(&dev, 10, 32, 0, 0xabcd, 7, 1000, jcollect_cb, &c, &st);
	CU_ASSERT_EQUAL(c.n, n);
	CU_ASSERT_EQUAL(st.stop_reason, 3);
	sds_journal_fini(&j);
	sds_crashsim_destroy(cs);
}

/* ================================================================ ETT */
static void
test_ett(void)
{
	struct sds_ett t;
	uint64_t id, ids[40];

	CU_ASSERT_EQUAL_FATAL(sds_ett_init(&t, 32, 16384, 1, SDS_TIER_NVME), 0);
	CU_ASSERT_EQUAL(sds_ett_alloc(&t, &id), 0);
	CU_ASSERT_EQUAL(id, 1); /* lowest first */
	CU_ASSERT_EQUAL(sds_ett_get(&t, 1)->phys_ref, 16384);
	CU_ASSERT_EQUAL(sds_ett_home_lba(&t, 17), 16384 + 16 * SDS_EXTENT_BLOCKS);
	CU_ASSERT_EQUAL(sds_ett_slabs_used(&t), 1);
	CU_ASSERT_EQUAL(sds_ett_free(&t, 1), 0);
	CU_ASSERT_PTR_NULL(sds_ett_get(&t, 1));
	CU_ASSERT_EQUAL(sds_ett_free(&t, 1), -EINVAL);
	/* Deferred: slot 1 is not handed out again before the checkpoint. */
	for (int i = 0; i < 31; i++) {
		CU_ASSERT_EQUAL(sds_ett_alloc(&t, &ids[i]), 0);
		CU_ASSERT_NOT_EQUAL(ids[i], 1);
	}
	CU_ASSERT_EQUAL(sds_ett_alloc(&t, &id), -ENOSPC);
	sds_ett_release_deferred(&t);
	CU_ASSERT_EQUAL(sds_ett_alloc(&t, &id), 0);
	CU_ASSERT_EQUAL(id, 1);
	CU_ASSERT_EQUAL(t.nvalid, 32);
	CU_ASSERT_EQUAL(sds_ett_slabs_used(&t), 2);
	sds_ett_fini(&t);
}

/* ================================================================ pool: functional */
static void
test_pool_basic(void)
{
	struct sds_blkdev dev;
	struct sds_crashsim *cs = new_pool_disk(&dev);
	struct sds_recovery_stats rs;
	struct sds_pool_stats st;
	struct sds_vol_info vi[4];
	struct sds_pool *p;
	struct sds_rng r;
	uint64_t a, b, id;
	uint8_t *w = aligned_alloc(BS, 64 * BS), *rd = aligned_alloc(BS, 64 * BS);

	sds_rng_seed(&r, 11);
	CU_ASSERT_EQUAL_FATAL(sds_pool_open(&dev, NULL, &p, &rs), 0);
	CU_ASSERT_EQUAL(sds_pool_check(p), 0);
	CU_ASSERT_EQUAL(sds_vol_create(p, "alpha", 100ull << 20, &a), 0);
	CU_ASSERT_EQUAL(sds_vol_create(p, "beta", 8ull << 20, &b), 0);
	CU_ASSERT_EQUAL(sds_vol_create(p, "alpha", 1 << 20, &id), -EEXIST);
	CU_ASSERT_EQUAL(sds_vol_create(p, "", 1 << 20, &id), -EINVAL);
	CU_ASSERT_EQUAL(sds_vol_create(p, "zero", 0, &id), -EINVAL);
	CU_ASSERT_EQUAL(sds_vol_find(p, "beta", &id), 0);
	CU_ASSERT_EQUAL(id, b);
	CU_ASSERT_EQUAL(sds_vol_list(p, vi, 4), 2);

	/* Thin: nothing allocated yet, unwritten data reads as zeroes. */
	sds_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.extents_used, 0);
	CU_ASSERT_EQUAL(sds_vol_read(p, a, 1000, 64, rd), 0);
	CU_ASSERT(is_zero(rd, 64 * BS));

	/* A 3-block write in the middle of a grain: the rest of the grain stays zero. */
	fill_random(&r, w, 3 * BS);
	CU_ASSERT_EQUAL(sds_vol_write(p, a, 5, 3, w, 0), 0);
	CU_ASSERT_EQUAL(sds_vol_read(p, a, 0, 16, rd), 0);
	CU_ASSERT(is_zero(rd, 5 * BS));
	CU_ASSERT_EQUAL(memcmp(rd + 5 * BS, w, 3 * BS), 0);
	CU_ASSERT(is_zero(rd + 8 * BS, 8 * BS));
	/* Cross-extent write (blocks 1020..1083 span extents 0 and 1). */
	fill_random(&r, w, 64 * BS);
	CU_ASSERT_EQUAL(sds_vol_write(p, a, 1020, 64, w, SDS_IO_FUA), 0);
	CU_ASSERT_EQUAL(sds_vol_read(p, a, 1020, 64, rd), 0);
	CU_ASSERT_EQUAL(memcmp(rd, w, 64 * BS), 0);
	sds_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.extents_used, 2);
	CU_ASSERT_EQUAL(sds_vol_info(p, a, &vi[0]), 0);
	CU_ASSERT_EQUAL(vi[0].mapped_extents, 2);

	/* Bounds. */
	CU_ASSERT_EQUAL(sds_vol_write(p, b, 2048, 1, w, 0), -EINVAL);
	CU_ASSERT_EQUAL(sds_vol_write(p, b, 2047, 2, w, 0), -EINVAL);
	CU_ASSERT_EQUAL(sds_vol_write(p, 999, 0, 1, w, 0), -ENOENT);
	CU_ASSERT_EQUAL(sds_vol_write(p, b, 2047, 1, w, 0), 0);
	CU_ASSERT_EQUAL(sds_pool_check(p), 0);

	/* Clean close and reopen: everything is there, nothing to replay. */
	CU_ASSERT_EQUAL(sds_pool_close(p), 0);
	CU_ASSERT_EQUAL_FATAL(sds_pool_open(&dev, NULL, &p, &rs), 0);
	CU_ASSERT_EQUAL(rs.journal_records, 0);
	CU_ASSERT_EQUAL(sds_pool_check(p), 0);
	CU_ASSERT_EQUAL(sds_vol_read(p, a, 1020, 64, rd), 0);
	CU_ASSERT_EQUAL(memcmp(rd, w, 64 * BS), 0);
	CU_ASSERT_EQUAL(sds_vol_find(p, "alpha", &id), 0);

	/* Delete frees the extents (after the delete's checkpoint). */
	CU_ASSERT_EQUAL(sds_vol_delete(p, a), 0);
	CU_ASSERT_EQUAL(sds_vol_find(p, "alpha", &id), -ENOENT);
	sds_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.extents_used, 1);
	CU_ASSERT_EQUAL(sds_pool_check(p), 0);
	CU_ASSERT_EQUAL(sds_pool_close(p), 0);
	free(w);
	free(rd);
	sds_crashsim_destroy(cs);
}

static void
test_pool_enospc_and_crc(void)
{
	struct sds_blkdev dev;
	struct sds_crashsim *cs = new_pool_disk(&dev);
	struct sds_pool_stats st;
	struct sds_pool *p;
	uint64_t big, small, lext;
	uint8_t *w = aligned_alloc(BS, BS), *rd = aligned_alloc(BS, BS);
	int rc = 0;

	memset(w, 0x5a, BS);
	CU_ASSERT_EQUAL_FATAL(sds_pool_open(&dev, NULL, &p, NULL), 0);
	/* Thin over-provisioning: 1 GiB volume on a 256 MB pool. */
	CU_ASSERT_EQUAL(sds_vol_create(p, "big", 1ull << 30, &big), 0);
	CU_ASSERT_EQUAL(sds_vol_create(p, "small", 4ull << 20, &small), 0);
	CU_ASSERT_EQUAL(sds_vol_write(p, small, 0, 1, w, 0), 0);
	for (lext = 0; lext < 256; lext++) {
		rc = sds_vol_write(p, big, lext * SDS_EXTENT_BLOCKS, 1, w, 0);
		if (rc) {
			break;
		}
	}
	CU_ASSERT_EQUAL(rc, -ENOSPC);
	CU_ASSERT_EQUAL(lext, 63);
	sds_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.extents_used, st.extents_total);
	CU_ASSERT_EQUAL(st.slabs_used, st.slabs_total);
	/* Writes into already-allocated extents still work when the pool is full. */
	CU_ASSERT_EQUAL(sds_vol_write(p, big, 7, 1, w, 0), 0);
	CU_ASSERT_EQUAL(sds_pool_check(p), 0);
	/* Deleting "small" makes room for exactly one more extent. */
	CU_ASSERT_EQUAL(sds_vol_delete(p, small), 0);
	CU_ASSERT_EQUAL(sds_vol_write(p, big, 63 * SDS_EXTENT_BLOCKS, 1, w, 0), 0);
	CU_ASSERT_EQUAL(sds_vol_write(p, big, 64 * SDS_EXTENT_BLOCKS, 1, w, 0), -ENOSPC);
	CU_ASSERT_EQUAL(sds_pool_check(p), 0);
	CU_ASSERT_EQUAL(sds_pool_close(p), 0);

	/* Silent corruption of a data block is caught on read (single replica: -EIO). */
	CU_ASSERT_EQUAL_FATAL(sds_pool_open(&dev, NULL, &p, NULL), 0);
	CU_ASSERT_EQUAL(sds_vol_read(p, big, 7, 1, rd), 0);
	CU_ASSERT_EQUAL(memcmp(rd, w, BS), 0);
	{
		uint8_t junk[BS];
		uint64_t lba = 0;

		/* Find big's block 7 on disk by its pattern, then flip one byte behind the engine's back. */
		for (uint64_t x = 16384; x < DISK_BLOCKS - 1 && !lba; x += SDS_EXTENT_BLOCKS) {
			CU_ASSERT_EQUAL(dev.read(dev.ctx, x + 7, 1, junk), 0);
			if (memcmp(junk, w, BS) == 0) {
				lba = x + 7;
			}
		}
		CU_ASSERT_FATAL(lba != 0);
		junk[100] ^= 0x01;
		CU_ASSERT_EQUAL(dev.write(dev.ctx, lba, 1, junk), 0);
	}
	CU_ASSERT_EQUAL(sds_vol_read(p, big, 7, 1, rd), -EIO);
	sds_pool_get_stats(p, &st);
	CU_ASSERT_EQUAL(st.crc_errors, 1);
	sds_pool_abandon(p);
	free(w);
	free(rd);
	sds_crashsim_destroy(cs);
}

static void
test_pool_journal_wrap(void)
{
	struct sds_blkdev dev;
	struct sds_crashsim *cs = new_pool_disk(&dev);
	struct sds_pool_opts o = { .ckpt_journal_blocks = 4 };
	struct sds_recovery_stats rs;
	struct sds_pool_stats st;
	struct sds_pool *p;
	struct sds_rng r;
	uint64_t v;
	uint8_t *w = aligned_alloc(BS, BS), *rd = aligned_alloc(BS, BS);
	uint32_t *crc = calloc(32768, sizeof(uint32_t));

	sds_rng_seed(&r, 3);
	CU_ASSERT_EQUAL_FATAL(sds_pool_open(&dev, &o, &p, NULL), 0);
	CU_ASSERT_EQUAL(sds_vol_create(p, "v", 128ull << 20, &v), 0);
	/* 20,000 single-block writes: many DIRTY/OWN records, many epochs, ring wraps. */
	for (int i = 0; i < 20000; i++) {
		uint64_t lba = sds_rng_next(&r) % 32768;

		fill_random(&r, w, BS);
		CU_ASSERT_EQUAL_FATAL(sds_vol_write(p, v, lba, 1, w, 0), 0);
		crc[lba] = sds_crc32c_block(w);
	}
	sds_pool_get_stats(p, &st);
	CU_ASSERT(st.checkpoints > 20);
	CU_ASSERT(st.journal_used_blocks <= 5);
	CU_ASSERT_EQUAL(sds_vol_flush(p), 0);
	sds_pool_abandon(p);       /* power cut right after the flush */
	sds_crashsim_crash(cs, 1, 0, 0);
	CU_ASSERT_EQUAL_FATAL(sds_pool_open(&dev, &o, &p, &rs), 0);
	CU_ASSERT_EQUAL(sds_pool_check(p), 0);
	for (uint64_t lba = 0; lba < 32768; lba++) {
		CU_ASSERT_EQUAL_FATAL(sds_vol_read(p, v, lba, 1, rd), 0);
		if (crc[lba]) {
			CU_ASSERT_EQUAL_FATAL(sds_crc32c_block(rd), crc[lba]);
		} else {
			CU_ASSERT_FATAL(is_zero(rd, BS));
		}
	}
	printf("\n    wrap: %lu checkpoints, recovery replayed %lu records, rescanned %lu grains ",
	       (unsigned long)st.checkpoints, (unsigned long)rs.journal_records, (unsigned long)rs.grains_rescanned);
	CU_ASSERT_EQUAL(sds_pool_close(p), 0);
	free(crc);
	free(w);
	free(rd);
	sds_crashsim_destroy(cs);
}

/* ================================================================ pool: crash torture */
struct vread {
	struct sds_pool *p;
	uint64_t vol;
	uint32_t *shadow;     /* CRC of what the volume holds now, as far as the test knows */
	uint64_t eio;
};

static int
vread_fn(void *ctx, uint64_t lba, void *buf)
{
	struct vread *v = ctx;
	int rc = sds_vol_read(v->p, v->vol, lba, 1, buf);

	if (rc == -EIO) {
		/* Count as a violation: a CRC failure after recovery means lost data. */
		v->eio++;
		memset(buf, 0xee, BS);
		rc = 0;
	}
	if (rc == 0) {
		v->shadow[lba] = sds_crc32c_block(buf);
	}
	return rc;
}

struct tvol {
	char name[8];
	uint64_t blocks, id;
	struct sds_ackcheck *ac;
	uint32_t *shadow;
};

struct crash_result {
	uint64_t cycles, ops, writes, flushes, checkpoints, reads_checked, read_mismatch;
	uint64_t violations, eio, grains_rescanned, records_replayed, recreates, batches;
	uint64_t recovery_ms_max;
};

#define NTV 3
/* 3 x 80 MB = 60 of the pool's 64 extents: recreated volumes reuse freed extents that still hold old data. */
#define TV_BLOCKS (80ull * MB_BLOCKS)

static void
tvol_reset(struct tvol *t)
{
	uint8_t zero[BS] = { 0 };
	uint32_t zc = sds_crc32c_block(zero);

	sds_ackcheck_destroy(t->ac);
	t->ac = sds_ackcheck_create(t->blocks);
	CU_ASSERT_PTR_NOT_NULL_FATAL(t->ac);
	for (uint64_t b = 0; b < t->blocks; b++) {
		t->shadow[b] = zc;
	}
}

static void
run_crash_cycles(uint64_t cycles, uint64_t seed, unsigned crash_flags, struct crash_result *res)
{
	struct sds_blkdev dev;
	struct sds_crashsim *cs = new_pool_disk(&dev);
	struct sds_pool_opts o = { .ckpt_journal_blocks = 24 };
	struct tvol tv[NTV];
	uint8_t *w = aligned_alloc(BS, 256 * BS), *rd = aligned_alloc(BS, 256 * BS);
	struct sds_recovery_stats rs;
	struct sds_pool *p;
	struct sds_rng r;

	memset(res, 0, sizeof(*res));
	memset(tv, 0, sizeof(tv));
	sds_rng_seed(&r, seed);
	CU_ASSERT_EQUAL_FATAL(sds_pool_open(&dev, &o, &p, NULL), 0);
	for (int i = 0; i < NTV; i++) {
		snprintf(tv[i].name, sizeof(tv[i].name), "v%d", i);
		tv[i].blocks = TV_BLOCKS;
		tv[i].shadow = calloc(tv[i].blocks, sizeof(uint32_t));
		CU_ASSERT_PTR_NOT_NULL_FATAL(tv[i].shadow);
		tvol_reset(&tv[i]);
		CU_ASSERT_EQUAL_FATAL(sds_vol_create(p, tv[i].name, tv[i].blocks * BS, &tv[i].id), 0);
	}

	for (uint64_t c = 0; c < cycles; c++) {
		int nops = 1 + (int)(sds_rng_next(&r) % 40);
		/* Half the cycles use server-style group commit, as the bdev_sdsvol worker does. */
		int batch = (int)(sds_rng_next(&r) % 2);

		if (batch) {
			sds_pool_batch_begin(p);
			res->batches++;
		}
		for (int op = 0; op < nops; op++) {
			unsigned k = (unsigned)(sds_rng_next(&r) % 100);
			struct tvol *t = &tv[sds_rng_next(&r) % NTV];

			res->ops++;
			if (batch && sds_rng_next(&r) % 8 == 0) {
				/* Batch boundary: OWN records of the batch's first writes go to the journal. */
				CU_ASSERT_EQUAL_FATAL(sds_pool_batch_end(p), 0);
				sds_pool_batch_begin(p);
			}
			if (k < 72 || k >= 97) {
				/* Write: mostly small and unaligned, some large; 5% FUA. */
				uint32_t n = k >= 97 ? 64 + (uint32_t)(sds_rng_next(&r) % 193)
						     : 1 + (uint32_t)(sds_rng_next(&r) % 40);
				uint64_t lba = sds_rng_next(&r) % (t->blocks - n + 1);
				unsigned fl = sds_rng_next(&r) % 20 == 0 ? SDS_IO_FUA : 0;

				if (sds_rng_next(&r) % 4 == 0) {
					lba &= ~(uint64_t)(SDS_GRAIN_BLOCKS - 1);
				}
				fill_random(&r, w, (size_t)n * BS);
				if (batch) {
					CU_ASSERT_EQUAL_FATAL(sds_vol_prepare_write(p, t->id, lba, n), 0);
					if (sds_rng_next(&r) % 2) {
						CU_ASSERT_EQUAL_FATAL(sds_pool_sync_marks(p), 0);
					}
				}
				CU_ASSERT_EQUAL_FATAL(sds_vol_write(p, t->id, lba, n, w, fl), 0);
				CU_ASSERT_EQUAL_FATAL(sds_ackcheck_on_write_ack(t->ac, lba, n, w, fl != 0), 0);
				for (uint32_t b = 0; b < n; b++) {
					t->shadow[lba + b] = sds_crc32c_block(w + (size_t)b * BS);
				}
				res->writes++;
			} else if (k < 82) {
				CU_ASSERT_EQUAL_FATAL(sds_vol_flush(p), 0);
				for (int i = 0; i < NTV; i++) {
					sds_ackcheck_on_flush_ack(tv[i].ac);
				}
				res->flushes++;
			} else if (k < 85) {
				CU_ASSERT_EQUAL_FATAL(sds_pool_checkpoint(p), 0);
				/* A checkpoint flushes: everything acknowledged so far must survive. */
				for (int i = 0; i < NTV; i++) {
					sds_ackcheck_on_flush_ack(tv[i].ac);
				}
				res->checkpoints++;
			} else if (k < 93) {
				/* Read-your-writes while running. */
				uint32_t n = 1 + (uint32_t)(sds_rng_next(&r) % 64);
				uint64_t lba = sds_rng_next(&r) % (t->blocks - n + 1);

				CU_ASSERT_EQUAL_FATAL(sds_vol_read(p, t->id, lba, n, rd), 0);
				for (uint32_t b = 0; b < n; b++) {
					if (sds_crc32c_block(rd + (size_t)b * BS) != t->shadow[lba + b]) {
						res->read_mismatch++;
					}
				}
				res->reads_checked += n;
			} else if (k < 95) {
				/*
				 * Delete and recreate: the new volume must read all zeroes even though it
				 * gets extents whose blocks still hold the old volume's data. Both steps
				 * checkpoint, so the new, empty volume is the durable baseline.
				 */
				CU_ASSERT_EQUAL_FATAL(sds_vol_delete(p, t->id), 0);
				CU_ASSERT_EQUAL_FATAL(sds_vol_create(p, t->name, t->blocks * BS, &t->id), 0);
				tvol_reset(t);
				for (int i = 0; i < NTV; i++) {
					sds_ackcheck_on_flush_ack(tv[i].ac);
				}
				res->recreates++;
			} else {
				/* Fill a whole extent of one volume so recreated volumes reach full allocation. */
				uint64_t lext = sds_rng_next(&r) % (t->blocks / SDS_EXTENT_BLOCKS);

				fill_random(&r, w, 256 * BS);
				CU_ASSERT_EQUAL_FATAL(sds_vol_write(p, t->id, lext * SDS_EXTENT_BLOCKS + 512, 256, w, 0), 0);
				CU_ASSERT_EQUAL_FATAL(sds_ackcheck_on_write_ack(t->ac, lext * SDS_EXTENT_BLOCKS + 512, 256, w, 0), 0);
				for (uint32_t b = 0; b < 256; b++) {
					t->shadow[lext * SDS_EXTENT_BLOCKS + 512 + b] = sds_crc32c_block(w + (size_t)b * BS);
				}
				res->writes++;
			}
		}

		/* Sometimes the power fails in the middle of a batch. */
		if (batch && sds_rng_next(&r) % 2) {
			CU_ASSERT_EQUAL_FATAL(sds_pool_batch_end(p), 0);
		}
		/* Power cut: each pending 4 KB unit survives or not, in any combination. */
		sds_pool_abandon(p);
		sds_crashsim_crash(cs, sds_rng_next(&r), (unsigned)(sds_rng_next(&r) % 101), crash_flags);
		if (sds_pool_open(&dev, &o, &p, &rs) != 0) {
			CU_FAIL_FATAL("pool failed to recover");
		}
		CU_ASSERT_EQUAL_FATAL(sds_pool_check(p), 0);
		res->grains_rescanned += rs.grains_rescanned;
		res->records_replayed += rs.journal_records;
		if (rs.ms > res->recovery_ms_max) {
			res->recovery_ms_max = rs.ms;
		}
		for (int i = 0; i < NTV; i++) {
			struct sds_ackcheck_report rep;
			struct vread vr = { .p = p, .shadow = tv[i].shadow };

			CU_ASSERT_EQUAL_FATAL(sds_vol_find(p, tv[i].name, &tv[i].id), 0);
			vr.vol = tv[i].id;
			sds_ackcheck_verify(tv[i].ac, c % 500 == 499, vread_fn, &vr, &rep);
			res->violations += rep.violations;
			res->eio += vr.eio;
			if ((rep.violations || vr.eio) && crash_flags == 0 && res->violations + res->eio < 20) {
				fprintf(stderr, "\n    cycle %lu vol %s: %lu violations (first lba %lu), %lu EIO\n",
					(unsigned long)c, tv[i].name, (unsigned long)rep.violations,
					(unsigned long)rep.first_bad_lba, (unsigned long)vr.eio);
			}
		}
		res->cycles++;
	}
	sds_pool_close(p);
	for (int i = 0; i < NTV; i++) {
		sds_ackcheck_destroy(tv[i].ac);
		free(tv[i].shadow);
	}
	free(w);
	free(rd);
	sds_crashsim_destroy(cs);
}

static void
test_pool_crash_torture(void)
{
	const char *env = getenv("SDS_POOL_CRASH_CYCLES");
	uint64_t cycles = env ? strtoull(env, NULL, 10) : 10000;
	struct crash_result res;
	time_t t0 = time(NULL);

	run_crash_cycles(cycles, 0x5d5c0ffee, 0, &res);
	printf("\n    %lu power cuts, %lu ops (%lu writes, %lu flushes, %lu checkpoints, %lu volume delete+recreate)"
	       "\n    %lu cycles in group-commit batches"
	       "\n    recovery: %lu journal records replayed, %lu grains rescanned, slowest %lu ms"
	       "\n    reads checked while running: %lu blocks, %lu mismatches"
	       "\n    after recovery: %lu violations, %lu CRC errors  (%ld s) ",
	       (unsigned long)res.cycles, (unsigned long)res.ops, (unsigned long)res.writes,
	       (unsigned long)res.flushes, (unsigned long)res.checkpoints, (unsigned long)res.recreates, (unsigned long)res.batches, (unsigned long)res.records_replayed,
	       (unsigned long)res.grains_rescanned, (unsigned long)res.recovery_ms_max,
	       (unsigned long)res.reads_checked, (unsigned long)res.read_mismatch, (unsigned long)res.violations,
	       (unsigned long)res.eio, (long)(time(NULL) - t0));
	CU_ASSERT_EQUAL(res.cycles, cycles);
	CU_ASSERT_EQUAL(res.read_mismatch, 0);
	CU_ASSERT_EQUAL(res.violations, 0);
	CU_ASSERT_EQUAL(res.eio, 0);
}

/* The oracle must be able to fail: drives that tear 4 KB writes break the 3.5 assumption. */
static void
test_pool_crash_detects_tearing(void)
{
	struct crash_result res;

	run_crash_cycles(300, 0x7ea5, SDS_CS_CRASH_TEAR_SECTORS, &res);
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
	CU_add_test(s, "pool: ENOSPC, CRC error on corruption", test_pool_enospc_and_crc);
	CU_add_test(s, "pool: journal wrap, many checkpoints", test_pool_journal_wrap);
	CU_add_test(s, "pool: crash torture (acceptance)", test_pool_crash_torture);
	CU_add_test(s, "pool: crash oracle detects torn writes", test_pool_crash_detects_tearing);
	CU_basic_set_mode(CU_BRM_VERBOSE);
	CU_basic_run_tests();
	failed = CU_get_number_of_failures();
	CU_cleanup_registry();
	return failed ? 1 : 0;
}
