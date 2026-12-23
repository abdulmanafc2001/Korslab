/*
 * Nexus engine (see korslab/nexus.h): segments -> PGs -> replicated members.
 *
 * Degraded bitmaps are kept per member id ("track"), not per PG: a segment belongs to
 * exactly one PG, so the bits of one id in different PGs never overlap, and a node that
 * is OUT in every PG of a large volume costs one bitmap. Bitmaps are allocated one
 * segment (4096 grains, 512 bytes) at a time, on first use. The write-intent bitmap
 * (persist mode) uses the same layout.
 *
 * Persistent layout (member blocks, before the client data at NVX_NEXUS_META_BLOCKS):
 *   0, 1          header copies, written alternately (seq & 1), FUA
 *   2 .. 1023     reserved
 *   1024 + b * 17 + slot
 *                 bitmap block b (16384 grains = 4 segments) of slot 0 (write intent)
 *                 or slot 1 + i (degraded bitmap of track i). Interleaving keeps every
 *                 slot of a small volume inside the first 4 MiB extent of a thin shard.
 */
#include "korslab/nexus.h"
#include "korslab/crypto.h"

#include <assert.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <time.h>

#define SEG_GRAINS (NVX_NEXUS_SEGMENT_BLOCKS / NVX_NEXUS_GRAIN_BLOCKS) /* 4096 */
#define SEG_BYTES  (SEG_GRAINS / 8)

#define NSLOT      (1u + NVX_NEXUS_MAX_TRACKED)   /* intent + one per track */
#define BM_BASE    1024u
#define BM_GRAINS  16384u                         /* grains per bitmap block */
#define BM_BYTES   (BM_GRAINS / 8)
#define BM_SEGS    (BM_GRAINS / SEG_GRAINS)       /* 4 */
#define HDR_MAGIC  0x484d584eu                    /* "NXMH" */
#define BLK_MAGIC  0x424d584eu                    /* "NXMB" */
#define META_VERSION 2u

_Static_assert(BM_BASE + (NVX_NEXUS_MAX_PERSIST_BLOCKS / NVX_NEXUS_GRAIN_BLOCKS / BM_GRAINS) * NSLOT ==
	       NVX_NEXUS_META_BLOCKS, "metadata range layout");
_Static_assert(NVX_NEXUS_MAX_TRACKED <= 32, "track masks are 32-bit");
_Static_assert(SEG_GRAINS % NVX_NEXUS_INTENT_CHUNK_MAX == 0, "an intent chunk never spans segments");

typedef struct __attribute__((packed)) {
	uint32_t id;
	uint32_t inc;            /* incarnation: bitmap blocks of another one read as clear */
	uint8_t  used;
	uint8_t  pad[7];
	uint8_t  all_deg[NVX_NEXUS_MAX_PGS / 8]; /* PGs where every grain is degraded */
	uint8_t  in_pg[NVX_NEXUS_MAX_PGS / 8];   /* PGs this id is a member of: elsewhere no bits */
} meta_slot_t;

typedef struct __attribute__((packed)) {
	uint32_t magic;
	uint16_t version;
	uint16_t nslots;
	uint64_t meta_id;        /* random, per new volume: older blocks never match */
	uint64_t seq;            /* newest valid header wins */
	uint8_t  uuid[16];
	uint32_t intent_inc;
	uint32_t pg_count;
	meta_slot_t slot[NVX_NEXUS_MAX_TRACKED];
	uint8_t  reserved[NVX_BLOCK_SIZE - 48 - NVX_NEXUS_MAX_TRACKED * sizeof(meta_slot_t) - 4];
	uint32_t crc;            /* CRC32C of the block with this field = 0 */
} meta_hdr_t;
_Static_assert(sizeof(meta_hdr_t) == NVX_BLOCK_SIZE, "header is one block");

typedef struct __attribute__((packed)) {
	uint32_t magic;
	uint16_t version;
	uint16_t slot;
	uint64_t meta_id;
	uint32_t inc;
	uint32_t index;          /* bitmap block number b */
	uint32_t crc;
	uint8_t  pad[36];
	uint8_t  bits[BM_BYTES];
	uint8_t  tail[NVX_BLOCK_SIZE - 64 - BM_BYTES];
} meta_blk_t;
_Static_assert(sizeof(meta_blk_t) == NVX_BLOCK_SIZE, "bitmap block is one block");

#define FLUSH_MAX ((size_t)NVX_NEXUS_MAX_PGS * NVX_NEXUS_MAX_MEMBERS)

struct fan;

struct nx_member {
	struct nvx_nexus_member m;
	enum nvx_nexus_member_state state;
	bool fresh;          /* added empty: all-zero grains need not be copied */
	/*
	 * Fresh in this PG, but its shard already serves another PG of the volume (striping):
	 * it may still hold this PG's data from an earlier membership, so an all-zero grain is
	 * skipped only if the member reads zero there too.
	 */
	bool check_zero;
	bool all_degraded;   /* every grain of the PG is degraded (bits not expanded yet) */
	bool exp_pending;    /* expanded bits not durable yet: the header still says "all" */
	uint64_t degraded;   /* bits set in its track, within this PG's segments */
};

struct nx_pg {
	uint32_t count;
	struct nx_member mem[NVX_NEXUS_MAX_MEMBERS];
};

struct nx_track {
	bool used;
	uint32_t id;
	uint8_t **seg;       /* [nseg]: NULL = no degraded grain in that segment */
	uint8_t *dirty;      /* persist: [nblk] bitmap blocks changed since last written */
};

struct nvx_nexus {
	uint8_t uuid[16];
	uint8_t layout[16]; /* segment -> PG hash key (opts->layout_uuid, or uuid) */
	uint64_t size_blocks;
	uint32_t pg_count;
	bool read_only;
	bool fenced;
	bool encrypted;           /* xts is initialized and keys every 4 KiB data unit */
	struct nvx_xts xts;
	uint64_t pr_key;          /* reservation key (the volume generation); 0: no reservations */
	const void *pr_held[64];  /* targets (ctx) this Nexus holds the reservation of */
	uint32_t pr_nheld;
	bool pr_held_all;         /* pr_held overflowed: treat every target as held */
	nvx_nexus_commit_fn commit;
	void *commit_ctx;
	uint64_t nseg;       /* length of every track's seg array */
	struct nx_track track[NVX_NEXUS_MAX_TRACKED];
	struct nvx_nexus_stats st;
	/* persist mode */
	bool persist;
	uint32_t ichunk;     /* grains per intent chunk (power of two) */
	bool started;        /* I/O allowed (always, without persist) */
	uint64_t moff;       /* member block of client block 0 */
	uint64_t meta_id, seq;
	uint32_t intent_inc;
	uint32_t slot_inc[NVX_NEXUS_MAX_TRACKED];
	uint64_t nblk;       /* bitmap blocks per slot */
	uint8_t **iseg;      /* [nseg] write-intent bits */
	uint8_t *idirty;     /* [nblk] */
	uint8_t *ihas;       /* [nblk] some intent bit is set */
	uint64_t *itime;     /* [nblk] last write, ms */
	uint64_t idirty_n;
	uint64_t now_ms;
	uint32_t bad;        /* tracks whose metadata write failed: eject everywhere */
	void *mbuf;          /* one block, metadata I/O */
	struct fan *flush_fan; /* do_flush: up to FLUSH_MAX distinct targets */
	/* concurrency (opts.yield): see "callers" below */
	void (*yield)(void *ctx);
	void *(*self)(void *ctx);
	void *sched_ctx;
	void *ctl_owner;     /* control lock: metadata I/O, membership, flush, tick */
	uint32_t ctl_depth;
	uint32_t drain;      /* exclusive operations waiting: no new writes */
	uint32_t wr_inflight;
	uint32_t i_writing;  /* intent-slot block writes in flight */
	uint32_t mw_slot;    /* bitmap block being written (one at a time, under ctl) */
	uint64_t mw_blk;
	bool mw_active, mw_redirty;
	uint32_t *ihold;     /* [nblk] writes in flight whose intent bits are in the block */
	struct nx_range { uint64_t lba, end; } *rng;   /* ranges being written */
	uint32_t nrng, rngcap;
	struct nx_pg pgs[NVX_NEXUS_MAX_PGS];
};

/* Fencing fails every later I/O; it also wipes the encryption key held in memory. */
static void
nx_fence(struct nvx_nexus *n)
{
	n->fenced = true;
	if (n->encrypted) {
		nvx_xts_wipe(&n->xts);
	}
}

/* ---------------------------------------------------------------- callers
 * With opts.yield, several callers (ULTs on one OS thread) may be inside the Nexus at
 * once, switching only where a target waits (or here, in nx_yield). Between two such
 * points a caller runs alone, so plain flags make the locks:
 *  - ctl: metadata I/O (shared mbuf, bitmap generations), membership commits, flush, tick.
 *    Re-entrant for its owner.
 *  - ranges: a block range is written by one caller at a time, so every member applies
 *    overlapping writes in the same order.
 *  - drain: exclusive operations (rebuild, rejoin, add, grow) wait until no write is in
 *    flight and keep new ones out, so the members a write fanned out to stay right.
 * Without opts.yield nothing ever waits on these.
 */
static void
nx_yield(struct nvx_nexus *n)
{
	assert(n->yield);
	n->yield(n->sched_ctx);
}

static void *
nx_self(const struct nvx_nexus *n)
{
	return n->self ? n->self(n->sched_ctx) : NULL;
}

static bool
ctl_free(const struct nvx_nexus *n)
{
	return n->ctl_depth == 0 || n->ctl_owner == nx_self(n);
}

static void
ctl_lock(struct nvx_nexus *n)
{
	while (!ctl_free(n)) {
		nx_yield(n);
	}
	n->ctl_owner = nx_self(n);
	n->ctl_depth++;
}

static void
ctl_unlock(struct nvx_nexus *n)
{
	assert(n->ctl_depth > 0);
	if (--n->ctl_depth == 0) {
		n->ctl_owner = NULL;
	}
}

/* Writes in flight are what an exclusive operation waits for. */
static void
wr_enter(struct nvx_nexus *n)
{
	while (n->drain) {
		nx_yield(n);
	}
	n->wr_inflight++;
}

static void
wr_exit(struct nvx_nexus *n)
{
	assert(n->wr_inflight > 0);
	n->wr_inflight--;
}

/* Exclusive: no write in flight, none starts, and the control lock. */
static void
excl_begin(struct nvx_nexus *n)
{
	n->drain++;
	while (n->wr_inflight) {
		nx_yield(n);
	}
	ctl_lock(n);
}

static void
excl_end(struct nvx_nexus *n)
{
	ctl_unlock(n);
	n->drain--;
}

static bool
rng_busy(const struct nvx_nexus *n, uint64_t lba, uint64_t end)
{
	for (uint32_t i = 0; i < n->nrng; i++) {
		if (lba < n->rng[i].end && n->rng[i].lba < end) {
			return true;
		}
	}
	return false;
}

/* Take every range [r[i].lba, r[i].end) at once (all or none, so no deadlock). */
static int
rng_take(struct nvx_nexus *n, const struct nx_range *r, uint32_t c)
{
	for (;;) {
		bool busy = false;

		for (uint32_t i = 0; i < c && !busy; i++) {
			busy = rng_busy(n, r[i].lba, r[i].end);
		}
		if (!busy) {
			break;
		}
		nx_yield(n);
	}
	if (n->nrng + c > n->rngcap) {
		uint32_t cap = n->rngcap ? n->rngcap : 64;
		struct nx_range *nr;

		while (cap < n->nrng + c) {
			cap *= 2;
		}
		if (!(nr = realloc(n->rng, cap * sizeof(*nr)))) {
			return -ENOMEM;
		}
		n->rng = nr;
		n->rngcap = cap;
	}
	memcpy(n->rng + n->nrng, r, c * sizeof(*r));
	n->nrng += c;
	return 0;
}

static void
rng_drop(struct nvx_nexus *n, const struct nx_range *r, uint32_t c)
{
	for (uint32_t i = 0; i < c; i++) {
		for (uint32_t j = 0; j < n->nrng; j++) {
			if (n->rng[j].lba == r[i].lba && n->rng[j].end == r[i].end) {
				n->rng[j] = n->rng[--n->nrng];
				break;
			}
		}
	}
}

/* One logical write (a single write or a whole batch) holds every range it touches
 * and counts as in flight from start to finish: concurrent overlapping writes run
 * whole before or whole after it, and a rebuild waits for all of it. */
static int
write_lock(struct nvx_nexus *n, const struct nx_range *r, uint32_t c)
{
	int rc;

	wr_enter(n);
	if ((rc = rng_take(n, r, c))) {
		wr_exit(n);
		return rc;
	}
	return 0;
}

static void
write_unlock(struct nvx_nexus *n, const struct nx_range *r, uint32_t c)
{
	rng_drop(n, r, c);
	wr_exit(n);
}

/* ---------------------------------------------------------------- hashing */
static uint64_t
fnv1a64(const uint8_t *b, size_t n)
{
	uint64_t h = 0xcbf29ce484222325ull;

	for (size_t i = 0; i < n; i++) {
		h ^= b[i];
		h *= 0x100000001b3ull;
	}
	return h;
}

static uint64_t
mix64(uint64_t z)
{
	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
	z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
	return z ^ (z >> 31);
}

uint64_t
nvx_nexus_segment_key(const uint8_t volume_uuid[16], uint64_t segment)
{
	return mix64(fnv1a64(volume_uuid, 16) + segment * 0x9e3779b97f4a7c15ull);
}

/* Lamping & Veach, identical to Go's placement.JumpHash. */
int32_t
nvx_nexus_jump_hash(uint64_t key, int32_t num_buckets)
{
	int64_t b = -1, j = 0;

	if (num_buckets <= 0) {
		return -1;
	}
	while (j < (int64_t)num_buckets) {
		b = j;
		key = key * 2862933555777941757ull + 1;
		j = (int64_t)((double)(b + 1) * ((double)(1ll << 31) / (double)((key >> 33) + 1)));
	}
	return (int32_t)b;
}

uint32_t
nvx_nexus_segment_to_pg(const uint8_t volume_uuid[16], uint64_t segment, uint32_t pg_count)
{
	int32_t pg = nvx_nexus_jump_hash(nvx_nexus_segment_key(volume_uuid, segment), (int32_t)pg_count);

	return pg < 0 ? 0 : (uint32_t)pg;
}

static uint32_t
pg_count_from_blocks(uint64_t size_blocks)
{
	const uint64_t per_pg = (64ull << 30) / NVX_BLOCK_SIZE;
	uint64_t n = size_blocks / per_pg + (size_blocks % per_pg != 0);

	if (n < 1) {
		n = 1;
	}
	if (n > NVX_NEXUS_MAX_PGS) {
		n = NVX_NEXUS_MAX_PGS;
	}
	return (uint32_t)n;
}

uint32_t
nvx_nexus_pg_count(uint64_t size_bytes)
{
	return pg_count_from_blocks(size_bytes / NVX_BLOCK_SIZE + (size_bytes % NVX_BLOCK_SIZE != 0));
}

/* ---------------------------------------------------------------- degraded bitmaps */
static uint64_t
nseg_for(uint64_t size_blocks)
{
	return (size_blocks + NVX_NEXUS_SEGMENT_BLOCKS - 1) / NVX_NEXUS_SEGMENT_BLOCKS;
}

static uint32_t
seg_pg(const struct nvx_nexus *n, uint64_t seg)
{
	return nvx_nexus_segment_to_pg(n->layout, seg, n->pg_count);
}

static uint64_t
total_grains(const struct nvx_nexus *n)
{
	return (n->size_blocks + NVX_NEXUS_GRAIN_BLOCKS - 1) / NVX_NEXUS_GRAIN_BLOCKS;
}

static uint64_t
nblk_for(uint64_t nseg)
{
	return (nseg + BM_SEGS - 1) / BM_SEGS;
}

/* ---------------------------------------------------------------- crc32c */
static uint32_t
crc32c(const void *buf, size_t len)
{
	static uint32_t table[256];
	static int ready;
	const uint8_t *p = buf;
	uint32_t c = 0xffffffffu;

	if (!__atomic_load_n(&ready, __ATOMIC_ACQUIRE)) {
		for (uint32_t i = 0; i < 256; i++) {
			uint32_t v = i;

			for (int k = 0; k < 8; k++) {
				v = (v >> 1) ^ (0x82f63b78u & (0u - (v & 1u)));
			}
			table[i] = v;
		}
		__atomic_store_n(&ready, 1, __ATOMIC_RELEASE);
	}
	for (size_t i = 0; i < len; i++) {
		c = table[(c ^ p[i]) & 0xffu] ^ (c >> 8);
	}
	return c ^ 0xffffffffu;
}

