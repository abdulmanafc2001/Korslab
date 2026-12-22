#include "korslab/crypto.h"

#include <errno.h>
#include <stddef.h>
#include <string.h>

#include <isa-l_crypto/aes_xts.h>

static void
secure_zero(void *p, size_t n)
{
	volatile uint8_t *v = p;

	while (n--) {
		*v++ = 0;
	}
}

int
nvx_xts_init(struct nvx_xts *ctx, const uint8_t key[NVX_XTS_KEY_SIZE])
{
	if (!ctx || !key) {
		return -EINVAL;
	}
	memcpy(ctx->key, key, NVX_XTS_KEY_SIZE);
	ctx->ready = true;
	return 0;
}

void
nvx_xts_wipe(struct nvx_xts *ctx)
{
	if (!ctx) {
		return;
	}
	secure_zero(ctx->key, sizeof(ctx->key));
	ctx->ready = false;
}

static int
xts_crypt(struct nvx_xts *ctx, uint64_t lba, uint32_t nblocks, const void *in, void *out, bool encrypt)
{
	const uint8_t *src = in;
	uint8_t *dst = out;

	if (!ctx || !ctx->ready) {
		return -EINVAL;
	}
	if (nblocks == 0) {
		return 0;
	}
	if (!src || !dst) {
		return -EINVAL;
	}
	for (uint32_t i = 0; i < nblocks; i++) {
		uint8_t tweak[16] = { 0 };
		uint64_t unit = lba + i;
		size_t off = (size_t)i * NVX_XTS_DATA_UNIT;
		int rc;

		for (unsigned j = 0; j < 8; j++) {
			tweak[j] = (uint8_t)(unit >> (8 * j));
		}
		if (encrypt) {
			rc = isal_aes_xts_enc_256(ctx->key + 32, ctx->key, tweak, NVX_XTS_DATA_UNIT,
						  src + off, dst + off);
		} else {
			rc = isal_aes_xts_dec_256(ctx->key + 32, ctx->key, tweak, NVX_XTS_DATA_UNIT,
						  src + off, dst + off);
		}
		if (rc != 0) {
			return -EIO;
		}
	}
	return 0;
}

int
nvx_xts_encrypt(struct nvx_xts *ctx, uint64_t lba, uint32_t nblocks, const void *in, void *out)
{
	return xts_crypt(ctx, lba, nblocks, in, out, true);
}

int
nvx_xts_decrypt(struct nvx_xts *ctx, uint64_t lba, uint32_t nblocks, const void *in, void *out)
{
	return xts_crypt(ctx, lba, nblocks, in, out, false);
}
