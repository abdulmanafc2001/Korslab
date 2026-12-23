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
 * The engine is synchronous and single-owner, like korslab/pool.h: it is called from the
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
 * Replication (spec 5.5-5.8). Each PG has up to NVX_NEXUS_MAX_MEMBERS members, each in
 * one of three states:
 *   IN_SYNC     receives every write and may serve reads; identical to the other in-sync
 *               members for every acknowledged write;
 *   OUT         left the in-sync set; gets no I/O; every grain written meanwhile is
 *               recorded in its degraded bitmap;
 *   REBUILDING  receives every write but never serves reads; nvx_nexus_rebuild() copies
 *               its degraded grains from an in-sync member, then it rejoins the set.
 * A write is acknowledged only after every in-sync member completed it. A member that
 * fails is removed from the in-sync set through opts.commit_in_sync (the etcd
 * compare-and-swap on the volume generation) *before* the write is acknowledged. If that
 * commit fails, another Nexus owns the volume: this one is fenced and fails every I/O
 * with -ESTALE from then on. The in-sync set is never committed empty: when every
 * in-sync member fails, the I/O fails and the set is unchanged.
 *
 * Persistent bitmaps (spec 5.6, opts.persist). Each member keeps a hidden metadata range
 * of NVX_NEXUS_META_BLOCKS blocks at the front of its namespace; client block b lives at
 * member block NVX_NEXUS_META_BLOCKS + b, so growing a volume never moves the metadata.
 * The range holds two header copies (slot table, generation) and, per 64 KiB grain:
 *   write-intent bitmap  a bit is written (FUA) to every member that receives writes
 *                        before the first write to a clean grain; it is cleared only
 *                        after the grain was idle NVX_NEXUS_INTENT_IDLE_MS and every
 *                        member flushed it (nvx_nexus_tick). After a Nexus crash,
 *                        nvx_nexus_start re-syncs exactly those grains from one in-sync
 *                        member to the others, before any client I/O;
 *   degraded bitmaps     the grains each OUT member misses, written lazily: an intent bit
 *                        is never cleared before the degraded bits of its grain are
 *                        durable, and on restart every intent grain counts as degraded for
 *                        every OUT member, so rebuild state survives a restart.
 * Bitmap blocks carry the metadata id, their slot's incarnation and a CRC: stale blocks
 * read as clear, torn blocks as fully set (conservative). A member that fails a metadata
 * write is ejected from every PG. A member rejoining the in-sync set first gets the
 * current bitmaps, so any in-sync member can serve them after a failover.
 */
#ifndef NVX_NEXUS_H
#define NVX_NEXUS_H

#include "korslab/blkdev.h"

#include <stdbool.h>
#include <stdint.h>

#define NVX_NEXUS_SEGMENT_SIZE   (256ull << 20) /* spec 3.1: unit of distribution */
#define NVX_NEXUS_SEGMENT_BLOCKS (NVX_NEXUS_SEGMENT_SIZE / NVX_BLOCK_SIZE)
#define NVX_NEXUS_MAX_PGS        256u
#define NVX_NEXUS_MAX_MEMBERS    5u     /* replicas per PG (R <= 5) */
#define NVX_NEXUS_MAX_TRACKED    16u    /* distinct members with a degraded bitmap */
#define NVX_NEXUS_GRAIN_BLOCKS   16u    /* 64 KiB: degraded / rebuild unit (spec 3.1) */
#define NVX_NEXUS_FUA            1u     /* write flag: durable on completion (= NVX_IO_FUA) */

/* Persist mode: hidden range at the front of every member (2 headers + 17 bitmap slots). */
#define NVX_NEXUS_META_BLOCKS        1115136ull     /* 4.25 GiB of thin address space */
#define NVX_NEXUS_MAX_PERSIST_BLOCKS (1ull << 34)   /* 64 TiB: largest persistent volume */
#define NVX_NEXUS_INTENT_IDLE_MS     5000u          /* intent bits clear after 5 s idle */
#define NVX_NEXUS_INTENT_CHUNK_MAX   1024u          /* grains: 64 MiB */

struct nvx_nexus;

