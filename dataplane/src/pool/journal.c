#include "sds/journal.h"

#include "spdk/crc32.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

uint32_t
sds_crc32c(const void *buf, size_t len)
{
	return spdk_crc32c_update(buf, len, ~0u) ^ ~0u;
}

static uint32_t
block_crc(uint8_t *blk)
{
	sds_jblock_hdr_t *h = (sds_jblock_hdr_t *)blk;
	uint32_t saved = h->crc32c, crc;

	h->crc32c = 0;
	crc = sds_crc32c(blk, SDS_BLOCK_SIZE);
	h->crc32c = saved;
	return crc;
}

int
sds_journal_init(struct sds_journal *j, struct sds_blkdev *dev, uint64_t ring_start, uint64_t ring_blocks,
		 uint16_t ring, uint32_t pool_tag)
{
	memset(j, 0, sizeof(*j));
	if (ring_blocks < 4) {
		return -EINVAL;
	}
	j->buf = aligned_alloc(SDS_BLOCK_SIZE, SDS_BLOCK_SIZE);
	if (!j->buf) {
		return -ENOMEM;
	}
	j->dev = dev;
	j->ring_start = ring_start;
	j->ring_blocks = ring_blocks;
	j->ring = ring;
	j->pool_tag = pool_tag;
	sds_journal_reset(j, 0, 1);
	return 0;
}

void
sds_journal_fini(struct sds_journal *j)
{
	free(j->buf);
	j->buf = NULL;
}

void
sds_journal_reset(struct sds_journal *j, uint64_t epoch, uint64_t start_seq)
{
	j->epoch = epoch;
	j->start_seq = start_seq;
	j->head_seq = start_seq;
	j->nrec = 0;
	j->dirty = 0;
	memset(j->buf, 0, SDS_BLOCK_SIZE);
}

static int
write_block(struct sds_journal *j)
{
	sds_jblock_hdr_t *h = (sds_jblock_hdr_t *)j->buf;
	int rc;

	h->magic = SDS_JRNL_MAGIC;
	h->ring = j->ring;
	h->nrec = j->nrec;
	h->block_seq = j->head_seq;
	h->epoch = j->epoch;
	h->pool_tag = j->pool_tag;
	h->crc32c = 0;
	h->crc32c = sds_crc32c(j->buf, SDS_BLOCK_SIZE);
	rc = j->dev->write(j->dev->ctx, j->ring_start + j->head_seq % j->ring_blocks, 1, j->buf);
	if (rc == 0) {
		j->dirty = 0;
		j->st.block_writes++;
	}
	return rc;
}

int
sds_journal_append(struct sds_journal *j, const sds_jrec_t *r)
{
	int rc;

	if (j->nrec == SDS_JRNL_RECS_PER_BLOCK) {
		/* Moving on would reuse a block of this epoch that replay still needs. */
		if (sds_journal_used(j) >= j->ring_blocks) {
			return -ENOSPC;
		}
		j->head_seq++;
		j->nrec = 0;
		memset(j->buf, 0, SDS_BLOCK_SIZE);
		j->st.blocks++;
	}
	memcpy(j->buf + sizeof(sds_jblock_hdr_t) + (size_t)j->nrec * sizeof(sds_jrec_t), r, sizeof(*r));
	j->nrec++;
	j->dirty = 1;
	j->st.records++;
	if (j->nrec == SDS_JRNL_RECS_PER_BLOCK) {
		/* Full: write it now; the next append starts a new block. */
		rc = write_block(j);
		if (rc) {
			return rc;
		}
	}
	return 0;
}

int
sds_journal_commit(struct sds_journal *j)
{
	return j->dirty ? write_block(j) : 0;
}

int
sds_journal_replay(struct sds_blkdev *dev, uint64_t ring_start, uint64_t ring_blocks, uint16_t ring,
		   uint32_t pool_tag, uint64_t epoch, uint64_t start_seq, sds_jreplay_fn fn, void *ctx,
		   struct sds_jreplay_stats *st)
{
	uint8_t *blk = aligned_alloc(SDS_BLOCK_SIZE, SDS_BLOCK_SIZE);
	const sds_jblock_hdr_t *h = (const sds_jblock_hdr_t *)blk;
	int rc = 0;

	memset(st, 0, sizeof(*st));
	st->last_seq = start_seq - 1;
	st->stop_reason = 3;
	if (!blk) {
		return -ENOMEM;
	}
	for (uint64_t seq = start_seq; seq < start_seq + ring_blocks; seq++) {
		rc = dev->read(dev->ctx, ring_start + seq % ring_blocks, 1, blk);
		if (rc) {
			break;
		}
		if (h->magic != SDS_JRNL_MAGIC || h->pool_tag != pool_tag || h->ring != ring ||
		    h->nrec > SDS_JRNL_RECS_PER_BLOCK || block_crc(blk) != h->crc32c) {
			st->stop_reason = 1;
			break;
		}
		if (h->epoch != epoch || h->block_seq != seq) {
			st->stop_reason = 2;
			break;
		}
		for (uint16_t i = 0; i < h->nrec; i++) {
			rc = fn(ctx, (const sds_jrec_t *)(blk + sizeof(*h) + (size_t)i * sizeof(sds_jrec_t)));
			if (rc) {
				goto out;
			}
			st->records++;
		}
		st->blocks++;
		st->last_seq = seq;
		if (h->nrec < SDS_JRNL_RECS_PER_BLOCK) {
			st->stop_reason = 0;
			break;
		}
	}
out:
	free(blk);
	return rc;
}
