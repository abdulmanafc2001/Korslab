/*
 * Nexus engine (see sds/nexus.h): segments -> PGs -> replicated members.
 *
 * Degraded bitmaps are kept per member id ("track"), not per PG: a segment belongs to
 * exactly one PG, so the bits of one id in different PGs never overlap, and a node that
 * is OUT in every PG of a large volume costs one bitmap. Bitmaps are allocated one
 * segment (4096 grains, 512 bytes) at a time, on first use.
 */
#include "sds/nexus.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#define SEG_GRAINS (SDS_NEXUS_SEGMENT_BLOCKS / SDS_NEXUS_GRAIN_BLOCKS) /* 4096 */
#define SEG_BYTES  (SEG_GRAINS / 8)

struct nx_member {
	struct sds_nexus_member m;
	enum sds_nexus_member_state state;
	bool fresh;          /* added empty: all-zero grains need not be copied */
	bool all_degraded;   /* every grain of the PG is degraded (bits not expanded yet) */
	uint64_t degraded;   /* bits set in its track, within this PG's segments */
};

struct nx_pg {
	uint32_t count;
	struct nx_member mem[SDS_NEXUS_MAX_MEMBERS];
};

struct nx_track {
	bool used;
	uint32_t id;
	uint8_t **seg;       /* [nseg]: NULL = no degraded grain in that segment */
};

struct sds_nexus {
	uint8_t uuid[16];
	uint64_t size_blocks;
	uint32_t pg_count;
	bool read_only;
	bool fenced;
	sds_nexus_commit_fn commit;
	void *commit_ctx;
	uint64_t nseg;       /* length of every track's seg array */
	struct nx_track track[SDS_NEXUS_MAX_TRACKED];
	struct sds_nexus_stats st;
	struct nx_pg pgs[SDS_NEXUS_MAX_PGS];
};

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
sds_nexus_segment_key(const uint8_t volume_uuid[16], uint64_t segment)
{
	return mix64(fnv1a64(volume_uuid, 16) + segment * 0x9e3779b97f4a7c15ull);
}

/* Lamping & Veach, identical to Go's placement.JumpHash. */
int32_t
sds_nexus_jump_hash(uint64_t key, int32_t num_buckets)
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
sds_nexus_segment_to_pg(const uint8_t volume_uuid[16], uint64_t segment, uint32_t pg_count)
{
	int32_t pg = sds_nexus_jump_hash(sds_nexus_segment_key(volume_uuid, segment), (int32_t)pg_count);

	return pg < 0 ? 0 : (uint32_t)pg;
}

static uint32_t
pg_count_from_blocks(uint64_t size_blocks)
{
	const uint64_t per_pg = (64ull << 30) / SDS_BLOCK_SIZE;
	uint64_t n = size_blocks / per_pg + (size_blocks % per_pg != 0);

	if (n < 1) {
		n = 1;
	}
	if (n > SDS_NEXUS_MAX_PGS) {
		n = SDS_NEXUS_MAX_PGS;
	}
	return (uint32_t)n;
}

uint32_t
sds_nexus_pg_count(uint64_t size_bytes)
{
	return pg_count_from_blocks(size_bytes / SDS_BLOCK_SIZE + (size_bytes % SDS_BLOCK_SIZE != 0));
}

/* ---------------------------------------------------------------- degraded bitmaps */
static uint64_t
nseg_for(uint64_t size_blocks)
{
	return (size_blocks + SDS_NEXUS_SEGMENT_BLOCKS - 1) / SDS_NEXUS_SEGMENT_BLOCKS;
}

static uint32_t
seg_pg(const struct sds_nexus *n, uint64_t seg)
{
	return sds_nexus_segment_to_pg(n->uuid, seg, n->pg_count);
}

static struct nx_track *
track_find(struct sds_nexus *n, uint32_t id)
{
	for (uint32_t i = 0; i < SDS_NEXUS_MAX_TRACKED; i++) {
		if (n->track[i].used && n->track[i].id == id) {
			return &n->track[i];
		}
	}
	return NULL;
}

