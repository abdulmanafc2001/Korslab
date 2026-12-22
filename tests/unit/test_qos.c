#include "korslab/qos.h"

#include <CUnit/Basic.h>
#include <stdint.h>

static struct nvx_qos q;

static void
test_disabled_and_stats(void)
{
	struct nvx_qos_stats s;
	uint64_t wait = 99;

	nvx_qos_init(&q, 0, 0, 0, 0);
	CU_ASSERT_TRUE(nvx_qos_acquire(&q, 1, 1ull << 40, 0, &wait));
	CU_ASSERT_EQUAL(wait, 0);
	nvx_qos_note_throttle(&q, 2, 4096, 123);
	nvx_qos_get_stats(&q, &s);
	CU_ASSERT_EQUAL(s.max_iops, 0);
	CU_ASSERT_EQUAL(s.max_bytes_per_sec, 0);
	CU_ASSERT_EQUAL(s.burst_iops, 0);
	CU_ASSERT_EQUAL(s.ops, 1);
	CU_ASSERT_EQUAL(s.bytes, 1ull << 40);
	CU_ASSERT_EQUAL(s.throttled_ops, 2);
	CU_ASSERT_EQUAL(s.throttled_bytes, 4096);
	CU_ASSERT_EQUAL(s.wait_ns, 123);
}

static void
test_iops_burst(void)
{
	uint64_t wait = 0, now = 0;

	nvx_qos_init(&q, 100, 0, 10, 0);
	CU_ASSERT_TRUE(nvx_qos_acquire(&q, 10, 0, now, &wait));
	CU_ASSERT_FALSE(nvx_qos_acquire(&q, 1, 0, now, &wait));
	CU_ASSERT_TRUE(wait >= 9000000 && wait <= 10000001);
	now += wait;
	CU_ASSERT_TRUE(nvx_qos_acquire(&q, 1, 0, now, &wait));
	CU_ASSERT_FALSE(nvx_qos_acquire(&q, 5, 0, now, &wait));
	CU_ASSERT_TRUE(wait >= 49000000 && wait <= 50000001);
	now += wait;
	CU_ASSERT_TRUE(nvx_qos_acquire(&q, 5, 0, now, &wait));
}

static void
test_bandwidth(void)
{
	uint64_t wait = 0;

	nvx_qos_init(&q, 0, 1000000, 0, 0);
	CU_ASSERT_TRUE(nvx_qos_acquire(&q, 1000, 1000000, 0, &wait));
	CU_ASSERT_FALSE(nvx_qos_acquire(&q, 1, 500000, 0, &wait));
	CU_ASSERT_TRUE(wait >= 499000000 && wait <= 500000001);
	CU_ASSERT_TRUE(nvx_qos_acquire(&q, 1, 500000, wait, &wait));
}

static void
test_oversized(void)
{
	uint64_t wait = 0;

	nvx_qos_init(&q, 10, 0, 2, 0);
	CU_ASSERT_TRUE(nvx_qos_acquire(&q, 5, 0, 0, &wait));
	CU_ASSERT_FALSE(nvx_qos_acquire(&q, 1, 0, 0, &wait));
	CU_ASSERT_TRUE(wait >= 399000000 && wait <= 400000001);
	CU_ASSERT_TRUE(nvx_qos_acquire(&q, 1, 0, wait, &wait));
}

static void
test_reconfigure(void)
{
	struct nvx_qos_stats s;
	uint64_t wait = 0;

	nvx_qos_init(&q, 0, 0, 0, 1000000000ull);
	CU_ASSERT_TRUE(nvx_qos_acquire(&q, 1000, 1000, 1000000000ull, &wait));
	nvx_qos_configure(&q, 100, 0, 10, 1000000000ull);
	CU_ASSERT_TRUE(nvx_qos_acquire(&q, 10, 0, 1000000000ull, &wait));
	CU_ASSERT_FALSE(nvx_qos_acquire(&q, 1, 0, 1000000000ull, &wait));
	nvx_qos_configure(&q, 100, 0, 10, 1000000000ull);
	CU_ASSERT_FALSE(nvx_qos_acquire(&q, 1, 0, 1000000000ull, &wait));
	nvx_qos_configure(&q, 0, 0, 0, 1000000000ull);
	CU_ASSERT_TRUE(nvx_qos_acquire(&q, 10000, 10000, 1000000000ull, &wait));
	nvx_qos_configure(&q, 50, 0, 5, 1000000000ull);
	CU_ASSERT_TRUE(nvx_qos_acquire(&q, 5, 0, 1000000000ull, &wait));
	nvx_qos_get_stats(&q, &s);
	CU_ASSERT_EQUAL(s.max_iops, 50);
	CU_ASSERT_EQUAL(s.ops, 11015);
}

int
main(void)
{
	CU_pSuite s;

	if (CU_initialize_registry() != CUE_SUCCESS) {
		return 1;
	}
	s = CU_add_suite("qos", NULL, NULL);
	CU_add_test(s, "disabled limits and stats", test_disabled_and_stats);
	CU_add_test(s, "IOPS rate and burst depth", test_iops_burst);
	CU_add_test(s, "bandwidth rate", test_bandwidth);
	CU_add_test(s, "oversized request borrows and repays", test_oversized);
	CU_add_test(s, "reconfigure preserves tokens and counters", test_reconfigure);
	CU_basic_set_mode(CU_BRM_VERBOSE);
	CU_basic_run_tests();
	int failed = CU_get_number_of_failures();
	CU_cleanup_registry();
	return failed ? 1 : 0;
}