/* A volume shard behind one placement group. Callbacks run on the Nexus owner thread. */
struct nvx_nexus_target {
	void *ctx;
	int (*read)(void *ctx, uint64_t lba, uint32_t nblocks, void *buf);
	int (*write)(void *ctx, uint64_t lba, uint32_t nblocks, const void *buf, unsigned flags);
	/* Optional: allocate extents and journal write intent before the data (group commit). */
	int (*prepare_write)(void *ctx, uint64_t lba, uint32_t nblocks);
	int (*flush)(void *ctx);
	/*
	 * Optional asynchronous forms (remote members), used for fan-out: start_write and
	 * start_flush queue the command and return at once with a tag (or fail without
	 * queueing); wait() blocks until that command completed and returns its result. The
	 * Nexus waits for every started command exactly once, before returning to its
	 * caller, and keeps the write buffer valid until then. Members with these get their
	 * command before the synchronous members run theirs, so the two overlap.
	 */
	int (*start_write)(void *ctx, uint64_t lba, uint32_t nblocks, const void *buf, unsigned flags,
			   uint64_t *tag);
	int (*start_flush)(void *ctx, uint64_t *tag);
	int (*wait)(void *ctx, uint64_t tag);
	/* Optional: TRIM, the range reads as zeroes afterwards (see nvx_nexus_unmap). */
	int (*unmap)(void *ctx, uint64_t lba, uint32_t nblocks);
	/*
	 * Optional: fencing by NVMe persistent reservation (spec 10.1). Make the Nexus whose
	 * key is `key` (opts.pr_key, the volume generation) the exclusive holder of this
	 * member, preempting a smaller key. 0: it already held it; 1: taken now (it was free
	 * or held by an older key, which may have written to it); -ESTALE: a larger key holds
	 * it, this Nexus was replaced; other errors: the member cannot be reached now. While
	 * another key holds the member, every read and write of ours on it fails with -ESTALE.
	 */
	int (*pr_acquire)(void *ctx, uint64_t key);
};

enum nvx_nexus_member_state {
	NVX_NEXUS_IN_SYNC = 0,
	NVX_NEXUS_OUT = 1,
	NVX_NEXUS_REBUILDING = 2,
};

/* A replica of one PG: a volume shard on node `id` (ids are unique within a Nexus). */
struct nvx_nexus_member {
	uint32_t id;
	bool local;                     /* co-located: preferred for reads (spec 5.7) */
	struct nvx_nexus_target target;
};

struct nvx_nexus_member_info {
	uint32_t id;
	bool local;
	enum nvx_nexus_member_state state;
	uint64_t degraded_grains;       /* grains this member still needs (OUT, REBUILDING) */
};

/*
 * Durably record a PG's new in-sync set (ids of its in-sync members, never empty).
 * Called from the I/O path before the I/O that caused the change completes; may block.
 * Nonzero means the commit was refused (generation changed): the Nexus is fenced.
 */
typedef int (*nvx_nexus_commit_fn)(void *ctx, uint32_t pg, const uint32_t *ids, uint32_t count);

struct nvx_nexus_opts {
	uint8_t volume_uuid[16];
	/*
	 * Key of the segment -> PG hash (Phase 3.1). All zero: volume_uuid. A volume restored
	 * from a snapshot passes its source's layout key, so every segment stays in the PG
	 * whose members hold its data.
	 */
	uint8_t layout_uuid[16];
	uint64_t size_blocks;
	uint32_t pg_count;              /* 0 = derive from size_blocks (spec 3.1) */
	bool read_only;                 /* snapshots: writes fail with -EROFS */
	const struct nvx_nexus_target *target; /* default for every PG; may be NULL */
	nvx_nexus_commit_fn commit_in_sync;    /* NULL: membership changes always commit */
	void *commit_ctx;
	bool persist;                   /* persistent bitmaps; I/O waits for nvx_nexus_start */
	/*
	 * Persist mode: a write sets the intent bits of every grain in its aligned chunk of
	 * intent_chunk_grains grains (0 or 1: the grain alone; else a power of two up to
	 * NVX_NEXUS_INTENT_CHUNK_MAX). Larger chunks mean far fewer durable intent updates
	 * (each costs a FUA write on every member) for a larger re-sync after a Nexus crash.
	 */
	uint32_t intent_chunk_grains;
	/*
	 * Concurrency (optional): callers on one OS thread as cooperative user-level threads
	 * (Argobots ULTs). A target's wait may then switch to another caller, which may enter
	 * the Nexus too. yield() lets other callers run; self() names the current caller.
	 * NULL: callers are serialized (one call at a time).
	 */
	void (*yield)(void *ctx);
	void *(*self)(void *ctx);
	void *sched_ctx;
	/*
	 * Fencing (spec 10.1), 0 = off: the volume generation this Nexus was started for. The
	 * Nexus takes every member's reservation with it (target pr_acquire) before it reads or
	 * writes the member: at nvx_nexus_start, and when a member is added or rejoins. Any
	 * member result of -ESTALE (another Nexus holds the member) fences this Nexus.
	 */
	uint64_t pr_key;
	/*
	 * Encryption at rest (M10): optional 64-byte AES-256-XTS key (data key in bytes
	 * 0..31, tweak key in 32..63). NULL: unencrypted. The Nexus copies the key and wipes
	 * its copy on fence or destroy.
	 */
	const uint8_t *xts_key;
};

