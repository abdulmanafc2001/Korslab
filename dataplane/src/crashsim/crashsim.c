#include "korslab/crashsim.h"
#include "korslab/rng.h"

#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

struct cs_pending {
	uint64_t lba;
	uint32_t nblocks;
	bool fua;
	uint8_t *data;
};

struct nvx_crashsim {
	uint64_t num_blocks;
	uint8_t *durable;   /* what survives a power cut */
	uint8_t *visible;   /* what reads return now */
	struct cs_pending *log;
	size_t nlog, caplog;
	struct nvx_crashsim_stats st;
};

static inline size_t
off(uint64_t lba)
{
	return (size_t)lba * NVX_CS_BLOCK_SIZE;
}

static bool
in_range(const struct nvx_crashsim *cs, uint64_t lba, uint32_t nblocks)
{
	return nblocks > 0 && lba < cs->num_blocks && nblocks <= cs->num_blocks - lba;
}

struct nvx_crashsim *
nvx_crashsim_create(uint64_t num_blocks)
{
	struct nvx_crashsim *cs;

	if (num_blocks == 0) {
		return NULL;
	}
	cs = calloc(1, sizeof(*cs));
	if (!cs) {
		return NULL;
	}
	cs->num_blocks = num_blocks;
	cs->durable = calloc(num_blocks, NVX_CS_BLOCK_SIZE);
	cs->visible = calloc(num_blocks, NVX_CS_BLOCK_SIZE);
	if (!cs->durable || !cs->visible) {
		nvx_crashsim_destroy(cs);
		return NULL;
	}
	return cs;
}

static void
drop_log(struct nvx_crashsim *cs)
{
	for (size_t i = 0; i < cs->nlog; i++) {
		free(cs->log[i].data);
	}
	cs->nlog = 0;
	cs->st.pending_writes = 0;
}

void
nvx_crashsim_destroy(struct nvx_crashsim *cs)
{
	if (!cs) {
		return;
	}
	drop_log(cs);
	free(cs->log);
	free(cs->durable);
	free(cs->visible);
	free(cs);
}

uint64_t
nvx_crashsim_num_blocks(const struct nvx_crashsim *cs)
{
	return cs->num_blocks;
}

int
nvx_crashsim_write(struct nvx_crashsim *cs, uint64_t lba, uint32_t nblocks, const void *buf, unsigned flags)
{
	size_t len;
	bool fua = flags & NVX_CS_WRITE_FUA;

	if (!in_range(cs, lba, nblocks)) {
		return -EINVAL;
	}
	len = (size_t)nblocks * NVX_CS_BLOCK_SIZE;

	/*
	 * A FUA write with an empty cache goes straight to media. Otherwise it is logged too
	 * (marked always-persist), so an older cached write to the same block can never be
	 * replayed on top of it during a crash.
	 */
	if (!fua || cs->nlog > 0) {
		struct cs_pending *p;

		if (cs->nlog == cs->caplog) {
			size_t ncap = cs->caplog ? cs->caplog * 2 : 64;
			struct cs_pending *nl = realloc(cs->log, ncap * sizeof(*nl));

			if (!nl) {
				return -ENOMEM;
			}
			cs->log = nl;
			cs->caplog = ncap;
		}
		p = &cs->log[cs->nlog];
		p->data = malloc(len);
		if (!p->data) {
			return -ENOMEM;
		}
		memcpy(p->data, buf, len);
		p->lba = lba;
		p->nblocks = nblocks;
		p->fua = fua;
		cs->nlog++;
		cs->st.pending_writes = cs->nlog;
	}
	memcpy(cs->visible + off(lba), buf, len);
	if (fua) {
		memcpy(cs->durable + off(lba), buf, len);
	}
	cs->st.writes++;
	return 0;
}

int
nvx_crashsim_read(struct nvx_crashsim *cs, uint64_t lba, uint32_t nblocks, void *buf)
{
	if (!in_range(cs, lba, nblocks)) {
		return -EINVAL;
	}
	memcpy(buf, cs->visible + off(lba), (size_t)nblocks * NVX_CS_BLOCK_SIZE);
	cs->st.reads++;
	return 0;
}

int
nvx_crashsim_flush(struct nvx_crashsim *cs)
{
	for (size_t i = 0; i < cs->nlog; i++) {
		const struct cs_pending *p = &cs->log[i];

		memcpy(cs->durable + off(p->lba), cs->visible + off(p->lba), (size_t)p->nblocks * NVX_CS_BLOCK_SIZE);
	}
	drop_log(cs);
	cs->st.flushes++;
	return 0;
}

void
nvx_crashsim_crash(struct nvx_crashsim *cs, uint64_t seed, unsigned persist_pct, unsigned flags)
{
	struct nvx_rng rng;
	size_t unit = (flags & NVX_CS_CRASH_TEAR_SECTORS) ? NVX_CS_SECTOR_SIZE : NVX_CS_BLOCK_SIZE;

	nvx_rng_seed(&rng, seed);
	if (persist_pct > 100) {
		persist_pct = 100;
	}

	/*
	 * Replay the log in order, keeping each unit independently. The final content of a
	 * unit is therefore its last kept version, which can be any pending version or the
	 * old durable data: this covers reordering inside the drive cache.
	 */
	for (size_t i = 0; i < cs->nlog; i++) {
		const struct cs_pending *p = &cs->log[i];
		size_t len = (size_t)p->nblocks * NVX_CS_BLOCK_SIZE;

		for (size_t o = 0; o < len; o += unit) {
			if (p->fua || nvx_rng_pct(&rng, persist_pct)) {
				memcpy(cs->durable + off(p->lba) + o, p->data + o, unit);
				cs->st.units_persisted++;
			} else {
				cs->st.units_lost++;
			}
		}
	}
	/* After power returns, the device shows only what reached media. */
	for (size_t i = 0; i < cs->nlog; i++) {
		const struct cs_pending *p = &cs->log[i];

		memcpy(cs->visible + off(p->lba), cs->durable + off(p->lba), (size_t)p->nblocks * NVX_CS_BLOCK_SIZE);
	}
	drop_log(cs);
	cs->st.crashes++;
}

void
nvx_crashsim_get_stats(const struct nvx_crashsim *cs, struct nvx_crashsim_stats *st)
{
	*st = cs->st;
}
