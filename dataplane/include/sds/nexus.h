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
 * pool worker thread, never from a reactor. It provides the routing, the hashes that
 * the Go control plane already uses (controlplane/placement) and the in-sync set
 * replication rules below. Encryption, CRC generation, QoS and reservation fencing
 * move into this layer later (docs/phase2-plan.md).
 *
 * Hashing rules are shared with the control plane bit for bit. Do not change them
 * without a format/version bump:
 *
 *   segment = lba / 65536                       (256 MiB / 4 KiB)
 *   pg      = jump_hash(mix64(fnv1a64(uuid) + segment * 0x9e3779b97f4a7c15), pg_count)
 *
 * pg_count follows spec 3.1: one PG per 64 GiB of logical size, clamped to 1..256.
 *
 * Replication (spec 5.5-5.8). Each PG has up to SDS_NEXUS_MAX_MEMBERS members, each in
 * one of three states:
 *   IN_SYNC     receives every write and may serve reads; identical to the other in-sync
 *               members for every acknowledged write;
 *   OUT         left the in-sync set; gets no I/O; every grain written meanwhile is
 *               recorded in its degraded bitmap;
 *   REBUILDING  receives every write but never serves reads; sds_nexus_rebuild() copies
 *               its degraded grains from an in-sync member, then it rejoins the set.
 * A write is acknowledged only after every in-sync member completed it. A member that
 * fails is removed from the in-sync set through opts.commit_in_sync (the etcd
 * compare-and-swap on the volume generation) *before* the write is acknowledged. If that
 * commit fails, another Nexus owns the volume: this one is fenced and fails every I/O
 * with -ESTALE from then on. The in-sync set is never committed empty: when every
 * in-sync member fails, the I/O fails and the set is unchanged.
 */
#ifndef SDS_NEXUS_H
#define SDS_NEXUS_H

#include "sds/blkdev.h"

#include <stdbool.h>
#include <stdint.h>

#define SDS_NEXUS_SEGMENT_SIZE   (256ull << 20) /* spec 3.1: unit of distribution */
#define SDS_NEXUS_SEGMENT_BLOCKS (SDS_NEXUS_SEGMENT_SIZE / SDS_BLOCK_SIZE)
#define SDS_NEXUS_MAX_PGS        256u
#define SDS_NEXUS_MAX_MEMBERS    5u     /* replicas per PG (R <= 5) */
#define SDS_NEXUS_MAX_TRACKED    16u    /* distinct members with a degraded bitmap */
#define SDS_NEXUS_GRAIN_BLOCKS   16u    /* 64 KiB: degraded / rebuild unit (spec 3.1) */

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

enum sds_nexus_member_state {
	SDS_NEXUS_IN_SYNC = 0,
	SDS_NEXUS_OUT = 1,
	SDS_NEXUS_REBUILDING = 2,
};

/* A replica of one PG: a volume shard on node `id` (ids are unique within a Nexus). */
struct sds_nexus_member {
	uint32_t id;
	bool local;                     /* co-located: preferred for reads (spec 5.7) */
	struct sds_nexus_target target;
};

struct sds_nexus_member_info {
	uint32_t id;
	bool local;
	enum sds_nexus_member_state state;
	uint64_t degraded_grains;       /* grains this member still needs (OUT, REBUILDING) */
};

/*
 * Durably record a PG's new in-sync set (ids of its in-sync members, never empty).
 * Called from the I/O path before the I/O that caused the change completes; may block.
 * Nonzero means the commit was refused (generation changed): the Nexus is fenced.
 */
typedef int (*sds_nexus_commit_fn)(void *ctx, uint32_t pg, const uint32_t *ids, uint32_t count);

struct sds_nexus_opts {
	uint8_t volume_uuid[16];
	uint64_t size_blocks;
	uint32_t pg_count;              /* 0 = derive from size_blocks (spec 3.1) */
	bool read_only;                 /* snapshots: writes fail with -EROFS */
	const struct sds_nexus_target *target; /* default for every PG; may be NULL */
	sds_nexus_commit_fn commit_in_sync;    /* NULL: membership changes always commit */
	void *commit_ctx;
};

struct sds_nexus_stats {
	uint64_t reads, writes, prepares, flushes;
	uint64_t bytes_read, bytes_written;
	uint64_t segments;   /* segment -> PG route computations */
	uint64_t split_ios;  /* top-level data requests split at a segment boundary */
	uint64_t child_ios;  /* per-segment data child I/Os */
	uint64_t member_writes;       /* writes sent to individual members */
	uint64_t ejections;           /* in-sync members removed after a failure */
	uint64_t rebuild_failures;    /* rebuilding members that failed and went OUT */
	uint64_t read_failovers;      /* reads retried on another in-sync member */
	uint64_t commits, commit_failures;
	uint64_t degraded_marks;      /* grains newly marked in some degraded bitmap */
	uint64_t rebuild_grains;      /* grains copied by sds_nexus_rebuild */
	uint64_t rebuild_zero_skips;  /* zero grains not written to a fresh member */
	uint64_t rejoins;             /* members that became IN_SYNC again */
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

/* Route one PG to a single local in-sync member with id 0 (unreplicated). */
int sds_nexus_set_target(struct sds_nexus *n, uint32_t pg, const struct sds_nexus_target *target);

/*
 * Replace a PG's members, all IN_SYNC (the control plane's view after an election).
 * Degraded bitmaps of ids that are no longer a member of any PG are dropped.
 */
int sds_nexus_set_members(struct sds_nexus *n, uint32_t pg, const struct sds_nexus_member *m,
			  uint32_t count);
/*
 * Add a new, empty member (a replacement node) as REBUILDING: every grain of the PG is
 * degraded and sds_nexus_rebuild() copies them; all-zero grains are not written.
 */
int sds_nexus_add_member(struct sds_nexus *n, uint32_t pg, const struct sds_nexus_member *m);
/* An OUT member is reachable again: it becomes REBUILDING and keeps its degraded bitmap. */
int sds_nexus_rejoin(struct sds_nexus *n, uint32_t pg, uint32_t id);
/*
 * Copy up to max_grains degraded grains of REBUILDING member `id` from an in-sync
 * member. When none are left, the member is committed into the in-sync set. *left gets
 * the grains still to copy (0 once IN_SYNC). Runs on the owner thread between I/Os, so
 * a grain copy never races a client write. Errors: -ENOENT (no such member), -EINVAL
 * (not REBUILDING), -ESTALE (fenced), or the failure that sent the member OUT again.
 */
int sds_nexus_rebuild(struct sds_nexus *n, uint32_t pg, uint32_t id, uint32_t max_grains, uint64_t *left);
/* Members of a PG; returns the count (at most max are written). */
int sds_nexus_get_members(const struct sds_nexus *n, uint32_t pg, struct sds_nexus_member_info *out,
			  uint32_t max);
/* True once a membership commit was refused: every I/O fails with -ESTALE. */
bool sds_nexus_is_fenced(const struct sds_nexus *n);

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