/* ---------------------------------------------------------------- tracks */
static int
track_index(const struct nvx_nexus *n, uint32_t id)
{
	for (uint32_t i = 0; i < NVX_NEXUS_MAX_TRACKED; i++) {
		if (n->track[i].used && n->track[i].id == id) {
			return (int)i;
		}
	}
	return -1;
}

static struct nx_track *
track_find(struct nvx_nexus *n, uint32_t id)
{
	int i = track_index(n, id);

	return i < 0 ? NULL : &n->track[i];
}

static uint32_t
track_bit(const struct nvx_nexus *n, uint32_t id)
{
	int i = track_index(n, id);

	return i < 0 ? 0 : 1u << i;
}

static int
track_assign(struct nvx_nexus *n, uint32_t i, uint32_t id)
{
	struct nx_track *t = &n->track[i];

	t->seg = calloc(n->nseg ? n->nseg : 1, sizeof(*t->seg));
	t->dirty = n->persist ? calloc(n->nblk ? n->nblk : 1, 1) : NULL;
	if (!t->seg || (n->persist && !t->dirty)) {
		free(t->seg);
		free(t->dirty);
		t->seg = NULL;
		t->dirty = NULL;
		return -ENOMEM;
	}
	t->used = true;
	t->id = id;
	return 0;
}

static void
track_release(struct nvx_nexus *n, struct nx_track *t)
{
	if (!t->used) {
		return;
	}
	for (uint64_t s = 0; s < n->nseg; s++) {
		free(t->seg[s]);
	}
	free(t->seg);
	free(t->dirty);
	memset(t, 0, sizeof(*t));
}

/*
 * Every member id gets its track when it joins, so the I/O path never needs a new one.
 * A new assignment starts a new incarnation of the slot: the blocks a former holder
 * left on the members read as clear.
 */
static int
track_ensure(struct nvx_nexus *n, uint32_t id)
{
	if (track_find(n, id)) {
		return 0;
	}
	for (uint32_t i = 0; i < NVX_NEXUS_MAX_TRACKED; i++) {
		if (!n->track[i].used) {
			n->slot_inc[i]++;
			return track_assign(n, i, id);
		}
	}
	return -ENOSPC;
}

/* Slot 0 is the write-intent bitmap, slot 1 + i the degraded bitmap of track i. */
static uint8_t **
slot_segs(struct nvx_nexus *n, uint32_t slot)
{
	return slot == 0 ? n->iseg : n->track[slot - 1].seg;
}

static void
seg_dirty(struct nvx_nexus *n, uint32_t slot, uint64_t s)
{
	uint64_t b = s / BM_SEGS;

	if (!n->persist || b >= n->nblk) {
		return;
	}
	if (n->mw_active && n->mw_slot == slot && n->mw_blk == b) {
		n->mw_redirty = true;   /* changed while being written: that write is stale */
	}
	if (slot == 0) {
		if (!n->idirty[b]) {
			n->idirty[b] = 1;
			n->idirty_n++;
		}
	} else {
		n->track[slot - 1].dirty[b] = 1;
	}
}

static uint32_t
track_slot(const struct nvx_nexus *n, const struct nx_track *t)
{
	return 1u + (uint32_t)(t - n->track);
}

static void
track_free_seg(struct nvx_nexus *n, struct nx_track *t, uint64_t s)
{
	if (t->seg[s]) {
		free(t->seg[s]);
		t->seg[s] = NULL;
		seg_dirty(n, track_slot(n, t), s);
	}
}

static bool
seg_empty(const uint8_t *b)
{
	for (uint32_t i = 0; i < SEG_BYTES; i++) {
		if (b[i]) {
			return false;
		}
	}
	return true;
}

static bool
is_member(const struct nvx_nexus *n, uint32_t id)
{
	for (uint32_t pg = 0; pg < n->pg_count; pg++) {
		for (uint32_t k = 0; k < n->pgs[pg].count; k++) {
			if (n->pgs[pg].mem[k].m.id == id) {
				return true;
			}
		}
	}
	return false;
}

/* Drop tracks of ids that are no longer a member of any PG. */
static void
track_gc(struct nvx_nexus *n)
{
	for (uint32_t i = 0; i < NVX_NEXUS_MAX_TRACKED; i++) {
		struct nx_track *t = &n->track[i];

		if (t->used && !is_member(n, t->id)) {
			track_release(n, t);
		}
	}
}

/*
 * Record that member `mem` of the PG owning [lba, lba+nblocks) misses those grains.
 * The range lies in one segment. If a bitmap page cannot be allocated, the member falls
 * back to "every grain degraded": never lose a mark.
 */
static void
mark_degraded(struct nvx_nexus *n, struct nx_member *mem, uint64_t lba, uint32_t nblocks)
{
	struct nx_track *t = track_find(n, mem->m.id);
	uint64_t g0 = lba / NVX_NEXUS_GRAIN_BLOCKS;
	uint64_t g1 = (lba + nblocks - 1) / NVX_NEXUS_GRAIN_BLOCKS;
	uint64_t s = lba / NVX_NEXUS_SEGMENT_BLOCKS;

	if (!nblocks || mem->all_degraded) {
		return;
	}
	if (!t || s >= n->nseg) {
		mem->all_degraded = true;
		return;
	}
	if (!t->seg[s] && !(t->seg[s] = calloc(1, SEG_BYTES))) {
		mem->all_degraded = true;
		return;
	}
	for (uint64_t g = g0; g <= g1; g++) {
		uint32_t bit = (uint32_t)(g % SEG_GRAINS);
		uint8_t m = (uint8_t)(1u << (bit & 7));

		if (!(t->seg[s][bit >> 3] & m)) {
			t->seg[s][bit >> 3] |= m;
			mem->degraded++;
			n->st.degraded_marks++;
			seg_dirty(n, track_slot(n, t), s);
		}
	}
}

static void
mark_out_members(struct nvx_nexus *n, struct nx_pg *p, uint64_t lba, uint32_t nblocks)
{
	for (uint32_t k = 0; k < p->count; k++) {
		if (p->mem[k].state == NVX_NEXUS_OUT) {
			mark_degraded(n, &p->mem[k], lba, nblocks);
		}
	}
}

/*
 * A member that stops receiving writes may have lost every write it acknowledged since
 * its last flush (a crash loses its write cache). Those are exactly the grains whose
 * intent bit is still set: a bit clears only after every member flushed its grain. So
 * they all count as degraded for it, whether or not this Nexus wrote them since.
 */
static void
mark_intent_degraded(struct nvx_nexus *n, uint32_t pg, struct nx_member *mem)
{
	if (!n->persist || !n->iseg) {
		return;
	}
	for (uint64_t s = 0; s < n->nseg; s++) {
		if (!n->iseg[s] || seg_pg(n, s) != pg) {
			continue;
		}
		for (uint32_t b = 0; b < SEG_GRAINS; b++) {
			if (n->iseg[s][b >> 3] & (1u << (b & 7))) {
				mark_degraded(n, mem, ((uint64_t)s * SEG_GRAINS + b) * NVX_NEXUS_GRAIN_BLOCKS, 1);
			}
		}
	}
}

/* Turn "all degraded" into real bits over every grain of the PG. */
static int
expand_all(struct nvx_nexus *n, uint32_t pg, struct nx_member *mem)
{
	struct nx_track *t = track_find(n, mem->m.id);
	uint64_t tg = total_grains(n);

	if (!t) {
		return -ENOENT;
	}
	for (uint64_t s = 0; s < n->nseg; s++) {
		if (seg_pg(n, s) != pg) {
			continue;
		}
		if (!t->seg[s] && !(t->seg[s] = calloc(1, SEG_BYTES))) {
			return -ENOMEM;
		}
	}
	mem->degraded = 0;
	for (uint64_t s = 0; s < n->nseg; s++) {
		uint64_t first = s * SEG_GRAINS;
		uint64_t cnt = tg - first < SEG_GRAINS ? tg - first : SEG_GRAINS;

		if (seg_pg(n, s) != pg) {
			continue;
		}
		memset(t->seg[s], 0, SEG_BYTES);
		for (uint64_t b = 0; b < cnt; b++) {
			t->seg[s][b >> 3] |= (uint8_t)(1u << (b & 7));
		}
		mem->degraded += cnt;
		seg_dirty(n, track_slot(n, t), s);
	}
	mem->all_degraded = false;
	/* Until these bits are durable, the header keeps saying "every grain". */
	mem->exp_pending = n->persist;
	return 0;
}

/* Recompute every member's degraded count; drop bits of members that are in sync. */
static void
recount(struct nvx_nexus *n)
{
	for (uint32_t pg = 0; pg < n->pg_count; pg++) {
		for (uint32_t k = 0; k < n->pgs[pg].count; k++) {
			struct nx_member *mem = &n->pgs[pg].mem[k];

			mem->degraded = 0;
			if (mem->state == NVX_NEXUS_IN_SYNC) {
				mem->exp_pending = false;
			}
		}
	}
	for (uint32_t i = 0; i < NVX_NEXUS_MAX_TRACKED; i++) {
		struct nx_track *t = &n->track[i];

		if (!t->used) {
			continue;
		}
		for (uint64_t s = 0; s < n->nseg; s++) {
			struct nx_pg *p;
			struct nx_member *mem = NULL;
			uint64_t c = 0;

			if (!t->seg[s]) {
				continue;
			}
			p = &n->pgs[seg_pg(n, s)];
			for (uint32_t k = 0; k < p->count; k++) {
				if (p->mem[k].m.id == t->id) {
					mem = &p->mem[k];
				}
			}
			if (!mem || mem->state == NVX_NEXUS_IN_SYNC) {
				track_free_seg(n, t, s);
				continue;
			}
			for (uint32_t b = 0; b < SEG_BYTES; b++) {
				c += (uint64_t)__builtin_popcount(t->seg[s][b]);
			}
			mem->degraded += c;
		}
	}
}

/* ---------------------------------------------------------------- member I/O */
/* Does this Nexus hold t's reservation (taken by pr_take)? Without reservations: yes. */
static bool
pr_holds(const struct nvx_nexus *n, const struct nvx_nexus_target *t)
{
	if (!n->pr_key || !t->pr_acquire || n->pr_held_all) {
		return true;
	}
	for (uint32_t i = 0; i < n->pr_nheld; i++) {
		if (n->pr_held[i] == t->ctx) {
			return true;
		}
	}
	return false;
}

static void
pr_mark_held(struct nvx_nexus *n, const struct nvx_nexus_target *t)
{
	if (pr_holds(n, t)) {
		return;
	}
	if (n->pr_nheld < sizeof(n->pr_held) / sizeof(n->pr_held[0])) {
		n->pr_held[n->pr_nheld++] = t->ctx;
	} else {
		n->pr_held_all = true;
	}
}

/*
 * Every member result passes through here. -ESTALE: the member refused us because another
 * Nexus holds its reservation (spec 10.1). From a member this Nexus holds, that means a newer
 * generation took it over and owns the volume: not the member's fault (no ejection); this
 * Nexus is fenced and fails all I/O from now on. From a member it never took (unreachable
 * when it tried, so an older Nexus may still hold it) it says nothing about ownership: the
 * member is just not usable yet, like any member that cannot be reached (-EIO), until a
 * rejoin takes it over.
 */
static int
tgt_rc(struct nvx_nexus *n, const struct nvx_nexus_target *t, int rc)
{
	if (rc == -ESTALE) {
		n->st.pr_conflicts++;
		if (!pr_holds(n, t)) {
			return -EIO;
		}
		nx_fence(n);
	}
	return rc;
}

static int
m_read(struct nvx_nexus *n, const struct nx_member *mem, uint64_t lba, uint32_t cnt, void *buf)
{
	const struct nvx_nexus_target *t = &mem->m.target;

	return tgt_rc(n, t, t->read ? t->read(t->ctx, n->moff + lba, cnt, buf) : -ENOTSUP);
}

static int
m_write(struct nvx_nexus *n, const struct nx_member *mem, uint64_t lba, uint32_t cnt, const void *buf,
	unsigned flags)
{
	const struct nvx_nexus_target *t = &mem->m.target;

	n->st.member_writes++;
	return tgt_rc(n, t, t->write ? t->write(t->ctx, n->moff + lba, cnt, buf, flags) : -ENOTSUP);
}

/*
 * Fan-out (spec 5.5: a write goes to every member in parallel). Asynchronous targets get
 * their command first, then the synchronous ones run theirs while those are in flight,
 * then every started command is waited for. f[i].rc gets each target's result.
 */
struct fan {
	const struct nvx_nexus_target *t;
	uint64_t lba;          /* write: member block, count, data, flags */
	uint32_t nb;
	const void *buf;
	unsigned flags;
	uint64_t tag;
	int rc;
	bool started;
};

static bool
fan_async(const struct nvx_nexus_target *t, bool flush)
{
	return t->wait && (flush ? t->start_flush != NULL : t->start_write != NULL);
}

/* Each entry carries its own write (lba, nb, buf, flags); a flush ignores them. */
static void
fan_exec(struct nvx_nexus *n, struct fan *f, uint32_t c, bool flush)
{
	for (uint32_t i = 0; i < c; i++) {
		const struct nvx_nexus_target *t = f[i].t;

		f[i].started = false;
		f[i].rc = 0;
		if (!fan_async(t, flush)) {
			continue;
		}
		f[i].rc = flush ? t->start_flush(t->ctx, &f[i].tag) :
			  t->start_write(t->ctx, f[i].lba, f[i].nb, f[i].buf, f[i].flags, &f[i].tag);
		f[i].started = f[i].rc == 0;
	}
	for (uint32_t i = 0; i < c; i++) {
		const struct nvx_nexus_target *t = f[i].t;

		if (fan_async(t, flush)) {
			continue;
		}
		if (flush) {
			f[i].rc = t->flush ? t->flush(t->ctx) : 0;
		} else {
			f[i].rc = t->write ? t->write(t->ctx, f[i].lba, f[i].nb, f[i].buf, f[i].flags) : -ENOTSUP;
		}
	}
	for (uint32_t i = 0; i < c; i++) {
		if (f[i].started) {
			f[i].rc = f[i].t->wait(f[i].t->ctx, f[i].tag);
		}
		f[i].rc = tgt_rc(n, f[i].t, f[i].rc);
	}
}

/* The same write (or a flush) on every target in f[0..c). */
static void
fan_run(struct nvx_nexus *n, struct fan *f, uint32_t c, bool flush, uint64_t lba, uint32_t nb, const void *buf,
	unsigned flags)
{
	for (uint32_t i = 0; i < c; i++) {
		f[i].lba = lba;
		f[i].nb = nb;
		f[i].buf = buf;
		f[i].flags = flags;
	}
	fan_exec(n, f, c, flush);
}

/* One entry per distinct member id (= one shard) over every PG. */
struct dmem {
	uint32_t ti;                        /* track index */
	const struct nvx_nexus_target *t;
	bool nonout;                        /* IN_SYNC or REBUILDING in some PG */
	bool insync;                        /* IN_SYNC in some PG */
};

static uint32_t
dm_collect(struct nvx_nexus *n, struct dmem *d)
{
	uint32_t c = 0;

	for (uint32_t pg = 0; pg < n->pg_count; pg++) {
		for (uint32_t k = 0; k < n->pgs[pg].count; k++) {
			const struct nx_member *mem = &n->pgs[pg].mem[k];
			int ti = track_index(n, mem->m.id);
			uint32_t j;

			if (ti < 0) {
				continue;
			}
			for (j = 0; j < c && d[j].ti != (uint32_t)ti; j++) {
			}
			if (j == c) {
				d[c++] = (struct dmem){ .ti = (uint32_t)ti, .t = &mem->m.target };
			}
			d[j].nonout |= mem->state != NVX_NEXUS_OUT;
			d[j].insync |= mem->state == NVX_NEXUS_IN_SYNC;
		}
	}
	return c;
}

/* Write one metadata block to every member that receives writes; returns the failures. */
static uint32_t
meta_put(struct nvx_nexus *n, uint64_t mlba, const void *buf, unsigned flags, uint32_t skip)
{
	struct dmem d[NVX_NEXUS_MAX_TRACKED];
	struct fan f[NVX_NEXUS_MAX_TRACKED];
	uint32_t ti[NVX_NEXUS_MAX_TRACKED];
	uint32_t c = dm_collect(n, d), nf = 0, failed = 0;

	for (uint32_t i = 0; i < c; i++) {
		if (!d[i].nonout || (skip & (1u << d[i].ti))) {
			continue;
		}
		ti[nf] = d[i].ti;
		f[nf++].t = d[i].t;
	}
	fan_run(n, f, nf, false, mlba, 1, buf, flags);
	n->st.meta_writes += nf;
	for (uint32_t i = 0; i < nf; i++) {
		if (f[i].rc) {
			failed |= 1u << ti[i];
		}
	}
	return failed;
}

