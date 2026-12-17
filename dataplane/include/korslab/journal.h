/*
 * Intent journal ring (spec Section 3.5), one per reactor, in the Tier 0 journal region.
 *
 * The ring is a sequence of 4 KB blocks. Each block carries up to 127 fixed 32-byte
 * records and a header with the block sequence number, the checkpoint epoch it belongs
 * to, a pool tag and a CRC32C over the whole block. Records are group-committed: many
 * appends fill one block, which is written once (and rewritten in place while it is
 * still filling).
 *
 * Replay rules, which make the recovered records an exact prefix of what was appended:
 *   - start at the checkpoint's start_seq, accept a block only if its magic, CRC, pool
 *     tag, ring id, epoch and block_seq are all as expected;
 *   - continue to the next block only if this one is full (we only move to a new block
 *     when the current one is full, so a partial block is always the last one);
 *   - stop at the first block that fails any check.
 * A later block that reached media while an earlier one did not is therefore ignored:
 * it was never covered by a flush, so dropping it is allowed.
 */
#ifndef NVX_JOURNAL_H
#define NVX_JOURNAL_H

#include "korslab/blkdev.h"

#include <stddef.h>
#include <stdint.h>

#define NVX_JRNL_MAGIC          0x4E524A53u /* "SJRN" */
#define NVX_JRNL_RECS_PER_BLOCK 127u

typedef struct __attribute__((packed)) {
	uint32_t magic;
	uint16_t ring;
	uint16_t nrec;
	uint64_t block_seq;
	uint64_t epoch;          /* checkpoint generation this block follows */
	uint32_t pool_tag;       /* CRC32C of pool_uuid: rejects blocks from an older pool */
	uint32_t crc32c;         /* over the whole 4 KB block with this field = 0 */
} nvx_jblock_hdr_t;

typedef struct __attribute__((packed)) {
	uint8_t  type;
	uint8_t  rsvd;
	uint16_t u16;
	uint32_t u32;
	uint64_t a, b, c;
} nvx_jrec_t;

_Static_assert(sizeof(nvx_jblock_hdr_t) == 32, "journal block header is 32 bytes");
_Static_assert(sizeof(nvx_jrec_t) == 32, "journal record is 32 bytes");
_Static_assert(sizeof(nvx_jblock_hdr_t) + NVX_JRNL_RECS_PER_BLOCK * sizeof(nvx_jrec_t) <= NVX_BLOCK_SIZE,
	       "records fit in one block");

struct nvx_journal_stats {
	uint64_t records;        /* appended */
	uint64_t block_writes;   /* 4 KB writes issued (including rewrites of a filling block) */
	uint64_t blocks;         /* distinct blocks started */
};

struct nvx_journal {
	struct nvx_blkdev *dev;
	uint64_t ring_start, ring_blocks;
	uint16_t ring;
	uint32_t pool_tag;
	uint64_t epoch;
	uint64_t start_seq;      /* first block of this epoch */
	uint64_t head_seq;       /* block being filled */
	uint16_t nrec;
	int dirty;               /* current block has records not yet written */
	uint8_t *buf;            /* 4 KB */
	struct nvx_journal_stats st;
};

int nvx_journal_init(struct nvx_journal *j, struct nvx_blkdev *dev, uint64_t ring_start, uint64_t ring_blocks,
		     uint16_t ring, uint32_t pool_tag);
void nvx_journal_fini(struct nvx_journal *j);

/* Begin a new epoch at block start_seq (after a checkpoint). Nothing is written. */
void nvx_journal_reset(struct nvx_journal *j, uint64_t epoch, uint64_t start_seq);

/*
 * Add a record to the current block. When the block becomes full it is written and a
 * new block is started. Returns -ENOSPC if the ring has no free block (checkpoint
 * first), or a device error.
 */
int nvx_journal_append(struct nvx_journal *j, const nvx_jrec_t *r);

/* Write the current block if it holds unwritten records. Does not flush. */
int nvx_journal_commit(struct nvx_journal *j);

/* Blocks in use in this epoch, including the one being filled. */
static inline uint64_t
nvx_journal_used(const struct nvx_journal *j)
{
	return j->head_seq - j->start_seq + 1;
}

/* Sequence number for the first block of the next epoch. */
static inline uint64_t
nvx_journal_next_seq(const struct nvx_journal *j)
{
	return j->head_seq + 1;
}

typedef int (*nvx_jreplay_fn)(void *ctx, const nvx_jrec_t *r);

struct nvx_jreplay_stats {
	uint64_t blocks, records;
	uint64_t last_seq;       /* last accepted block, start_seq - 1 if none */
	int stop_reason;         /* 0 partial block, 1 bad magic/CRC/tag, 2 wrong epoch/seq, 3 ring end */
};

/*
 * Read the ring from start_seq and call fn for every record of the recovered prefix,
 * in order. fn returning non-zero aborts replay with that value.
 */
int nvx_journal_replay(struct nvx_blkdev *dev, uint64_t ring_start, uint64_t ring_blocks, uint16_t ring,
		       uint32_t pool_tag, uint64_t epoch, uint64_t start_seq, nvx_jreplay_fn fn, void *ctx,
		       struct nvx_jreplay_stats *st);

uint32_t nvx_crc32c(const void *buf, size_t len);

#endif
