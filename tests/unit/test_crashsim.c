/* Unit tests for the crash simulator and the acknowledged-write checker. */
#include "korslab/ackcheck.h"
#include "korslab/crashsim.h"
#include "korslab/rng.h"

#include "spdk/crc32.h"

#include <CUnit/Basic.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BS NVX_CS_BLOCK_SIZE

static uint8_t g_buf[64 * BS];
static uint8_t g_rd[64 * BS];

static void
fill(uint8_t *p, size_t len, uint64_t seed)
{
	struct nvx_rng r;

	nvx_rng_seed(&r, seed);
	for (size_t i = 0; i < len; i += 8) {
		uint64_t v = nvx_rng_next(&r);
		memcpy(p + i, &v, 8);
	}
}

static int
cs_read_fn(void *ctx, uint64_t lba, void *buf)
{
	return nvx_crashsim_read(ctx, lba, 1, buf);
}

static int
zero_read_fn(void *ctx, uint64_t lba, void *buf)
{
	(void)ctx;
	(void)lba;
	memset(buf, 0, BS);
	return 0;
}

/* ------------------------------------------------------------------ */

static void
test_crc32c_vector(void)
{
	/* RFC 3720 / iSCSI check value */
	CU_ASSERT_EQUAL(spdk_crc32c_update("123456789", 9, ~0u) ^ ~0u, 0xE3069283u);
}

static void
test_bounds(void)
{
	struct nvx_crashsim *cs = nvx_crashsim_create(16);

	CU_ASSERT_PTR_NOT_NULL_FATAL(cs);
	CU_ASSERT_EQUAL(nvx_crashsim_write(cs, 16, 1, g_buf, 0), -EINVAL);
	CU_ASSERT_EQUAL(nvx_crashsim_write(cs, 15, 2, g_buf, 0), -EINVAL);
	CU_ASSERT_EQUAL(nvx_crashsim_write(cs, 0, 0, g_buf, 0), -EINVAL);
	CU_ASSERT_EQUAL(nvx_crashsim_read(cs, UINT64_MAX, 1, g_rd), -EINVAL);
	CU_ASSERT_EQUAL(nvx_crashsim_write(cs, 15, 1, g_buf, 0), 0);
	nvx_crashsim_destroy(cs);
}

static void
test_read_your_writes(void)
{
	struct nvx_crashsim *cs = nvx_crashsim_create(64);

	fill(g_buf, 8 * BS, 1);
	CU_ASSERT_EQUAL(nvx_crashsim_write(cs, 10, 8, g_buf, 0), 0);
	CU_ASSERT_EQUAL(nvx_crashsim_read(cs, 10, 8, g_rd), 0);
	CU_ASSERT_EQUAL(memcmp(g_buf, g_rd, 8 * BS), 0);
	nvx_crashsim_destroy(cs);
}

static void
test_unflushed_lost_at_pct0(void)
{
	struct nvx_crashsim *cs = nvx_crashsim_create(64);
	static const uint8_t zero[4 * BS];

	fill(g_buf, 4 * BS, 2);
	nvx_crashsim_write(cs, 0, 4, g_buf, 0);
	nvx_crashsim_crash(cs, 42, 0, 0);
	nvx_crashsim_read(cs, 0, 4, g_rd);
	CU_ASSERT_EQUAL(memcmp(g_rd, zero, sizeof(zero)), 0);
	nvx_crashsim_destroy(cs);
}

static void
test_unflushed_kept_at_pct100(void)
{
	struct nvx_crashsim *cs = nvx_crashsim_create(64);

	fill(g_buf, 4 * BS, 3);
	nvx_crashsim_write(cs, 0, 4, g_buf, 0);
	nvx_crashsim_crash(cs, 42, 100, 0);
	nvx_crashsim_read(cs, 0, 4, g_rd);
	CU_ASSERT_EQUAL(memcmp(g_rd, g_buf, 4 * BS), 0);
	nvx_crashsim_destroy(cs);
}