static void
hdr_build(struct nvx_nexus *n, meta_hdr_t *h)
{
	memset(h, 0, sizeof(*h));
	h->magic = HDR_MAGIC;
	h->version = META_VERSION;
	h->nslots = NVX_NEXUS_MAX_TRACKED;
	h->meta_id = n->meta_id;
	h->seq = n->seq;
	memcpy(h->uuid, n->uuid, sizeof(h->uuid));
	h->intent_inc = n->intent_inc;
	h->pg_count = n->pg_count;
	for (uint32_t i = 0; i < NVX_NEXUS_MAX_TRACKED; i++) {
		const struct nx_track *t = &n->track[i];

		h->slot[i].inc = n->slot_inc[i];
		if (!t->used) {
			continue;
		}
		h->slot[i].used = 1;
		h->slot[i].id = t->id;
		for (uint32_t pg = 0; pg < n->pg_count; pg++) {
			for (uint32_t k = 0; k < n->pgs[pg].count; k++) {
				const struct nx_member *mem = &n->pgs[pg].mem[k];

				if (mem->m.id != t->id) {
					continue;
				}
				h->slot[i].in_pg[pg >> 3] |= (uint8_t)(1u << (pg & 7));
				if (mem->all_degraded || mem->exp_pending) {
					h->slot[i].all_deg[pg >> 3] |= (uint8_t)(1u << (pg & 7));
				}
			}
		}
	}
	h->crc = crc32c(h, sizeof(*h));
}

static bool
hdr_valid(const meta_hdr_t *h, const uint8_t uuid[16])
{
	meta_hdr_t c;

	if (h->magic != HDR_MAGIC || h->version != META_VERSION || h->nslots != NVX_NEXUS_MAX_TRACKED ||
	    memcmp(h->uuid, uuid, 16) != 0) {
		return false;
	}
	memcpy(&c, h, sizeof(c));
	c.crc = 0;
	return crc32c(&c, sizeof(c)) == h->crc;
}

/* Write a new header generation (FUA) to every member that receives writes. */
static uint32_t
hdr_put(struct nvx_nexus *n, uint32_t skip)
{
	meta_hdr_t *h = n->mbuf;

	n->seq++;
	hdr_build(n, h);
	n->st.header_writes++;
	return meta_put(n, n->seq & 1, h, NVX_NEXUS_FUA, skip);
}

static void
bm_build(struct nvx_nexus *n, uint32_t slot, uint64_t b, meta_blk_t *mb)
{
	uint8_t **segs = slot_segs(n, slot);

	memset(mb, 0, sizeof(*mb));
	mb->magic = BLK_MAGIC;
	mb->version = META_VERSION;
	mb->slot = (uint16_t)slot;
	mb->meta_id = n->meta_id;
	mb->inc = slot == 0 ? n->intent_inc : n->slot_inc[slot - 1];
	mb->index = (uint32_t)b;
	for (uint32_t j = 0; j < BM_SEGS; j++) {
		uint64_t s = b * BM_SEGS + j;

		if (s < n->nseg && segs[s]) {
			memcpy(mb->bits + j * SEG_BYTES, segs[s], SEG_BYTES);
		}
	}
	mb->crc = crc32c(mb, sizeof(*mb));
}

static bool
bm_nonzero(struct nvx_nexus *n, uint32_t slot, uint64_t b)
{
	uint8_t **segs = slot_segs(n, slot);

	for (uint32_t j = 0; j < BM_SEGS; j++) {
		uint64_t s = b * BM_SEGS + j;

		if (s < n->nseg && segs[s]) {
			return true;
		}
	}
	return false;
}

static uint64_t
bm_lba(uint32_t slot, uint64_t b)
{
	return BM_BASE + b * NSLOT + slot;
}

/*
 * Write every dirty bitmap block of a slot; returns the members that failed. A block
 * stays dirty until one write reached every member that receives writes.
 */
static uint32_t
slot_flush(struct nvx_nexus *n, uint32_t slot, unsigned flags)
{
	uint8_t *dirty = slot == 0 ? n->idirty : n->track[slot - 1].dirty;
	uint32_t failed = 0;

	for (uint64_t b = 0; b < n->nblk; b++) {
		uint32_t f;

		if (!dirty[b]) {
			continue;
		}
		bm_build(n, slot, b, n->mbuf);
		n->mw_slot = slot;
		n->mw_blk = b;
		n->mw_active = true;
		n->mw_redirty = false;
		n->i_writing += slot == 0;
		/* Intent bits are always written FUA: writers rely on them once this completes. */
		f = meta_put(n, bm_lba(slot, b), n->mbuf, slot == 0 ? flags | NVX_NEXUS_FUA : flags, 0);
		n->i_writing -= slot == 0;
		n->mw_active = false;
		if (!f && !n->mw_redirty) {
			dirty[b] = 0;
			if (slot == 0) {
				n->idirty_n--;
			}
		}
		failed |= f;
	}
	return failed;
}

/* ---------------------------------------------------------------- membership */
static bool
member_fault(int rc)
{
	/*
	 * Request errors are identical on every member; -ESTALE is ours (fenced, see tgt_rc);
	 * anything else is the member's.
	 */
	return rc != -EINVAL && rc != -ENOTSUP && rc != -EROFS && rc != -ESTALE;
}

/*
 * Fencing by persistent reservation (spec 10.1): make this Nexus (key n->pr_key, the volume
 * generation) the exclusive holder of a member before anything is read from or written to
 * it. The target preempts an older key; a newer one fences this Nexus (-ESTALE). Other
 * failures leave the member as it is: its I/O fails, and it is handled like any member
 * that cannot be reached.
 */
static int
pr_take(struct nvx_nexus *n, const struct nvx_nexus_target *t)
{
	int rc;

	if (!n->pr_key || !t->pr_acquire) {
		return 0;
	}
	rc = t->pr_acquire(t->ctx, n->pr_key);
	if (rc > 0) {
		n->st.pr_acquires++;
	}
	if (rc >= 0) {
		pr_mark_held(n, t);
	} else if (rc == -ESTALE) {	/* a newer key holds it: a newer generation owns the volume */
		n->st.pr_conflicts++;
		nx_fence(n);
	}
	return rc;
}

/* pr_take on every distinct member target of every PG; -ESTALE once one is held by a newer key. */
static int
pr_take_all(struct nvx_nexus *n)
{
	const void *seen[64];
	uint32_t nseen = 0;

	for (uint32_t pg = 0; pg < n->pg_count; pg++) {
		for (uint32_t k = 0; k < n->pgs[pg].count; k++) {
			const struct nvx_nexus_target *t = &n->pgs[pg].mem[k].m.target;
			uint32_t i;

			for (i = 0; i < nseen && seen[i] != t->ctx; i++) {
			}
			if (i < nseen) {
				continue;
			}
			if (nseen < 64) {
				seen[nseen++] = t->ctx;
			}
			if (pr_take(n, t) == -ESTALE) {
				return -ESTALE;
			}
		}
	}
	return 0;
}

/*
 * Commit the PG's in-sync set with members in `drop` removed and those in `add` added,
 * then apply it. A refused commit fences the Nexus. In persist mode the header that
 * records how much each dropped member misses is durable first; members that fail that
 * write are dropped too (or, in other PGs, ejected by settle()).
 */
static int
commit_pg(struct nvx_nexus *n, uint32_t pg, uint32_t drop, uint32_t add)
{
	struct nx_pg *p = &n->pgs[pg];
	uint32_t ids[NVX_NEXUS_MAX_MEMBERS];
	uint32_t cnt = 0;

	/* Once fenced, a newer owner may hold the members: write nothing, commit nothing. */
	if (n->fenced) {
		return -ESTALE;
	}
	if (n->persist && n->started && drop) {
		uint32_t skip = 0;

		for (uint32_t k = 0; k < p->count; k++) {
			if (drop & (1u << k)) {
				p->mem[k].fresh = false;
				skip |= track_bit(n, p->mem[k].m.id);
			}
		}
		for (;;) {
			uint32_t failed = hdr_put(n, skip);

			if (!failed) {
				break;
			}
			n->bad |= failed;
			skip |= failed;
			for (uint32_t k = 0; k < p->count; k++) {
				if ((failed & track_bit(n, p->mem[k].m.id)) && p->mem[k].state == NVX_NEXUS_IN_SYNC) {
					drop |= 1u << k;
				}
			}
		}
	}
	for (uint32_t k = 0; k < p->count; k++) {
		bool in = (p->mem[k].state == NVX_NEXUS_IN_SYNC && !(drop & (1u << k))) || (add & (1u << k));

		if (in) {
			ids[cnt++] = p->mem[k].m.id;
		}
	}
	if (cnt == 0) {
		return n->persist ? -EIO : -EINVAL;
	}
	if (n->fenced) {	/* fenced while the header write above yielded */
		return -ESTALE;
	}
	n->st.commits++;
	if (n->commit && n->commit(n->commit_ctx, pg, ids, cnt) != 0) {
		n->st.commit_failures++;
		nx_fence(n);
		return -ESTALE;
	}
	for (uint32_t k = 0; k < p->count; k++) {
		if (drop & (1u << k)) {
			p->mem[k].state = NVX_NEXUS_OUT;
			p->mem[k].fresh = false;
			n->st.ejections++;
			mark_intent_degraded(n, pg, &p->mem[k]);
		}
		if (add & (1u << k)) {
			p->mem[k].state = NVX_NEXUS_IN_SYNC;
			p->mem[k].fresh = false;
			p->mem[k].exp_pending = false;
			n->st.rejoins++;
		}
	}
	return 0;
}

static uint32_t
in_sync_count(const struct nx_pg *p)
{
	uint32_t c = 0;

	for (uint32_t k = 0; k < p->count; k++) {
		c += p->mem[k].state == NVX_NEXUS_IN_SYNC;
	}
	return c;
}

static void
rebuild_failed(struct nvx_nexus *n, uint32_t pg, struct nx_member *mem)
{
	mem->state = NVX_NEXUS_OUT;
	mem->fresh = false;
	n->st.rebuild_failures++;
	mark_intent_degraded(n, pg, mem);
}

/*
 * Eject members whose metadata write failed (n->bad) from every PG: their copy of the
 * bitmaps is stale, so they may not stay a source of them. -EIO when that would empty
 * a PG's in-sync set (the members stay, and so does the error).
 */
static int
settle(struct nvx_nexus *n)
{
	while (n->bad) {
		uint32_t bad = n->bad;

		for (uint32_t pg = 0; pg < n->pg_count; pg++) {
			struct nx_pg *p = &n->pgs[pg];
			uint32_t drop = 0;

			for (uint32_t k = 0; k < p->count; k++) {
				if (!(bad & track_bit(n, p->mem[k].m.id))) {
					continue;
				}
				if (p->mem[k].state == NVX_NEXUS_IN_SYNC) {
					drop |= 1u << k;
				} else if (p->mem[k].state == NVX_NEXUS_REBUILDING) {
					rebuild_failed(n, pg, &p->mem[k]);
				}
			}
			if (drop) {
				int rc = commit_pg(n, pg, drop, 0);

				if (rc) {
					return rc;
				}
			}
		}
		n->st.meta_failures += (uint64_t)__builtin_popcount(bad);
		/* commit_pg may have found more; the ones handled are OUT everywhere now. */
		n->bad &= ~bad;
	}
	return 0;
}

/*
 * Make every dirty block of a slot durable on every member that receives writes:
 * members that fail are ejected (then they get no more writes) and the rest retried.
 */
static int
slot_sync_locked(struct nvx_nexus *n, uint32_t slot, unsigned flags)
{
	for (uint32_t fails = 0;;) {
		uint32_t failed = slot_flush(n, slot, flags);
		int rc;

		if (!failed) {
			/* A block that changed while it was written is written again. */
			uint8_t *dirty = slot == 0 ? n->idirty : n->track[slot - 1].dirty;
			bool more = false;

			for (uint64_t b = 0; b < n->nblk && !more; b++) {
				more = dirty[b] != 0;
			}
			if (!more) {
				return 0;
			}
			continue;
		}
		if (++fails > NVX_NEXUS_MAX_TRACKED) {
			return -EIO;
		}
		n->bad |= failed;
		if ((rc = settle(n))) {
			return rc;
		}
	}
}

static int
slot_sync(struct nvx_nexus *n, uint32_t slot, unsigned flags)
{
	int rc;

	ctl_lock(n);
	rc = slot_sync_locked(n, slot, flags);
	ctl_unlock(n);
	return rc;
}

/* ---------------------------------------------------------------- write intent */
/* Set the intent bits of [lba, lba+cnt) (one segment); new bits make their block dirty. */
static int
intent_mark(struct nvx_nexus *n, uint64_t lba, uint32_t cnt)
{
	uint64_t s = lba / NVX_NEXUS_SEGMENT_BLOCKS;
	/* Whole chunks; a chunk never spans segments (it divides SEG_GRAINS). */
	uint64_t g0 = lba / NVX_NEXUS_GRAIN_BLOCKS & ~(uint64_t)(n->ichunk - 1);
	uint64_t g1 = ((lba + cnt - 1) / NVX_NEXUS_GRAIN_BLOCKS | (n->ichunk - 1));
	uint64_t b = s / BM_SEGS;

	if (!n->persist) {
		return 0;
	}
	if (g1 >= total_grains(n)) {
		g1 = total_grains(n) - 1;
	}
	if (!n->iseg[s] && !(n->iseg[s] = calloc(1, SEG_BYTES))) {
		return -ENOMEM;
	}
	for (uint64_t g = g0; g <= g1; g++) {
		uint32_t bit = (uint32_t)(g % SEG_GRAINS);
		uint8_t m = (uint8_t)(1u << (bit & 7));

		if (!(n->iseg[s][bit >> 3] & m)) {
			n->iseg[s][bit >> 3] |= m;
			n->st.intent_sets++;
			seg_dirty(n, 0, s);
		}
	}
	n->ihas[b] = 1;
	n->itime[b] = n->now_ms;
	return 0;
}

/*
 * Make the caller's intent bits durable on every member that receives writes, before the
 * data. Another caller's intent write in flight may carry them: wait for it; bits set
 * after it took its copy leave the block dirty, and are written next.
 */
static int
intent_sync(struct nvx_nexus *n)
{
	if (!n->persist) {
		return 0;
	}
	for (;;) {
		int rc;

		if (!n->idirty_n && !n->i_writing) {
			return 0;
		}
		if (n->idirty_n && ctl_free(n)) {
			n->st.intent_persists++;
			if ((rc = slot_sync(n, 0, NVX_NEXUS_FUA))) {
				return rc;
			}
			continue;
		}
		nx_yield(n);
	}
}

/* Writes in flight per intent bitmap block: tick never clears their bits. */
static void
intent_hold(struct nvx_nexus *n, uint64_t lba, uint32_t cnt, int d)
{
	uint64_t b = lba / NVX_NEXUS_SEGMENT_BLOCKS / BM_SEGS;

	if (n->persist && n->ihold && b < n->nblk) {
		n->ihold[b] += (uint32_t)d;
	}
	(void)cnt;
}

/* ---------------------------------------------------------------- lifecycle */
static int
set_members(struct nvx_nexus *n, uint32_t pg, const struct nvx_nexus_member *m, uint32_t count)
{
	struct nx_pg *p;
	int rc;

	if (!n || !m || pg >= n->pg_count || count == 0 || count > NVX_NEXUS_MAX_MEMBERS) {
		return -EINVAL;
	}
	if (n->persist && n->started) {
		return -EBUSY;
	}
	for (uint32_t i = 0; i < count; i++) {
		for (uint32_t j = 0; j < i; j++) {
			if (m[i].id == m[j].id) {
				return -EINVAL;
			}
		}
	}
	for (uint32_t i = 0; i < count; i++) {
		if ((rc = track_ensure(n, m[i].id))) {
			track_gc(n);
			return rc;
		}
	}
	p = &n->pgs[pg];
	memset(p, 0, sizeof(*p));
	p->count = count;
	for (uint32_t i = 0; i < count; i++) {
		p->mem[i].m = m[i];
		p->mem[i].state = NVX_NEXUS_IN_SYNC;
	}
	recount(n);
	track_gc(n);
	return 0;
}

