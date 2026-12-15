/*
 * Nexus: the per-volume I/O front door (spec Sections 2 and 5.4).
 *
 * Every volume is exposed through exactly one Nexus, even when it is not replicated.
 * The Nexus owns the routing decision: a client offset is cut into 256 MiB segments,
 * each segment is mapped to a placement group with Jump Consistent Hash over the
 * volume UUID, and the PG selects its target (in Phase 1, the local volume shard).
 * An I/O that crosses a segment boundary is split into one child I/O per segment, so
 * Phase 2 can place the segments on different nodes without changing this layer.
 *
 * The engine is synchronous and single-owner, like sds/pool.h: it is called from the
 * pool worker thread, never from a reactor. Encryption, CRC generation, QoS and
 * fencing move into this layer in later phases; Phase 1 provides the routing skeleton
 * and the hashes that the Go control plane already uses (controlplane/placement).
 *
 * Hashing rules are shared with the control plane bit for bit. Do not change them
 * without a format/version bump:
 *
 *   segment = lba / 65536                       (256 MiB / 4 KiB)
 *   pg      = jump_hash(mix64(fnv1a64(uuid) + segment * 0x9e3779b97f4a7c15), pg_count)
 *
 * pg_count follows spec 3.1: one PG per 64 GiB of logical size, clamped to 1..256.
 */
#ifndef SDS_NEXUS_H
#define SDS_NEXUS_H

#include "sds/blkdev.h"

#include <stdbool.h>
#include <stdint.h>

#define SDS_NEXUS_SEGMENT_SIZE   (256ull << 20) /* spec 3.1: unit of distribution */
#define SDS_NEXUS_SEGMENT_BLOCKS (SDS_NEXUS_SEGMENT_SIZE / SDS_BLOCK_SIZE)
#define SDS_NEXUS_MAX_PGS        256u

struct sds_nexus;

/* A volume shard behind one placement group. Callbacks run on the Nexus owner thread. */
struct sds_nexus_target {
	void *ctx;
	int (*read)(void *ctx, uint64_t lba, uint32_t nblocks, void *buf);
	int (*write)(void *ctx, uint64_t lba, uint32_t nblocks, const void *buf, unsigned flags);
	/* Optional: allocate extents and journal write intent before the data (group commit). */
	int (*prepare_write)(void *ctx, uint64_t lba, uint32_t nblocks);
	int (*flush)(void *ctx);
};

struct sds_nexus_opts {
	uint8_t volume_uuid[16];
	uint64_t size_blocks;
	uint32_t pg_count;              /* 0 = derive from size_blocks (spec 3.1) */
	bool read_only;                 /* snapshots: writes fail with -EROFS */
	const struct sds_nexus_target *target; /* default for every PG; may be NULL */
};

struct sds_nexus_stats {
	uint64_t reads, writes, prepares, flushes;
	uint64_t bytes_read, bytes_written;
	uint64_t segments;   /* segment -> PG route computations */
	uint64_t split_ios;  /* top-level data requests split at a segment boundary */
	uint64_t child_ios;  /* per-segment data child I/Os */
};

/* Spec 3.1: pg_count = clamp(ceil(size_bytes / 64 GiB), 1, 256). */
uint32_t sds_nexus_pg_count(uint64_t size_bytes);

/* Placement helpers, identical to controlplane/internal/placement/hash.go. */
uint64_t sds_nexus_segment_key(const uint8_t volume_uuid[16], uint64_t segment);
int32_t sds_nexus_jump_hash(uint64_t key, int32_t num_buckets);
uint32_t sds_nexus_segment_to_pg(const uint8_t volume_uuid[16], uint64_t segment, uint32_t pg_count);

/*
 * Create a Nexus. If opts->target is set it is installed for every PG; otherwise the
 * caller must sds_nexus_set_target() every PG before serving I/O (-ENODEV until then).
 */
int sds_nexus_create(struct sds_nexus **out, const struct sds_nexus_opts *opts);
void sds_nexus_destroy(struct sds_nexus *n);

/* Route one PG to a target (Phase 2 replaces the local shard with a remote node). */
int sds_nexus_set_target(struct sds_nexus *n, uint32_t pg, const struct sds_nexus_target *target);

/* I/O in 4 KiB blocks. Out-of-range requests fail with -EINVAL. */
int sds_nexus_read(struct sds_nexus *n, uint64_t lba, uint32_t nblocks, void *buf);
int sds_nexus_write(struct sds_nexus *n, uint64_t lba, uint32_t nblocks, const void *buf, unsigned flags);
int sds_nexus_prepare_write(struct sds_nexus *n, uint64_t lba, uint32_t nblocks);
int sds_nexus_flush(struct sds_nexus *n);

uint32_t sds_nexus_get_pg_count(const struct sds_nexus *n);
uint64_t sds_nexus_get_size_blocks(const struct sds_nexus *n);
/*
 * Online grow (spec 4.4): new size in blocks, never smaller (-EINVAL). pg_count grows
 * to what spec 5.1 gives for the new size; new PGs get PG 0's target.
 */
int sds_nexus_grow(struct sds_nexus *n, uint64_t size_blocks);
bool sds_nexus_is_read_only(const struct sds_nexus *n);
const uint8_t *sds_nexus_get_uuid(const struct sds_nexus *n);
void sds_nexus_get_stats(const struct sds_nexus *n, struct sds_nexus_stats *st);

#endif
