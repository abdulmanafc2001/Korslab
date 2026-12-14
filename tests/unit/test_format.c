/* Unit and crash tests for on-disk format v1: layout, superblocks, slab allocator. */
#include "sds/blkdev.h"
#include "sds/crashsim.h"
#include "sds/format.h"
#include "sds/rng.h"
#include "sds/slabmap.h"

#include <CUnit/Basic.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define GIB_BLOCKS ((1ull << 30) / SDS_BLOCK_SIZE)
/* Smallest practical test disk: 6 slabs after the 64 MB-aligned data start. */
#define TEST_DISK_BLOCKS (7ull * SDS_SLAB_BLOCKS + 1)

static const struct sds_format_opts g_plain = { .disk_id = 3, .media_tier = SDS_TIER_SSD, .label = "test" };

/* ------------------------------------------------------------ power-cut injector */
struct inj {
	struct sds_blkdev *in;
	int ops_left;   /* writes + flushes allowed before the power goes; <0 = unlimited */
};

static int
inj_take(struct inj *j)
{
	if (j->ops_left == 0) {
		return -EIO;
	}
	if (j->ops_left > 0) {
		j->ops_left--;
	}
	return 0;
}

static int
inj_read(void *c, uint64_t lba, uint32_t n, void *b)
{
	struct inj *j = c;

	return j->in->read(j->in->ctx, lba, n, b);
}

static int
inj_write(void *c, uint64_t lba, uint32_t n, const void *b)
{
	struct inj *j = c;

	return inj_take(j) ? -EIO : j->in->write(j->in->ctx, lba, n, b);
}

static int
inj_flush(void *c)
{
	struct inj *j = c;

	return inj_take(j) ? -EIO : j->in->flush(j->in->ctx);
}

static void
inj_wrap(struct sds_blkdev *out, struct inj *j, struct sds_blkdev *in, int ops)
{
	j->in = in;
	j->ops_left = ops;
	*out = (struct sds_blkdev){ .ctx = j, .num_blocks = in->num_blocks, .read = inj_read, .write = inj_write,
				    .flush = inj_flush };
}

/* ------------------------------------------------------------ layout */
static void
check_layout(uint64_t blocks, const struct sds_format_opts *o)
{
	struct sds_layout l;

	CU_ASSERT_EQUAL_FATAL(sds_layout_compute(blocks, o, &l), 0);
	CU_ASSERT_EQUAL(l.bir_start, 1);
	CU_ASSERT(l.smap_a_start >= l.bir_start + l.bir_blocks);
	CU_ASSERT_EQUAL(l.smap_b_start, l.smap_a_start + l.smap_blocks);
	if (o->tier0) {
		CU_ASSERT(l.journal_start >= l.smap_b_start + l.smap_blocks);
		CU_ASSERT_EQUAL(l.meta_start, l.journal_start + l.journal_blocks);
		CU_ASSERT(l.data_start >= l.meta_start + l.meta_blocks);
	} else {
		CU_ASSERT_EQUAL(l.journal_blocks, 0);
		CU_ASSERT(l.data_start >= l.smap_b_start + l.smap_blocks);
	}
	CU_ASSERT_EQUAL(l.data_start % SDS_SLAB_BLOCKS, 0);
	CU_ASSERT(l.data_start + (uint64_t)l.nslabs * SDS_SLAB_BLOCKS <= blocks - 1);
	CU_ASSERT(blocks - 1 - (l.data_start + (uint64_t)l.nslabs * SDS_SLAB_BLOCKS) < SDS_SLAB_BLOCKS);
	CU_ASSERT(l.bir_blocks * SDS_BLOCK_SIZE >= (uint64_t)l.nslabs * SDS_SLAB_BLOCKS * 4);
	CU_ASSERT(l.smap_blocks * SDS_BITS_PER_BLOCK >= l.nslabs);
}