static int
alloc_intent(struct nvx_nexus *n, uint64_t nseg, uint64_t nblk)
{
	uint8_t **iseg = realloc(n->iseg, (nseg ? nseg : 1) * sizeof(*iseg));
	uint8_t *idirty, *ihas;
	uint64_t *itime;

	if (!iseg) {
		return -ENOMEM;
	}
	memset(iseg + n->nseg, 0, (nseg - n->nseg) * sizeof(*iseg));
	n->iseg = iseg;
	if (!(idirty = realloc(n->idirty, nblk ? nblk : 1))) {
		return -ENOMEM;
	}
	n->idirty = idirty;
	if (!(ihas = realloc(n->ihas, nblk ? nblk : 1))) {
		return -ENOMEM;
	}
	n->ihas = ihas;
	if (!(itime = realloc(n->itime, (nblk ? nblk : 1) * sizeof(*itime)))) {
		return -ENOMEM;
	}
	n->itime = itime;
	{
		uint32_t *ihold = realloc(n->ihold, (nblk ? nblk : 1) * sizeof(*ihold));

		if (!ihold) {
			return -ENOMEM;
		}
		n->ihold = ihold;
		memset(n->ihold + n->nblk, 0, (nblk - n->nblk) * sizeof(*ihold));
	}
	memset(n->idirty + n->nblk, 0, nblk - n->nblk);
	memset(n->ihas + n->nblk, 0, nblk - n->nblk);
	memset(n->itime + n->nblk, 0, (nblk - n->nblk) * sizeof(*itime));
	return 0;
}

int
nvx_nexus_create(struct nvx_nexus **out, const struct nvx_nexus_opts *opts)
{
	struct nvx_nexus *n;
	uint32_t pg_count;

	if (!out || !opts) {
		return -EINVAL;
	}
	*out = NULL;
	if (opts->size_blocks == 0) {
		return -EINVAL;
	}
	if (opts->persist && opts->size_blocks > NVX_NEXUS_MAX_PERSIST_BLOCKS) {
		return -EFBIG;
	}
	pg_count = opts->pg_count ? opts->pg_count : pg_count_from_blocks(opts->size_blocks);
	if (pg_count == 0 || pg_count > NVX_NEXUS_MAX_PGS) {
		return -EINVAL;
	}
	if (opts->intent_chunk_grains > NVX_NEXUS_INTENT_CHUNK_MAX ||
	    (opts->intent_chunk_grains & (opts->intent_chunk_grains - 1))) {
		return -EINVAL;
	}
	n = calloc(1, sizeof(*n));
	if (!n) {
		return -ENOMEM;
	}
	n->flush_fan = calloc(FLUSH_MAX, sizeof(*n->flush_fan));
	if (!n->flush_fan) {
		free(n);
		return -ENOMEM;
	}
	memcpy(n->uuid, opts->volume_uuid, sizeof(n->uuid));
	{
		static const uint8_t zero[16];

		memcpy(n->layout, memcmp(opts->layout_uuid, zero, 16) ? opts->layout_uuid : opts->volume_uuid,
		       sizeof(n->layout));
	}
	n->size_blocks = opts->size_blocks;
	n->pg_count = pg_count;
	n->read_only = opts->read_only;
	if (opts->xts_key) {
		int rc = nvx_xts_init(&n->xts, opts->xts_key);

		if (rc) {
			nvx_nexus_destroy(n);
			return rc;
		}
		n->encrypted = true;
	}
	n->commit = opts->commit_in_sync;
	n->commit_ctx = opts->commit_ctx;
	n->persist = opts->persist;
	n->ichunk = opts->intent_chunk_grains ? opts->intent_chunk_grains : 1;
	n->yield = opts->yield;
	n->self = opts->self;
	n->sched_ctx = opts->sched_ctx;
	n->started = !opts->persist;
	n->pr_key = opts->pr_key;
	if (n->persist) {
		uint64_t nseg = nseg_for(opts->size_blocks);
		uint64_t nblk = nblk_for(nseg);

		n->moff = NVX_NEXUS_META_BLOCKS;
		n->mbuf = aligned_alloc(NVX_BLOCK_SIZE, NVX_BLOCK_SIZE);
		if (!n->mbuf || alloc_intent(n, nseg, nblk)) {
			nvx_nexus_destroy(n);
			return -ENOMEM;
		}
		n->nblk = nblk;
	}
	n->nseg = nseg_for(opts->size_blocks);
	if (opts->target) {
		for (uint32_t pg = 0; pg < pg_count; pg++) {
			int rc = nvx_nexus_set_target(n, pg, opts->target);

			if (rc) {
				nvx_nexus_destroy(n);
				return rc;
			}
		}
	}
	*out = n;
	return 0;
}

void
nvx_nexus_destroy(struct nvx_nexus *n)
{
	if (!n) {
		return;
	}
	for (uint32_t i = 0; i < NVX_NEXUS_MAX_TRACKED; i++) {
		track_release(n, &n->track[i]);
	}
	if (n->iseg) {
		for (uint64_t s = 0; s < n->nseg; s++) {
			free(n->iseg[s]);
		}
	}
	free(n->iseg);
	free(n->idirty);
	free(n->ihas);
	free(n->itime);
	free(n->ihold);
	free(n->rng);
	free(n->mbuf);
	free(n->flush_fan);
	nvx_xts_wipe(&n->xts);
	free(n);
}

int
nvx_nexus_set_target(struct nvx_nexus *n, uint32_t pg, const struct nvx_nexus_target *target)
{
	struct nvx_nexus_member m = { .id = 0, .local = true };

	if (!target) {
		return -EINVAL;
	}
	m.target = *target;
	return set_members(n, pg, &m, 1);
}

int
nvx_nexus_set_members(struct nvx_nexus *n, uint32_t pg, const struct nvx_nexus_member *m, uint32_t count)
{
	return set_members(n, pg, m, count);
}

static struct nx_member *
find_member(struct nvx_nexus *n, uint32_t pg, uint32_t id, uint32_t *k_out)
{
	if (!n || pg >= n->pg_count) {
		return NULL;
	}
	for (uint32_t k = 0; k < n->pgs[pg].count; k++) {
		if (n->pgs[pg].mem[k].m.id == id) {
			if (k_out) {
				*k_out = k;
			}
			return &n->pgs[pg].mem[k];
		}
	}
	return NULL;
}

static int
nvx_nexus_add_member_impl(struct nvx_nexus *n, uint32_t pg, const struct nvx_nexus_member *m)
{
	struct nx_pg *p;
	struct nx_member *mem;
	int rc;

	if (!n || !m || pg >= n->pg_count) {
		return -EINVAL;
	}
	if (n->fenced) {
		return -ESTALE;
	}
	p = &n->pgs[pg];
	if (p->count == 0 || p->count >= NVX_NEXUS_MAX_MEMBERS || in_sync_count(p) == 0) {
		return -EINVAL;
	}
	if (find_member(n, pg, m->id, NULL)) {
		return -EEXIST;
	}
	if ((rc = pr_take(n, &m->target)) < 0) {
		return rc;
	}
	if ((rc = track_ensure(n, m->id))) {
		return rc;
	}
	bool shared = false;

	for (uint32_t q = 0; q < n->pg_count && !shared; q++) {
		shared = q != pg && find_member(n, q, m->id, NULL);
	}
	mem = &p->mem[p->count++];
	memset(mem, 0, sizeof(*mem));
	mem->m = *m;
	mem->state = NVX_NEXUS_REBUILDING;
	mem->fresh = true;
	mem->check_zero = shared;
	mem->all_degraded = true;
	if (n->persist && n->started) {
		/*
		 * The header must name the new holder of the slot and its "every grain" state
		 * before the member gets writes: an older header might still list a former
		 * holder of this slot (or this id in another slot) with fewer bits.
		 */
		uint32_t failed = hdr_put(n, 0);

		if (failed) {
			n->bad |= failed;
			return settle(n);
		}
	}
	return 0;
}

static int
nvx_nexus_eject_member_impl(struct nvx_nexus *n, uint32_t pg, uint32_t id)
{
	struct nx_pg *p;
	uint32_t k;
	int rc;

	if (!n || pg >= n->pg_count) {
		return -EINVAL;
	}
	if (n->fenced) {
		return -ESTALE;
	}
	p = &n->pgs[pg];
	if (!find_member(n, pg, id, &k)) {
		return -ENOENT;
	}
	if (p->mem[k].state != NVX_NEXUS_IN_SYNC) {
		return 0;
	}
	if (in_sync_count(p) <= 1) {
		return -EIO;
	}
	if ((rc = commit_pg(n, pg, 1u << k, 0))) {
		return rc;
	}
	return settle(n);
}

static int
nvx_nexus_remove_member_impl(struct nvx_nexus *n, uint32_t pg, uint32_t id)
{
	struct nx_pg *p;
	uint32_t k;

	if (!n || pg >= n->pg_count) {
		return -EINVAL;
	}
	if (n->fenced) {
		return -ESTALE;
	}
	p = &n->pgs[pg];
	if (!find_member(n, pg, id, &k)) {
		return -ENOENT;
	}
	if (p->mem[k].state != NVX_NEXUS_OUT) {
		return -EINVAL;
	}
	for (uint32_t j = k + 1; j < p->count; j++) {
		p->mem[j - 1] = p->mem[j];
	}
	p->count--;
	memset(&p->mem[p->count], 0, sizeof(p->mem[p->count]));
	recount(n);
	track_gc(n);
	return 0;
}

/*
 * Phase 3.3 make-before-break: drop a member the control plane moved off this PG. An
 * IN_SYNC member is ejected through the normal in-sync commit, but only while at least
 * `keep` other members stay in sync (-EBUSY otherwise: the caller retries once the PG is
 * healthy again); a REBUILDING one (a cancelled move) just stops. Then it is removed. Both
 * happen under one exclusive section, so the reconnect loop never sees it OUT and lets it
 * rejoin in between.
 */
static int
nvx_nexus_retire_member_impl(struct nvx_nexus *n, uint32_t pg, uint32_t id, uint32_t keep)
{
	struct nx_pg *p;
	struct nx_member *mem;
	uint32_t k;
	int rc;

	if (!n || pg >= n->pg_count) {
		return -EINVAL;
	}
	if (n->fenced) {
		return -ESTALE;
	}
	p = &n->pgs[pg];
	if (!(mem = find_member(n, pg, id, &k))) {
		return -ENOENT;
	}
	if (mem->state == NVX_NEXUS_IN_SYNC) {
		if (in_sync_count(p) <= (keep ? keep : 1)) {
			return -EBUSY;
		}
		if ((rc = commit_pg(n, pg, 1u << k, 0))) {
			return rc;
		}
		if ((rc = settle(n))) {
			return rc;
		}
	} else if (mem->state == NVX_NEXUS_REBUILDING) {
		mem->state = NVX_NEXUS_OUT;
		mem->fresh = false;
	}
	return nvx_nexus_remove_member_impl(n, pg, id);
}

static int nvx_nexus_rejoin_full_impl(struct nvx_nexus *n, uint32_t pg, uint32_t id);

static int
nvx_nexus_rejoin_impl(struct nvx_nexus *n, uint32_t pg, uint32_t id)
{
	struct nx_member *mem = find_member(n, pg, id, NULL);
	int rc;

	if (!mem) {
		return -ENOENT;
	}
	if (n->fenced) {
		return -ESTALE;
	}
	if (mem->state != NVX_NEXUS_OUT) {
		return -EINVAL;
	}
	if ((rc = pr_take(n, &mem->m.target)) < 0) {
		return rc;
	}
	if (rc > 0) {
		/*
		 * We had to take the member over: it was down when this Nexus started, so an older
		 * Nexus still held it and may have written to it since, beyond what its degraded
		 * bitmap knows (a write that failed elsewhere and was never acknowledged). Only a
		 * whole copy makes it equal to the others.
		 */
		return nvx_nexus_rejoin_full_impl(n, pg, id);
	}
	mem->state = NVX_NEXUS_REBUILDING;
	return 0;
}

static int
nvx_nexus_rejoin_full_impl(struct nvx_nexus *n, uint32_t pg, uint32_t id)
{
	struct nx_member *mem;
	uint32_t k;
	int rc;

	mem = find_member(n, pg, id, &k);
	if (!mem) {
		return -ENOENT;
	}
	if (n->fenced) {
		return -ESTALE;
	}
	if ((rc = pr_take(n, &mem->m.target)) < 0) {
		return rc;
	}
	if (mem->state == NVX_NEXUS_IN_SYNC) {
		rc = commit_pg(n, pg, 1u << k, 0);
		if (rc) {
			return rc;
		}
	}
	mem->state = NVX_NEXUS_REBUILDING;
	mem->fresh = false;
	mem->all_degraded = true;
	mem->degraded = 0;
	if (n->persist && n->started) {
		uint32_t failed = hdr_put(n, 0);

		if (failed) {
			n->bad |= failed;
			return settle(n);
		}
	}
	return settle(n);
}

/* ---------------------------------------------------------------- routing */
static bool
in_range(const struct nvx_nexus *n, uint64_t lba, uint32_t nblocks)
{
	return lba <= n->size_blocks && nblocks <= n->size_blocks - lba;
}

static uint32_t
route(struct nvx_nexus *n, uint64_t lba)
{
	n->st.segments++;
	return seg_pg(n, lba / NVX_NEXUS_SEGMENT_BLOCKS);
}

/* True when a range touches more than one 256 MiB segment (stats only). */
static bool
spans_segments(uint64_t lba, uint32_t nblocks)
{
	return lba / NVX_NEXUS_SEGMENT_BLOCKS != (lba + nblocks - 1) / NVX_NEXUS_SEGMENT_BLOCKS;
}

static bool
same_target(const struct nvx_nexus_target *a, const struct nvx_nexus_target *b)
{
	return a->ctx == b->ctx && a->read == b->read && a->write == b->write &&
	       a->prepare_write == b->prepare_write && a->flush == b->flush &&
	       a->start_write == b->start_write && a->start_flush == b->start_flush && a->wait == b->wait &&
	       a->unmap == b->unmap && a->pr_acquire == b->pr_acquire;
}

/* Common entry checks of the I/O calls. */
static int
io_check(const struct nvx_nexus *n)
{
	if (n->fenced) {
		return -ESTALE;
	}
	return n->started ? 0 : -EAGAIN;
}

/* ---------------------------------------------------------------- I/O */
/* Pick the preferred in-sync member for a read (local first), skipping `skip`. */
static int
pick_read_member(const struct nx_pg *p, uint32_t skip, uint32_t failed, bool skip_failed)
{
	int k = -1;

	for (uint32_t j = 0; j < p->count; j++) {
		if (p->mem[j].state != NVX_NEXUS_IN_SYNC || (skip & (1u << j)) ||
		    (skip_failed && (failed & (1u << j)))) {
			continue;
		}
		if (k < 0 || (p->mem[j].m.local && !p->mem[k].m.local)) {
			k = (int)j;
		}
	}
	return k;
}

/*
 * A member failed while another in-sync member served the read. Re-read a good copy under
 * the range write lock (so a concurrent write cannot be overwritten by stale data), then
 * write it back to every failed in-sync member in place. Successful repairs keep the
 * member in sync; a failed repair write falls back to the normal ejection commit.
 */
static int
repair_read(struct nvx_nexus *n, uint32_t pg, uint64_t lba, uint32_t cnt, void *buf, uint32_t failed)
{
	struct nx_pg *p = &n->pgs[pg];
	struct nx_range r = { .lba = lba, .end = lba + cnt };
	uint32_t bad = 0;
	bool got = false;
	int rc, gerr = 0;

	if ((rc = write_lock(n, &r, 1))) {
		return rc;
	}
	/* Prefer members that did not fail, then retry the failed ones in case it was transient. */
	for (int pass = 0; pass < 2 && !got; pass++) {
		uint32_t seen = 0;

		for (;;) {
			int k = pick_read_member(p, seen, failed, pass == 0);

			if (k < 0) {
				break;
			}
			seen |= 1u << k;
			rc = m_read(n, &p->mem[k], lba, cnt, buf);
			if (!rc) {
				failed &= ~(1u << k);
				got = true;
				break;
			}
			if (!member_fault(rc)) {
				write_unlock(n, &r, 1);
				return rc;
			}
			failed |= 1u << k;
			gerr = gerr ? gerr : rc;
		}
	}
	if (!got) {
		write_unlock(n, &r, 1);
		return gerr ? gerr : -ENODEV;
	}
	for (uint32_t j = 0; j < p->count; j++) {
		if (!(failed & (1u << j)) || p->mem[j].state != NVX_NEXUS_IN_SYNC) {
			continue;
		}
		rc = m_write(n, &p->mem[j], lba, cnt, buf, NVX_NEXUS_FUA);
		if (!rc) {
			n->st.read_repairs++;
			n->st.read_repair_bytes += (uint64_t)cnt * NVX_BLOCK_SIZE;
		} else if (!member_fault(rc)) {
			write_unlock(n, &r, 1);
			return rc;
		} else {
			bad |= 1u << j;
			n->st.read_repair_failures++;
		}
	}
	if (bad) {
		ctl_lock(n);
		/* Another caller may have ejected some of them meanwhile. */
		for (uint32_t j = 0; j < p->count; j++) {
			if ((bad & (1u << j)) && p->mem[j].state != NVX_NEXUS_IN_SYNC) {
				bad &= ~(1u << j);
			}
		}
		rc = bad ? commit_pg(n, pg, bad, 0) : 0;
		for (uint32_t j = 0; j < p->count && !rc; j++) {
			if (bad & (1u << j)) {
				mark_degraded(n, &p->mem[j], lba, cnt);
			}
		}
		ctl_unlock(n);
		if (rc) {
			write_unlock(n, &r, 1);
			return rc;
		}
	}
	write_unlock(n, &r, 1);
	n->st.read_failovers++;
	return 0;
}