/* Every member id gets its track when it joins, so the I/O path never needs a new one. */
static int
track_ensure(struct sds_nexus *n, uint32_t id)
{
	if (track_find(n, id)) {
		return 0;
	}
	for (uint32_t i = 0; i < SDS_NEXUS_MAX_TRACKED; i++) {
		struct nx_track *t = &n->track[i];

		if (!t->used) {
			t->seg = calloc(n->nseg ? n->nseg : 1, sizeof(*t->seg));
			if (!t->seg) {
				return -ENOMEM;
			}
			t->used = true;
			t->id = id;
			return 0;
		}
	}
	return -ENOSPC;
}

static void
track_free_seg(struct nx_track *t, uint64_t s)
{
	free(t->seg[s]);
	t->seg[s] = NULL;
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
is_member(const struct sds_nexus *n, uint32_t id)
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
track_gc(struct sds_nexus *n)
{
	for (uint32_t i = 0; i < SDS_NEXUS_MAX_TRACKED; i++) {
		struct nx_track *t = &n->track[i];

		if (!t->used || is_member(n, t->id)) {
			continue;
		}
		for (uint64_t s = 0; s < n->nseg; s++) {
			free(t->seg[s]);
		}
		free(t->seg);
		memset(t, 0, sizeof(*t));
	}
}

/*
 * Record that member `mem` of the PG owning [lba, lba+nblocks) misses those grains.
 * The range lies in one segment. If a bitmap page cannot be allocated, the member falls
 * back to "every grain degraded": never lose a mark.
 */
static void
mark_degraded(struct sds_nexus *n, struct nx_member *mem, uint64_t lba, uint32_t nblocks)
{
	struct nx_track *t = track_find(n, mem->m.id);
	uint64_t g0 = lba / SDS_NEXUS_GRAIN_BLOCKS;
	uint64_t g1 = (lba + nblocks - 1) / SDS_NEXUS_GRAIN_BLOCKS;
	uint64_t s = lba / SDS_NEXUS_SEGMENT_BLOCKS;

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
		}
	}
}

static void
mark_out_members(struct sds_nexus *n, struct nx_pg *p, uint64_t lba, uint32_t nblocks)
{
	for (uint32_t k = 0; k < p->count; k++) {
		if (p->mem[k].state == SDS_NEXUS_OUT) {
			mark_degraded(n, &p->mem[k], lba, nblocks);
		}
	}
}

/* Turn "all degraded" into real bits over every grain of the PG. */
static int
expand_all(struct sds_nexus *n, uint32_t pg, struct nx_member *mem)
{
	struct nx_track *t = track_find(n, mem->m.id);
	uint64_t total_grains = (n->size_blocks + SDS_NEXUS_GRAIN_BLOCKS - 1) / SDS_NEXUS_GRAIN_BLOCKS;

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
		uint64_t cnt = total_grains - first < SEG_GRAINS ? total_grains - first : SEG_GRAINS;

		if (seg_pg(n, s) != pg) {
			continue;
		}
		memset(t->seg[s], 0, SEG_BYTES);
		for (uint64_t b = 0; b < cnt; b++) {
			t->seg[s][b >> 3] |= (uint8_t)(1u << (b & 7));
		}
		mem->degraded += cnt;
	}
	mem->all_degraded = false;
	return 0;
}

/* Recompute every member's degraded count; drop bits of members that are in sync. */
static void
recount(struct sds_nexus *n)
{
	for (uint32_t pg = 0; pg < n->pg_count; pg++) {
		for (uint32_t k = 0; k < n->pgs[pg].count; k++) {
			n->pgs[pg].mem[k].degraded = 0;
		}
	}
	for (uint32_t i = 0; i < SDS_NEXUS_MAX_TRACKED; i++) {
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
			if (!mem || mem->state == SDS_NEXUS_IN_SYNC) {
				track_free_seg(t, s);
				continue;
			}
			for (uint32_t b = 0; b < SEG_BYTES; b++) {
				c += (uint64_t)__builtin_popcount(t->seg[s][b]);
			}
			mem->degraded += c;
		}
	}
}

