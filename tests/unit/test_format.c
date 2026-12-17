/* Unit and crash tests for on-disk format v1: layout, superblocks, slab allocator. */
#include "korslab/blkdev.h"
#include "korslab/crashsim.h"
#include "korslab/format.h"
#include "korslab/rng.h"
#include "korslab/slabmap.h"

#include <CUnit/Basic.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define GIB_BLOCKS ((1ull << 30) / NVX_BLOCK_SIZE)
/* Smallest practical test disk: 6 slabs after the 64 MB-aligned data start. */
#define TEST_DISK_BLOCKS (7ull * NVX_SLAB_BLOCKS + 1)

static const struct nvx_format_opts g_plain = { .disk_id = 3, .media_tier = NVX_TIER_SSD, .label = "test" };

/* ------------------------------------------------------------ power-cut injector */
struct inj {
	struct nvx_blkdev *in;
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
inj_wrap(struct nvx_blkdev *out, struct inj *j, struct nvx_blkdev *in, int ops)
{
	j->in = in;
	j->ops_left = ops;
	*out = (struct nvx_blkdev){ .ctx = j, .num_blocks = in->num_blocks, .read = inj_read, .write = inj_write,
				    .flush = inj_flush };
}

/* ------------------------------------------------------------ layout */
static void
check_layout(uint64_t blocks, const struct nvx_format_opts *o)
{
	struct nvx_layout l;

	CU_ASSERT_EQUAL_FATAL(nvx_layout_compute(blocks, o, &l), 0);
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
	CU_ASSERT_EQUAL(l.data_start % NVX_SLAB_BLOCKS, 0);
	CU_ASSERT(l.data_start + (uint64_t)l.nslabs * NVX_SLAB_BLOCKS <= blocks - 1);
	CU_ASSERT(blocks - 1 - (l.data_start + (uint64_t)l.nslabs * NVX_SLAB_BLOCKS) < NVX_SLAB_BLOCKS);
	CU_ASSERT(l.bir_blocks * NVX_BLOCK_SIZE >= (uint64_t)l.nslabs * NVX_SLAB_BLOCKS * 4);
	CU_ASSERT(l.smap_blocks * NVX_BITS_PER_BLOCK >= l.nslabs);
}

static void
test_layout(void)
{
	struct nvx_format_opts t0 = { .tier0 = 1, .reactors = 4 };
	struct nvx_layout l;

	check_layout(TEST_DISK_BLOCKS, &g_plain);
	check_layout(100 * GIB_BLOCKS, &g_plain);
	check_layout(100 * GIB_BLOCKS, &t0);
	check_layout(20000 * GIB_BLOCKS, &t0); /* ~20 TB */

	/* 20 TB Tier 0 disk: BIR about 0.1%, metadata 1% */
	nvx_layout_compute(20000 * GIB_BLOCKS, &t0, &l);
	CU_ASSERT(l.bir_blocks * 1000 / (20000 * GIB_BLOCKS) <= 1);
	CU_ASSERT_EQUAL(l.meta_blocks, 20000 * GIB_BLOCKS / 100);
	CU_ASSERT_EQUAL(l.journal_blocks, 4ull * NVX_JOURNAL_RING_BLKS);

	CU_ASSERT_EQUAL(nvx_layout_compute(NVX_SLAB_BLOCKS, &g_plain, &l), -ENOSPC);
	CU_ASSERT_EQUAL(nvx_layout_compute(2, &g_plain, &l), -ENOSPC);
	CU_ASSERT_EQUAL(nvx_layout_compute(TEST_DISK_BLOCKS, &t0, &l), -ENOSPC); /* journal does not fit */
}

/* ------------------------------------------------------------ superblock */
static void
test_sb_seal_check(void)
{
	nvx_superblock_t sb;
	struct nvx_crashsim *cs = nvx_crashsim_create(TEST_DISK_BLOCKS);
	struct nvx_blkdev dev;

	nvx_blkdev_from_crashsim(&dev, cs);
	CU_ASSERT_EQUAL_FATAL(nvx_format(&dev, &g_plain, &sb), 0);
	CU_ASSERT_EQUAL(nvx_sb_check(&sb), 0);
	sb.label[0] ^= 1;                       /* one flipped bit */
	CU_ASSERT_EQUAL(nvx_sb_check(&sb), -EUCLEAN);
	sb.label[0] ^= 1;
	sb.format_major = 2;
	nvx_sb_seal(&sb);
	CU_ASSERT_EQUAL(nvx_sb_check(&sb), -EPROTONOSUPPORT);
	nvx_crashsim_destroy(cs);
}

static void
test_format_mount_repair(void)
{
	struct nvx_crashsim *cs = nvx_crashsim_create(TEST_DISK_BLOCKS);
	struct nvx_blkdev dev, small;
	struct nvx_mount_info mi;
	nvx_superblock_t f, m;
	uint8_t junk[NVX_BLOCK_SIZE];

	nvx_blkdev_from_crashsim(&dev, cs);
	CU_ASSERT_EQUAL(nvx_mount(&dev, &m, &mi), -EUCLEAN); /* blank disk */
	CU_ASSERT_EQUAL_FATAL(nvx_format(&dev, &g_plain, &f), 0);
	nvx_crashsim_crash(cs, 1, 0, 0);                      /* format flushed: survives */

	CU_ASSERT_EQUAL_FATAL(nvx_mount(&dev, &m, &mi), 0);
	CU_ASSERT(mi.primary_valid && mi.backup_valid && !mi.repaired);
	CU_ASSERT_EQUAL(m.generation, 1);
	CU_ASSERT_EQUAL(memcmp(&m, &f, sizeof(m)), 0);
	CU_ASSERT_STRING_EQUAL(m.label, "test");
	CU_ASSERT_EQUAL(m.disk_id, 3);

	/* Corrupt the primary: mount uses the backup and repairs the primary. */
	memset(junk, 0xA5, sizeof(junk));
	dev.write(dev.ctx, 0, 1, junk);
	dev.flush(dev.ctx);
	CU_ASSERT_EQUAL(nvx_mount(&dev, &m, &mi), 0);
	CU_ASSERT(!mi.primary_valid && mi.backup_valid && mi.repaired);
	CU_ASSERT_EQUAL(nvx_mount(&dev, &m, &mi), 0);
	CU_ASSERT(mi.primary_valid && mi.backup_valid && !mi.repaired);

	/* Both gone: refuse. */
	dev.write(dev.ctx, 0, 1, junk);
	dev.write(dev.ctx, TEST_DISK_BLOCKS - 1, 1, junk);
	CU_ASSERT_EQUAL(nvx_mount(&dev, &m, &mi), -EUCLEAN);

	/* Device shrank below the recorded size: refuse. */
	nvx_format(&dev, &g_plain, &f);
	small = dev;
	small.num_blocks = TEST_DISK_BLOCKS - NVX_SLAB_BLOCKS;
	CU_ASSERT_EQUAL(nvx_mount(&small, &m, &mi), -ERANGE);
	nvx_crashsim_destroy(cs);
}

/* Power cuts at every point of a superblock update, with and without torn writes. */
static void
test_sb_update_crash_cycles(void)
{
	struct nvx_crashsim *cs = nvx_crashsim_create(TEST_DISK_BLOCKS);
	struct nvx_blkdev dev, idev;
	struct nvx_mount_info mi;
	struct nvx_rng r;
	struct inj j;
	nvx_superblock_t sb, m;
	unsigned cycles = 4000, completed = 0, rolled_forward = 0;

	nvx_rng_seed(&r, 42);
	nvx_blkdev_from_crashsim(&dev, cs);
	CU_ASSERT_EQUAL_FATAL(nvx_format(&dev, &g_plain, &sb), 0);
	for (unsigned c = 0; c < cycles; c++) {
		uint64_t acked = sb.generation;
		int rc;

		snprintf(sb.label, sizeof(sb.label), "gen-%llu", (unsigned long long)(acked + 1));
		inj_wrap(&idev, &j, &dev, (int)nvx_rng_below(&r, 5)); /* 4 ops = complete update */
		rc = nvx_sb_update(&idev, &sb);
		nvx_crashsim_crash(cs, nvx_rng_next(&r), (unsigned)nvx_rng_below(&r, 101),
				   nvx_rng_pct(&r, 50) ? NVX_CS_CRASH_TEAR_SECTORS : 0);

		CU_ASSERT_EQUAL_FATAL(nvx_mount(&dev, &m, &mi), 0);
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
	nvx_crashsim_destroy(cs);
}

/* ------------------------------------------------------------ slab allocator */
static void
test_slabmap_alloc_free(void)
{
	struct nvx_slabmap *m = nvx_slabmap_create(130); /* spans 3 words */
	uint32_t s, seen[130] = {0};

	for (int i = 0; i < 130; i++) {
		CU_ASSERT_EQUAL_FATAL(nvx_slabmap_alloc(m, &s), 0);
		CU_ASSERT_FATAL(s < 130);
		CU_ASSERT_EQUAL(seen[s]++, 0);
	}
	CU_ASSERT_EQUAL(nvx_slabmap_used(m), 130);
	CU_ASSERT_EQUAL(nvx_slabmap_alloc(m, &s), -ENOSPC);
	CU_ASSERT_EQUAL(nvx_slabmap_free(m, 130), -EINVAL);
	CU_ASSERT_EQUAL(nvx_slabmap_free(m, 64), 0);
	CU_ASSERT_EQUAL(nvx_slabmap_free(m, 64), -EINVAL); /* double free */
	CU_ASSERT_EQUAL(nvx_slabmap_alloc(m, &s), 0);
	CU_ASSERT_EQUAL(s, 64);
	CU_ASSERT_EQUAL(nvx_slabmap_is_used(m, 64), 1);
	nvx_slabmap_destroy(m);
}

static void
snapshot(const struct nvx_slabmap *m, uint8_t *bits)
{
	for (uint32_t i = 0; i < nvx_slabmap_nslabs(m); i++) {
		bits[i] = (uint8_t)nvx_slabmap_is_used(m, i);
	}
}

static void
test_slabmap_persist_crash_cycles(void)
{
	struct nvx_crashsim *cs = nvx_crashsim_create(TEST_DISK_BLOCKS);
	struct nvx_blkdev dev, idev;
	struct nvx_layout l;
	struct nvx_slabmap *m, *ld;
	struct nvx_rng r;
	struct inj j;
	nvx_superblock_t sb;
	uint8_t acked[64], inflight[64], got[64];
	unsigned cycles = 3000;

	nvx_rng_seed(&r, 7);
	nvx_blkdev_from_crashsim(&dev, cs);
	CU_ASSERT_EQUAL_FATAL(nvx_format(&dev, &g_plain, &sb), 0);
	nvx_sb_to_layout(&sb, &l);
	CU_ASSERT_FATAL(l.nslabs <= 64);
	CU_ASSERT_EQUAL_FATAL(nvx_slabmap_load(&dev, &l, &m), 0);
	CU_ASSERT_EQUAL(nvx_slabmap_used(m), 0);
	snapshot(m, acked);

	for (unsigned c = 0; c < cycles; c++) {
		int rc;

		for (int k = 0; k < 3; k++) { /* change some allocations */
			uint32_t s = (uint32_t)nvx_rng_below(&r, l.nslabs);

			if (nvx_slabmap_is_used(m, s)) {
				nvx_slabmap_free(m, s);
			} else {
				nvx_slabmap_alloc(m, &s);
			}
		}
		snapshot(m, inflight);
		inj_wrap(&idev, &j, &dev, (int)nvx_rng_below(&r, 3)); /* 2 ops = complete save */
		rc = nvx_slabmap_save(m, &idev, &l);
		nvx_crashsim_crash(cs, nvx_rng_next(&r), (unsigned)nvx_rng_below(&r, 101),
				   nvx_rng_pct(&r, 50) ? NVX_CS_CRASH_TEAR_SECTORS : 0);

		CU_ASSERT_EQUAL_FATAL(nvx_slabmap_load(&dev, &l, &ld), 0);
		snapshot(ld, got);
		if (rc == 0) {
			CU_ASSERT_EQUAL_FATAL(memcmp(got, inflight, l.nslabs), 0);
		} else {
			CU_ASSERT_FATAL(memcmp(got, acked, l.nslabs) == 0 || memcmp(got, inflight, l.nslabs) == 0);
		}
		memcpy(acked, got, l.nslabs);
		nvx_slabmap_destroy(m);
		m = ld; /* "restart": continue from what is on disk */
	}
	printf("\n    %u slab-map power cuts: always the last saved or the in-flight map ", cycles);
	nvx_slabmap_destroy(m);
	nvx_crashsim_destroy(cs);
}

/* ------------------------------------------------------------ real file, reopen */
static void
test_file_format_reopen(void)
{
	char path[] = "/tmp/nvx_fmt_XXXXXX";
	int fd = mkstemp(path);
	struct nvx_blkdev dev;
	struct nvx_layout l;
	struct nvx_slabmap *m;
	nvx_superblock_t f, sb;
	uint32_t s;

	CU_ASSERT_FATAL(fd >= 0);
	close(fd);
	CU_ASSERT_EQUAL_FATAL(nvx_blkdev_open_file(&dev, path, 1, 1ull << 30), 0); /* sparse 1 GiB */
	CU_ASSERT_EQUAL_FATAL(nvx_format(&dev, &g_plain, &f), 0);
	nvx_sb_to_layout(&f, &l);
	CU_ASSERT_EQUAL_FATAL(nvx_slabmap_load(&dev, &l, &m), 0);
	nvx_slabmap_alloc(m, &s);
	nvx_slabmap_alloc(m, &s);
	CU_ASSERT_EQUAL(nvx_slabmap_save(m, &dev, &l), 0);
	nvx_slabmap_destroy(m);
	nvx_blkdev_close_file(&dev);

	CU_ASSERT_EQUAL_FATAL(nvx_blkdev_open_file(&dev, path, 0, 0), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_mount(&dev, &sb, NULL), 0);
	CU_ASSERT_EQUAL(memcmp(sb.pool_uuid, f.pool_uuid, 16), 0);
	CU_ASSERT_EQUAL_FATAL(nvx_slabmap_load(&dev, &l, &m), 0);
	CU_ASSERT_EQUAL(nvx_slabmap_used(m), 2);
	nvx_slabmap_destroy(m);
	nvx_blkdev_close_file(&dev);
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