/*
 * Read one segment-bounded chunk from an in-sync member (local first), trying the others
 * on member faults. When another member serves the read, the failed members are ejected
 * (normal path) or repaired in place from the good copy (top-level reads). When all fail,
 * the fault is more likely ours (path, Nexus) than theirs, and the in-sync set is left
 * alone. An ejected member's copy of the range is rebuilt.
 */
static int
read_chunk(struct nvx_nexus *n, uint32_t pg, uint64_t lba, uint32_t cnt, void *buf, bool repair)
{
	struct nx_pg *p = &n->pgs[pg];
	uint32_t tried = 0;
	int err = 0;

	for (;;) {
		struct nx_member *mem;
		int k = pick_read_member(p, tried, 0, false);
		int rc;

		if (k < 0) {
			return tried ? err : -ENODEV;
		}
		mem = &p->mem[k];
		rc = m_read(n, mem, lba, cnt, buf);
		if (rc && !member_fault(rc)) {
			return rc;
		}
		if (rc) {
			tried |= 1u << k;
			err = err ? err : rc;
			continue;
		}
		if (!tried) {
			return 0;
		}
		if (repair) {
			return repair_read(n, pg, lba, cnt, buf, tried);
		}
		ctl_lock(n);
		/* Another caller may have ejected some of them meanwhile. */
		for (uint32_t j = 0; j < p->count; j++) {
			if ((tried & (1u << j)) && p->mem[j].state != NVX_NEXUS_IN_SYNC) {
				tried &= ~(1u << j);
			}
		}
		rc = tried ? commit_pg(n, pg, tried, 0) : 0;
		for (uint32_t j = 0; j < p->count && !rc; j++) {
			if (tried & (1u << j)) {
				mark_degraded(n, &p->mem[j], lba, cnt);
			}
		}
		ctl_unlock(n);
		if (rc) {
			return rc;
		}
		n->st.read_failovers++;
		return 0;
	}
}

int
nvx_nexus_read(struct nvx_nexus *n, uint64_t lba, uint32_t nblocks, void *buf)
{
	uint8_t *out = buf;
	uint64_t pos = lba;
	uint32_t left = nblocks;
	uint64_t done = 0;
	int rc;

	if (!n || (!buf && nblocks)) {
		return -EINVAL;
	}
	if ((rc = io_check(n))) {
		return rc;
	}
	if (nblocks == 0) {
		return 0;
	}
	if (!in_range(n, lba, nblocks)) {
		return -EINVAL;
	}
	n->st.reads++;
	n->st.bytes_read += (uint64_t)nblocks * NVX_BLOCK_SIZE;
	if (spans_segments(lba, nblocks)) {
		n->st.split_ios++;
	}
	while (left) {
		uint64_t off = pos % NVX_NEXUS_SEGMENT_BLOCKS;
		uint32_t cnt = (uint32_t)(NVX_NEXUS_SEGMENT_BLOCKS - off);
		uint32_t pg;

		if (cnt > left) {
			cnt = left;
		}
		pg = route(n, pos);
		if (n->pgs[pg].count == 0) {
			return -ENODEV;
		}
		uint8_t *chunk = out + (size_t)done * NVX_BLOCK_SIZE;

		rc = read_chunk(n, pg, pos, cnt, chunk, true);
		if (!rc && n->encrypted) {
			if (!n->xts.ready) {
				return n->fenced ? -ESTALE : -EIO;
			}
			rc = nvx_xts_decrypt(&n->xts, pos, cnt, chunk, chunk);
		}
		if (!rc && n->bad) {
			ctl_lock(n);
			rc = settle(n);
			ctl_unlock(n);
		}
		if (rc) {
			return rc;
		}
		n->st.child_ios++;
		pos += cnt;
		left -= cnt;
		done += cnt;
	}
	return 0;
}

/*
 * Results of one chunk's fan-out (f[0..c), member indexes kk): request errors end it;
 * failed in-sync members are ejected by a commit before the write may be acknowledged
 * (when every in-sync member failed, the write fails and the set is unchanged); failed
 * rebuilding members go OUT; OUT members get the chunk's grains in their degraded bitmap.
 * In a batch, a member may already be OUT through an earlier chunk: nothing more to do.
 */
static int chunk_done_locked(struct nvx_nexus *n, uint32_t pg, uint64_t lba, uint32_t cnt, const struct fan *f,
			     const uint32_t *kk, uint32_t c);

/*
 * Member states are read again under the control lock: another caller may have ejected a
 * member meanwhile (then it is OUT and only gets the grains marked), and an ejection being
 * committed must complete before this write may be acknowledged.
 */
static int
chunk_done(struct nvx_nexus *n, uint32_t pg, uint64_t lba, uint32_t cnt, const struct fan *f, const uint32_t *kk,
	   uint32_t c)
{
	bool any = n->bad != 0;
	int rc;

	for (uint32_t i = 0; i < c && !any; i++) {
		any = f[i].rc != 0;
	}
	if (!any) {
		return chunk_done_locked(n, pg, lba, cnt, f, kk, c);
	}
	ctl_lock(n);
	rc = chunk_done_locked(n, pg, lba, cnt, f, kk, c);
	ctl_unlock(n);
	return rc;
}

static int
chunk_done_locked(struct nvx_nexus *n, uint32_t pg, uint64_t lba, uint32_t cnt, const struct fan *f,
		  const uint32_t *kk, uint32_t c)
{
	struct nx_pg *p = &n->pgs[pg];
	uint32_t failed = 0, ok = 0;
	int err = 0;
	int rc;

	for (uint32_t i = 0; i < c; i++) {
		if (f[i].rc && !member_fault(f[i].rc)) {
			return f[i].rc;
		}
	}
	for (uint32_t i = 0; i < c; i++) {
		uint32_t k = kk[i];
		struct nx_member *mem = &p->mem[k];

		rc = f[i].rc;
		if (rc == 0) {
			ok += mem->state == NVX_NEXUS_IN_SYNC;
			continue;
		}
		if (mem->state == NVX_NEXUS_IN_SYNC) {
			failed |= 1u << k;
			err = err ? err : rc;
		} else if (mem->state == NVX_NEXUS_REBUILDING) {
			rebuild_failed(n, pg, mem);
		}
	}
	if (failed) {
		if (!ok) {
			return err;
		}
		if ((rc = commit_pg(n, pg, failed, 0))) {
			return rc;
		}
	}
	mark_out_members(n, p, lba, cnt);
	return settle(n);
}

/* Members of the PG that receive writes, as fan entries for one chunk. */
static uint32_t
chunk_fan(struct nvx_nexus *n, uint32_t pg, uint64_t lba, uint32_t cnt, const void *buf, unsigned flags,
	  struct fan *f, uint32_t *kk)
{
	struct nx_pg *p = &n->pgs[pg];
	uint32_t c = 0;

	for (uint32_t k = 0; k < p->count; k++) {
		if (p->mem[k].state != NVX_NEXUS_OUT) {
			kk[c] = k;
			f[c] = (struct fan){ .t = &p->mem[k].m.target, .lba = n->moff + lba, .nb = cnt, .buf = buf,
					     .flags = flags };
			c++;
		}
	}
	return c;
}

/*
 * Write one chunk to every in-sync and rebuilding member (spec 5.5). Persist mode: the
 * grains' intent bits are durable on every member before the data goes out.
 */
static int
write_chunk(struct nvx_nexus *n, uint32_t pg, uint64_t lba, uint32_t cnt, const void *buf, unsigned flags)
{
	struct fan f[NVX_NEXUS_MAX_MEMBERS];
	uint32_t kk[NVX_NEXUS_MAX_MEMBERS], c;
	int rc;

	intent_hold(n, lba, cnt, 1);
	if (n->persist && ((rc = intent_mark(n, lba, cnt)) || (rc = intent_sync(n)))) {
		goto out;
	}
	if ((rc = io_check(n))) {
		goto out;
	}
	c = chunk_fan(n, pg, lba, cnt, buf, flags, f, kk);
	fan_exec(n, f, c, false);
	n->st.member_writes += c;
	rc = chunk_done(n, pg, lba, cnt, f, kk, c);
out:
	intent_hold(n, lba, cnt, -1);
	return rc;
}

/* Shared argument checks of nvx_nexus_write and the batch; 1: nothing to write. */
static int
write_check(const struct nvx_nexus *n, uint64_t lba, uint32_t nblocks, const void *buf)
{
	if (!buf && nblocks) {
		return -EINVAL;
	}
	if (nblocks == 0) {
		return 1;
	}
	if (!in_range(n, lba, nblocks)) {
		return -EINVAL;
	}
	return n->read_only ? -EROFS : 0;
}

static bool
overlaps(const struct nvx_nexus_wreq *a, const struct nvx_nexus_wreq *b)
{
	return a->lba < b->lba + b->nblocks && b->lba < a->lba + a->nblocks;
}

struct wchunk {
	uint32_t r;            /* request index */
	uint32_t pg;
	uint64_t lba;
	uint32_t cnt;
	uint32_t f0, nf;       /* its fan entries */
	uint8_t *scratch;      /* encrypted ciphertext for this chunk, or NULL */
};

/* One wave: requests idx[0..m) of w, pairwise disjoint, all valid. */
static void
write_wave(struct nvx_nexus *n, struct nvx_nexus_wreq *w, const uint32_t *idx, uint32_t m)
{
	uint32_t nch = 0, nfan = 0;
	struct wchunk *ch;
	struct fan *f;
	uint32_t *kk;
	int rc;

	for (uint32_t i = 0; i < m; i++) {
		const struct nvx_nexus_wreq *q = &w[idx[i]];

		nch += (uint32_t)((q->lba + q->nblocks - 1) / NVX_NEXUS_SEGMENT_BLOCKS - q->lba / NVX_NEXUS_SEGMENT_BLOCKS) + 1;
	}
	ch = malloc(nch * sizeof(*ch));
	f = malloc((size_t)nch * NVX_NEXUS_MAX_MEMBERS * sizeof(*f));
	kk = malloc((size_t)nch * NVX_NEXUS_MAX_MEMBERS * sizeof(*kk));
	if (!ch || !f || !kk) {
		for (uint32_t i = 0; i < m; i++) {
			w[idx[i]].rc = -ENOMEM;
		}
		nch = 0;
		goto out;
	}
	nch = 0;
	for (uint32_t i = 0; i < m; i++) {
		struct nvx_nexus_wreq *q = &w[idx[i]];
		uint64_t pos = q->lba;
		uint32_t left = q->nblocks;

		n->st.writes++;
		n->st.bytes_written += (uint64_t)q->nblocks * NVX_BLOCK_SIZE;
		if (spans_segments(q->lba, q->nblocks)) {
			n->st.split_ios++;
		}
		while (left) {
			uint64_t off = pos % NVX_NEXUS_SEGMENT_BLOCKS;
			uint32_t cnt = (uint32_t)(NVX_NEXUS_SEGMENT_BLOCKS - off);

			if (cnt > left) {
				cnt = left;
			}
			ch[nch++] = (struct wchunk){ .r = idx[i], .pg = route(n, pos), .lba = pos, .cnt = cnt };
			intent_hold(n, pos, cnt, 1);
			if (n->persist && (rc = intent_mark(n, pos, cnt)) && !q->rc) {
				q->rc = rc;
			}
			pos += cnt;
			left -= cnt;
		}
	}
	/* One durable intent update for the whole wave. */
	if (n->persist && (rc = intent_sync(n))) {
		for (uint32_t i = 0; i < m; i++) {
			w[idx[i]].rc = w[idx[i]].rc ? w[idx[i]].rc : rc;
		}
		goto out;
	}
	if (n->encrypted) {
		uint32_t fail = 0;

		for (uint32_t j = 0; j < nch; j++) {
			struct wchunk *c = &ch[j];
			const struct nvx_nexus_wreq *q = &w[c->r];
			const uint8_t *plain;

			if (q->rc || n->pgs[c->pg].count == 0) {
				continue;
			}
			if (!n->xts.ready) {
				fail = fail ? fail : (n->fenced ? (uint32_t)-ESTALE : (uint32_t)-EIO);
				break;
			}
			plain = (const uint8_t *)q->buf + (size_t)(c->lba - q->lba) * NVX_BLOCK_SIZE;
			c->scratch = malloc((size_t)c->cnt * NVX_BLOCK_SIZE);
			if (!c->scratch) {
				fail = (uint32_t)-ENOMEM;
				break;
			}
			int erc = nvx_xts_encrypt(&n->xts, c->lba, c->cnt, plain, c->scratch);

			if (erc) {
				fail = (uint32_t)erc;
				break;
			}
		}
		if (fail) {
			for (uint32_t i = 0; i < m; i++) {
				w[idx[i]].rc = w[idx[i]].rc ? w[idx[i]].rc : (int)fail;
			}
			goto out;
		}
	}
	for (uint32_t j = 0; j < nch; j++) {
		struct wchunk *c = &ch[j];
		const struct nvx_nexus_wreq *q = &w[c->r];
		const uint8_t *data;

		c->f0 = nfan;
		c->nf = 0;
		if (q->rc) {
			continue;
		}
		if (n->pgs[c->pg].count == 0) {
			w[c->r].rc = -ENODEV;
			continue;
		}
		data = (const uint8_t *)q->buf + (size_t)(c->lba - q->lba) * NVX_BLOCK_SIZE;
		if (c->scratch) {
			data = c->scratch;
		}
		c->nf = chunk_fan(n, c->pg, c->lba, c->cnt, data, q->flags, f + nfan, kk + nfan);
		nfan += c->nf;
	}
	/* Every write to every member is in flight before any is waited for. */
	if ((rc = io_check(n))) {
		for (uint32_t i = 0; i < m; i++) {
			w[idx[i]].rc = w[idx[i]].rc ? w[idx[i]].rc : rc;
		}
		goto out;
	}
	fan_exec(n, f, nfan, false);
	n->st.member_writes += nfan;
	for (uint32_t j = 0; j < nch; j++) {
		struct wchunk *c = &ch[j];

		if (!c->nf) {
			continue;
		}
		if ((rc = io_check(n))) {
			w[c->r].rc = w[c->r].rc ? w[c->r].rc : rc;
			continue;
		}
		rc = chunk_done(n, c->pg, c->lba, c->cnt, f + c->f0, kk + c->f0, c->nf);
		if (rc) {
			w[c->r].rc = w[c->r].rc ? w[c->r].rc : rc;
		} else {
			n->st.child_ios++;
		}
	}
out:
	for (uint32_t j = 0; ch && j < nch; j++) {
		intent_hold(n, ch[j].lba, ch[j].cnt, -1);
		free(ch[j].scratch);
	}
	free(ch);
	free(f);
	free(kk);
}

static int
range_cmp(const void *a, const void *b)
{
	const struct nx_range *x = a, *y = b;

	return x->lba < y->lba ? -1 : x->lba > y->lba ? 1 : 0;
}