static void
test_layout(void)
{
	struct sds_format_opts t0 = { .tier0 = 1, .reactors = 4 };
	struct sds_layout l;

	check_layout(TEST_DISK_BLOCKS, &g_plain);
	check_layout(100 * GIB_BLOCKS, &g_plain);
	check_layout(100 * GIB_BLOCKS, &t0);
	check_layout(20000 * GIB_BLOCKS, &t0); /* ~20 TB */

	/* 20 TB Tier 0 disk: BIR about 0.1%, metadata 1% */
	sds_layout_compute(20000 * GIB_BLOCKS, &t0, &l);
	CU_ASSERT(l.bir_blocks * 1000 / (20000 * GIB_BLOCKS) <= 1);
	CU_ASSERT_EQUAL(l.meta_blocks, 20000 * GIB_BLOCKS / 100);
	CU_ASSERT_EQUAL(l.journal_blocks, 4ull * SDS_JOURNAL_RING_BLKS);

	CU_ASSERT_EQUAL(sds_layout_compute(SDS_SLAB_BLOCKS, &g_plain, &l), -ENOSPC);
	CU_ASSERT_EQUAL(sds_layout_compute(2, &g_plain, &l), -ENOSPC);
	CU_ASSERT_EQUAL(sds_layout_compute(TEST_DISK_BLOCKS, &t0, &l), -ENOSPC); /* journal does not fit */
}

/* ------------------------------------------------------------ superblock */
static void
test_sb_seal_check(void)
{
	sds_superblock_t sb;
	struct sds_crashsim *cs = sds_crashsim_create(TEST_DISK_BLOCKS);
	struct sds_blkdev dev;

	sds_blkdev_from_crashsim(&dev, cs);
	CU_ASSERT_EQUAL_FATAL(sds_format(&dev, &g_plain, &sb), 0);
	CU_ASSERT_EQUAL(sds_sb_check(&sb), 0);
	sb.label[0] ^= 1;                       /* one flipped bit */
	CU_ASSERT_EQUAL(sds_sb_check(&sb), -EUCLEAN);
	sb.label[0] ^= 1;
	sb.format_major = 2;
	sds_sb_seal(&sb);
	CU_ASSERT_EQUAL(sds_sb_check(&sb), -EPROTONOSUPPORT);
	sds_crashsim_destroy(cs);
}

static void
test_format_mount_repair(void)
{
	struct sds_crashsim *cs = sds_crashsim_create(TEST_DISK_BLOCKS);
	struct sds_blkdev dev, small;
	struct sds_mount_info mi;
	sds_superblock_t f, m;
	uint8_t junk[SDS_BLOCK_SIZE];

	sds_blkdev_from_crashsim(&dev, cs);
	CU_ASSERT_EQUAL(sds_mount(&dev, &m, &mi), -EUCLEAN); /* blank disk */
	CU_ASSERT_EQUAL_FATAL(sds_format(&dev, &g_plain, &f), 0);
	sds_crashsim_crash(cs, 1, 0, 0);                      /* format flushed: survives */

	CU_ASSERT_EQUAL_FATAL(sds_mount(&dev, &m, &mi), 0);
	CU_ASSERT(mi.primary_valid && mi.backup_valid && !mi.repaired);
	CU_ASSERT_EQUAL(m.generation, 1);
	CU_ASSERT_EQUAL(memcmp(&m, &f, sizeof(m)), 0);
	CU_ASSERT_STRING_EQUAL(m.label, "test");
	CU_ASSERT_EQUAL(m.disk_id, 3);

	/* Corrupt the primary: mount uses the backup and repairs the primary. */
	memset(junk, 0xA5, sizeof(junk));
	dev.write(dev.ctx, 0, 1, junk);
	dev.flush(dev.ctx);
	CU_ASSERT_EQUAL(sds_mount(&dev, &m, &mi), 0);
	CU_ASSERT(!mi.primary_valid && mi.backup_valid && mi.repaired);
	CU_ASSERT_EQUAL(sds_mount(&dev, &m, &mi), 0);
	CU_ASSERT(mi.primary_valid && mi.backup_valid && !mi.repaired);

	/* Both gone: refuse. */
	dev.write(dev.ctx, 0, 1, junk);
	dev.write(dev.ctx, TEST_DISK_BLOCKS - 1, 1, junk);
	CU_ASSERT_EQUAL(sds_mount(&dev, &m, &mi), -EUCLEAN);

	/* Device shrank below the recorded size: refuse. */
	sds_format(&dev, &g_plain, &f);
	small = dev;
	small.num_blocks = TEST_DISK_BLOCKS - SDS_SLAB_BLOCKS;
	CU_ASSERT_EQUAL(sds_mount(&small, &m, &mi), -ERANGE);
	sds_crashsim_destroy(cs);
}