/* A PG's committed in-sync set, as the control plane recorded it. */
struct nvx_nexus_pg_in_sync {
	uint32_t count;
	uint32_t ids[NVX_NEXUS_MAX_MEMBERS];
};

struct nvx_nexus_recovery {
	uint64_t header_seq;            /* header generation found (0: new volume) */
	uint64_t intent_grains;         /* grains with a write-intent bit */
	uint64_t resync_grains;         /* intent grains copied to the other in-sync members */
	uint64_t degraded_grains;       /* grains OUT members still need, after recovery */
	uint64_t torn_blocks;           /* bitmap blocks that failed their CRC (read as set) */
	uint32_t ejected;               /* members that failed during recovery */
};

struct nvx_nexus_stats {
	uint64_t reads, writes, prepares, flushes;
	uint64_t bytes_read, bytes_written;
	uint64_t segments;   /* segment -> PG route computations */
	uint64_t split_ios;  /* top-level data requests split at a segment boundary */
	uint64_t child_ios;  /* per-segment data child I/Os */
	uint64_t member_writes;       /* writes sent to individual members */
	uint64_t ejections;           /* in-sync members removed after a failure */
	uint64_t rebuild_failures;    /* rebuilding members that failed and went OUT */
	uint64_t read_failovers;      /* reads retried on another in-sync member */
	uint64_t read_repairs;        /* failed members repaired in place from a peer copy */
	uint64_t read_repair_failures; /* repair writes that failed and ejected the member */
	uint64_t read_repair_bytes;   /* bytes rewritten by successful read repairs */
	uint64_t commits, commit_failures;
	uint64_t degraded_marks;      /* grains newly marked in some degraded bitmap */
	uint64_t rebuild_grains;      /* grains copied by nvx_nexus_rebuild */
	uint64_t rebuild_zero_skips;  /* zero grains not written to a fresh member */
	uint64_t rebuild_zero_checks; /* zero grains read back from a member that serves other PGs */
	uint64_t rebuild_bytes;       /* bytes written to rebuilding members */
	uint64_t rejoins;             /* members that became IN_SYNC again */
	uint64_t intent_sets;         /* grains whose intent bit was set (persist mode) */
	uint64_t intent_persists;     /* synchronous intent flushes before a write */
	uint64_t intent_clears;       /* bitmap blocks whose intent bits were cleared */
	uint64_t meta_writes;         /* metadata blocks written to members */
	uint64_t meta_failures;       /* members ejected after a metadata write failed */
	uint64_t header_writes;
	uint64_t unmaps;              /* nvx_nexus_unmap calls that reached a member */
	uint64_t bytes_unmapped;
	uint64_t pr_acquires;         /* member reservations taken (spec 10.1) */
	uint64_t pr_conflicts;        /* member results of -ESTALE: another Nexus holds it */
};

/* Spec 3.1: pg_count = clamp(ceil(size_bytes / 64 GiB), 1, 256). */
uint32_t nvx_nexus_pg_count(uint64_t size_bytes);

/* Placement helpers, identical to controlplane/internal/placement/hash.go. */
uint64_t nvx_nexus_segment_key(const uint8_t volume_uuid[16], uint64_t segment);
int32_t nvx_nexus_jump_hash(uint64_t key, int32_t num_buckets);
uint32_t nvx_nexus_segment_to_pg(const uint8_t volume_uuid[16], uint64_t segment, uint32_t pg_count);