int
nvx_nexus_write_batch(struct nvx_nexus *n, struct nvx_nexus_wreq *w, uint32_t count)
{
	uint32_t *idx;
	struct nx_range *rg = NULL;
	uint32_t i = 0, nvalid = 0, nm = 0;
	bool locked = false;
	int rc;

	if (!n || (!w && count)) {
		return -EINVAL;
	}
	if ((rc = io_check(n))) {
		return rc;
	}
	if (!count) {
		return 0;
	}
	if (!(idx = malloc(count * sizeof(*idx)))) {
		return -ENOMEM;
	}
	for (uint32_t k = 0; k < count; k++) {
		int c = write_check(n, w[k].lba, w[k].nblocks, w[k].buf);

		w[k].rc = c < 0 ? c : 0;
		if (w[k].rc == 0 && w[k].nblocks) {
			nvalid++;
		}
	}
	/* The whole batch holds the union of its ranges: overlapping writes by others run
	 * entirely before or after it, so the acknowledged order is the applied order. */
	if (nvalid) {
		uint32_t j = 0;

		if (!(rg = malloc(nvalid * sizeof(*rg)))) {
			for (uint32_t k = 0; k < count; k++) {
				if (w[k].rc == 0 && w[k].nblocks) {
					w[k].rc = -ENOMEM;
				}
			}
			free(idx);
			return 0;
		}
		for (uint32_t k = 0; k < count; k++) {
			if (w[k].rc == 0 && w[k].nblocks) {
				rg[j++] = (struct nx_range){ .lba = w[k].lba, .end = w[k].lba + w[k].nblocks };
			}
		}
		qsort(rg, nvalid, sizeof(*rg), range_cmp);
		for (j = 0; j < nvalid; j++) {
			if (nm && rg[j].lba <= rg[nm - 1].end) {
				if (rg[j].end > rg[nm - 1].end) {
					rg[nm - 1].end = rg[j].end;
				}
			} else {
				rg[nm++] = rg[j];
			}
		}
		if ((rc = write_lock(n, rg, nm))) {
			for (uint32_t k = 0; k < count; k++) {
				if (w[k].rc == 0 && w[k].nblocks) {
					w[k].rc = rc;
				}
			}
			free(rg);
			free(idx);
			return 0;
		}
		locked = true;
	}
	/* Waves of disjoint writes, in order: a write overlapping an earlier one waits for it. */
	while (i < count) {
		uint32_t m = 0;

		for (; i < count; i++) {
			bool clash = false;

			if (w[i].rc || w[i].nblocks == 0) {
				continue;
			}
			for (uint32_t k = 0; k < m && !clash; k++) {
				clash = overlaps(&w[idx[k]], &w[i]);
			}
			if (clash) {
				break;
			}
			idx[m++] = i;
		}
		if (m == 0) {
			continue;
		}
		if ((rc = io_check(n))) {
			for (uint32_t k = 0; k < m; k++) {
				w[idx[k]].rc = rc;
			}
			for (; i < count; i++) {
				w[i].rc = w[i].rc ? w[i].rc : rc;
			}
			break;
		}
		write_wave(n, w, idx, m);
	}
	if (locked) {
		write_unlock(n, rg, nm);
	}
	free(rg);
	free(idx);
	return 0;
}

int
nvx_nexus_write(struct nvx_nexus *n, uint64_t lba, uint32_t nblocks, const void *buf, unsigned flags)
{
	const uint8_t *in = buf;
	struct nx_range r = { .lba = lba, .end = lba + nblocks };
	uint64_t pos = lba;
	uint32_t left = nblocks;
	uint64_t done = 0;
	int rc;

	if (!n || (!buf && nblocks)) {
		return -EINVAL;
	}
	if ((rc = io_check(n))) {
		return rc;
	}
	if (nblocks == 0) {
		return 0;
	}
	if (!in_range(n, lba, nblocks)) {
		return -EINVAL;
	}
	if (n->read_only) {
		return -EROFS;
	}
	n->st.writes++;
	n->st.bytes_written += (uint64_t)nblocks * NVX_BLOCK_SIZE;
	if (spans_segments(lba, nblocks)) {
		n->st.split_ios++;
	}
	if ((rc = write_lock(n, &r, 1))) {
		return rc;
	}
	while (left) {
		uint64_t off = pos % NVX_NEXUS_SEGMENT_BLOCKS;
		uint32_t cnt = (uint32_t)(NVX_NEXUS_SEGMENT_BLOCKS - off);
		uint32_t pg;

		if (cnt > left) {
			cnt = left;
		}
		pg = route(n, pos);
		if (n->pgs[pg].count == 0) {
			rc = -ENODEV;
			break;
		}
		const uint8_t *data = in + (size_t)done * NVX_BLOCK_SIZE;
		uint8_t *scratch = NULL;

		if (n->encrypted) {
			if (!n->xts.ready) {
				rc = n->fenced ? -ESTALE : -EIO;
				break;
			}
			scratch = malloc((size_t)cnt * NVX_BLOCK_SIZE);
			if (!scratch) {
				rc = -ENOMEM;
				break;
			}
			rc = nvx_xts_encrypt(&n->xts, pos, cnt, data, scratch);
			if (rc) {
				free(scratch);
				break;
			}
			data = scratch;
		}
		rc = write_chunk(n, pg, pos, cnt, data, flags);
		free(scratch);
		if (rc) {
			break;
		}
		n->st.child_ios++;
		pos += cnt;
		left -= cnt;
		done += cnt;
	}
	write_unlock(n, &r, 1);
	return rc;
}

/* The single in-sync member of the PG behind lba that can unmap, or NULL. */
static struct nx_member *
unmap_member(struct nvx_nexus *n, uint64_t lba)
{
	struct nx_pg *p = &n->pgs[seg_pg(n, lba / NVX_NEXUS_SEGMENT_BLOCKS)];

	if (p->count != 1 || p->mem[0].state != NVX_NEXUS_IN_SYNC || !p->mem[0].m.target.unmap) {
		return NULL;
	}
	return &p->mem[0];
}

int
nvx_nexus_unmap(struct nvx_nexus *n, uint64_t lba, uint32_t nblocks)
{
	struct nx_range r = { .lba = lba, .end = lba + nblocks };
	uint64_t pos;
	uint32_t left;
	int rc;

	if (!n) {
		return -EINVAL;
	}
	if ((rc = io_check(n))) {
		return rc;
	}
	if (nblocks == 0) {
		return 0;
	}
	if (!in_range(n, lba, nblocks)) {
		return -EINVAL;
	}
	if (n->read_only) {
		return -EROFS;
	}
	if (n->encrypted) {
		return -ENOTSUP;
	}
	if ((rc = write_lock(n, &r, 1))) {
		return rc;
	}
	/* All segments first: either the whole range can be unmapped or nothing is. */
	for (pos = lba - lba % NVX_NEXUS_SEGMENT_BLOCKS; pos < r.end; pos += NVX_NEXUS_SEGMENT_BLOCKS) {
		if (!unmap_member(n, pos)) {
			write_unlock(n, &r, 1);
			return -ENOTSUP;
		}
	}
	n->st.unmaps++;
	n->st.bytes_unmapped += (uint64_t)nblocks * NVX_BLOCK_SIZE;
	for (pos = lba, left = nblocks; left && !rc;) {
		uint32_t cnt = (uint32_t)(NVX_NEXUS_SEGMENT_BLOCKS - pos % NVX_NEXUS_SEGMENT_BLOCKS);
		struct nx_member *mem = unmap_member(n, pos);

		if (cnt > left) {
			cnt = left;
		}
		n->st.segments++;
		rc = tgt_rc(n, &mem->m.target, mem->m.target.unmap(mem->m.target.ctx, n->moff + pos, cnt));
		pos += cnt;
		left -= cnt;
	}
	write_unlock(n, &r, 1);
	return rc;
}

/*
 * Group-commit preparation on every member that will receive the write. Persist mode
 * also sets the intent bits, so the batch's first write makes all of them durable at once.
 */
int
nvx_nexus_prepare_write(struct nvx_nexus *n, uint64_t lba, uint32_t nblocks)
{
	uint64_t pos = lba;
	uint32_t left = nblocks;
	int rc;

	if (!n) {
		return -EINVAL;
	}
	if ((rc = io_check(n))) {
		return rc;
	}
	if (nblocks == 0) {
		return 0;
	}
	if (!in_range(n, lba, nblocks)) {
		return -EINVAL;
	}
	if (n->read_only) {
		return -EROFS;
	}
	n->st.prepares++;
	while (left) {
		uint64_t off = pos % NVX_NEXUS_SEGMENT_BLOCKS;
		uint32_t cnt = (uint32_t)(NVX_NEXUS_SEGMENT_BLOCKS - off);
		struct nx_pg *p;

		if (cnt > left) {
			cnt = left;
		}
		p = &n->pgs[route(n, pos)];
		if (p->count == 0) {
			return -ENODEV;
		}
		if ((rc = intent_mark(n, pos, cnt))) {
			return rc;
		}
		for (uint32_t k = 0; k < p->count; k++) {
			struct nx_member *mem = &p->mem[k];

			if (mem->state != NVX_NEXUS_OUT && mem->m.target.prepare_write) {
				rc = tgt_rc(n, &mem->m.target, mem->m.target.prepare_write(mem->m.target.ctx, n->moff + pos, cnt));
				/* The write itself handles member faults; only report request errors. */
				if (rc && (!member_fault(rc) || p->count == 1)) {
					return rc;
				}
			}
		}
		pos += cnt;
		left -= cnt;
	}
	return 0;
}

/*
 * Flush every distinct member target once. A member whose flush fails may have lost
 * any acknowledged write since its last flush, so it is ejected with every grain of
 * the PG degraded (full rebuild).
 */
static int
do_flush(struct nvx_nexus *n)
{
	/* Per volume (under ctl), not per thread: other volumes flush while this one waits. */
	struct fan *f = n->flush_fan;
	size_t nseen = 0;
	int ret = 0;

	n->st.flushes++;
	/* Every distinct target once, all in parallel. */
	for (uint32_t pg = 0; pg < n->pg_count; pg++) {
		for (uint32_t k = 0; k < n->pgs[pg].count; k++) {
			const struct nvx_nexus_target *t = &n->pgs[pg].mem[k].m.target;
			size_t i;

			if (n->pgs[pg].mem[k].state == NVX_NEXUS_OUT) {
				continue;
			}
			for (i = 0; i < nseen && !same_target(f[i].t, t); i++) {
			}
			if (i == nseen) {
				f[nseen++].t = t;
			}
		}
	}
	fan_run(n, f, (uint32_t)nseen, true, 0, 0, NULL, 0);
	for (uint32_t pg = 0; pg < n->pg_count; pg++) {
		struct nx_pg *p = &n->pgs[pg];
		uint32_t failed = 0, ok = 0;
		int err = 0;

		for (uint32_t k = 0; k < p->count; k++) {
			struct nx_member *mem = &p->mem[k];
			const struct nvx_nexus_target *t = &mem->m.target;
			size_t i;
			int rc;

			if (mem->state == NVX_NEXUS_OUT) {
				continue;
			}
			for (i = 0; i < nseen && !same_target(f[i].t, t); i++) {
			}
			rc = f[i].rc;
			if (rc == 0) {
				ok += mem->state == NVX_NEXUS_IN_SYNC;
				continue;
			}
			if (!member_fault(rc) || p->count == 1) {
				ret = ret ? ret : rc;
				continue;
			}
			if (mem->state == NVX_NEXUS_IN_SYNC) {
				failed |= 1u << k;
				err = err ? err : rc;
			} else {
				rebuild_failed(n, pg, mem);
				mem->all_degraded = true;
			}
		}
		if (failed) {
			int rc = err;

			if (ok) {
				/* Before the commit, so that its header records the full rebuild. */
				for (uint32_t k = 0; k < p->count; k++) {
					if (failed & (1u << k)) {
						p->mem[k].all_degraded = true;
					}
				}
				rc = commit_pg(n, pg, failed, 0);
				if (rc) {
					for (uint32_t k = 0; k < p->count; k++) {
						if ((failed & (1u << k)) && p->mem[k].state == NVX_NEXUS_IN_SYNC) {
							p->mem[k].all_degraded = false;
						}
					}
				}
			}
			if (rc) {
				return rc;
			}
		}
	}
	if (ret) {
		return ret;
	}
	if ((ret = settle(n))) {
		return ret;
	}
	return nseen ? 0 : -ENODEV;
}

static int
nvx_nexus_flush_impl(struct nvx_nexus *n)
{
	int rc;

	if (!n) {
		return -EINVAL;
	}
	if ((rc = io_check(n))) {
		return rc;
	}
	return do_flush(n);
}

/* ---------------------------------------------------------------- rebuild */
static bool
all_zero(const uint8_t *b, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		if (b[i]) {
			return false;
		}
	}
	return true;
}

/*
 * Before a member joins the in-sync set it gets the current bitmaps: it missed the
 * metadata writes made while it was OUT, and once in sync it may be the one that a new
 * Nexus reads them from.
 */
static int
meta_copy_to(struct nvx_nexus *n, const struct nx_member *mem)
{
	const struct nvx_nexus_target *t = &mem->m.target;

	if (!n->persist) {
		return 0;
	}
	for (uint32_t slot = 0; slot < NSLOT; slot++) {
		if (slot > 0 && !n->track[slot - 1].used) {
			continue;
		}
		for (uint64_t b = 0; b < n->nblk; b++) {
			int rc;

			if (!bm_nonzero(n, slot, b)) {
				continue;
			}
			bm_build(n, slot, b, n->mbuf);
			rc = tgt_rc(n, t, t->write ? t->write(t->ctx, bm_lba(slot, b), 1, n->mbuf, 0) : -ENOTSUP);
			n->st.meta_writes++;
			if (rc) {
				return rc;
			}
		}
	}
	return 0;
}

/*
 * Rebuild runs beside client I/O and beside other rebuilds (Phase 3.2). The step counts as
 * a write in flight for its whole copy phase, so a membership change (add, remove, grow:
 * exclusive operations) waits for it and the member arrays stay put; each grain is copied
 * under a write lock on its own range, so a client write to it runs wholly before or after
 * the copy and is never overwritten by older data. Only the rare parts take the volume's
 * exclusive lock: expanding a whole-member rebuild's bitmap, and the completion.
 */

/* Collect up to `budget` degraded grains of the member in `pg` (no I/O, no yield). */
static uint32_t
rebuild_pick(struct nvx_nexus *n, uint32_t pg, const struct nx_track *t, uint64_t *g_out, uint32_t budget)
{
	uint32_t c = 0;

	for (uint64_t s = 0; s < n->nseg && c < budget; s++) {
		if (!t->seg[s] || seg_pg(n, s) != pg) {
			continue;
		}
		for (uint32_t b = 0; b < SEG_GRAINS && c < budget; b++) {
			if (t->seg[s][b >> 3] & (1u << (b & 7))) {
				g_out[c++] = (uint64_t)s * SEG_GRAINS + b;
			}
		}
	}
	return c;
}

static bool
grain_degraded(const struct nx_track *t, uint64_t g)
{
	uint64_t s = g / SEG_GRAINS;
	uint32_t b = (uint32_t)(g % SEG_GRAINS);

	return t->seg[s] && (t->seg[s][b >> 3] & (1u << (b & 7)));
}

/* Copy one grain to the rebuilding member under its range lock. 1: copied, 0: skipped
 * (no longer degraded, or the member stopped rebuilding), < 0: error. */
static int
rebuild_grain(struct nvx_nexus *n, uint32_t pg, uint32_t id, uint64_t g, uint64_t tg, uint8_t *buf, uint8_t *cur,
	      uint64_t *written)
{
	uint64_t lba = g * NVX_NEXUS_GRAIN_BLOCKS;
	uint32_t cnt = NVX_NEXUS_GRAIN_BLOCKS;
	struct nx_range r = { .lba = lba, .end = lba + cnt };
	struct nx_member *mem;
	struct nx_track *t;
	int rc = 1;

	if (g >= tg) {
		return 1;       /* past the end (the volume shrank its tail grain): just clear */
	}
	if (n->size_blocks - lba < cnt) {
		cnt = (uint32_t)(n->size_blocks - lba);
		r.end = lba + cnt;
	}
	if ((rc = rng_take(n, &r, 1))) {
		return rc;
	}
	mem = find_member(n, pg, id, NULL);
	t = track_find(n, id);
	if (!mem || !t || mem->state != NVX_NEXUS_REBUILDING || !grain_degraded(t, g)) {
		rng_drop(n, &r, 1);
		return 0;
	}
	rc = read_chunk(n, pg, lba, cnt, buf, false);
	if (!rc) {
		bool skip = mem->fresh && all_zero(buf, (size_t)cnt * NVX_BLOCK_SIZE);

		if (skip && mem->check_zero) {
			/* Counted first: tests match every read of a rebuilding member. */
			n->st.rebuild_zero_checks++;
			if ((rc = m_read(n, mem, lba, cnt, cur))) {
				rebuild_failed(n, pg, mem);
			}
			skip = all_zero(cur, (size_t)cnt * NVX_BLOCK_SIZE);
		}
		if (rc) {
			/* member failed */
		} else if (skip) {
			n->st.rebuild_zero_skips++;
		} else if ((rc = m_write(n, mem, lba, cnt, buf, 0))) {
			rebuild_failed(n, pg, mem);
		} else {
			*written += (uint64_t)cnt * NVX_BLOCK_SIZE;
		}
	}
	rng_drop(n, &r, 1);
	return rc ? rc : 1;
}