/* Power cuts at every point of a superblock update, with and without torn writes. */
static void
test_sb_update_crash_cycles(void)
{
	struct sds_crashsim *cs = sds_crashsim_create(TEST_DISK_BLOCKS);
	struct sds_blkdev dev, idev;
	struct sds_mount_info mi;
	struct sds_rng r;
	struct inj j;
	sds_superblock_t sb, m;
	unsigned cycles = 4000, completed = 0, rolled_forward = 0;

	sds_rng_seed(&r, 42);
	sds_blkdev_from_crashsim(&dev, cs);
	CU_ASSERT_EQUAL_FATAL(sds_format(&dev, &g_plain, &sb), 0);
	for (unsigned c = 0; c < cycles; c++) {
		uint64_t acked = sb.generation;
		int rc;

		snprintf(sb.label, sizeof(sb.label), "gen-%llu", (unsigned long long)(acked + 1));
		inj_wrap(&idev, &j, &dev, (int)sds_rng_below(&r, 5)); /* 4 ops = complete update */
		rc = sds_sb_update(&idev, &sb);
		sds_crashsim_crash(cs, sds_rng_next(&r), (unsigned)sds_rng_below(&r, 101),
				   sds_rng_pct(&r, 50) ? SDS_CS_CRASH_TEAR_SECTORS : 0);

		CU_ASSERT_EQUAL_FATAL(sds_mount(&dev, &m, &mi), 0);
		if (rc == 0) {
			completed++;
			CU_ASSERT_EQUAL_FATAL(m.generation, acked + 1); /* acknowledged: must survive */
		} else {
			CU_ASSERT_FATAL(m.generation == acked || m.generation == acked + 1);
			rolled_forward += m.generation == acked + 1;
		}
		if (m.generation > 1) {
			char want[64];

			snprintf(want, sizeof(want), "gen-%llu", (unsigned long long)m.generation);
			CU_ASSERT_STRING_EQUAL_FATAL(m.label, want);
		}
		sb = m;
	}
	printf("\n    %u superblock power cuts: %u updates completed, %u interrupted "
	       "(%u of those rolled forward), 0 unmountable ", cycles, completed, cycles - completed, rolled_forward);
	sds_crashsim_destroy(cs);
}

/* ------------------------------------------------------------ slab allocator */
static void
test_slabmap_alloc_free(void)
{
	struct sds_slabmap *m = sds_slabmap_create(130); /* spans 3 words */
	uint32_t s, seen[130] = {0};

	for (int i = 0; i < 130; i++) {
		CU_ASSERT_EQUAL_FATAL(sds_slabmap_alloc(m, &s), 0);
		CU_ASSERT_FATAL(s < 130);
		CU_ASSERT_EQUAL(seen[s]++, 0);
	}
	CU_ASSERT_EQUAL(sds_slabmap_used(m), 130);
	CU_ASSERT_EQUAL(sds_slabmap_alloc(m, &s), -ENOSPC);
	CU_ASSERT_EQUAL(sds_slabmap_free(m, 130), -EINVAL);
	CU_ASSERT_EQUAL(sds_slabmap_free(m, 64), 0);
	CU_ASSERT_EQUAL(sds_slabmap_free(m, 64), -EINVAL); /* double free */
	CU_ASSERT_EQUAL(sds_slabmap_alloc(m, &s), 0);
	CU_ASSERT_EQUAL(s, 64);
	CU_ASSERT_EQUAL(sds_slabmap_is_used(m, 64), 1);
	sds_slabmap_destroy(m);
}

static void
snapshot(const struct sds_slabmap *m, uint8_t *bits)
{
	for (uint32_t i = 0; i < sds_slabmap_nslabs(m); i++) {
		bits[i] = (uint8_t)sds_slabmap_is_used(m, i);
	}
}