/* ---------------------------------------------------------------- membership */
static bool
member_fault(int rc)
{
	/* Request errors are identical on every member; anything else is the member's. */
	return rc != -EINVAL && rc != -ENOTSUP && rc != -EROFS;
}

/*
 * Commit the PG's in-sync set with members in `drop` removed and those in `add` added,
 * then apply it. A refused commit fences the Nexus.
 */
static int
commit_pg(struct sds_nexus *n, uint32_t pg, uint32_t drop, uint32_t add)
{
	struct nx_pg *p = &n->pgs[pg];
	uint32_t ids[SDS_NEXUS_MAX_MEMBERS];
	uint32_t cnt = 0;

	for (uint32_t k = 0; k < p->count; k++) {
		bool in = (p->mem[k].state == SDS_NEXUS_IN_SYNC && !(drop & (1u << k))) || (add & (1u << k));

		if (in) {
			ids[cnt++] = p->mem[k].m.id;
		}
	}
	if (cnt == 0) {
		return -EINVAL;
	}
	n->st.commits++;
	if (n->commit && n->commit(n->commit_ctx, pg, ids, cnt) != 0) {
		n->st.commit_failures++;
		n->fenced = true;
		return -ESTALE;
	}
	for (uint32_t k = 0; k < p->count; k++) {
		if (drop & (1u << k)) {
			p->mem[k].state = SDS_NEXUS_OUT;
			p->mem[k].fresh = false;
			n->st.ejections++;
		}
		if (add & (1u << k)) {
			p->mem[k].state = SDS_NEXUS_IN_SYNC;
			p->mem[k].fresh = false;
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
		c += p->mem[k].state == SDS_NEXUS_IN_SYNC;
	}
	return c;
}

static void
rebuild_failed(struct sds_nexus *n, struct nx_member *mem)
{
	mem->state = SDS_NEXUS_OUT;
	mem->fresh = false;
	n->st.rebuild_failures++;
}

/* ---------------------------------------------------------------- lifecycle */
static int
set_members(struct sds_nexus *n, uint32_t pg, const struct sds_nexus_member *m, uint32_t count)
{
	struct nx_pg *p;
	int rc;

	if (!n || !m || pg >= n->pg_count || count == 0 || count > SDS_NEXUS_MAX_MEMBERS) {
		return -EINVAL;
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
		p->mem[i].state = SDS_NEXUS_IN_SYNC;
	}
	recount(n);
	track_gc(n);
	return 0;
}

int
sds_nexus_create(struct sds_nexus **out, const struct sds_nexus_opts *opts)
{
	struct sds_nexus *n;
	uint32_t pg_count;

	if (!out || !opts) {
		return -EINVAL;
	}
	*out = NULL;
	if (opts->size_blocks == 0) {
		return -EINVAL;
	}
	pg_count = opts->pg_count ? opts->pg_count : pg_count_from_blocks(opts->size_blocks);
	if (pg_count == 0 || pg_count > SDS_NEXUS_MAX_PGS) {
		return -EINVAL;
	}
	n = calloc(1, sizeof(*n));
	if (!n) {
		return -ENOMEM;
	}
	memcpy(n->uuid, opts->volume_uuid, sizeof(n->uuid));
	n->size_blocks = opts->size_blocks;
	n->nseg = nseg_for(opts->size_blocks);
	n->pg_count = pg_count;
	n->read_only = opts->read_only;
	n->commit = opts->commit_in_sync;
	n->commit_ctx = opts->commit_ctx;
	if (opts->target) {
		for (uint32_t pg = 0; pg < pg_count; pg++) {
			int rc = sds_nexus_set_target(n, pg, opts->target);

			if (rc) {
				sds_nexus_destroy(n);
				return rc;
			}
		}
	}
	*out = n;
	return 0;
}

void
sds_nexus_destroy(struct sds_nexus *n)
{
	if (!n) {
		return;
	}
	for (uint32_t i = 0; i < SDS_NEXUS_MAX_TRACKED; i++) {
		if (n->track[i].used) {
			for (uint64_t s = 0; s < n->nseg; s++) {
				free(n->track[i].seg[s]);
			}
			free(n->track[i].seg);
		}
	}
	free(n);
}

int
sds_nexus_set_target(struct sds_nexus *n, uint32_t pg, const struct sds_nexus_target *target)
{
	struct sds_nexus_member m = { .id = 0, .local = true };

	if (!target) {
		return -EINVAL;
	}
	m.target = *target;
	return set_members(n, pg, &m, 1);
}

int
sds_nexus_set_members(struct sds_nexus *n, uint32_t pg, const struct sds_nexus_member *m, uint32_t count)
{
	return set_members(n, pg, m, count);
}

static struct nx_member *
find_member(struct sds_nexus *n, uint32_t pg, uint32_t id, uint32_t *k_out)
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

int
sds_nexus_add_member(struct sds_nexus *n, uint32_t pg, const struct sds_nexus_member *m)
{
	struct nx_pg *p;
	struct nx_member *mem;
	int rc;

	if (!n || !m || pg >= n->pg_count) {
		return -EINVAL;
	}
	p = &n->pgs[pg];
	if (p->count == 0 || p->count >= SDS_NEXUS_MAX_MEMBERS || in_sync_count(p) == 0) {
		return -EINVAL;
	}
	if (find_member(n, pg, m->id, NULL)) {
		return -EEXIST;
	}
	if ((rc = track_ensure(n, m->id))) {
		return rc;
	}
	mem = &p->mem[p->count++];
	memset(mem, 0, sizeof(*mem));
	mem->m = *m;
	mem->state = SDS_NEXUS_REBUILDING;
	mem->fresh = true;
	mem->all_degraded = true;
	return 0;
}

int
sds_nexus_rejoin(struct sds_nexus *n, uint32_t pg, uint32_t id)
{
	struct nx_member *mem = find_member(n, pg, id, NULL);

	if (!mem) {
		return -ENOENT;
	}
	if (mem->state != SDS_NEXUS_OUT) {
		return -EINVAL;
	}
	mem->state = SDS_NEXUS_REBUILDING;
	return 0;
}

/* ---------------------------------------------------------------- routing */
static bool
in_range(const struct sds_nexus *n, uint64_t lba, uint32_t nblocks)
{
	return lba <= n->size_blocks && nblocks <= n->size_blocks - lba;
}

static uint32_t
route(struct sds_nexus *n, uint64_t lba)
{
	n->st.segments++;
	return seg_pg(n, lba / SDS_NEXUS_SEGMENT_BLOCKS);
}

/* True when a range touches more than one 256 MiB segment (stats only). */
static bool
spans_segments(uint64_t lba, uint32_t nblocks)
{
	return lba / SDS_NEXUS_SEGMENT_BLOCKS != (lba + nblocks - 1) / SDS_NEXUS_SEGMENT_BLOCKS;
}

static bool
same_target(const struct sds_nexus_target *a, const struct sds_nexus_target *b)
{
	return a->ctx == b->ctx && a->read == b->read && a->write == b->write &&
	       a->prepare_write == b->prepare_write && a->flush == b->flush;
}

/* ---------------------------------------------------------------- I/O */
/*
 * Read one segment-bounded chunk from an in-sync member (local first), trying the others
 * on member faults. Members that failed are ejected only once another one served the
 * read: when all fail, the fault is more likely ours (path, Nexus) than theirs, and the
 * in-sync set is left alone. An ejected member's copy of the range is rebuilt.
 */
static int
read_chunk(struct sds_nexus *n, uint32_t pg, uint64_t lba, uint32_t cnt, void *buf)
{
	struct nx_pg *p = &n->pgs[pg];
	uint32_t tried = 0;
	int err = 0;

	for (;;) {
		int k = -1;
		struct nx_member *mem;
		int rc;

		for (uint32_t j = 0; j < p->count; j++) {
			if (p->mem[j].state == SDS_NEXUS_IN_SYNC && !(tried & (1u << j)) &&
			    (k < 0 || (p->mem[j].m.local && !p->mem[k].m.local))) {
				k = (int)j;
			}
		}
		if (k < 0) {
			return tried ? err : -ENODEV;
		}
		mem = &p->mem[k];
		rc = mem->m.target.read ? mem->m.target.read(mem->m.target.ctx, lba, cnt, buf) : -ENOTSUP;
		if (rc && !member_fault(rc)) {
			return rc;
		}
		if (rc) {
			tried |= 1u << k;
			err = err ? err : rc;
			continue;
		}
		if (tried) {
			if ((rc = commit_pg(n, pg, tried, 0))) {
				return rc;
			}
			for (uint32_t j = 0; j < p->count; j++) {
				if (tried & (1u << j)) {
					mark_degraded(n, &p->mem[j], lba, cnt);
				}
			}
			n->st.read_failovers++;
		}
		return 0;
	}
}

int
sds_nexus_read(struct sds_nexus *n, uint64_t lba, uint32_t nblocks, void *buf)
{
	uint8_t *out = buf;
	uint64_t pos = lba;
	uint32_t left = nblocks;
	uint64_t done = 0;

	if (!n || (!buf && nblocks)) {
		return -EINVAL;
	}
	if (n->fenced) {
		return -ESTALE;
	}
	if (nblocks == 0) {
		return 0;
	}
	if (!in_range(n, lba, nblocks)) {
		return -EINVAL;
	}
	n->st.reads++;
	n->st.bytes_read += (uint64_t)nblocks * SDS_BLOCK_SIZE;
	if (spans_segments(lba, nblocks)) {
		n->st.split_ios++;
	}
	while (left) {
		uint64_t off = pos % SDS_NEXUS_SEGMENT_BLOCKS;
		uint32_t cnt = (uint32_t)(SDS_NEXUS_SEGMENT_BLOCKS - off);
		uint32_t pg;
		int rc;

		if (cnt > left) {
			cnt = left;
		}
		pg = route(n, pos);
		if (n->pgs[pg].count == 0) {
			return -ENODEV;
		}
		rc = read_chunk(n, pg, pos, cnt, out + (size_t)done * SDS_BLOCK_SIZE);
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
 * Write one chunk to every in-sync and rebuilding member (spec 5.5). Failed in-sync
 * members are ejected by a commit before this returns success; when all in-sync
 * members fail, the write fails and the set is unchanged.
 */
static int
write_chunk(struct sds_nexus *n, uint32_t pg, uint64_t lba, uint32_t cnt, const void *buf, unsigned flags)
{
	struct nx_pg *p = &n->pgs[pg];
	uint32_t failed = 0, ok = 0;
	int err = 0;

	for (uint32_t k = 0; k < p->count; k++) {
		struct nx_member *mem = &p->mem[k];
		int rc;

		if (mem->state == SDS_NEXUS_OUT) {
			continue;
		}
		rc = mem->m.target.write ? mem->m.target.write(mem->m.target.ctx, lba, cnt, buf, flags) : -ENOTSUP;
		n->st.member_writes++;
		if (rc == 0) {
			ok += mem->state == SDS_NEXUS_IN_SYNC;
			continue;
		}
		if (!member_fault(rc)) {
			return rc;
		}
		if (mem->state == SDS_NEXUS_IN_SYNC) {
			failed |= 1u << k;
			err = err ? err : rc;
		} else {
			rebuild_failed(n, mem);
		}
	}
	if (failed) {
		int rc;

		if (!ok) {
			return err;
		}
		if ((rc = commit_pg(n, pg, failed, 0))) {
			return rc;
		}
	}
	mark_out_members(n, p, lba, cnt);
	return 0;
}

int
sds_nexus_write(struct sds_nexus *n, uint64_t lba, uint32_t nblocks, const void *buf, unsigned flags)
{
	const uint8_t *in = buf;
	uint64_t pos = lba;
	uint32_t left = nblocks;
	uint64_t done = 0;

	if (!n || (!buf && nblocks)) {
		return -EINVAL;
	}
	if (n->fenced) {
		return -ESTALE;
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
	n->st.bytes_written += (uint64_t)nblocks * SDS_BLOCK_SIZE;
	if (spans_segments(lba, nblocks)) {
		n->st.split_ios++;
	}
	while (left) {
		uint64_t off = pos % SDS_NEXUS_SEGMENT_BLOCKS;
		uint32_t cnt = (uint32_t)(SDS_NEXUS_SEGMENT_BLOCKS - off);
		uint32_t pg;
		int rc;

		if (cnt > left) {
			cnt = left;
		}
		pg = route(n, pos);
		if (n->pgs[pg].count == 0) {
			return -ENODEV;
		}
		rc = write_chunk(n, pg, pos, cnt, in + (size_t)done * SDS_BLOCK_SIZE, flags);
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

/* Group-commit preparation on every member that will receive the write. */
int
sds_nexus_prepare_write(struct sds_nexus *n, uint64_t lba, uint32_t nblocks)
{
	uint64_t pos = lba;
	uint32_t left = nblocks;

	if (!n) {
		return -EINVAL;
	}
	if (n->fenced) {
		return -ESTALE;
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
		uint64_t off = pos % SDS_NEXUS_SEGMENT_BLOCKS;
		uint32_t cnt = (uint32_t)(SDS_NEXUS_SEGMENT_BLOCKS - off);
		struct nx_pg *p;

		if (cnt > left) {
			cnt = left;
		}
		p = &n->pgs[route(n, pos)];
		if (p->count == 0) {
			return -ENODEV;
		}
		for (uint32_t k = 0; k < p->count; k++) {
			struct nx_member *mem = &p->mem[k];

			if (mem->state != SDS_NEXUS_OUT && mem->m.target.prepare_write) {
				int rc = mem->m.target.prepare_write(mem->m.target.ctx, pos, cnt);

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
int
sds_nexus_flush(struct sds_nexus *n)
{
	enum { MAXT = SDS_NEXUS_MAX_PGS * SDS_NEXUS_MAX_MEMBERS };
	static __thread const struct sds_nexus_target *seen[MAXT];
	static __thread int seen_rc[MAXT];
	size_t nseen = 0;
	int ret = 0;

	if (!n) {
		return -EINVAL;
	}
	if (n->fenced) {
		return -ESTALE;
	}
	n->st.flushes++;
	for (uint32_t pg = 0; pg < n->pg_count; pg++) {
		struct nx_pg *p = &n->pgs[pg];
		uint32_t failed = 0, ok = 0;
		int err = 0;

		for (uint32_t k = 0; k < p->count; k++) {
			struct nx_member *mem = &p->mem[k];
			const struct sds_nexus_target *t = &mem->m.target;
			size_t i;
			int rc;

			if (mem->state == SDS_NEXUS_OUT) {
				continue;
			}
			for (i = 0; i < nseen && !same_target(seen[i], t); i++) {
			}
			if (i == nseen) {
				seen[nseen] = t;
				seen_rc[nseen] = t->flush ? t->flush(t->ctx) : 0;
				nseen++;
			}
			rc = seen_rc[i];
			if (rc == 0) {
				ok += mem->state == SDS_NEXUS_IN_SYNC;
				continue;
			}
			if (!member_fault(rc) || p->count == 1) {
				ret = ret ? ret : rc;
				continue;
			}
			if (mem->state == SDS_NEXUS_IN_SYNC) {
				failed |= 1u << k;
				err = err ? err : rc;
			} else {
				rebuild_failed(n, mem);
				mem->all_degraded = true;
			}
		}
		if (failed) {
			int rc = ok ? commit_pg(n, pg, failed, 0) : err;

			if (rc) {
				return rc;
			}
			for (uint32_t k = 0; k < p->count; k++) {
				if (failed & (1u << k)) {
					p->mem[k].all_degraded = true;
				}
			}
		}
	}
	if (ret) {
		return ret;
	}
	return nseen ? 0 : -ENODEV;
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

int
sds_nexus_rebuild(struct sds_nexus *n, uint32_t pg, uint32_t id, uint32_t max_grains, uint64_t *left)
{
	uint32_t k;
	struct nx_member *mem = find_member(n, pg, id, &k);
	struct nx_track *t;
	uint8_t *buf = NULL;
	uint32_t budget = max_grains;
	int rc = 0;

	if (left) {
		*left = 0;
	}
	if (!mem) {
		return -ENOENT;
	}
	if (n->fenced) {
		return -ESTALE;
	}
	if (mem->state != SDS_NEXUS_REBUILDING) {
		return -EINVAL;
	}
	t = track_find(n, id);
	if (!t) {
		return -ENOENT;
	}
	if (mem->all_degraded && (rc = expand_all(n, pg, mem))) {
		goto out;
	}
	if (mem->degraded && !(buf = malloc((size_t)SDS_NEXUS_GRAIN_BLOCKS * SDS_BLOCK_SIZE))) {
		rc = -ENOMEM;
		goto out;
	}
	for (uint64_t s = 0; s < n->nseg && budget && mem->degraded; s++) {
		if (!t->seg[s] || seg_pg(n, s) != pg) {
			continue;
		}
		for (uint32_t b = 0; b < SEG_GRAINS && budget; b++) {
			uint8_t m = (uint8_t)(1u << (b & 7));
			uint64_t lba = ((uint64_t)s * SEG_GRAINS + b) * SDS_NEXUS_GRAIN_BLOCKS;
			uint32_t cnt = SDS_NEXUS_GRAIN_BLOCKS;

			if (!(t->seg[s][b >> 3] & m)) {
				continue;
			}
			if (lba < n->size_blocks) {
				if (n->size_blocks - lba < cnt) {
					cnt = (uint32_t)(n->size_blocks - lba);
				}
				if ((rc = read_chunk(n, pg, lba, cnt, buf))) {
					goto out;
				}
				if (mem->fresh && all_zero(buf, (size_t)cnt * SDS_BLOCK_SIZE)) {
					n->st.rebuild_zero_skips++;
				} else {
					rc = mem->m.target.write ?
					     mem->m.target.write(mem->m.target.ctx, lba, cnt, buf, 0) : -ENOTSUP;
					n->st.member_writes++;
					if (rc) {
						rebuild_failed(n, mem);
						goto out;
					}
				}
			}
			t->seg[s][b >> 3] &= (uint8_t)~m;
			mem->degraded--;
			n->st.rebuild_grains++;
			budget--;
		}
		if (seg_empty(t->seg[s])) {
			track_free_seg(t, s);
		}
	}
	if (mem->degraded == 0) {
		/* Copied data must be durable on the member before it may serve reads. */
		if (mem->m.target.flush && (rc = mem->m.target.flush(mem->m.target.ctx))) {
			rebuild_failed(n, mem);
			mem->all_degraded = true;
			goto out;
		}
		rc = commit_pg(n, pg, 0, 1u << k);
	}
out:
	free(buf);
	if (left) {
		*left = mem->state == SDS_NEXUS_IN_SYNC ? 0 : mem->degraded + (mem->all_degraded ? 1 : 0);
	}
	return rc;
}

/* ---------------------------------------------------------------- introspection */
uint32_t
sds_nexus_get_pg_count(const struct sds_nexus *n)
{
	return n->pg_count;
}

int
sds_nexus_get_members(const struct sds_nexus *n, uint32_t pg, struct sds_nexus_member_info *out, uint32_t max)
{
	const struct nx_pg *p;

	if (!n || pg >= n->pg_count) {
		return -EINVAL;
	}
	p = &n->pgs[pg];
	for (uint32_t k = 0; k < p->count && k < max; k++) {
		out[k] = (struct sds_nexus_member_info){
			.id = p->mem[k].m.id,
			.local = p->mem[k].m.local,
			.state = p->mem[k].state,
			.degraded_grains = p->mem[k].degraded,
		};
		if (p->mem[k].all_degraded) {
			/* Not expanded yet: count the PG's grains. */
			uint64_t total = (n->size_blocks + SDS_NEXUS_GRAIN_BLOCKS - 1) / SDS_NEXUS_GRAIN_BLOCKS;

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
sds_nexus_is_fenced(const struct sds_nexus *n)
{
	return n->fenced;
}

/*
 * Online grow (spec 4.4). Jump hash moves some existing segments into the new PGs, so a
 * new PG cannot simply copy PG 0's member states: a member that is OUT or REBUILDING in
 * any PG is OUT (or REBUILDING) in every new PG, and the new PGs' in-sync sets are
 * committed before the new size is published.
 */
int
sds_nexus_grow(struct sds_nexus *n, uint64_t size_blocks)
{
	uint32_t pgs;
	uint64_t nseg;

	if (!n || size_blocks < n->size_blocks) {
		return -EINVAL;
	}
	if (n->fenced) {
		return -ESTALE;
	}
	pgs = pg_count_from_blocks(size_blocks);
	if (pgs < n->pg_count) {
		pgs = n->pg_count; /* an explicit pg_count from create is never reduced */
	}
	if (pgs > n->pg_count && n->pgs[0].count == 0) {
		return -ENODEV;
	}
	nseg = nseg_for(size_blocks);
	if (nseg > n->nseg) {
		for (uint32_t i = 0; i < SDS_NEXUS_MAX_TRACKED; i++) {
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
		}
		n->nseg = nseg;
	}
	for (uint32_t pg = n->pg_count; pg < pgs; pg++) {
		struct nx_pg *p = &n->pgs[pg];

		*p = n->pgs[0];
		for (uint32_t k = 0; k < p->count; k++) {
			struct nx_member *mem = &p->mem[k];

			mem->degraded = 0;
			for (uint32_t q = 0; q < n->pg_count; q++) {
				struct nx_member *o = find_member(n, q, mem->m.id, NULL);

				if (!o || o->state == SDS_NEXUS_IN_SYNC) {
					continue;
				}
				if (o->state == SDS_NEXUS_OUT || mem->state == SDS_NEXUS_IN_SYNC) {
					mem->state = o->state;
				}
				mem->fresh = mem->fresh && o->fresh;
				mem->all_degraded |= o->all_degraded;
			}
		}
		if (in_sync_count(p) == 0) {
			memset(&n->pgs[n->pg_count], 0, (size_t)(pg + 1 - n->pg_count) * sizeof(*p));
			return -EBUSY;
		}
	}
	for (uint32_t pg = n->pg_count; pg < pgs; pg++) {
		if (n->commit) {
			int rc = commit_pg(n, pg, 0, 0);

			if (rc) {
				return rc;
			}
		}
	}
	/* Members first: a router on another thread sees the new count only after them. */
	__atomic_store_n(&n->pg_count, pgs, __ATOMIC_RELEASE);
	__atomic_store_n(&n->size_blocks, size_blocks, __ATOMIC_RELEASE);
	recount(n);
	return 0;
}

uint64_t
sds_nexus_get_size_blocks(const struct sds_nexus *n)
{
	return n->size_blocks;
}

bool
sds_nexus_is_read_only(const struct sds_nexus *n)
{
	return n->read_only;
}

const uint8_t *
sds_nexus_get_uuid(const struct sds_nexus *n)
{
	return n->uuid;
}

void
sds_nexus_get_stats(const struct sds_nexus *n, struct sds_nexus_stats *st)
{
	*st = n->st;
}