/*
 * Create a Nexus. If opts->target is set it is installed for every PG; otherwise the
 * caller must nvx_nexus_set_target() every PG before serving I/O (-ENODEV until then).
 */
int nvx_nexus_create(struct nvx_nexus **out, const struct nvx_nexus_opts *opts);
void nvx_nexus_destroy(struct nvx_nexus *n);

/*
 * Persist mode only, after the members of every PG are set and before any I/O (which
 * fails with -EAGAIN until then).
 *   in_sync == NULL: a new volume. Writes fresh metadata to every member.
 *   otherwise: in_sync[pg] (one entry per PG) is the committed in-sync set. Reads the
 *   newest header and the bitmaps from the members, makes every member not in the set
 *   OUT with the grains it misses, re-syncs every grain with a write-intent bit and
 *   writes the new state. Members that fail are ejected. -EUCLEAN: no valid header;
 *   -EIO: a PG would lose its last in-sync member.
 */
int nvx_nexus_start(struct nvx_nexus *n, const struct nvx_nexus_pg_in_sync *in_sync,
		    struct nvx_nexus_recovery *rs);
/*
 * Housekeeping, about once a second, with a monotonic clock: in persist mode clears the
 * intent bits of grains idle for NVX_NEXUS_INTENT_IDLE_MS (degraded bits, then a flush of
 * every member, then the clear). Returns 0 or the error of that flush.
 */
int nvx_nexus_tick(struct nvx_nexus *n, uint64_t now_ms);

/* Route one PG to a single local in-sync member with id 0 (unreplicated). */
int nvx_nexus_set_target(struct nvx_nexus *n, uint32_t pg, const struct nvx_nexus_target *target);

/*
 * Replace a PG's members, all IN_SYNC (the control plane's view after an election).
 * Degraded bitmaps of ids that are no longer a member of any PG are dropped.
 * Persist mode: only before nvx_nexus_start (-EBUSY after).
 */
int nvx_nexus_set_members(struct nvx_nexus *n, uint32_t pg, const struct nvx_nexus_member *m,
			  uint32_t count);
/*
 * Add a new, empty member (a replacement node) as REBUILDING: every grain of the PG is
 * degraded and nvx_nexus_rebuild() copies them; all-zero grains are not written.
 */
int nvx_nexus_add_member(struct nvx_nexus *n, uint32_t pg, const struct nvx_nexus_member *m);
/* Eject an IN_SYNC member from one PG through the normal in-sync commit (node failure). */
int nvx_nexus_eject_member(struct nvx_nexus *n, uint32_t pg, uint32_t id);
/* Drop an OUT member from one PG once its replacement is in sync. */
int nvx_nexus_remove_member(struct nvx_nexus *n, uint32_t pg, uint32_t id);
/*
 * Phase 3.3: drop a member the rebalancer moved off the PG (its new copy is in sync). An
 * IN_SYNC member is ejected through the in-sync commit only while more than `keep`
 * members (0: 1) are in sync, else -EBUSY; a REBUILDING one stops. Then it is removed,
 * all in one exclusive section. -ENOENT if it is not a member of the PG.
 */
int nvx_nexus_retire_member(struct nvx_nexus *n, uint32_t pg, uint32_t id, uint32_t keep);
/* An OUT member is reachable again: it becomes REBUILDING and keeps its degraded bitmap. */
int nvx_nexus_rejoin(struct nvx_nexus *n, uint32_t pg, uint32_t id);
/*
 * Whole-member rebuild (disk replacement, M4.5d): every grain of the PG becomes
 * degraded, so nvx_nexus_rebuild() copies the whole member. An IN_SYNC member is first
 * ejected through the normal in-sync commit (never empties the set: -EIO/-ESTALE as
 * nvx_nexus_write would), then it becomes REBUILDING. OUT and REBUILDING members just
 * have their bitmap reset to "every grain".
 */
int nvx_nexus_rejoin_full(struct nvx_nexus *n, uint32_t pg, uint32_t id);
/*
 * Copy up to max_grains degraded grains of REBUILDING member `id` from an in-sync
 * member. When none are left, the member is committed into the in-sync set. *left gets
 * the grains still to copy (0 once IN_SYNC). Runs on the owner thread beside client I/O
 * (see nvx_nexus_rebuild_ex). Errors: -ENOENT (no such member), -EINVAL
 * (not REBUILDING), -ESTALE (fenced), or the failure that sent the member OUT again.
 */