static void
test_slabmap_persist_crash_cycles(void)
{
	struct sds_crashsim *cs = sds_crashsim_create(TEST_DISK_BLOCKS);
	struct sds_blkdev dev, idev;
	struct sds_layout l;
	struct sds_slabmap *m, *ld;
	struct sds_rng r;
	struct inj j;
	sds_superblock_t sb;
	uint8_t acked[64], inflight[64], got[64];
	unsigned cycles = 3000;

	sds_rng_seed(&r, 7);
	sds_blkdev_from_crashsim(&dev, cs);
	CU_ASSERT_EQUAL_FATAL(sds_format(&dev, &g_plain, &sb), 0);
	sds_sb_to_layout(&sb, &l);
	CU_ASSERT_FATAL(l.nslabs <= 64);
	CU_ASSERT_EQUAL_FATAL(sds_slabmap_load(&dev, &l, &m), 0);
	CU_ASSERT_EQUAL(sds_slabmap_used(m), 0);
	snapshot(m, acked);

	for (unsigned c = 0; c < cycles; c++) {
		int rc;

		for (int k = 0; k < 3; k++) { /* change some allocations */
			uint32_t s = (uint32_t)sds_rng_below(&r, l.nslabs);

			if (sds_slabmap_is_used(m, s)) {
				sds_slabmap_free(m, s);
			} else {
				sds_slabmap_alloc(m, &s);
			}
		}
		snapshot(m, inflight);
		inj_wrap(&idev, &j, &dev, (int)sds_rng_below(&r, 3)); /* 2 ops = complete save */
		rc = sds_slabmap_save(m, &idev, &l);
		sds_crashsim_crash(cs, sds_rng_next(&r), (unsigned)sds_rng_below(&r, 101),
				   sds_rng_pct(&r, 50) ? SDS_CS_CRASH_TEAR_SECTORS : 0);

		CU_ASSERT_EQUAL_FATAL(sds_slabmap_load(&dev, &l, &ld), 0);
		snapshot(ld, got);
		if (rc == 0) {
			CU_ASSERT_EQUAL_FATAL(memcmp(got, inflight, l.nslabs), 0);
		} else {
			CU_ASSERT_FATAL(memcmp(got, acked, l.nslabs) == 0 || memcmp(got, inflight, l.nslabs) == 0);
		}
		memcpy(acked, got, l.nslabs);
		sds_slabmap_destroy(m);
		m = ld; /* "restart": continue from what is on disk */
	}
	printf("\n    %u slab-map power cuts: always the last saved or the in-flight map ", cycles);
	sds_slabmap_destroy(m);
	sds_crashsim_destroy(cs);
}

/* ------------------------------------------------------------ real file, reopen */
static void
test_file_format_reopen(void)
{
	char path[] = "/tmp/sds_fmt_XXXXXX";
	int fd = mkstemp(path);
	struct sds_blkdev dev;
	struct sds_layout l;
	struct sds_slabmap *m;
	sds_superblock_t f, sb;
	uint32_t s;

	CU_ASSERT_FATAL(fd >= 0);
	close(fd);
	CU_ASSERT_EQUAL_FATAL(sds_blkdev_open_file(&dev, path, 1, 1ull << 30), 0); /* sparse 1 GiB */
	CU_ASSERT_EQUAL_FATAL(sds_format(&dev, &g_plain, &f), 0);
	sds_sb_to_layout(&f, &l);
	CU_ASSERT_EQUAL_FATAL(sds_slabmap_load(&dev, &l, &m), 0);
	sds_slabmap_alloc(m, &s);
	sds_slabmap_alloc(m, &s);
	CU_ASSERT_EQUAL(sds_slabmap_save(m, &dev, &l), 0);
	sds_slabmap_destroy(m);
	sds_blkdev_close_file(&dev);

	CU_ASSERT_EQUAL_FATAL(sds_blkdev_open_file(&dev, path, 0, 0), 0);
	CU_ASSERT_EQUAL_FATAL(sds_mount(&dev, &sb, NULL), 0);
	CU_ASSERT_EQUAL(memcmp(sb.pool_uuid, f.pool_uuid, 16), 0);
	CU_ASSERT_EQUAL_FATAL(sds_slabmap_load(&dev, &l, &m), 0);
	CU_ASSERT_EQUAL(sds_slabmap_used(m), 2);
	sds_slabmap_destroy(m);
	sds_blkdev_close_file(&dev);
	unlink(path);
}

int
main(void)
{
	CU_pSuite s;
	unsigned failures;

	if (CU_initialize_registry() != CUE_SUCCESS) {
		return 2;
	}
	s = CU_add_suite("format", NULL, NULL);
	CU_add_test(s, "layout invariants", test_layout);
	CU_add_test(s, "superblock seal/check", test_sb_seal_check);
	CU_add_test(s, "format, mount, repair, refuse", test_format_mount_repair);
	CU_add_test(s, "superblock update power cuts", test_sb_update_crash_cycles);
	CU_add_test(s, "slab alloc/free", test_slabmap_alloc_free);
	CU_add_test(s, "slab map save power cuts", test_slabmap_persist_crash_cycles);
	CU_add_test(s, "file: format, close, reopen", test_file_format_reopen);
	CU_basic_set_mode(CU_BRM_VERBOSE);
	CU_basic_run_tests();
	failures = CU_get_number_of_failures();
	CU_cleanup_registry();
	return failures ? 1 : 0;
}
