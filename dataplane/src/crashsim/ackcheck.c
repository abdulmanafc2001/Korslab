#include "korslab/ackcheck.h"
#include "korslab/crashsim.h"

#include "spdk/crc32.h"

#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

struct ac_block {
	uint32_t durable;   /* last value that must survive */
	uint32_t ncand, capcand;
	uint32_t *cand;     /* values acknowledged since then (may or may not survive) */
	bool dirty;         /* touched since last verify */
};

struct nvx_ackcheck {
	uint64_t num_blocks;
	struct ac_block *b;
	uint64_t *dirty;    /* list of dirty LBAs */
	uint64_t ndirty;
};

uint32_t
nvx_crc32c_block(const void *buf4k)
{
	return spdk_crc32c_update(buf4k, NVX_CS_BLOCK_SIZE, ~0u) ^ ~0u;
}

struct nvx_ackcheck *
nvx_ackcheck_create(uint64_t num_blocks)
{
	struct nvx_ackcheck *ac = calloc(1, sizeof(*ac));
	static const uint8_t zero[NVX_CS_BLOCK_SIZE];
	uint32_t zcrc = nvx_crc32c_block(zero);

	if (!ac) {
		return NULL;
	}
	ac->num_blocks = num_blocks;
	ac->b = calloc(num_blocks, sizeof(*ac->b));
	ac->dirty = calloc(num_blocks, sizeof(*ac->dirty));
	if (!ac->b || !ac->dirty) {
		nvx_ackcheck_destroy(ac);
		return NULL;
	}
	for (uint64_t i = 0; i < num_blocks; i++) {
		ac->b[i].durable = zcrc;
	}
	return ac;
}

void
nvx_ackcheck_destroy(struct nvx_ackcheck *ac)
{
	if (!ac) {
		return;
	}
	if (ac->b) {
		for (uint64_t i = 0; i < ac->num_blocks; i++) {
			free(ac->b[i].cand);
		}
	}
	free(ac->b);
	free(ac->dirty);
	free(ac);
}

static void
mark_dirty(struct nvx_ackcheck *ac, uint64_t lba)
{
	if (!ac->b[lba].dirty) {
		ac->b[lba].dirty = true;
		ac->dirty[ac->ndirty++] = lba;
	}
}

int
nvx_ackcheck_on_write_ack(struct nvx_ackcheck *ac, uint64_t lba, uint32_t nblocks, const void *buf, int durable)
{
	const uint8_t *p = buf;

	if (nblocks == 0 || lba >= ac->num_blocks || nblocks > ac->num_blocks - lba) {
		return -EINVAL;
	}
	for (uint32_t i = 0; i < nblocks; i++) {
		struct ac_block *b = &ac->b[lba + i];
		uint32_t crc = nvx_crc32c_block(p + (size_t)i * NVX_CS_BLOCK_SIZE);

		mark_dirty(ac, lba + i);
		if (durable) {
			b->durable = crc;
			b->ncand = 0;
			continue;
		}
		if (b->ncand == b->capcand) {
			uint32_t ncap = b->capcand ? b->capcand * 2 : 4;
			uint32_t *nc = realloc(b->cand, ncap * sizeof(*nc));

			if (!nc) {
				return -ENOMEM;
			}
			b->cand = nc;
			b->capcand = ncap;
		}
		b->cand[b->ncand++] = crc;
	}
	return 0;
}

void
nvx_ackcheck_set_durable(struct nvx_ackcheck *ac, uint64_t lba, uint32_t crc)
{
	if (lba < ac->num_blocks) {
		ac->b[lba].durable = crc;
		ac->b[lba].ncand = 0;
	}
}

void
nvx_ackcheck_on_flush_ack(struct nvx_ackcheck *ac)
{
	for (uint64_t i = 0; i < ac->ndirty; i++) {
		struct ac_block *b = &ac->b[ac->dirty[i]];

		if (b->ncand) {
			b->durable = b->cand[b->ncand - 1];
			b->ncand = 0;
		}
	}
}

static bool
acceptable(const struct ac_block *b, uint32_t crc)
{
	if (crc == b->durable) {
		return true;
	}
	for (uint32_t i = 0; i < b->ncand; i++) {
		if (crc == b->cand[i]) {
			return true;
		}
	}
	return false;
}

static int
check_one(struct nvx_ackcheck *ac, uint64_t lba, uint8_t *buf, nvx_ackcheck_read_fn read_fn, void *ctx,
	  struct nvx_ackcheck_report *rep)
{
	struct ac_block *b = &ac->b[lba];
	uint32_t crc;
	int rc = read_fn(ctx, lba, buf);

	if (rc) {
		return rc;
	}
	crc = nvx_crc32c_block(buf);
	rep->blocks_checked++;
	if (!acceptable(b, crc)) {
		if (rep->violations++ == 0) {
			rep->first_bad_lba = lba;
			rep->first_bad_crc = crc;
			rep->first_expected_crc = b->durable;
		}
	}
	/* Adopt what survived as the new baseline. */
	b->durable = crc;
	b->ncand = 0;
	b->dirty = false;
	return 0;
}

int
nvx_ackcheck_verify(struct nvx_ackcheck *ac, int full, nvx_ackcheck_read_fn read_fn, void *ctx,
		    struct nvx_ackcheck_report *rep)
{
	uint8_t *buf = malloc(NVX_CS_BLOCK_SIZE);
	int rc = 0;

	memset(rep, 0, sizeof(*rep));
	if (!buf) {
		return -ENOMEM;
	}
	if (full) {
		for (uint64_t lba = 0; lba < ac->num_blocks && !rc; lba++) {
			rc = check_one(ac, lba, buf, read_fn, ctx, rep);
		}
	} else {
		for (uint64_t i = 0; i < ac->ndirty && !rc; i++) {
			rc = check_one(ac, ac->dirty[i], buf, read_fn, ctx, rep);
		}
	}
	if (!rc) {
		for (uint64_t i = 0; i < ac->ndirty; i++) {
			ac->b[ac->dirty[i]].dirty = false;
		}
		ac->ndirty = 0;
	}
	free(buf);
	return rc ? rc : (rep->violations ? -EIO : 0);
}
