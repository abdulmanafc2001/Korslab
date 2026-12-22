#include "korslab/crypto.h"

#include <CUnit/Basic.h>
#include <errno.h>
#include <stdint.h>
#include <string.h>

static void
fill_key(uint8_t key[NVX_XTS_KEY_SIZE], uint8_t seed)
{
	for (uint32_t i = 0; i < NVX_XTS_KEY_SIZE; i++) {
		key[i] = (uint8_t)(seed + i);
	}
}

static void
test_roundtrip(void)
{
	uint8_t key[NVX_XTS_KEY_SIZE], pt[NVX_XTS_DATA_UNIT], ct[NVX_XTS_DATA_UNIT], out[NVX_XTS_DATA_UNIT];
	struct nvx_xts ctx = { 0 };

	fill_key(key, 0x10);
	for (uint32_t i = 0; i < sizeof(pt); i++) {
		pt[i] = (uint8_t)(i * 13 + 7);
	}
	CU_ASSERT_EQUAL(nvx_xts_init(&ctx, key), 0);
	CU_ASSERT_EQUAL(nvx_xts_encrypt(&ctx, 0, 1, pt, ct), 0);
	CU_ASSERT_TRUE(memcmp(pt, ct, sizeof(pt)) != 0);
	CU_ASSERT_EQUAL(nvx_xts_decrypt(&ctx, 0, 1, ct, out), 0);
	CU_ASSERT_EQUAL(memcmp(pt, out, sizeof(pt)), 0);
	nvx_xts_wipe(&ctx);
}

static void
test_tweak_and_inplace(void)
{
	uint8_t key[NVX_XTS_KEY_SIZE], pt[NVX_XTS_DATA_UNIT * 2], a[NVX_XTS_DATA_UNIT * 2], b[NVX_XTS_DATA_UNIT * 2];
	struct nvx_xts ctx = { 0 };

	fill_key(key, 0x80);
	for (uint32_t i = 0; i < sizeof(pt); i++) {
		pt[i] = (uint8_t)(255 - (i & 0xff));
	}
	CU_ASSERT_EQUAL(nvx_xts_init(&ctx, key), 0);
	CU_ASSERT_EQUAL(nvx_xts_encrypt(&ctx, 5, 2, pt, a), 0);
	CU_ASSERT_EQUAL(nvx_xts_encrypt(&ctx, 5, 2, pt, b), 0);
	CU_ASSERT_EQUAL(memcmp(a, b, sizeof(a)), 0);
	/* Different logical block numbers use different tweaks. */
	CU_ASSERT_EQUAL(nvx_xts_encrypt(&ctx, 6, 2, pt, b), 0);
	CU_ASSERT_TRUE(memcmp(a, b, sizeof(a)) != 0);
	/* Blocks inside one request are independent units. */
	CU_ASSERT_EQUAL(nvx_xts_encrypt(&ctx, 5, 1, pt, b), 0);
	CU_ASSERT_EQUAL(memcmp(a, b, NVX_XTS_DATA_UNIT), 0);
	CU_ASSERT_TRUE(memcmp(a + NVX_XTS_DATA_UNIT, b + NVX_XTS_DATA_UNIT, NVX_XTS_DATA_UNIT) != 0);

	/* In-place works. */
	memcpy(b, pt, sizeof(pt));
	CU_ASSERT_EQUAL(nvx_xts_encrypt(&ctx, 5, 2, b, b), 0);
	CU_ASSERT_EQUAL(memcmp(a, b, sizeof(a)), 0);
	CU_ASSERT_EQUAL(nvx_xts_decrypt(&ctx, 5, 2, b, b), 0);
	CU_ASSERT_EQUAL(memcmp(pt, b, sizeof(pt)), 0);
	nvx_xts_wipe(&ctx);
}

static void
test_wipe_and_errors(void)
{
	uint8_t key[NVX_XTS_KEY_SIZE], pt[NVX_XTS_DATA_UNIT] = { 1 }, out[NVX_XTS_DATA_UNIT];
	struct nvx_xts ctx = { 0 };

	fill_key(key, 0x33);
	CU_ASSERT_EQUAL(nvx_xts_init(NULL, key), -EINVAL);
	CU_ASSERT_EQUAL(nvx_xts_init(&ctx, NULL), -EINVAL);
	CU_ASSERT_EQUAL(nvx_xts_encrypt(&ctx, 0, 1, pt, out), -EINVAL);
	CU_ASSERT_EQUAL(nvx_xts_init(&ctx, key), 0);
	CU_ASSERT_EQUAL(nvx_xts_encrypt(&ctx, 0, 0, pt, out), 0);
	CU_ASSERT_EQUAL(nvx_xts_encrypt(&ctx, 0, 1, NULL, out), -EINVAL);
	nvx_xts_wipe(&ctx);
	for (uint32_t i = 0; i < NVX_XTS_KEY_SIZE; i++) {
		CU_ASSERT_EQUAL(ctx.key[i], 0);
	}
	CU_ASSERT_FALSE(ctx.ready);
	CU_ASSERT_EQUAL(nvx_xts_decrypt(&ctx, 0, 1, pt, out), -EINVAL);
	nvx_xts_wipe(&ctx);
	nvx_xts_wipe(NULL);
}

int
main(void)
{
	CU_pSuite s;

	if (CU_initialize_registry() != CUE_SUCCESS) {
		return 1;
	}
	s = CU_add_suite("crypto", NULL, NULL);
	CU_add_test(s, "AES-256-XTS roundtrip", test_roundtrip);
	CU_add_test(s, "tweak per LBA and in-place buffers", test_tweak_and_inplace);
	CU_add_test(s, "wipe and invalid arguments", test_wipe_and_errors);
	CU_basic_set_mode(CU_BRM_VERBOSE);
	CU_basic_run_tests();
	int failed = CU_get_number_of_failures();
	CU_cleanup_registry();
	return failed ? 1 : 0;
}