/* The member holds every grain: make it durable and commit it into the in-sync set. */
static int
rebuild_finish(struct nvx_nexus *n, uint32_t pg, uint32_t id)
{
	uint32_t k;
	struct nx_member *mem;
	int rc = 0;

	excl_begin(n);
	mem = find_member(n, pg, id, &k);
	if (mem && mem->state == NVX_NEXUS_REBUILDING && !mem->degraded && !mem->all_degraded) {
		/* Copied data (and the bitmaps) must be durable on the member before it serves reads. */
		if ((rc = meta_copy_to(n, mem)) ||
		    (mem->m.target.flush && (rc = tgt_rc(n, &mem->m.target, mem->m.target.flush(mem->m.target.ctx))))) {
			rebuild_failed(n, pg, mem);
			mem->all_degraded = true;
		} else {
			rc = commit_pg(n, pg, 0, 1u << k);
			if (!rc && n->persist) {
				n->bad |= hdr_put(n, 0);
			}
		}
	}
	if (!rc) {
		rc = settle(n);
	}
	excl_end(n);
	return rc;
}

static uint64_t
rebuild_left(struct nvx_nexus *n, uint32_t pg, uint32_t id)
{
	struct nx_member *mem = find_member(n, pg, id, NULL);

	if (!mem || mem->state == NVX_NEXUS_IN_SYNC) {
		return 0;
	}
	return mem->degraded + (mem->all_degraded ? 1 : 0);
}

/* At most RB_BATCH grains per pass: max_grains may mean "all" (UINT32_MAX). */
#define RB_BATCH 1024u

/* One pass: pick up to `want` degraded grains of the member, copy each under its range
 * lock, flush the member, then clear the copied bits. *picked: grains picked. */
static int
rebuild_batch(struct nvx_nexus *n, uint32_t pg, uint32_t id, uint64_t *g, uint32_t want, uint8_t *buf,
	      uint8_t *cur, uint64_t *written, uint32_t *picked)
{
	struct nx_member *mem;
	struct nx_track *t;
	uint64_t tg;
	uint32_t ng = 0, ndone = 0;
	bool fresh_check;
	int rc = 0;

	/* 2. Copy: a write in flight, so the member arrays and bitmaps stay where they are. */
	wr_enter(n);
	ctl_lock(n);
	mem = find_member(n, pg, id, NULL);
	t = track_find(n, id);
	if (mem && t && mem->state == NVX_NEXUS_REBUILDING && mem->degraded) {
		ng = rebuild_pick(n, pg, t, g, want);
	}
	tg = total_grains(n);
	ctl_unlock(n);
	for (uint32_t i = 0; i < ng; i++) {
		int c = rebuild_grain(n, pg, id, g[i], tg, buf, cur, written);

		if (c < 0) {
			rc = c;
			break;
		}
		if (c > 0) {
			g[ndone++] = g[i];
		}
	}
	/* 3. A crash of the member before this flush loses the copies: only now do they count. */
	mem = find_member(n, pg, id, NULL);
	fresh_check = !rc && ndone && mem && mem->state == NVX_NEXUS_REBUILDING;
	if (fresh_check && mem->m.target.flush &&
	    (rc = tgt_rc(n, &mem->m.target, mem->m.target.flush(mem->m.target.ctx)))) {
		mem = find_member(n, pg, id, NULL);
		if (mem && mem->state == NVX_NEXUS_REBUILDING) {
			rebuild_failed(n, pg, mem);
		}
		fresh_check = false;
	}
	ctl_lock(n);
	mem = find_member(n, pg, id, NULL);
	t = track_find(n, id);
	/* A member that failed meanwhile keeps every bit: nothing it holds is trusted. */
	if (fresh_check && mem && t && mem->state == NVX_NEXUS_REBUILDING) {
		for (uint32_t i = 0; i < ndone; i++) {
			uint64_t s = g[i] / SEG_GRAINS;
			uint32_t b = (uint32_t)(g[i] % SEG_GRAINS);

			if (!grain_degraded(t, g[i])) {
				continue;
			}
			t->seg[s][b >> 3] &= (uint8_t)~(1u << (b & 7));
			seg_dirty(n, track_slot(n, t), s);
			mem->degraded--;
			n->st.rebuild_grains++;
			if (seg_empty(t->seg[s])) {
				track_free_seg(n, t, s);
			}
		}
	}
	ctl_unlock(n);
	wr_exit(n);
	*picked = ng;
	return rc;
}

int
nvx_nexus_rebuild(struct nvx_nexus *n, uint32_t pg, uint32_t id, uint32_t max_grains, uint64_t *left)
{
	return nvx_nexus_rebuild_ex(n, pg, id, max_grains, left, NULL);
}

int
nvx_nexus_rebuild_ex(struct nvx_nexus *n, uint32_t pg, uint32_t id, uint32_t max_grains, uint64_t *left,
		     uint64_t *written_bytes)
{
	uint64_t written = 0;
	struct nx_member *mem;
	uint8_t *buf = NULL, *cur = NULL;
	uint64_t *g = NULL;
	uint32_t batch, ng;
	int rc = 0;

	if (left) {
		*left = 0;
	}
	if (!n) {
		return -EINVAL;
	}
	if ((rc = io_check(n))) {
		return rc;
	}
	mem = find_member(n, pg, id, NULL);
	if (!mem) {
		return -ENOENT;
	}
	if (mem->state != NVX_NEXUS_REBUILDING) {
		return -EINVAL;
	}
	if (!track_find(n, id)) {
		return -ENOENT;
	}
	/* 1. A whole-member rebuild first turns "all degraded" into bits (exclusive, once). */
	if (mem->all_degraded) {
		excl_begin(n);
		mem = find_member(n, pg, id, NULL);
		if (mem && mem->state == NVX_NEXUS_REBUILDING && mem->all_degraded) {
			rc = expand_all(n, pg, mem);
		}
		excl_end(n);
		if (rc) {
			goto out;
		}
	}
	if (max_grains == 0) {
		goto finish;
	}
	batch = max_grains < RB_BATCH ? max_grains : RB_BATCH;
	if (!(buf = malloc((size_t)NVX_NEXUS_GRAIN_BLOCKS * NVX_BLOCK_SIZE)) ||
	    !(cur = malloc((size_t)NVX_NEXUS_GRAIN_BLOCKS * NVX_BLOCK_SIZE)) ||
	    !(g = malloc((size_t)batch * sizeof(*g)))) {
		rc = -ENOMEM;
		goto out;
	}
	/* max_grains may be "all" (UINT32_MAX): work in bounded batches. */
	for (uint32_t budget = max_grains; budget && !rc;) {
		uint32_t want = budget < batch ? budget : batch;

		ng = 0;
		rc = rebuild_batch(n, pg, id, g, want, buf, cur, &written, &ng);
		budget -= want;
		if (ng < want) {
			break;  /* nothing more to copy now */
		}
	}
	if (rc) {
		goto out;
	}
finish:
	/* 4. Done: commit it into the in-sync set (exclusive). */
	mem = find_member(n, pg, id, NULL);
	if (mem && mem->state == NVX_NEXUS_REBUILDING && !mem->degraded && !mem->all_degraded) {
		rc = rebuild_finish(n, pg, id);
	} else if (n->bad) {
		ctl_lock(n);
		rc = settle(n);
		ctl_unlock(n);
	}
out:
	free(cur);
	free(buf);
	free(g);
	if (left) {
		*left = rebuild_left(n, pg, id);
	}
	if (written_bytes) {
		*written_bytes = written;
	}
	n->st.rebuild_bytes += written;
	return rc;
}

/* ---------------------------------------------------------------- housekeeping */
static int
nvx_nexus_tick_impl(struct nvx_nexus *n, uint64_t now_ms)
{
	bool any = false, hdr = false;
	int rc;

	if (!n) {
		return -EINVAL;
	}
	n->now_ms = now_ms;
	if (!n->persist || !n->started || n->fenced) {
		return 0;
	}
	for (uint64_t b = 0; b < n->nblk && !any; b++) {
		any = n->ihas[b] && !n->ihold[b] && now_ms >= n->itime[b] + NVX_NEXUS_INTENT_IDLE_MS;
	}
	if (!any) {
		return 0;
	}
	/* 1. Degraded bits of every grain about to lose its intent bit. */
	for (uint32_t i = 0; i < NVX_NEXUS_MAX_TRACKED; i++) {
		if (n->track[i].used && (rc = slot_sync(n, 1 + i, 0))) {
			return rc;
		}
	}
	/* 2. Every member holds the data and those bits durably. */
	if ((rc = do_flush(n))) {
		return rc;
	}
	for (uint32_t pg = 0; pg < n->pg_count; pg++) {
		for (uint32_t k = 0; k < n->pgs[pg].count; k++) {
			hdr |= n->pgs[pg].mem[k].exp_pending;
			n->pgs[pg].mem[k].exp_pending = false;
		}
	}
	if (hdr) {
		/* Expanded bitmaps are durable: the header may stop saying "every grain". */
		n->bad |= hdr_put(n, 0);
	}
	/* 3. Clear the idle blocks (a lost clear only costs a re-sync after a crash). */
	for (uint64_t b = 0; b < n->nblk; b++) {
		/* A write still in flight there keeps its bits (it may have waited long). */
		if (!n->ihas[b] || n->ihold[b] || now_ms < n->itime[b] + NVX_NEXUS_INTENT_IDLE_MS) {
			continue;
		}
		for (uint32_t j = 0; j < BM_SEGS; j++) {
			uint64_t s = b * BM_SEGS + j;

			if (s < n->nseg && n->iseg[s]) {
				free(n->iseg[s]);
				n->iseg[s] = NULL;
			}
		}
		n->ihas[b] = 0;
		seg_dirty(n, 0, b * BM_SEGS);
		n->st.intent_clears++;
	}
	return slot_sync(n, 0, 0);
}

/* ---------------------------------------------------------------- start / recovery */
static uint64_t
new_meta_id(const struct nvx_nexus *n)
{
	uint64_t id = 0;
	struct timespec ts;

	if (getrandom(&id, sizeof(id), 0) != (ssize_t)sizeof(id) || id == 0) {
		clock_gettime(CLOCK_REALTIME, &ts);
		id = mix64((uint64_t)ts.tv_sec * 1000000007ull ^ (uint64_t)ts.tv_nsec ^ (uintptr_t)n) | 1;
	}
	return id;
}

/*
 * Merge one bitmap block read from a member: OR its bits into slot's segments.
 * Returns 1 for a torn block (its whole range is set), 0 otherwise, -ENOMEM.
 */
static int
bm_merge(struct nvx_nexus *n, uint32_t slot, uint64_t b, uint32_t inc, const meta_blk_t *mb)
{
	uint8_t **segs = slot_segs(n, slot);
	meta_blk_t c;
	bool torn;

	if (mb->magic != BLK_MAGIC) {
		return 0;                      /* never written */
	}
	memcpy(&c, mb, sizeof(c));
	c.crc = 0;
	torn = crc32c(&c, sizeof(c)) != mb->crc;
	if (!torn && (mb->version != META_VERSION || mb->slot != slot || mb->meta_id != n->meta_id ||
		      mb->inc != inc || mb->index != b)) {
		return 0;                      /* another volume, slot holder or generation */
	}
	for (uint32_t j = 0; j < BM_SEGS; j++) {
		uint64_t s = b * BM_SEGS + j;

		if (s >= n->nseg) {
			break;
		}
		if (!torn && all_zero(mb->bits + j * SEG_BYTES, SEG_BYTES)) {
			continue;
		}
		if (!segs[s] && !(segs[s] = calloc(1, SEG_BYTES))) {
			return -ENOMEM;
		}
		for (uint32_t i = 0; i < SEG_BYTES; i++) {
			segs[s][i] |= torn ? 0xff : mb->bits[j * SEG_BYTES + i];
		}
	}
	return torn ? 1 : 0;
}

static bool
grain_set(uint8_t *const *segs, uint64_t g)
{
	const uint8_t *s = segs[g / SEG_GRAINS];
	uint32_t bit = (uint32_t)(g % SEG_GRAINS);

	return s && (s[bit >> 3] & (1u << (bit & 7)));
}

static int
start_new(struct nvx_nexus *n, struct nvx_nexus_recovery *rs)
{
	n->meta_id = new_meta_id(n);
	n->seq = 0;
	n->intent_inc = 1;
	if (hdr_put(n, 0)) {
		return -EIO;
	}
	rs->header_seq = 0;
	n->started = true;
	return 0;
}

/* Read the newest valid header copy from the members. */
static int
load_header(struct nvx_nexus *n, meta_hdr_t *best)
{
	struct dmem d[NVX_NEXUS_MAX_TRACKED];
	uint32_t c = dm_collect(n, d);
	bool found = false;

	for (uint32_t i = 0; i < c; i++) {
		for (uint64_t copy = 0; copy < 2; copy++) {
			int rc = tgt_rc(n, d[i].t, d[i].t->read ? d[i].t->read(d[i].t->ctx, copy, 1, n->mbuf) : -ENOTSUP);

			if (rc) {
				if (d[i].insync) {
					n->bad |= 1u << d[i].ti;
				}
				break;
			}
			if (hdr_valid(n->mbuf, n->uuid) && (!found || ((meta_hdr_t *)n->mbuf)->seq > best->seq)) {
				memcpy(best, n->mbuf, sizeof(*best));
				found = true;
			}
		}
	}
	return found ? 0 : -EUCLEAN;
}

/* Re-create the tracks in the header's slots, so every id keeps its slot and incarnation. */
static int
restore_tracks(struct nvx_nexus *n, const meta_hdr_t *h, bool *recorded)
{
	uint32_t ids[NVX_NEXUS_MAX_PGS * NVX_NEXUS_MAX_MEMBERS];
	uint32_t nid = 0;

	for (uint32_t i = 0; i < NVX_NEXUS_MAX_TRACKED; i++) {
		if (n->track[i].used) {
			ids[nid++] = n->track[i].id;
		}
		track_release(n, &n->track[i]);
		n->slot_inc[i] = h->slot[i].inc;
		recorded[i] = false;
	}
	for (uint32_t i = 0; i < NVX_NEXUS_MAX_TRACKED; i++) {
		if (h->slot[i].used && is_member(n, h->slot[i].id)) {
			int rc = track_assign(n, i, h->slot[i].id);

			if (rc) {
				return rc;
			}
			recorded[i] = true;
		}
	}
	for (uint32_t j = 0; j < nid; j++) {
		int rc = track_ensure(n, ids[j]);

		if (rc) {
			return rc;
		}
	}
	return 0;
}