static void
test_flush_makes_durable(void)
{
	struct nvx_crashsim *cs = nvx_crashsim_create(64);

	fill(g_buf, 4 * BS, 4);
	nvx_crashsim_write(cs, 5, 4, g_buf, 0);
	nvx_crashsim_flush(cs);
	nvx_crashsim_crash(cs, 7, 0, 0);
	nvx_crashsim_read(cs, 5, 4, g_rd);
	CU_ASSERT_EQUAL(memcmp(g_rd, g_buf, 4 * BS), 0);
	nvx_crashsim_destroy(cs);
}

static void
test_fua_survives_and_is_not_overwritten_by_older(void)
{
	struct nvx_crashsim *cs = nvx_crashsim_create(64);
	uint8_t newer[BS];

	fill(g_buf, BS, 5);
	fill(newer, BS, 6);
	nvx_crashsim_write(cs, 3, 1, g_buf, 0);             /* cached, older */
	nvx_crashsim_write(cs, 3, 1, newer, NVX_CS_WRITE_FUA); /* durable, newer */
	nvx_crashsim_crash(cs, 9, 100, 0);                    /* older one is replayed first */
	nvx_crashsim_read(cs, 3, 1, g_rd);
	CU_ASSERT_EQUAL(memcmp(g_rd, newer, BS), 0);
	nvx_crashsim_destroy(cs);
}

static void
test_deterministic_replay(void)
{
	struct nvx_crashsim *a = nvx_crashsim_create(64), *b = nvx_crashsim_create(64);
	uint8_t ra[64 * BS];

	for (int i = 0; i < 20; i++) {
		fill(g_buf, 4 * BS, 100 + i);
		nvx_crashsim_write(a, (uint64_t)(i * 3) % 60, 4, g_buf, 0);
		nvx_crashsim_write(b, (uint64_t)(i * 3) % 60, 4, g_buf, 0);
	}
	nvx_crashsim_crash(a, 1234, 50, NVX_CS_CRASH_TEAR_SECTORS);
	nvx_crashsim_crash(b, 1234, 50, NVX_CS_CRASH_TEAR_SECTORS);
	nvx_crashsim_read(a, 0, 64, ra);
	nvx_crashsim_read(b, 0, 64, g_rd);
	CU_ASSERT_EQUAL(memcmp(ra, g_rd, 64 * BS), 0);
	nvx_crashsim_destroy(a);
	nvx_crashsim_destroy(b);
}

static void
test_checker_catches_lost_flushed_write(void)
{
	struct nvx_ackcheck *ac = nvx_ackcheck_create(8);
	struct nvx_ackcheck_report rep;

	fill(g_buf, BS, 7);
	nvx_ackcheck_on_write_ack(ac, 2, 1, g_buf, 0);
	nvx_ackcheck_on_flush_ack(ac);
	/* a buggy "device" that returns zeroes after the crash */
	CU_ASSERT_EQUAL(nvx_ackcheck_verify(ac, 0, zero_read_fn, NULL, &rep), -EIO);
	CU_ASSERT_EQUAL(rep.violations, 1);
	CU_ASSERT_EQUAL(rep.first_bad_lba, 2);
	nvx_ackcheck_destroy(ac);
}

static void
test_checker_accepts_lost_unflushed_write(void)
{
	struct nvx_ackcheck *ac = nvx_ackcheck_create(8);
	struct nvx_ackcheck_report rep;

	fill(g_buf, BS, 8);
	nvx_ackcheck_on_write_ack(ac, 2, 1, g_buf, 0); /* never flushed: losing it is legal */
	CU_ASSERT_EQUAL(nvx_ackcheck_verify(ac, 1, zero_read_fn, NULL, &rep), 0);
	CU_ASSERT_EQUAL(rep.violations, 0);
	CU_ASSERT_EQUAL(rep.blocks_checked, 8);
	nvx_ackcheck_destroy(ac);
}

/*
 * Random workload against the 4 KB-atomic device, crash, verify. This is the Week 2
 * acceptance gate: 10,000 crash cycles, zero violations.
 */
