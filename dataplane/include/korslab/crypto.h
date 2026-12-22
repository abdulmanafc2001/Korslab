/*
 * AES-256-XTS encryption for Nexus data units (docs/phase2-plan.md M10).
 *
 * The key is 64 bytes: key[0..31] encrypts data, key[32..63] encrypts the tweak.
 * Every 4 KiB data unit is encrypted on its own with the little-endian 64-bit unit
 * number (the client LBA) as the first half of the 128-bit XTS tweak and zeroes in
 * the second half. Metadata bitmaps are not encrypted.
 */
#ifndef NVX_CRYPTO_H
#define NVX_CRYPTO_H

#include <stdbool.h>
#include <stdint.h>

#define NVX_XTS_KEY_SIZE 64u
#define NVX_XTS_DATA_UNIT 4096u

struct nvx_xts {
	uint8_t key[NVX_XTS_KEY_SIZE];
	bool ready;
};

/* Copies the key into ctx (the caller wipes its copy). Returns 0 or -EINVAL. */
int nvx_xts_init(struct nvx_xts *ctx, const uint8_t key[NVX_XTS_KEY_SIZE]);

/* Overwrites the key and marks ctx unusable. Safe on zeroed or already wiped ctx. */
void nvx_xts_wipe(struct nvx_xts *ctx);

/*
 * Encrypt/decrypt nblocks data units starting at logical block lba. Buffers may be
 * equal (in-place). Returns 0, -EINVAL, or -EIO if ISA-L reports a failure.
 */
int nvx_xts_encrypt(struct nvx_xts *ctx, uint64_t lba, uint32_t nblocks, const void *in, void *out);
int nvx_xts_decrypt(struct nvx_xts *ctx, uint64_t lba, uint32_t nblocks, const void *in, void *out);

#endif