static int
nvx_nexus_start_impl(struct nvx_nexus *n, const struct nvx_nexus_pg_in_sync *in_sync, struct nvx_nexus_recovery *rs)
{
	struct nvx_nexus_recovery r = { 0 };
	struct dmem d[NVX_NEXUS_MAX_TRACKED];
	bool recorded[NVX_NEXUS_MAX_TRACKED];
	meta_hdr_t *h = NULL;
	uint8_t *buf = NULL;
	uint64_t ej0 = n ? n->st.ejections : 0, tg;
	uint32_t c, readers = 0;
	int rc = 0;

	if (!n || !n->persist || n->started) {
		return -EINVAL;
	}
	if (n->fenced) {
		return -ESTALE;
	}
	for (uint32_t pg = 0; pg < n->pg_count; pg++) {
		if (n->pgs[pg].count == 0) {
			return -ENODEV;
		}
	}
	/* Spec 10.1: hold every member before reading or writing any of them. */
	if (pr_take_all(n) == -ESTALE) {
		return -ESTALE;
	}
	if (!in_sync) {
		rc = start_new(n, &r);
		goto out;
	}
	/* The control plane's in-sync sets; every other member is OUT. */
	for (uint32_t pg = 0; pg < n->pg_count; pg++) {
		const struct nvx_nexus_pg_in_sync *is = &in_sync[pg];

		if (is->count == 0 || is->count > NVX_NEXUS_MAX_MEMBERS) {
			return -EINVAL;
		}
		for (uint32_t j = 0; j < is->count; j++) {
			if (!find_member(n, pg, is->ids[j], NULL)) {
				return -EINVAL;
			}
		}
	}
	for (uint32_t pg = 0; pg < n->pg_count; pg++) {
		struct nx_pg *p = &n->pgs[pg];

		for (uint32_t k = 0; k < p->count; k++) {
			bool in = false;

			for (uint32_t j = 0; j < in_sync[pg].count; j++) {
				in |= in_sync[pg].ids[j] == p->mem[k].m.id;
			}
			p->mem[k].state = in ? NVX_NEXUS_IN_SYNC : NVX_NEXUS_OUT;
			p->mem[k].fresh = false; /* in-flight writes may have reached it */
			p->mem[k].all_degraded = false;
			p->mem[k].exp_pending = false;
		}
	}
	h = malloc(sizeof(*h));
	buf = malloc((size_t)NVX_NEXUS_GRAIN_BLOCKS * NVX_BLOCK_SIZE);
	if (!h || !buf) {
		rc = -ENOMEM;
		goto out;
	}
	if ((rc = load_header(n, h))) {
		goto out;
	}
	r.header_seq = h->seq;
	n->meta_id = h->meta_id;
	n->seq = h->seq;
	n->intent_inc = h->intent_inc;
	if ((rc = restore_tracks(n, h, recorded))) {
		goto out;
	}
	/* OUT members: "every grain" from the header; no slot recorded means no knowledge. */
	for (uint32_t pg = 0; pg < n->pg_count; pg++) {
		struct nx_pg *p = &n->pgs[pg];

		for (uint32_t k = 0; k < p->count; k++) {
			struct nx_member *mem = &p->mem[k];
			int ti = track_index(n, mem->m.id);
			bool all;

			if (mem->state != NVX_NEXUS_OUT) {
				continue;
			}
			if (ti < 0 || !recorded[ti]) {
				all = true;
			} else if (h->pg_count == n->pg_count) {
				/*
				 * Not a member of this PG when the header was written (an add that
				 * the crash cut short): its bitmap says nothing about the PG.
				 */
				all = (h->slot[ti].all_deg[pg >> 3] & (1u << (pg & 7))) ||
				      !(h->slot[ti].in_pg[pg >> 3] & (1u << (pg & 7)));
			} else {
				/* PG numbering changed since (grow): any PG in "all" counts for all. */
				bool member = false;

				all = false;
				for (uint32_t q = 0; q < NVX_NEXUS_MAX_PGS / 8; q++) {
					all |= h->slot[ti].all_deg[q] != 0;
					member |= h->slot[ti].in_pg[q] != 0;
				}
				all |= !member;
			}
			mem->all_degraded = all;
		}
	}
	/* Bitmaps: the union over every member that is in sync somewhere. */
	c = dm_collect(n, d);
	for (uint32_t i = 0; i < c; i++) {
		const struct nvx_nexus_target *t = d[i].t;
		bool fail = false;

		if (!d[i].insync || (n->bad & (1u << d[i].ti))) {
			continue;
		}
		for (uint32_t slot = 0; slot < NSLOT && !fail; slot++) {
			uint32_t inc = slot == 0 ? n->intent_inc : n->slot_inc[slot - 1];

			if (slot > 0 && !recorded[slot - 1]) {
				continue;
			}
			for (uint64_t b = 0; b < n->nblk; b++) {
				int m;

				if (!t->read || tgt_rc(n, t, t->read(t->ctx, bm_lba(slot, b), 1, n->mbuf))) {
					fail = true;
					break;
				}
				m = bm_merge(n, slot, b, inc, n->mbuf);
				if (m < 0) {
					rc = m;
					goto out;
				}
				r.torn_blocks += (uint64_t)m;
			}
		}
		if (fail) {
			n->bad |= 1u << d[i].ti;
		} else {
			readers++;
		}
	}
	if (!readers) {
		rc = -EIO;
		goto out;
	}
	if ((rc = settle(n))) {
		goto out;
	}
	/* Every intent grain may differ between members: OUT members miss it, in-sync ones re-sync. */
	tg = total_grains(n);
	for (uint64_t g = 0; g < tg; g++) {
		uint64_t lba = g * NVX_NEXUS_GRAIN_BLOCKS;
		uint32_t cnt = NVX_NEXUS_GRAIN_BLOCKS;
		uint32_t pg;
		struct nx_pg *p;
		uint32_t failed = 0;

		if (!n->iseg[g / SEG_GRAINS]) {
			g += SEG_GRAINS - 1 - g % SEG_GRAINS;
			continue;
		}
		if (!grain_set(n->iseg, g)) {
			continue;
		}
		if (n->size_blocks - lba < cnt) {
			cnt = (uint32_t)(n->size_blocks - lba);
		}
		r.intent_grains++;
		pg = seg_pg(n, g / SEG_GRAINS);
		p = &n->pgs[pg];
		mark_out_members(n, p, lba, cnt);
		if (in_sync_count(p) < 2) {
			continue;
		}
		if ((rc = read_chunk(n, pg, lba, cnt, buf, false))) {
			goto out;
		}
		for (uint32_t k = 0; k < p->count; k++) {
			if (p->mem[k].state == NVX_NEXUS_IN_SYNC && m_write(n, &p->mem[k], lba, cnt, buf, 0)) {
				failed |= 1u << k;
			}
		}
		if (failed) {
			if (in_sync_count(p) == (uint32_t)__builtin_popcount(failed)) {
				rc = -EIO;
				goto out;
			}
			if ((rc = commit_pg(n, pg, failed, 0))) {
				goto out;
			}
			mark_out_members(n, p, lba, cnt);
		}
		r.resync_grains++;
	}
	recount(n);
	/*
	 * Make the result durable: degraded bitmaps (every nonzero block, so all members agree),
	 * a flush, then a header with a new intent incarnation, which clears every intent bit.
	 */
	for (uint32_t i = 0; i < NVX_NEXUS_MAX_TRACKED; i++) {
		if (!n->track[i].used) {
			continue;
		}
		for (uint64_t b = 0; b < n->nblk; b++) {
			if (bm_nonzero(n, 1 + i, b)) {
				n->track[i].dirty[b] = 1;
			}
		}
	}
	n->started = true;
	for (uint32_t i = 0; i < NVX_NEXUS_MAX_TRACKED; i++) {
		if (n->track[i].used && (rc = slot_sync(n, 1 + i, 0))) {
			goto out;
		}
	}
	if ((rc = settle(n)) || (rc = do_flush(n))) {
		goto out;
	}
	for (uint64_t s = 0; s < n->nseg; s++) {
		free(n->iseg[s]);
		n->iseg[s] = NULL;
	}
	memset(n->ihas, 0, n->nblk);
	memset(n->idirty, 0, n->nblk);
	n->idirty_n = 0;
	n->intent_inc++;
	n->bad |= hdr_put(n, 0);
	rc = settle(n);
out:
	if (n->fenced) {	/* a member is held by a newer Nexus */
		rc = -ESTALE;
	}
	if (rc && in_sync) {
		n->started = false;
	}
	r.ejected = (uint32_t)(n->st.ejections - ej0);
	for (uint32_t pg = 0; pg < n->pg_count && !rc; pg++) {
		for (uint32_t k = 0; k < n->pgs[pg].count; k++) {
			r.degraded_grains += n->pgs[pg].mem[k].degraded;
		}
	}
	if (rs) {
		*rs = r;
	}
	free(h);
	free(buf);
	return rc;
}

/* ---------------------------------------------------------------- introspection */
uint32_t
nvx_nexus_get_pg_count(const struct nvx_nexus *n)
{
	return n->pg_count;
}

int
nvx_nexus_get_members(const struct nvx_nexus *n, uint32_t pg, struct nvx_nexus_member_info *out, uint32_t max)
{
	const struct nx_pg *p;

	if (!n || pg >= n->pg_count) {
		return -EINVAL;
	}
	p = &n->pgs[pg];
	for (uint32_t k = 0; k < p->count && k < max; k++) {
		out[k] = (struct nvx_nexus_member_info){
			.id = p->mem[k].m.id,
			.local = p->mem[k].m.local,
			.state = p->mem[k].state,
			.degraded_grains = p->mem[k].degraded,
		};
		if (p->mem[k].all_degraded) {
			/* Not expanded yet: count the PG's grains. */
			uint64_t total = total_grains(n);

			out[k].degraded_grains = 0;
			for (uint64_t s = 0; s < n->nseg; s++) {
				if (seg_pg(n, s) == pg) {
					uint64_t first = s * SEG_GRAINS;

					out[k].degraded_grains += total - first < SEG_GRAINS ? total - first : SEG_GRAINS;
				}
			}
		}
	}
	return (int)p->count;
}

bool
nvx_nexus_is_fenced(const struct nvx_nexus *n)
{
	return n->fenced;
}

/*
 * Online grow (spec 4.4). Jump hash moves some existing segments into the new PGs, so a
 * new PG cannot simply copy PG 0's member states: a member that is OUT or REBUILDING in
 * any PG is OUT (or REBUILDING) in every new PG, and the new PGs' in-sync sets are
 * committed before the new size is published.
 */
/* Every PG has the same member ids (Phase 2 layout): only then may PGs be added. */
static bool
pgs_uniform(struct nvx_nexus *n)
{
	for (uint32_t pg = 1; pg < n->pg_count; pg++) {
		const struct nx_pg *p = &n->pgs[pg];

		if (p->count != n->pgs[0].count) {
			return false;
		}
		for (uint32_t k = 0; k < p->count; k++) {
			if (!find_member(n, 0, p->mem[k].m.id, NULL)) {
				return false;
			}
		}
	}
	return true;
}

static int
nvx_nexus_grow_impl(struct nvx_nexus *n, uint64_t size_blocks, uint32_t want_pgs)
{
	uint32_t pgs;
	uint64_t nseg;
	int rc;

	if (!n || size_blocks < n->size_blocks || want_pgs > NVX_NEXUS_MAX_PGS) {
		return -EINVAL;
	}
	if (n->fenced) {
		return -ESTALE;
	}
	if (n->persist && size_blocks > NVX_NEXUS_MAX_PERSIST_BLOCKS) {
		return -EFBIG;
	}
	pgs = want_pgs ? want_pgs : pg_count_from_blocks(size_blocks);
	if (pgs < n->pg_count) {
		pgs = n->pg_count; /* the PG count is never reduced */
	}
	if (pgs > n->pg_count && n->pgs[0].count == 0) {
		return -ENODEV;
	}
	/*
	 * New PGs take over about 1/n of the existing segments (Jump Hash) and get PG 0's
	 * members: correct only if every PG has those members. With per-PG member sets
	 * (striped volumes, replacements) moved segments would be read from nodes that never
	 * stored them, so the caller must keep the count (or move the data first).
	 */
	if (pgs > n->pg_count && !pgs_uniform(n)) {
		return -EINVAL;
	}
	nseg = nseg_for(size_blocks);
	if (nseg > n->nseg) {
		uint64_t nblk = nblk_for(nseg);

		if (n->persist && (rc = alloc_intent(n, nseg, nblk))) {
			return rc;
		}
		for (uint32_t i = 0; i < NVX_NEXUS_MAX_TRACKED; i++) {
			struct nx_track *t = &n->track[i];
			uint8_t **seg;

			if (!t->used) {
				continue;
			}
			seg = realloc(t->seg, nseg * sizeof(*seg));
			if (!seg) {
				return -ENOMEM;
			}
			memset(seg + n->nseg, 0, (nseg - n->nseg) * sizeof(*seg));
			t->seg = seg;
			if (n->persist) {
				uint8_t *dirty = realloc(t->dirty, nblk);

				if (!dirty) {
					return -ENOMEM;
				}
				memset(dirty + n->nblk, 0, nblk - n->nblk);
				t->dirty = dirty;
			}
		}
		n->nseg = nseg;
		if (n->persist) {
			n->nblk = nblk;
		}
	}
	for (uint32_t pg = n->pg_count; pg < pgs; pg++) {
		struct nx_pg *p = &n->pgs[pg];

		*p = n->pgs[0];
		for (uint32_t k = 0; k < p->count; k++) {
			struct nx_member *mem = &p->mem[k];

			mem->degraded = 0;
			for (uint32_t q = 0; q < n->pg_count; q++) {
				struct nx_member *o = find_member(n, q, mem->m.id, NULL);

				if (!o || o->state == NVX_NEXUS_IN_SYNC) {
					continue;
				}
				if (o->state == NVX_NEXUS_OUT || mem->state == NVX_NEXUS_IN_SYNC) {
					mem->state = o->state;
				}
				mem->fresh = mem->fresh && o->fresh;
				mem->all_degraded |= o->all_degraded;
				mem->exp_pending |= o->exp_pending;
			}
		}
		if (in_sync_count(p) == 0) {
			memset(&n->pgs[n->pg_count], 0, (size_t)(pg + 1 - n->pg_count) * sizeof(*p));
			return -EBUSY;
		}
	}
	for (uint32_t pg = n->pg_count; pg < pgs; pg++) {
		if (n->commit) {
			rc = commit_pg(n, pg, 0, 0);
			if (rc) {
				return rc;
			}
		}
	}
	/* Members first: a router on another thread sees the new count only after them. */
	__atomic_store_n(&n->pg_count, pgs, __ATOMIC_RELEASE);
	__atomic_store_n(&n->size_blocks, size_blocks, __ATOMIC_RELEASE);
	recount(n);
	if (n->persist && n->started) {
		n->bad |= hdr_put(n, 0);
		return settle(n);
	}
	return 0;
}

uint64_t
nvx_nexus_get_size_blocks(const struct nvx_nexus *n)
{
	return n->size_blocks;
}

bool
nvx_nexus_is_encrypted(const struct nvx_nexus *n)
{
	return n && n->encrypted;
}

bool
nvx_nexus_is_read_only(const struct nvx_nexus *n)
{
	return n->read_only;
}

const uint8_t *
nvx_nexus_get_uuid(const struct nvx_nexus *n)
{
	return n->uuid;
}

const uint8_t *
nvx_nexus_get_layout_uuid(const struct nvx_nexus *n)
{
	return n->layout;
}

void
nvx_nexus_get_stats(const struct nvx_nexus *n, struct nvx_nexus_stats *st)
{
	*st = n->st;
}

/* ---------------------------------------------------------------- locked entry points */

int
nvx_nexus_flush(struct nvx_nexus *n)
{
	int rc;

	if (!n) {
		return -EINVAL;
	}
	ctl_lock(n);
	rc = nvx_nexus_flush_impl(n);
	ctl_unlock(n);
	return rc;
}

int
nvx_nexus_tick(struct nvx_nexus *n, uint64_t now_ms)
{
	int rc;

	if (!n) {
		return -EINVAL;
	}
	ctl_lock(n);
	rc = nvx_nexus_tick_impl(n, now_ms);
	ctl_unlock(n);
	return rc;
}

int
nvx_nexus_rejoin(struct nvx_nexus *n, uint32_t pg, uint32_t id)
{
	int rc;

	if (!n) {
		return -EINVAL;
	}
	excl_begin(n);
	rc = nvx_nexus_rejoin_impl(n, pg, id);
	excl_end(n);
	return rc;
}

int
nvx_nexus_rejoin_full(struct nvx_nexus *n, uint32_t pg, uint32_t id)
{
	int rc;

	if (!n) {
		return -EINVAL;
	}
	excl_begin(n);
	rc = nvx_nexus_rejoin_full_impl(n, pg, id);
	excl_end(n);
	return rc;
}

int
nvx_nexus_add_member(struct nvx_nexus *n, uint32_t pg, const struct nvx_nexus_member *m)
{
	int rc;

	if (!n) {
		return -EINVAL;
	}
	excl_begin(n);
	rc = nvx_nexus_add_member_impl(n, pg, m);
	excl_end(n);
	return rc;
}

int
nvx_nexus_eject_member(struct nvx_nexus *n, uint32_t pg, uint32_t id)
{
	int rc;

	if (!n) {
		return -EINVAL;
	}
	excl_begin(n);
	rc = nvx_nexus_eject_member_impl(n, pg, id);
	excl_end(n);
	return rc;
}

int
nvx_nexus_remove_member(struct nvx_nexus *n, uint32_t pg, uint32_t id)
{
	int rc;

	if (!n) {
		return -EINVAL;
	}
	excl_begin(n);
	rc = nvx_nexus_remove_member_impl(n, pg, id);
	excl_end(n);
	return rc;
}

int
nvx_nexus_retire_member(struct nvx_nexus *n, uint32_t pg, uint32_t id, uint32_t keep)
{
	int rc;

	if (!n) {
		return -EINVAL;
	}
	excl_begin(n);
	rc = nvx_nexus_retire_member_impl(n, pg, id, keep);
	excl_end(n);
	return rc;
}

int
nvx_nexus_grow_pgs(struct nvx_nexus *n, uint64_t size_blocks, uint32_t pg_count)
{
	int rc;

	if (!n) {
		return -EINVAL;
	}
	excl_begin(n);
	rc = nvx_nexus_grow_impl(n, size_blocks, pg_count);
	excl_end(n);
	return rc;
}

int
nvx_nexus_grow(struct nvx_nexus *n, uint64_t size_blocks)
{
	return nvx_nexus_grow_pgs(n, size_blocks, 0);
}

int
nvx_nexus_start(struct nvx_nexus *n, const struct nvx_nexus_pg_in_sync *in_sync, struct nvx_nexus_recovery *rs)
{
	int rc;

	if (!n) {
		return -EINVAL;
	}
	excl_begin(n);
	rc = nvx_nexus_start_impl(n, in_sync, rs);
	excl_end(n);
	return rc;
}