static uint64_t
run_cycles(uint64_t seed0, unsigned cycles, unsigned crash_flags)
{
	const uint64_t nblocks = 1024;
	struct nvx_crashsim *cs = nvx_crashsim_create(nblocks);
	struct nvx_ackcheck *ac = nvx_ackcheck_create(nblocks);
	struct nvx_rng r;
	uint64_t violations = 0;

	CU_ASSERT_PTR_NOT_NULL_FATAL(cs);
	CU_ASSERT_PTR_NOT_NULL_FATAL(ac);
	nvx_rng_seed(&r, seed0);
	for (unsigned c = 0; c < cycles; c++) {
		unsigned nops = 1 + (unsigned)nvx_rng_below(&r, 20);
		struct nvx_ackcheck_report rep;
		int rc;

		for (unsigned i = 0; i < nops; i++) {
			unsigned kind = (unsigned)nvx_rng_below(&r, 100);

			if (kind < 20) {
				nvx_crashsim_flush(cs);
				nvx_ackcheck_on_flush_ack(ac);
			} else {
				uint32_t n = 1 + (uint32_t)nvx_rng_below(&r, 4);
				uint64_t lba = nvx_rng_below(&r, nblocks - n + 1);
				int fua = kind < 25;

				fill(g_buf, (size_t)n * BS, nvx_rng_next(&r));
				CU_ASSERT_EQUAL_FATAL(nvx_crashsim_write(cs, lba, n, g_buf, fua ? NVX_CS_WRITE_FUA : 0), 0);
				nvx_ackcheck_on_write_ack(ac, lba, n, g_buf, fua);
			}
		}
		nvx_crashsim_crash(cs, nvx_rng_next(&r), (unsigned)nvx_rng_below(&r, 101), crash_flags);
		rc = nvx_ackcheck_verify(ac, c % 500 == 0, cs_read_fn, cs, &rep);
		CU_ASSERT_TRUE_FATAL(rc == 0 || rc == -EIO);
		violations += rep.violations;
	}
	nvx_ackcheck_destroy(ac);
	nvx_crashsim_destroy(cs);
	return violations;
}

static void
test_10000_crash_cycles_atomic_4k(void)
{
	uint64_t v = run_cycles(0xC0FFEE, 10000, 0);

	printf("\n    10000 crash cycles (4 KB atomic): %llu violations ", (unsigned long long)v);
	CU_ASSERT_EQUAL(v, 0);
}

static void
test_checker_detects_torn_sectors(void)
{
	/* Without 4 KB atomicity, blocks come back half old, half new: the checker must see it. */
	uint64_t v = run_cycles(0xBADC0DE, 200, NVX_CS_CRASH_TEAR_SECTORS);

	printf("\n    200 crash cycles (512 B tearing): %llu torn blocks detected ", (unsigned long long)v);
	CU_ASSERT_TRUE(v > 0);
}

int
main(void)
{
	CU_pSuite s;
	unsigned failures;

	if (CU_initialize_registry() != CUE_SUCCESS) {
		return 2;
	}
	s = CU_add_suite("crashsim", NULL, NULL);
	CU_add_test(s, "crc32c check vector", test_crc32c_vector);
	CU_add_test(s, "bounds", test_bounds);
	CU_add_test(s, "read your writes", test_read_your_writes);
	CU_add_test(s, "unflushed lost at 0%", test_unflushed_lost_at_pct0);
	CU_add_test(s, "unflushed kept at 100%", test_unflushed_kept_at_pct100);
	CU_add_test(s, "flush makes durable", test_flush_makes_durable);
	CU_add_test(s, "FUA survives, not overwritten by older", test_fua_survives_and_is_not_overwritten_by_older);
	CU_add_test(s, "deterministic replay", test_deterministic_replay);
	CU_add_test(s, "checker catches lost flushed write", test_checker_catches_lost_flushed_write);
	CU_add_test(s, "checker accepts lost unflushed write", test_checker_accepts_lost_unflushed_write);
	CU_add_test(s, "10000 crash cycles, 4 KB atomic", test_10000_crash_cycles_atomic_4k);
	CU_add_test(s, "checker detects torn sectors", test_checker_detects_torn_sectors);
	CU_basic_set_mode(CU_BRM_VERBOSE);
	CU_basic_run_tests();
	failures = CU_get_number_of_failures();
	CU_cleanup_registry();
	return failures ? 1 : 0;
}