int nvx_nexus_rebuild(struct nvx_nexus *n, uint32_t pg, uint32_t id, uint32_t max_grains, uint64_t *left);
/*
 * nvx_nexus_rebuild, and *written_bytes: the bytes written to the member by this call (zero
 * grains skipped are not counted). Rebuild steps of different PGs or members may run at
 * once (Phase 3.2): each grain is copied under a lock on its own range, so client writes
 * elsewhere keep running and a write to the same range is never overwritten by older data.
 */
int nvx_nexus_rebuild_ex(struct nvx_nexus *n, uint32_t pg, uint32_t id, uint32_t max_grains, uint64_t *left,
			 uint64_t *written_bytes);
/* Members of a PG; returns the count (at most max are written). */
int nvx_nexus_get_members(const struct nvx_nexus *n, uint32_t pg, struct nvx_nexus_member_info *out,
			  uint32_t max);
/* True once a membership commit was refused: every I/O fails with -ESTALE. */
bool nvx_nexus_is_fenced(const struct nvx_nexus *n);

/* I/O in 4 KiB blocks. Out-of-range requests fail with -EINVAL. */
int nvx_nexus_read(struct nvx_nexus *n, uint64_t lba, uint32_t nblocks, void *buf);
int nvx_nexus_write(struct nvx_nexus *n, uint64_t lba, uint32_t nblocks, const void *buf, unsigned flags);
int nvx_nexus_prepare_write(struct nvx_nexus *n, uint64_t lba, uint32_t nblocks);

/* One write of nvx_nexus_write_batch; rc is its result (as nvx_nexus_write would return). */
struct nvx_nexus_wreq {
	uint64_t lba;
	uint32_t nblocks;
	unsigned flags;
	const void *buf;
	int rc;
};
/*
 * Group commit of several writes: in persist mode their intent bits are made durable
 * together, then every write goes to every member before any of them is waited for
 * (writes to members overlap). Same rules per write as nvx_nexus_write: each is
 * acknowledged (rc 0) only when every in-sync member has it. A write that overlaps an
 * earlier one of the batch runs after it, so members see them in batch order. Returns 0
 * with per-write results, or an error of the whole call (-EINVAL, -ESTALE, -EAGAIN).
 */
int nvx_nexus_write_batch(struct nvx_nexus *n, struct nvx_nexus_wreq *w, uint32_t count);
int nvx_nexus_flush(struct nvx_nexus *n);
/*
 * TRIM (spec 4.5): [lba, lba + nblocks) reads as zeroes afterwards. Supported when every
 * PG it touches has a single member, in sync, whose target has unmap (an unreplicated
 * volume); -ENOTSUP otherwise (replicas would have to agree on every grain: later),
 * checked before anything is unmapped.
 */
int nvx_nexus_unmap(struct nvx_nexus *n, uint64_t lba, uint32_t nblocks);

uint32_t nvx_nexus_get_pg_count(const struct nvx_nexus *n);
uint64_t nvx_nexus_get_size_blocks(const struct nvx_nexus *n);
bool nvx_nexus_is_encrypted(const struct nvx_nexus *n);
/*
 * Online grow (spec 4.4): new size in blocks, never smaller (-EINVAL). pg_count grows
 * to what spec 3.1 gives for the new size; new PGs get PG 0's members. Adding PGs is
 * refused (-EINVAL) unless every PG has the same member ids: Jump Hash moves existing
 * segments into the new PGs, so with per-PG member sets their data would be missing.
 */
int nvx_nexus_grow(struct nvx_nexus *n, uint64_t size_blocks);
/* Same, with an explicit target PG count (0 = derive from the size; never reduced). */
int nvx_nexus_grow_pgs(struct nvx_nexus *n, uint64_t size_blocks, uint32_t pg_count);
bool nvx_nexus_is_read_only(const struct nvx_nexus *n);
const uint8_t *nvx_nexus_get_uuid(const struct nvx_nexus *n);
/* The segment -> PG hash key: opts->layout_uuid, or the volume uuid when that was zero. */
const uint8_t *nvx_nexus_get_layout_uuid(const struct nvx_nexus *n);
void nvx_nexus_get_stats(const struct nvx_nexus *n, struct nvx_nexus_stats *st);

#endif
