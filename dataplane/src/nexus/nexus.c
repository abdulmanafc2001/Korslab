/* Nexus routing engine (see sds/nexus.h): segments -> PGs -> targets. */
#include "sds/nexus.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

struct sds_nexus {
	uint8_t uuid[16];
	uint64_t size_blocks;
	uint32_t pg_count;
	bool read_only;
	bool have_target[SDS_NEXUS_MAX_PGS];
	struct sds_nexus_target targets[SDS_NEXUS_MAX_PGS];
	struct sds_nexus_stats st;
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

/* ---------------------------------------------------------------- lifecycle */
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
	n->pg_count = pg_count;
	n->read_only = opts->read_only;
	if (opts->target) {
		for (uint32_t pg = 0; pg < pg_count; pg++) {
			n->targets[pg] = *opts->target;
			n->have_target[pg] = true;
		}
	}
	*out = n;
	return 0;
}

void
sds_nexus_destroy(struct sds_nexus *n)
{
	free(n);
}

int
sds_nexus_set_target(struct sds_nexus *n, uint32_t pg, const struct sds_nexus_target *target)
{
	if (!n || !target || pg >= n->pg_count) {
		return -EINVAL;
	}
	n->targets[pg] = *target;
	n->have_target[pg] = true;
	return 0;
}

/* ---------------------------------------------------------------- routing */
static bool
in_range(const struct sds_nexus *n, uint64_t lba, uint32_t nblocks)
{
	return lba <= n->size_blocks && nblocks <= n->size_blocks - lba;
}

static const struct sds_nexus_target *
route(struct sds_nexus *n, uint64_t lba, uint32_t *pg_out)
{
	uint64_t segment = lba / SDS_NEXUS_SEGMENT_BLOCKS;
	uint32_t pg = sds_nexus_segment_to_pg(n->uuid, segment, n->pg_count);

	n->st.segments++;
	if (pg_out) {
		*pg_out = pg;
	}
	return n->have_target[pg] ? &n->targets[pg] : NULL;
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
		const struct sds_nexus_target *t;

		if (cnt > left) {
			cnt = left;
		}
		t = route(n, pos, NULL);
		if (!t) {
			return -ENODEV;
		}
		if (!t->read) {
			return -ENOTSUP;
		}
		int rc = t->read(t->ctx, pos, cnt, out + (size_t)done * SDS_BLOCK_SIZE);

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
		const struct sds_nexus_target *t;

		if (cnt > left) {
			cnt = left;
		}
		t = route(n, pos, NULL);
		if (!t) {
			return -ENODEV;
		}
		if (!t->write) {
			return -ENOTSUP;
		}
		int rc = t->write(t->ctx, pos, cnt, in + (size_t)done * SDS_BLOCK_SIZE, flags);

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

int
sds_nexus_prepare_write(struct sds_nexus *n, uint64_t lba, uint32_t nblocks)
{
	uint64_t pos = lba;
	uint32_t left = nblocks;

	if (!n) {
		return -EINVAL;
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
		const struct sds_nexus_target *t;

		if (cnt > left) {
			cnt = left;
		}
		t = route(n, pos, NULL);
		if (!t) {
			return -ENODEV;
		}
		if (t->prepare_write) {
			int rc = t->prepare_write(t->ctx, pos, cnt);

			if (rc) {
				return rc;
			}
		}
		pos += cnt;
		left -= cnt;
	}
	return 0;
}

int
sds_nexus_flush(struct sds_nexus *n)
{
	const struct sds_nexus_target *seen[SDS_NEXUS_MAX_PGS];
	size_t nseen = 0;

	if (!n) {
		return -EINVAL;
	}
	n->st.flushes++;
	for (uint32_t pg = 0; pg < n->pg_count; pg++) {
		const struct sds_nexus_target *t = &n->targets[pg];
		bool duplicate = false;

		if (!n->have_target[pg]) {
			continue;
		}
		for (size_t i = 0; i < nseen; i++) {
			if (same_target(seen[i], t)) {
				duplicate = true;
				break;
			}
		}
		if (duplicate) {
			continue;
		}
		seen[nseen++] = t;
		if (t->flush) {
			int rc = t->flush(t->ctx);

			if (rc) {
				return rc;
			}
		}
	}
	return nseen ? 0 : -ENODEV;
}

/* ---------------------------------------------------------------- introspection */
uint32_t
sds_nexus_get_pg_count(const struct sds_nexus *n)
{
	return n->pg_count;
}

int
sds_nexus_grow(struct sds_nexus *n, uint64_t size_blocks)
{
	uint32_t pgs;

	if (!n || size_blocks < n->size_blocks) {
		return -EINVAL;
	}
	/*
	 * Same pg_count a fresh Nexus of this size gets (spec 5.1), so routing does not
	 * depend on whether the volume was grown or reopened. Jump hash moves only the
	 * segments that land in the new PGs; they get PG 0's target (Phase 1: all local).
	 */
	pgs = pg_count_from_blocks(size_blocks);
	if (pgs < n->pg_count) {
		pgs = n->pg_count; /* an explicit pg_count from create is never reduced */
	}
	for (uint32_t pg = n->pg_count; pg < pgs; pg++) {
		if (!n->have_target[0]) {
			return -ENODEV;
		}
		n->targets[pg] = n->targets[0];
		n->have_target[pg] = true;
	}
	/* Targets first: a router on another thread sees the new count only after them. */
	__atomic_store_n(&n->pg_count, pgs, __ATOMIC_RELEASE);
	__atomic_store_n(&n->size_blocks, size_blocks, __ATOMIC_RELEASE);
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
