/*
 * Acknowledged-write checker (test oracle).
 *
 * Records the CRC32C of every 4 KB block the system under test has acknowledged, and
 * which of those acknowledgements were followed by a completed flush. After a crash and
 * recovery, each block must hold either
 *   - its last flushed value, or
 *   - a value acknowledged after that flush (the drive may or may not have kept it).
 * Anything else (older data, zeroes where data was flushed, or a torn mix) is a violation.
 *
 * Works at any layer: the raw crash-sim disk now, and the volume engine later.
 */
#ifndef NVX_ACKCHECK_H
#define NVX_ACKCHECK_H

#include <stdint.h>

struct nvx_ackcheck;

typedef int (*nvx_ackcheck_read_fn)(void *ctx, uint64_t lba, void *buf4k);

struct nvx_ackcheck_report {
	uint64_t blocks_checked;
	uint64_t violations;
	uint64_t first_bad_lba;   /* valid when violations > 0 */
	uint32_t first_bad_crc;
	uint32_t first_expected_crc; /* the last flushed value */
};

/* All blocks start as zero-filled and durable. */
struct nvx_ackcheck *nvx_ackcheck_create(uint64_t num_blocks);
void nvx_ackcheck_destroy(struct nvx_ackcheck *ac);

/* Call when a write of nblocks x 4 KB completes successfully. */
int nvx_ackcheck_on_write_ack(struct nvx_ackcheck *ac, uint64_t lba, uint32_t nblocks, const void *buf,
			      int durable);
/* Set a block's durable value directly (e.g. a clone starts as its snapshot's data). */
void nvx_ackcheck_set_durable(struct nvx_ackcheck *ac, uint64_t lba, uint32_t crc);

/* Call when a flush completes: everything acknowledged before it is now required. */
void nvx_ackcheck_on_flush_ack(struct nvx_ackcheck *ac);

/*
 * After crash + recovery: read every block that changed since the last check (or every
 * block when full != 0), verify it,
 * and adopt the observed value as the new durable baseline. Returns 0 if no violations,
 * -EIO if violations were found, or the read function's error.
 */
int nvx_ackcheck_verify(struct nvx_ackcheck *ac, int full, nvx_ackcheck_read_fn read_fn, void *ctx,
			struct nvx_ackcheck_report *rep);

uint32_t nvx_crc32c_block(const void *buf4k);

#endif
