/*
 * Nexus routing engine: hash parity with the Go control plane, segment splitting,
 * per-PG target routing, group-commit preparation, flush de-duplication and errors;
 * replication: in-sync set, ejection, fencing, read failover, rebuild (spec 5.5-5.8).
 */
#include "korslab/nexus.h"
#include "korslab/crypto.h"
#include "korslab/rng.h"

#include <CUnit/Basic.h>
#include <abt.h>
#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BS NVX_BLOCK_SIZE
#define SEG_BLOCKS NVX_NEXUS_SEGMENT_BLOCKS

/* A 16-byte binary volume UUID (0b5c3a5e-6a3e-4d43-9a43-0c1f6f1c7a11). */
static const uint8_t g_uuid[16] = {
	0x0b, 0x5c, 0x3a, 0x5e, 0x6a, 0x3e, 0x4d, 0x43,
	0x9a, 0x43, 0x0c, 0x1f, 0x6f, 0x1c, 0x7a, 0x11,
};

struct call {
	uint64_t lba;
	uint32_t nblocks;
};

struct fake {
	uint64_t window_start, window_blocks;
	uint8_t *data;
	int fail_read, fail_write, fail_prepare, fail_flush;

	struct call read_log[8], write_log[8], prepare_log[8];
	int nread, nwrite, nprepare;
	int nflush;
	uint64_t last_flush_ctx;
};

static int
fake_range(struct fake *f, uint64_t lba, uint32_t n, const char *what)
{
	if (lba < f->window_start || n > f->window_blocks || lba - f->window_start > f->window_blocks - n) {
		fprintf(stderr, "fake %s out of window: lba %" PRIu64 " n %u (window %" PRIu64 "+%" PRIu64 ")\n",
			what, lba, n, f->window_start, f->window_blocks);
		return -EIO;
	}
	return 0;
}

static int
fake_read(void *ctx, uint64_t lba, uint32_t n, void *buf)
{
	struct fake *f = ctx;
	int rc;

	f->nread++;
	if (f->nread <= 8) {
		f->read_log[f->nread - 1] = (struct call){ lba, n };
	}
	if (f->fail_read) {
		return f->fail_read;
	}
	if ((rc = fake_range(f, lba, n, "read"))) {
		return rc;
	}
	memcpy(buf, f->data + (lba - f->window_start) * BS, (size_t)n * BS);
	return 0;
}

static int
fake_write(void *ctx, uint64_t lba, uint32_t n, const void *buf, unsigned flags)
{
	struct fake *f = ctx;
	int rc;

	(void)flags;
	f->nwrite++;
	if (f->nwrite <= 8) {
		f->write_log[f->nwrite - 1] = (struct call){ lba, n };
	}
	if (f->fail_write) {
		return f->fail_write;
	}
	if ((rc = fake_range(f, lba, n, "write"))) {
		return rc;
	}
	memcpy(f->data + (lba - f->window_start) * BS, buf, (size_t)n * BS);
	return 0;
}

static int
fake_prepare(void *ctx, uint64_t lba, uint32_t n)
{
	struct fake *f = ctx;

	f->nprepare++;
	if (f->nprepare <= 8) {
		f->prepare_log[f->nprepare - 1] = (struct call){ lba, n };
	}
	if (f->fail_prepare) {
		return f->fail_prepare;
	}
	return fake_range(f, lba, n, "prepare");
}

static int
fake_flush(void *ctx)
{
	struct fake *f = ctx;

	f->nflush++;
	if (f->fail_flush) {
		return f->fail_flush;
	}
	return 0;
}

static struct nvx_nexus_target
fake_target(struct fake *f)
{
	return (struct nvx_nexus_target){
		.ctx = f,
		.read = fake_read,
		.write = fake_write,
		.prepare_write = fake_prepare,
		.flush = fake_flush,
	};
}

static void
fill_pattern(uint8_t *buf, size_t len, unsigned seed)
{
	for (size_t i = 0; i < len; i++) {
		buf[i] = (uint8_t)(seed * 131u + i * 17u + (i >> 7));
	}
}

/* ================================================================ hashing */
static void
test_hash_parity(void)
{
	/* Vectors generated with controlplane/internal/placement (same UUID bytes). */
	CU_ASSERT_EQUAL(nvx_nexus_segment_key(g_uuid, 0), 0x36a4ef80e265da4dull);
	CU_ASSERT_EQUAL(nvx_nexus_segment_key(g_uuid, 1), 0xd2d246315fd93ddcull);
	CU_ASSERT_EQUAL(nvx_nexus_segment_key(g_uuid, 2), 0x82603a7172a1a9afull);
	CU_ASSERT_EQUAL(nvx_nexus_segment_key(g_uuid, 3), 0x369fe085029c641aull);
	CU_ASSERT_EQUAL(nvx_nexus_segment_key(g_uuid, 7), 0x94e17aa8ca34a1a3ull);
	CU_ASSERT_EQUAL(nvx_nexus_segment_key(g_uuid, 15), 0x715a0e3d160bccfeull);
	CU_ASSERT_EQUAL(nvx_nexus_segment_key(g_uuid, 16), 0x618a2013a2343c9cull);
	CU_ASSERT_EQUAL(nvx_nexus_segment_key(g_uuid, 255), 0x9c611f77e7722bbcull);
	CU_ASSERT_EQUAL(nvx_nexus_segment_key(g_uuid, 256), 0x0649c034d21e95c9ull);
	CU_ASSERT_EQUAL(nvx_nexus_segment_key(g_uuid, 4096), 0x6232d74438a64a5eull);

	CU_ASSERT_EQUAL(nvx_nexus_jump_hash(0, 0), -1);
	CU_ASSERT_EQUAL(nvx_nexus_jump_hash(12345, 1), 0);

	static const uint64_t segs[] = { 0, 1, 2, 3, 7, 15, 16, 255, 256, 4096 };
	static const uint32_t pg16[] = { 1, 0, 5, 9, 6, 7, 12, 4, 4, 3 };
	static const uint32_t pg256[] = { 215, 194, 205, 33, 24, 7, 86, 224, 37, 201 };

	for (size_t i = 0; i < sizeof(segs) / sizeof(segs[0]); i++) {
		CU_ASSERT_EQUAL(nvx_nexus_segment_to_pg(g_uuid, segs[i], 16), pg16[i]);
		CU_ASSERT_EQUAL(nvx_nexus_segment_to_pg(g_uuid, segs[i], 256), pg256[i]);
	}
}

static void
test_pg_count(void)
{
	CU_ASSERT_EQUAL(nvx_nexus_pg_count(0), 1);
	CU_ASSERT_EQUAL(nvx_nexus_pg_count(1), 1);
	CU_ASSERT_EQUAL(nvx_nexus_pg_count(64ull << 30), 1);
	CU_ASSERT_EQUAL(nvx_nexus_pg_count((64ull << 30) + 1), 2);
	CU_ASSERT_EQUAL(nvx_nexus_pg_count(1ull << 40), 16);
	CU_ASSERT_EQUAL(nvx_nexus_pg_count(100ull << 40), 256);
}

/* ================================================================ routing */
static void
test_split_at_segment_boundary(void)
{
	struct fake f = {
		.window_start = SEG_BLOCKS - 100,
		.window_blocks = 200,
	};
	struct nvx_nexus_target t = fake_target(&f);
	struct nvx_nexus_opts o = {
		.size_blocks = 4 * SEG_BLOCKS,
		.target = &t,
	};
	struct nvx_nexus *n = NULL;
	struct nvx_nexus_stats st;
	uint8_t *in = malloc(200 * BS), *out = malloc(200 * BS);

	CU_ASSERT_PTR_NOT_NULL_FATAL(in);
	CU_ASSERT_PTR_NOT_NULL_FATAL(out);
	f.data = calloc(200, BS);
	CU_ASSERT_PTR_NOT_NULL_FATAL(f.data);
	memcpy(o.volume_uuid, g_uuid, sizeof(g_uuid));
	CU_ASSERT_EQUAL_FATAL(nvx_nexus_create(&n, &o), 0);
	fill_pattern(in, 200 * BS, 3);

	CU_ASSERT_EQUAL(nvx_nexus_write(n, f.window_start, 200, in, 0), 0);
	CU_ASSERT_EQUAL(f.nwrite, 2);
	CU_ASSERT_EQUAL(f.write_log[0].lba, f.window_start);
	CU_ASSERT_EQUAL(f.write_log[0].nblocks, 100);
	CU_ASSERT_EQUAL(f.write_log[1].lba, SEG_BLOCKS);
	CU_ASSERT_EQUAL(f.write_log[1].nblocks, 100);
	CU_ASSERT_EQUAL(memcmp(f.data, in, 200 * BS), 0);

	memset(out, 0, 200 * BS);
	CU_ASSERT_EQUAL(nvx_nexus_read(n, f.window_start, 200, out), 0);
	CU_ASSERT_EQUAL(f.nread, 2);
	CU_ASSERT_EQUAL(f.read_log[0].lba, f.window_start);
	CU_ASSERT_EQUAL(f.read_log[0].nblocks, 100);
	CU_ASSERT_EQUAL(f.read_log[1].lba, SEG_BLOCKS);
	CU_ASSERT_EQUAL(f.read_log[1].nblocks, 100);
	CU_ASSERT_EQUAL(memcmp(out, in, 200 * BS), 0);

	nvx_nexus_get_stats(n, &st);
	CU_ASSERT_EQUAL(st.reads, 1);
	CU_ASSERT_EQUAL(st.writes, 1);
	CU_ASSERT_EQUAL(st.split_ios, 2);
	CU_ASSERT_EQUAL(st.child_ios, 4);
	CU_ASSERT_EQUAL(st.segments, 4);
	CU_ASSERT_EQUAL(st.bytes_written, 200ull * BS);
	CU_ASSERT_EQUAL(st.bytes_read, 200ull * BS);

	nvx_nexus_destroy(n);
	free(in);
	free(out);
	free(f.data);
}

static void
test_prepare_split_and_flush_dedup(void)
{
	struct fake f = {
		.window_start = SEG_BLOCKS - 10,
		.window_blocks = 20,
	};
	struct nvx_nexus_target t = fake_target(&f);
	struct nvx_nexus_opts o = {
		.size_blocks = 4 * SEG_BLOCKS,
		.pg_count = 4,
		.target = &t,
	};
	struct nvx_nexus *n = NULL;
	struct nvx_nexus_stats st;

	CU_ASSERT_PTR_NOT_NULL_FATAL(f.data = calloc(20, BS));
	memcpy(o.volume_uuid, g_uuid, sizeof(g_uuid));
	CU_ASSERT_EQUAL_FATAL(nvx_nexus_create(&n, &o), 0);

	CU_ASSERT_EQUAL(nvx_nexus_prepare_write(n, f.window_start, 20), 0);
	CU_ASSERT_EQUAL(f.nprepare, 2);
	CU_ASSERT_EQUAL(f.prepare_log[0].lba, f.window_start);
	CU_ASSERT_EQUAL(f.prepare_log[0].nblocks, 10);
	CU_ASSERT_EQUAL(f.prepare_log[1].lba, SEG_BLOCKS);
	CU_ASSERT_EQUAL(f.prepare_log[1].nblocks, 10);

	/* Four PGs, all pointing at the same target: one flush is enough. */
	CU_ASSERT_EQUAL(nvx_nexus_flush(n), 0);
	CU_ASSERT_EQUAL(f.nflush, 1);

	nvx_nexus_get_stats(n, &st);
	CU_ASSERT_EQUAL(st.prepares, 1);
	CU_ASSERT_EQUAL(st.flushes, 1);
	CU_ASSERT_EQUAL(st.segments, 2); /* two prepare children; flush does not route */

	nvx_nexus_destroy(n);
	free(f.data);
}

static void
test_multiple_targets(void)
{
	struct fake f[4] = {};
	struct nvx_nexus_target t[4];
	struct nvx_nexus_opts o = {
		.size_blocks = 64 * SEG_BLOCKS,
		.pg_count = 4,
	};
	struct nvx_nexus *n = NULL;
	uint64_t seg_for_pg[4];
	uint8_t data[4][BS], out[BS];

	memcpy(o.volume_uuid, g_uuid, sizeof(g_uuid));
	for (int i = 0; i < 4; i++) {
		seg_for_pg[i] = UINT64_MAX;
		t[i] = fake_target(&f[i]);
	}
	for (uint64_t s = 0; s < 64; s++) {
		uint32_t pg = nvx_nexus_segment_to_pg(g_uuid, s, 4);

		if (seg_for_pg[pg] == UINT64_MAX) {
			seg_for_pg[pg] = s;
		}
	}
	for (int i = 0; i < 4; i++) {
		CU_ASSERT_FATAL(seg_for_pg[i] != UINT64_MAX);
		f[i].window_start = seg_for_pg[i] * SEG_BLOCKS;
		f[i].window_blocks = 1;
		CU_ASSERT_PTR_NOT_NULL_FATAL(f[i].data = calloc(1, BS));
		fill_pattern(data[i], BS, (unsigned)i + 1);
	}
	CU_ASSERT_EQUAL_FATAL(nvx_nexus_create(&n, &o), 0);
	for (uint32_t pg = 0; pg < 4; pg++) {
		CU_ASSERT_EQUAL_FATAL(nvx_nexus_set_target(n, pg, &t[pg]), 0);
	}

	for (int i = 0; i < 4; i++) {
		CU_ASSERT_EQUAL(nvx_nexus_write(n, f[i].window_start, 1, data[i], 0), 0);
		CU_ASSERT_EQUAL(f[i].nwrite, 1);
		CU_ASSERT_EQUAL(f[i].write_log[0].lba, f[i].window_start);
		CU_ASSERT_EQUAL(memcmp(f[i].data, data[i], BS), 0);
	}
	for (int i = 0; i < 4; i++) {
		CU_ASSERT_EQUAL(nvx_nexus_read(n, f[i].window_start, 1, out), 0);
		CU_ASSERT_EQUAL(f[i].nread, 1);
		CU_ASSERT_EQUAL(memcmp(out, data[i], BS), 0);
	}
	/* Distinct targets: a flush reaches every one. */
	CU_ASSERT_EQUAL(nvx_nexus_flush(n), 0);
	for (int i = 0; i < 4; i++) {
		CU_ASSERT_EQUAL(f[i].nflush, 1);
	}

	nvx_nexus_destroy(n);
	for (int i = 0; i < 4; i++) {
		free(f[i].data);
	}
}

static void
test_random_window(void)
{
	struct fake f = {
		.window_start = SEG_BLOCKS - 256,
		.window_blocks = 512, /* 2 MiB across the boundary */
	};
	struct nvx_nexus_target t = fake_target(&f);
	struct nvx_nexus_opts o = {
		.size_blocks = 4 * SEG_BLOCKS,
		.target = &t,
	};
	struct nvx_nexus *n = NULL;
	uint8_t *ref, *io;
	uint32_t seed = 0x9e3779b9;

	CU_ASSERT_PTR_NOT_NULL_FATAL(ref = calloc(f.window_blocks, BS));
	CU_ASSERT_PTR_NOT_NULL_FATAL(io = calloc(f.window_blocks, BS));
	f.data = ref;
	memcpy(o.volume_uuid, g_uuid, sizeof(g_uuid));
	CU_ASSERT_EQUAL_FATAL(nvx_nexus_create(&n, &o), 0);

	for (int i = 0; i < 2000; i++) {
		uint64_t off = (seed = seed * 1664525u + 1013904223u) % (f.window_blocks - 64);
		uint32_t len = 1 + (seed >> 8) % 64;
		uint64_t lba = f.window_start + off;
		uint8_t *b = io + off * BS;

		if (seed & 1) {
			fill_pattern(b, (size_t)len * BS, (unsigned)i);
			CU_ASSERT_EQUAL_FATAL(nvx_nexus_write(n, lba, len, b, 0), 0);
			memcpy(ref + off * BS, b, (size_t)len * BS);
		} else {
			memset(b, 0, (size_t)len * BS);
			CU_ASSERT_EQUAL_FATAL(nvx_nexus_read(n, lba, len, b), 0);
			CU_ASSERT_EQUAL(memcmp(b, ref + off * BS, (size_t)len * BS), 0);
		}
	}
	CU_ASSERT_EQUAL(nvx_nexus_flush(n), 0);

	nvx_nexus_destroy(n);
	free(ref);
	free(io);
}

/* ================================================================ errors */
static void
test_errors(void)
{
	struct fake f = { .window_start = 0, .window_blocks = 8 };
	struct nvx_nexus_target t = fake_target(&f);
	struct nvx_nexus_opts o = {
		.size_blocks = 8,
		.target = &t,
	};
	struct nvx_nexus *n = NULL;
	uint8_t buf[8 * BS];

	CU_ASSERT_PTR_NOT_NULL_FATAL(f.data = calloc(8, BS));
	memcpy(o.volume_uuid, g_uuid, sizeof(g_uuid));

	CU_ASSERT_EQUAL(nvx_nexus_create(NULL, &o), -EINVAL);
	o.size_blocks = 0;
	CU_ASSERT_EQUAL(nvx_nexus_create(&n, &o), -EINVAL);
	o.size_blocks = 8;
	o.pg_count = NVX_NEXUS_MAX_PGS + 1;
	CU_ASSERT_EQUAL(nvx_nexus_create(&n, &o), -EINVAL);
	o.pg_count = 0;
	CU_ASSERT_EQUAL_FATAL(nvx_nexus_create(&n, &o), 0);
	CU_ASSERT_EQUAL(memcmp(nvx_nexus_get_uuid(n), g_uuid, 16), 0);

	CU_ASSERT_EQUAL(nvx_nexus_read(n, 8, 1, buf), -EINVAL);
	CU_ASSERT_EQUAL(nvx_nexus_write(n, 0, 9, buf, 0), -EINVAL);
	CU_ASSERT_EQUAL(nvx_nexus_prepare_write(n, 8, 1), -EINVAL);
	CU_ASSERT_EQUAL(nvx_nexus_read(n, UINT64_MAX, 2, buf), -EINVAL);
	CU_ASSERT_EQUAL(nvx_nexus_set_target(n, 1, &t), -EINVAL);

	f.fail_write = -EIO;
	CU_ASSERT_EQUAL(nvx_nexus_write(n, 0, 1, buf, 0), -EIO);
	f.fail_write = 0;
	f.fail_read = -EIO;
	CU_ASSERT_EQUAL(nvx_nexus_read(n, 0, 1, buf), -EIO);
	f.fail_read = 0;
	f.fail_prepare = -ENOSPC;
	CU_ASSERT_EQUAL(nvx_nexus_prepare_write(n, 0, 1), -ENOSPC);
	f.fail_prepare = 0;
	f.fail_flush = -EIO;
	CU_ASSERT_EQUAL(nvx_nexus_flush(n), -EIO);
	f.fail_flush = 0;

	/* A read-only Nexus refuses writes and preparation but still reads. */
	struct nvx_nexus *ro = NULL;
	o.read_only = true;
	CU_ASSERT_EQUAL_FATAL(nvx_nexus_create(&ro, &o), 0);
	CU_ASSERT_TRUE(nvx_nexus_is_read_only(ro));
	CU_ASSERT_EQUAL(nvx_nexus_write(ro, 0, 1, buf, 0), -EROFS);
	CU_ASSERT_EQUAL(nvx_nexus_prepare_write(ro, 0, 1), -EROFS);
	CU_ASSERT_EQUAL(nvx_nexus_read(ro, 0, 1, buf), 0);
	nvx_nexus_destroy(ro);

	/* No target installed: I/O and flush fail with -ENODEV. */
	struct nvx_nexus *empty = NULL;
	o.read_only = false;
	o.target = NULL;
	CU_ASSERT_EQUAL_FATAL(nvx_nexus_create(&empty, &o), 0);
	CU_ASSERT_EQUAL(nvx_nexus_read(empty, 0, 1, buf), -ENODEV);
	CU_ASSERT_EQUAL(nvx_nexus_write(empty, 0, 1, buf, 0), -ENODEV);
	CU_ASSERT_EQUAL(nvx_nexus_prepare_write(empty, 0, 1), -ENODEV);
	CU_ASSERT_EQUAL(nvx_nexus_flush(empty), -ENODEV);
	CU_ASSERT_EQUAL_FATAL(nvx_nexus_set_target(empty, 0, &t), 0);
	CU_ASSERT_EQUAL(nvx_nexus_read(empty, 0, 1, buf), 0);
	nvx_nexus_destroy(empty);

	nvx_nexus_destroy(n);
	free(f.data);
}

static void
test_getters(void)
{
	struct fake f = { .window_start = 0, .window_blocks = 1 };
	struct nvx_nexus_target t = fake_target(&f);
	struct nvx_nexus_opts o = { .size_blocks = 3 };
	struct nvx_nexus *n = NULL;
	struct nvx_nexus_stats st;
	struct nvx_nexus_stats zero = {};

	CU_ASSERT_PTR_NOT_NULL_FATAL(f.data = calloc(1, BS));
	memcpy(o.volume_uuid, g_uuid, sizeof(g_uuid));
	o.target = &t;
	o.pg_count = 7;
	CU_ASSERT_EQUAL_FATAL(nvx_nexus_create(&n, &o), 0);
	CU_ASSERT_EQUAL(nvx_nexus_get_pg_count(n), 7);
	CU_ASSERT_EQUAL(nvx_nexus_get_size_blocks(n), 3);
	CU_ASSERT_FALSE(nvx_nexus_is_read_only(n));
	CU_ASSERT_EQUAL(memcmp(nvx_nexus_get_uuid(n), g_uuid, 16), 0);
	nvx_nexus_get_stats(n, &st);
	CU_ASSERT_EQUAL(memcmp(&st, &zero, sizeof(st)), 0);
	nvx_nexus_destroy(n);
	free(f.data);
}

/* Online grow (spec 4.4): size and pg_count match a fresh Nexus of the new size. */
static void
test_grow(void)
{
	const uint64_t GIB = (1ull << 30) / BS;
	struct fake f = { .window_start = 80 * GIB, .window_blocks = 1 };
	struct nvx_nexus_target t = fake_target(&f);
	struct nvx_nexus_opts o = { .size_blocks = 10 * GIB };
	struct nvx_nexus *n = NULL;
	uint8_t in[BS], out[BS];

	CU_ASSERT_PTR_NOT_NULL_FATAL(f.data = calloc(1, BS));
	memcpy(o.volume_uuid, g_uuid, sizeof(g_uuid));
	o.target = &t;
	CU_ASSERT_EQUAL_FATAL(nvx_nexus_create(&n, &o), 0);
	CU_ASSERT_EQUAL(nvx_nexus_get_pg_count(n), 1);
	fill_pattern(in, BS, 9);
	/* Past the end before the grow. */
	CU_ASSERT_EQUAL(nvx_nexus_write(n, 80 * GIB, 1, in, 0), -EINVAL);
	/* Shrink is refused and changes nothing. */
	CU_ASSERT_EQUAL(nvx_nexus_grow(n, 5 * GIB), -EINVAL);
	CU_ASSERT_EQUAL(nvx_nexus_get_size_blocks(n), 10 * GIB);
	/* 10 GiB -> 100 GiB: 2 PGs (ceil(100 / 64)), both routed to the target. */
	CU_ASSERT_EQUAL(nvx_nexus_grow(n, 100 * GIB), 0);
	CU_ASSERT_EQUAL(nvx_nexus_get_size_blocks(n), 100 * GIB);
	CU_ASSERT_EQUAL(nvx_nexus_get_pg_count(n), nvx_nexus_pg_count(100ull << 30));
	CU_ASSERT_EQUAL(nvx_nexus_get_pg_count(n), 2);
	CU_ASSERT_EQUAL(nvx_nexus_write(n, 80 * GIB, 1, in, 0), 0);
	CU_ASSERT_EQUAL(nvx_nexus_read(n, 80 * GIB, 1, out), 0);
	CU_ASSERT_EQUAL(memcmp(in, out, BS), 0);
	CU_ASSERT_EQUAL(nvx_nexus_write(n, 100 * GIB, 1, in, 0), -EINVAL);
	/* An explicit pg_count is never reduced by a small grow. */
	nvx_nexus_destroy(n);
	o.pg_count = 7;
	CU_ASSERT_EQUAL_FATAL(nvx_nexus_create(&n, &o), 0);
	CU_ASSERT_EQUAL(nvx_nexus_grow(n, 20 * GIB), 0);
	CU_ASSERT_EQUAL(nvx_nexus_get_pg_count(n), 7);
	/* An explicit target count is honoured; a lower one never reduces it. */
	CU_ASSERT_EQUAL(nvx_nexus_grow_pgs(n, 30 * GIB, 9), 0);
	CU_ASSERT_EQUAL(nvx_nexus_get_pg_count(n), 9);
	CU_ASSERT_EQUAL(nvx_nexus_grow_pgs(n, 40 * GIB, 3), 0);
	CU_ASSERT_EQUAL(nvx_nexus_get_pg_count(n), 9);
	CU_ASSERT_EQUAL(nvx_nexus_grow_pgs(n, 50 * GIB, NVX_NEXUS_MAX_PGS + 1), -EINVAL);
	nvx_nexus_destroy(n);
	free(f.data);
}
/* ================================================================ replication (spec 5.5-5.8) */
#define GB NVX_NEXUS_GRAIN_BLOCKS
#define MAXM 4

/* A replica: sparse in-memory volume, 64 KiB grains allocated on first write. */
struct rep {
	uint32_t id;
	uint64_t blocks;
	uint8_t **grain;
	bool broken;          /* every I/O fails with -EIO */
	bool corrupt;         /* one block fails its CRC check on read */
	uint64_t corrupt_lba; /* member block of the corrupt block */
	bool torn;            /* a failing write first applies its first half */
	bool fail_meta;       /* writes to the hidden metadata range fail */
	int fail_flush;
	bool async;           /* also offers start_write/start_flush/wait (a remote member) */
	uint64_t reads, writes;
	/* Write cache: grains written since the last flush, and their last durable content. */
	uint8_t **dur;        /* NULL entry: durable content is zeroes */
	bool *vd;             /* grain has unflushed changes */
	uint64_t *vlist;
	uint64_t nv, vcap;
	bool lost;            /* lost power; the Nexus has not noticed yet */
	uint64_t *lostb;      /* client blocks whose unflushed writes were lost */
	uint64_t nlost, lostcap;
	/* Fencing (spec 10.1): key of the reservation holder (0: none), reservations taken. */
	uint64_t pr_holder, pr_takes, pr_refused;
};

/* A started, not yet waited-for command of an async member. */
struct pend {
	struct rep *r;
	uint64_t lba;
	uint32_t n;
	const void *buf;
	uint64_t sum;         /* buffer checksum at start: the buffer must not change */
	unsigned flags;
	bool flush;
	bool live;
};
#define MAXPEND 2048

static struct {
	struct nvx_nexus *n;  /* for the read-side invariant */
	bool refuse;          /* next commit is refused (another Nexus took over) */
	int commits;
	uint32_t ids[NVX_NEXUS_MAX_PGS][NVX_NEXUS_MAX_MEMBERS];
	uint32_t cnt[NVX_NEXUS_MAX_PGS];
	int bad_reads;        /* reads served by a member that is not IN_SYNC */
	uint64_t check_reads; /* reads of rebuilding members (rebuild stale-data checks) */
	int empty_commits;
	uint64_t moff;        /* persist mode: member block of client block 0 */
	int crash_in;         /* >0: the Nexus dies during that many-th member write */
	bool frozen;          /* the Nexus died: its member I/O and commits have no effect */
	struct pend pend[MAXPEND];
	int outstanding;      /* started, not yet waited for */
	int max_outstanding;
	int out_at_sync;      /* most async commands in flight while a sync member wrote */
	bool in_wait;
	int bad_waits;        /* wait on an unknown or finished tag */
	int buf_changed;      /* a write buffer changed between start and wait */
	int start_fails;
	bool conc;            /* callers are ULTs: a wait first lets others run (random order) */
	struct nvx_rng yr;
	/* Parallel rebuild tests (Phase 3.2): synchronous member I/O also lets others run,
	 * like a remote command does; a write of hold_rep at block hold_lba waits while hold. */
	bool sync_yield;
	bool hold, held;
	const struct rep *hold_rep;
	uint64_t hold_lba;
} R;

static void
sync_io_yield(const struct rep *r, uint64_t lba, bool write)
{
	if (!R.conc || R.in_wait) {
		return;
	}
	while (write && R.hold && r == R.hold_rep && lba == R.hold_lba) {
		R.held = true;
		ABT_thread_yield();
	}
	if (R.sync_yield) {
		for (uint64_t k = nvx_rng_below(&R.yr, 3); k > 0; k--) {
			ABT_thread_yield();
		}
	}
}

/* Concurrency hooks for the Nexus (opts.yield/self) when R.conc. */
static void
t_yield(void *ctx)
{
	(void)ctx;
	ABT_thread_yield();
}

static void *
t_self(void *ctx)
{
	ABT_thread t = ABT_THREAD_NULL;

	(void)ctx;
	ABT_self_get_thread(&t);
	return (void *)t;
}

static int
rep_commit(void *ctx, uint32_t pg, const uint32_t *ids, uint32_t count)
{
	(void)ctx;
	if (R.frozen) {
		return 0;
	}
	if (count == 0) {
		R.empty_commits++;
	}
	if (R.refuse) {
		return -1;
	}
	R.commits++;
	R.cnt[pg] = count;
	memcpy(R.ids[pg], ids, count * sizeof(*ids));
	return 0;
}

static void
rep_init(struct rep *r, uint32_t id, uint64_t blocks)
{
	memset(r, 0, sizeof(*r));
	r->id = id;
	r->blocks = blocks;
	r->grain = calloc(blocks / GB + 1, sizeof(*r->grain));
	r->dur = calloc(blocks / GB + 1, sizeof(*r->dur));
	r->vd = calloc(blocks / GB + 1, sizeof(*r->vd));
	CU_ASSERT_PTR_NOT_NULL_FATAL(r->grain && r->dur && r->vd);
}

static void
rep_fini(struct rep *r)
{
	for (uint64_t g = 0; g <= r->blocks / GB; g++) {
		free(r->grain[g]);
		free(r->dur[g]);
	}
	free(r->grain);
	free(r->dur);
	free(r->vd);
	free(r->vlist);
	free(r->lostb);
}

/* The grain's current content becomes durable. */
static void
rep_persist_grain(struct rep *r, uint64_t g)
{
	if (!r->grain[g]) {
		free(r->dur[g]);
		r->dur[g] = NULL;
	} else {
		if (!r->dur[g]) {
			r->dur[g] = malloc((size_t)GB * BS);
			CU_ASSERT_PTR_NOT_NULL_FATAL(r->dur[g]);
		}
		memcpy(r->dur[g], r->grain[g], (size_t)GB * BS);
	}
	r->vd[g] = false;
}

/* FLUSH: everything written so far is durable. */
static void
rep_persist_all(struct rep *r)
{
	for (uint64_t i = 0; i < r->nv; i++) {
		if (r->vd[r->vlist[i]]) {
			rep_persist_grain(r, r->vlist[i]);
		}
	}
	r->nv = 0;
}

/* Power loss: every unflushed grain goes back to its durable content. */
static void
rep_power_loss(struct rep *r)
{
	for (uint64_t i = 0; i < r->nv; i++) {
		uint64_t g = r->vlist[i];

		if (!r->vd[g]) {
			continue;
		}
		if (!r->dur[g]) {
			free(r->grain[g]);
			r->grain[g] = NULL;
		} else {
			memcpy(r->grain[g], r->dur[g], (size_t)GB * BS);
		}
		r->vd[g] = false;
		for (uint64_t b = 0; b < GB; b++) {
			uint64_t lba = g * GB + b;

			if (lba < R.moff || lba - R.moff >= r->blocks - R.moff) {
				continue;
			}
			if (r->nlost == r->lostcap) {
				r->lostcap = r->lostcap ? 2 * r->lostcap : 1024;
				r->lostb = realloc(r->lostb, r->lostcap * sizeof(*r->lostb));
				CU_ASSERT_PTR_NOT_NULL_FATAL(r->lostb);
			}
			r->lostb[r->nlost++] = lba - R.moff;
		}
	}
	r->nv = 0;
	r->lost = true;
	r->broken = true;
}

static uint8_t *
rep_block(struct rep *r, uint64_t lba, bool alloc)
{
	uint8_t **g = &r->grain[lba / GB];

	if (!*g && alloc) {
		*g = calloc(GB, BS);
	}
	return *g ? *g + (lba % GB) * BS : NULL;
}

static void
rep_put(struct rep *r, uint64_t lba, uint32_t n, const uint8_t *buf)
{
	static const uint8_t zero[BS];

	for (uint32_t i = 0; i < n; i++) {
		const uint8_t *src = buf + (size_t)i * BS;
		/* Zeroes into an unallocated grain change nothing (keeps rebuilt replicas sparse). */
		uint8_t *b = rep_block(r, lba + i, memcmp(src, zero, BS) != 0);
		uint64_t g = (lba + i) / GB;

		if (!b) {
			continue;
		}
		memcpy(b, src, BS);
		if (!r->vd[g]) {
			r->vd[g] = true;
			if (r->nv == r->vcap) {
				r->vcap = r->vcap ? 2 * r->vcap : 1024;
				r->vlist = realloc(r->vlist, r->vcap * sizeof(*r->vlist));
				CU_ASSERT_PTR_NOT_NULL_FATAL(r->vlist);
			}
			r->vlist[r->nv++] = g;
		}
	}
}

static void
rep_get(struct rep *r, uint64_t lba, uint32_t n, uint8_t *buf)
{
	for (uint32_t i = 0; i < n; i++) {
		uint8_t *b = rep_block(r, lba + i, false);

		if (b) {
			memcpy(buf + (size_t)i * BS, b, BS);
		} else {
			memset(buf + (size_t)i * BS, 0, BS);
		}
	}
}

static enum nvx_nexus_member_state
state_of(struct nvx_nexus *n, uint32_t pg, uint32_t id)
{
	struct nvx_nexus_member_info mi[NVX_NEXUS_MAX_MEMBERS];
	int c = nvx_nexus_get_members(n, pg, mi, NVX_NEXUS_MAX_MEMBERS);

	for (int k = 0; k < c; k++) {
		if (mi[k].id == id) {
			return mi[k].state;
		}
	}
	return (enum nvx_nexus_member_state)-1;
}

static int
rep_read(void *ctx, uint64_t lba, uint32_t n, void *buf)
{
	struct rep *r = ctx;

	sync_io_yield(r, lba, false);
	r->reads++;
	if (R.frozen) {
		memset(buf, 0, (size_t)n * BS);
		return 0;
	}
	if (R.n && lba >= R.moff) {
		uint32_t pg = nvx_nexus_segment_to_pg(nvx_nexus_get_layout_uuid(R.n), (lba - R.moff) / SEG_BLOCKS,
						      nvx_nexus_get_pg_count(R.n));

		enum nvx_nexus_member_state st = state_of(R.n, pg, r->id);

		if (st == NVX_NEXUS_REBUILDING) {
			/* Only the rebuild's stale-data check may read a rebuilding member, and it
			 * counts every such read before making it. */
			struct nvx_nexus_stats ns;

			nvx_nexus_get_stats(R.n, &ns);
			if (++R.check_reads > ns.rebuild_zero_checks) {
				R.bad_reads++;
			}
		} else if (st != NVX_NEXUS_IN_SYNC) {
			R.bad_reads++;
		}
	}
	if (r->broken) {
		return -EIO;
	}
	if (lba + n > r->blocks) {
		return -EINVAL;
	}
	if (r->corrupt && r->corrupt_lba >= lba && r->corrupt_lba < lba + n) {
		return -EIO;
	}
	rep_get(r, lba, n, buf);
	return 0;
}

static int
rep_write(void *ctx, uint64_t lba, uint32_t n, const void *buf, unsigned flags)
{
	struct rep *r = ctx;

	sync_io_yield(r, lba, true);
	r->writes++;
	if (!R.in_wait && R.outstanding > R.out_at_sync) {
		R.out_at_sync = R.outstanding;
	}
	if (R.frozen) {
		return 0;
	}
	if (lba + n > r->blocks) {
		return -EINVAL;
	}
	if (R.crash_in > 0 && --R.crash_in == 0) {
		/* The Nexus dies while this write is in flight: half of it lands. */
		if (!r->broken) {
			rep_put(r, lba, n / 2, buf);
		}
		R.frozen = true;
		return 0;
	}
	if (r->fail_meta && lba < R.moff) {
		return -EIO;
	}
	if (r->broken) {
		if (r->torn && n > 1) {
			rep_put(r, lba, n / 2, buf);
		}
		return -EIO;
	}
	rep_put(r, lba, n, buf);
	if (r->corrupt && r->corrupt_lba >= lba && r->corrupt_lba < lba + n) {
		r->corrupt = false;
	}
	if (flags & NVX_NEXUS_FUA) {
		for (uint64_t g = lba / GB; g <= (lba + n - 1) / GB; g++) {
			rep_persist_grain(r, g);
		}
	}
	return 0;
}

static int
rep_flush(void *ctx)
{
	struct rep *r = ctx;

	if (R.frozen) {
		return 0;
	}
	if (r->broken || r->fail_flush) {
		return r->broken ? -EIO : r->fail_flush;
	}
	rep_persist_all(r);
	return 0;
}

static uint64_t
buf_sum(const void *buf, size_t len)
{
	const uint8_t *b = buf;
	uint64_t h = 1469598103934665603ull;

	for (size_t i = 0; i < len; i++) {
		h = (h ^ b[i]) * 1099511628211ull;
	}
	return h;
}

static int
rep_start(struct rep *r, bool flush, uint64_t lba, uint32_t n, const void *buf, unsigned flags, uint64_t *tag)
{
	uint32_t i;

	if (r->broken && r->async && !flush && (lba ^ n) % 7 == 0) {
		/* A dead connection can refuse the command outright. */
		R.start_fails++;
		return -EIO;
	}
	for (i = 0; i < MAXPEND && R.pend[i].live; i++) {
	}
	CU_ASSERT_FATAL(i < MAXPEND);
	R.pend[i] = (struct pend){ .r = r, .lba = lba, .n = n, .buf = buf, .flags = flags, .flush = flush,
				   .live = true, .sum = flush ? 0 : buf_sum(buf, (size_t)n * BS) };
	*tag = 1000 + i;
	if (++R.outstanding > R.max_outstanding) {
		R.max_outstanding = R.outstanding;
	}
	return 0;
}

static int
rep_start_write(void *ctx, uint64_t lba, uint32_t n, const void *buf, unsigned flags, uint64_t *tag)
{
	return rep_start(ctx, false, lba, n, buf, flags, tag);
}

static int
rep_start_flush(void *ctx, uint64_t *tag)
{
	return rep_start(ctx, true, 0, 0, NULL, 0, tag);
}

/* The command takes effect when the Nexus waits for it (in flight until then). */
static int
rep_wait(void *ctx, uint64_t tag)
{
	struct pend *p;
	int rc;

	if (tag < 1000 || tag >= 1000 + MAXPEND || !R.pend[tag - 1000].live || R.pend[tag - 1000].r != ctx) {
		R.bad_waits++;
		return -EIO;
	}
	p = &R.pend[tag - 1000];
	if (R.conc) {
		/* Other callers run meanwhile: commands complete in a random order. */
		for (uint64_t k = nvx_rng_below(&R.yr, 4); k > 0; k--) {
			ABT_thread_yield();
		}
	}
	if (!p->flush && buf_sum(p->buf, (size_t)p->n * BS) != p->sum) {
		R.buf_changed++;
	}
	R.in_wait = true;
	rc = p->flush ? rep_flush(p->r) : rep_write(p->r, p->lba, p->n, p->buf, p->flags);
	R.in_wait = false;
	p->live = false;
	R.outstanding--;
	return rc;
}

static struct nvx_nexus_member
rep_member(struct rep *r, bool local)
{
	struct nvx_nexus_member m = {
		.id = r->id,
		.local = local,
		.target = { .ctx = r, .read = rep_read, .write = rep_write, .flush = rep_flush },
	};

	if (r->async) {
		m.target.start_write = rep_start_write;
		m.target.start_flush = rep_start_flush;
		m.target.wait = rep_wait;
	}
	return m;
}

/* After every Nexus call: nothing left in flight, no misuse of the async interface. */
static void
async_check(void)
{
	CU_ASSERT_EQUAL(R.outstanding, 0);
	CU_ASSERT_EQUAL(R.bad_waits, 0);
	CU_ASSERT_EQUAL(R.buf_changed, 0);
}

/* Block content: lba and a version, so any block can be checked without a copy. */
static void
fill_block(uint8_t *b, uint64_t lba, uint32_t ver)
{
	for (size_t i = 0; i < BS; i += 8) {
		uint64_t v = lba * 0x9e3779b97f4a7c15ull ^ ((uint64_t)ver << 20) ^ i;

		memcpy(b + i, &v, 8);
	}
}

static struct nvx_nexus *
repl_nexus_key(uint64_t blocks, uint32_t pg_count, struct rep *reps, uint32_t nrep, const uint8_t *key)
{
	struct nvx_nexus_opts o = { .size_blocks = blocks, .pg_count = pg_count, .commit_in_sync = rep_commit,
		.xts_key = key };
	struct nvx_nexus_member m[NVX_NEXUS_MAX_MEMBERS];
	struct nvx_nexus *n = NULL;

	memcpy(o.volume_uuid, g_uuid, sizeof(g_uuid));
	memset(&R, 0, sizeof(R));
	CU_ASSERT_EQUAL_FATAL(nvx_nexus_create(&n, &o), 0);
	for (uint32_t i = 0; i < nrep; i++) {
		m[i] = rep_member(&reps[i], i == 0);
	}
	for (uint32_t pg = 0; pg < nvx_nexus_get_pg_count(n); pg++) {
		CU_ASSERT_EQUAL_FATAL(nvx_nexus_set_members(n, pg, m, nrep), 0);
		/* The control plane's record that set_members reflects. */
		R.cnt[pg] = nrep;
		for (uint32_t i = 0; i < nrep; i++) {
			R.ids[pg][i] = m[i].id;
		}
	}
	R.n = n;
	return n;
}

static struct nvx_nexus *
repl_nexus(uint64_t blocks, uint32_t pg_count, struct rep *reps, uint32_t nrep)
{
	return repl_nexus_key(blocks, pg_count, reps, nrep, NULL);
}

static bool
rep_equal(struct rep *a, struct rep *b, uint64_t lba, uint32_t n)
{
	uint8_t x[BS], y[BS];

	for (uint32_t i = 0; i < n; i++) {
		rep_get(a, lba + i, 1, x);
		rep_get(b, lba + i, 1, y);
		if (memcmp(x, y, BS)) {
			return false;
		}
	}
	return true;
}

/*
 * Remote (async) members get their write before the local one runs, so all copies are in
 * flight together; the buffer stays untouched until every one completed; a remote that
 * fails (at start or at completion) is ejected like a local one.
 */
static struct nvx_nexus *pnexus(uint64_t blocks, uint32_t pg_count, struct rep *reps, uint32_t nrep,
				const struct nvx_nexus_pg_in_sync *in_sync, struct nvx_nexus_recovery *rec,
				int *start_rc);

static void
test_repl_async_fanout(void)
{
	const uint64_t blocks = 4096;
	struct rep r[3];
	struct nvx_nexus *n;
	struct nvx_nexus_stats st;
	uint8_t buf[16 * BS];

	for (uint32_t i = 0; i < 3; i++) {
		rep_init(&r[i], 10 + i, blocks);
	}
	r[1].async = r[2].async = true;
	n = repl_nexus(blocks, 1, r, 3);
	for (uint32_t i = 0; i < 16; i++) {
		fill_block(buf + i * BS, 64 + i, 1);
	}
	CU_ASSERT_EQUAL(nvx_nexus_write(n, 64, 16, buf, 0), 0);
	CU_ASSERT_EQUAL(R.out_at_sync, 2);       /* both remotes in flight during the local write */
	CU_ASSERT_EQUAL(R.max_outstanding, 2);
	async_check();
	CU_ASSERT_TRUE(rep_equal(&r[0], &r[1], 0, 200) && rep_equal(&r[0], &r[2], 0, 200));
	CU_ASSERT_EQUAL(r[1].writes, 1);
	CU_ASSERT_EQUAL(nvx_nexus_flush(n), 0);
	async_check();

	/* A remote fails at completion: ejected before the ack. */
	r[2].broken = true;
	fill_block(buf, 64, 2);
	CU_ASSERT_EQUAL(nvx_nexus_write(n, 64, 1, buf, 0), 0);
	async_check();
	CU_ASSERT_EQUAL(state_of(n, 0, 12), NVX_NEXUS_OUT);
	CU_ASSERT_TRUE(rep_equal(&r[0], &r[1], 64, 1));
	/* A remote refuses the command at start (lba ^ n divisible by 7): ejected too. */
	r[1].broken = true;
	fill_block(buf, 6, 2);
	CU_ASSERT_EQUAL(nvx_nexus_write(n, 6, 1, buf, 0), 0);      /* 6 ^ 1 = 7 */
	async_check();
	CU_ASSERT_EQUAL(R.start_fails, 1);
	CU_ASSERT_EQUAL(state_of(n, 0, 11), NVX_NEXUS_OUT);
	CU_ASSERT_EQUAL(state_of(n, 0, 10), NVX_NEXUS_IN_SYNC);
	nvx_nexus_get_stats(n, &st);
	CU_ASSERT_EQUAL(st.ejections, 2);
	nvx_nexus_destroy(n);

	/* Persist mode: intent bits and headers fan out the same way. */
	for (uint32_t i = 0; i < 3; i++) {
		rep_fini(&r[i]);
		rep_init(&r[i], 10 + i, NVX_NEXUS_META_BLOCKS + blocks);
	}
	r[1].async = r[2].async = true;
	memset(&R, 0, sizeof(R));
	n = pnexus(blocks, 1, r, 3, NULL, NULL, NULL);
	CU_ASSERT_EQUAL(R.out_at_sync, 2);       /* the new-volume header */
	R.out_at_sync = 0;
	fill_block(buf, 5, 1);
	CU_ASSERT_EQUAL(nvx_nexus_write(n, 5, 1, buf, NVX_NEXUS_FUA), 0);
	CU_ASSERT_EQUAL(R.out_at_sync, 2);
	async_check();
	nvx_nexus_get_stats(n, &st);
	CU_ASSERT_EQUAL(st.intent_persists, 1);
	CU_ASSERT_TRUE(rep_equal(&r[0], &r[1], NVX_NEXUS_META_BLOCKS + 5, 1));
	CU_ASSERT_TRUE(rep_equal(&r[0], &r[2], 0, 1100));     /* headers and intent blocks */
	CU_ASSERT_EQUAL(nvx_nexus_tick(n, 10000), 0);
	async_check();
	nvx_nexus_destroy(n);
	for (uint32_t i = 0; i < 3; i++) {
		rep_fini(&r[i]);
	}
}

/* Check every member holds version ver of [lba, lba+cnt). */
static bool
reps_hold(struct rep *r, uint32_t nrep, uint64_t moff, uint64_t lba, uint32_t cnt, uint32_t ver)
{
	uint8_t want[BS], got[BS];

	for (uint32_t i = 0; i < nrep; i++) {
		for (uint32_t b = 0; b < cnt; b++) {
			fill_block(want, lba + b, ver);
			rep_get(&r[i], moff + lba + b, 1, got);
			if (memcmp(want, got, BS)) {
				return false;
			}
		}
	}
	return true;
}

/*
 * Batch writes: disjoint writes go out together (one wave), an overlapping write waits
 * for the earlier one, so every member ends with the batch-order result; a member that
 * fails is ejected once; in persist mode one intent update covers the wave.
 */
static void
test_repl_batch(void)
{
	const uint64_t blocks = 4096;
	struct rep r[3];
	struct nvx_nexus *n;
	struct nvx_nexus_stats st;
	uint8_t b[6][16 * BS];
	struct nvx_nexus_wreq w[6] = {
		{ .lba = 0, .nblocks = 16 },  { .lba = 32, .nblocks = 16 }, { .lba = 8, .nblocks = 4 },
		{ .lba = 100, .nblocks = 1 }, { .lba = 0, .nblocks = 4 },   { .lba = blocks, .nblocks = 1 },
	};
	const uint32_t ver[6] = { 1, 1, 2, 1, 3, 1 };

	for (uint32_t i = 0; i < 3; i++) {
		rep_init(&r[i], 10 + i, blocks);
	}
	r[1].async = r[2].async = true;
	n = repl_nexus(blocks, 1, r, 3);
	for (uint32_t k = 0; k < 6; k++) {
		for (uint32_t i = 0; i < w[k].nblocks && w[k].lba + i < blocks; i++) {
			fill_block(b[k] + i * BS, w[k].lba + i, ver[k]);
		}
		w[k].buf = b[k];
	}
	CU_ASSERT_EQUAL(nvx_nexus_write_batch(n, w, 6), 0);
	async_check();
	for (uint32_t k = 0; k < 5; k++) {
		CU_ASSERT_EQUAL(w[k].rc, 0);
	}
	CU_ASSERT_EQUAL(w[5].rc, -EINVAL);
	/* Wave 1 = writes 0, 1, 3: three chunks to two remote members, all in flight at once. */
	CU_ASSERT_EQUAL(R.max_outstanding, 6);
	CU_ASSERT_EQUAL(R.out_at_sync, 6);
	CU_ASSERT_TRUE(reps_hold(r, 3, 0, 0, 4, 3));
	CU_ASSERT_TRUE(reps_hold(r, 3, 0, 4, 4, 1));
	CU_ASSERT_TRUE(reps_hold(r, 3, 0, 8, 4, 2));
	CU_ASSERT_TRUE(reps_hold(r, 3, 0, 12, 4, 1));
	CU_ASSERT_TRUE(reps_hold(r, 3, 0, 32, 16, 1));
	CU_ASSERT_TRUE(reps_hold(r, 3, 0, 100, 1, 1));
	nvx_nexus_get_stats(n, &st);
	CU_ASSERT_EQUAL(st.writes, 5);

	/* A remote fails under a batch: ejected by one commit, every write acknowledged. */
	r[2].broken = true;
	for (uint32_t k = 0; k < 3; k++) {
		w[k].rc = 99;
	}
	CU_ASSERT_EQUAL(nvx_nexus_write_batch(n, w, 3), 0);
	async_check();
	CU_ASSERT(w[0].rc == 0 && w[1].rc == 0 && w[2].rc == 0);
	CU_ASSERT_EQUAL(state_of(n, 0, 12), NVX_NEXUS_OUT);
	CU_ASSERT_EQUAL(R.commits, 1);
	CU_ASSERT_EQUAL(nvx_nexus_get_members(n, 0, (struct nvx_nexus_member_info[NVX_NEXUS_MAX_MEMBERS]){}, 5), 3);
	nvx_nexus_destroy(n);

	/* Persist mode: one durable intent update for a wave of writes to four new grains. */
	for (uint32_t i = 0; i < 3; i++) {
		rep_fini(&r[i]);
		rep_init(&r[i], 10 + i, NVX_NEXUS_META_BLOCKS + blocks);
	}
	r[1].async = r[2].async = true;
	memset(&R, 0, sizeof(R));
	n = pnexus(blocks, 1, r, 3, NULL, NULL, NULL);
	for (uint32_t k = 0; k < 4; k++) {
		w[k] = (struct nvx_nexus_wreq){ .lba = 64 * k, .nblocks = 1, .buf = b[k] };
		fill_block(b[k], 64 * k, 7);
	}
	CU_ASSERT_EQUAL(nvx_nexus_write_batch(n, w, 4), 0);
	async_check();
	nvx_nexus_get_stats(n, &st);
	CU_ASSERT_EQUAL(st.intent_persists, 1);
	CU_ASSERT_EQUAL(st.intent_sets, 4);
	for (uint32_t k = 0; k < 4; k++) {
		CU_ASSERT_EQUAL(w[k].rc, 0);
		CU_ASSERT_TRUE(reps_hold(r, 3, NVX_NEXUS_META_BLOCKS, 64 * k, 1, 7));
	}
	nvx_nexus_destroy(n);
	for (uint32_t i = 0; i < 3; i++) {
		rep_fini(&r[i]);
	}
}

/* Writes reach every member; a failed member is ejected before the ack; rejoin copies only what it missed. */
static void
test_repl_eject_rejoin(void)
{
	const uint64_t blocks = 4096;
	struct rep r[3];
	struct nvx_nexus *n;
	struct nvx_nexus_stats st;
	struct nvx_nexus_member_info mi[NVX_NEXUS_MAX_MEMBERS];
	uint8_t buf[8 * BS], out[8 * BS];
	uint64_t left = 0;

	for (uint32_t i = 0; i < 3; i++) {
		rep_init(&r[i], 10 + i, blocks);
	}
	n = repl_nexus(blocks, 1, r, 3);
	for (uint32_t i = 0; i < 8; i++) {
		fill_block(buf + i * BS, 100 + i, 1);
	}
	CU_ASSERT_EQUAL(nvx_nexus_write(n, 100, 8, buf, 0), 0);
	CU_ASSERT_TRUE(rep_equal(&r[0], &r[1], 0, 200) && rep_equal(&r[0], &r[2], 0, 200));
	CU_ASSERT_EQUAL(R.commits, 0);

	/* Member 12 fails: ejected through one commit of {10, 11}, then the write is acked. */
	r[2].broken = true;
	CU_ASSERT_EQUAL(nvx_nexus_write(n, 100, 8, buf, 0), 0);
	CU_ASSERT_EQUAL(R.commits, 1);
	CU_ASSERT_EQUAL(R.cnt[0], 2);
	CU_ASSERT_TRUE(R.ids[0][0] == 10 && R.ids[0][1] == 11);
	CU_ASSERT_EQUAL(state_of(n, 0, 12), NVX_NEXUS_OUT);
	/* While OUT it gets no I/O; its missed grains are recorded (grain 6, then 62). */
	r[2].broken = false;
	uint64_t w = r[2].writes;

	for (uint32_t i = 0; i < 8; i++) {
		fill_block(buf + i * BS, 1000 + i, 2);
	}
	CU_ASSERT_EQUAL(nvx_nexus_write(n, 1000, 8, buf, 0), 0);   /* grain 62 */
	CU_ASSERT_EQUAL(r[2].writes, w);
	CU_ASSERT_EQUAL(nvx_nexus_get_members(n, 0, mi, NVX_NEXUS_MAX_MEMBERS), 3);
	CU_ASSERT_EQUAL(mi[2].degraded_grains, 2);
	CU_ASSERT_EQUAL(nvx_nexus_read(n, 1000, 8, out), 0);
	CU_ASSERT_EQUAL(memcmp(buf, out, sizeof(buf)), 0);
	CU_ASSERT_EQUAL(r[2].reads, 0);
	/* Rebuild: REBUILDING members are never read and leave only after a commit. */
	CU_ASSERT_EQUAL(nvx_nexus_rebuild(n, 0, 12, 1, &left), -EINVAL);
	CU_ASSERT_EQUAL(nvx_nexus_rejoin(n, 0, 12), 0);
	CU_ASSERT_EQUAL(nvx_nexus_rebuild(n, 0, 12, 1, &left), 0);
	CU_ASSERT_EQUAL(left, 1);
	CU_ASSERT_EQUAL(state_of(n, 0, 12), NVX_NEXUS_REBUILDING);
	CU_ASSERT_EQUAL(nvx_nexus_rebuild(n, 0, 12, 100, &left), 0);
	CU_ASSERT_EQUAL(left, 0);
	CU_ASSERT_EQUAL(state_of(n, 0, 12), NVX_NEXUS_IN_SYNC);
	CU_ASSERT_EQUAL(R.commits, 2);
	CU_ASSERT_EQUAL(R.cnt[0], 3);
	CU_ASSERT_TRUE(rep_equal(&r[0], &r[2], 0, blocks));
	nvx_nexus_get_stats(n, &st);
	CU_ASSERT_EQUAL(st.ejections, 1);
	CU_ASSERT_EQUAL(st.rejoins, 1);
	CU_ASSERT_EQUAL(st.rebuild_grains, 2);
	CU_ASSERT_EQUAL(R.bad_reads, 0);
	nvx_nexus_destroy(n);
	for (uint32_t i = 0; i < 3; i++) {
		rep_fini(&r[i]);
	}
}

/* A replaced disk's member is rebuilt as a whole, even when it was still in sync. */
static void
test_repl_rejoin_full(void)
{
	const uint64_t blocks = 4096;
	struct rep r[3];
	struct nvx_nexus *n;
	uint8_t buf[8 * BS];
	uint64_t left = 0;

	for (uint32_t i = 0; i < 3; i++) {
		rep_init(&r[i], 20 + i, blocks);
	}
	n = repl_nexus(blocks, 1, r, 3);
	for (uint32_t i = 0; i < 8; i++) {
		fill_block(buf + i * BS, 200 + i, 3);
	}
	CU_ASSERT_EQUAL(nvx_nexus_write(n, 0, 8, buf, 0), 0);
	r[2].broken = true;
	CU_ASSERT_EQUAL(nvx_nexus_write(n, 1000, 8, buf, 0), 0);
	CU_ASSERT_EQUAL(state_of(n, 0, 22), NVX_NEXUS_OUT);
	r[2].broken = false;
	CU_ASSERT_EQUAL(nvx_nexus_rejoin_full(n, 0, 22), 0);
	CU_ASSERT_EQUAL(state_of(n, 0, 22), NVX_NEXUS_REBUILDING);
	do {
		CU_ASSERT_EQUAL(nvx_nexus_rebuild(n, 0, 22, 16, &left), 0);
	} while (left > 0);
	CU_ASSERT_EQUAL(state_of(n, 0, 22), NVX_NEXUS_IN_SYNC);
	CU_ASSERT_TRUE(rep_equal(&r[0], &r[2], 0, blocks));
	/* Now an in-sync member: a full rejoin drops it first, then rebuilds everything. */
	CU_ASSERT_EQUAL(nvx_nexus_rejoin_full(n, 0, 21), 0);
	CU_ASSERT_EQUAL(state_of(n, 0, 21), NVX_NEXUS_REBUILDING);
	do {
		CU_ASSERT_EQUAL(nvx_nexus_rebuild(n, 0, 21, 16, &left), 0);
	} while (left > 0);
	CU_ASSERT_EQUAL(state_of(n, 0, 21), NVX_NEXUS_IN_SYNC);
	CU_ASSERT_TRUE(rep_equal(&r[0], &r[1], 0, blocks));
	nvx_nexus_destroy(n);
	for (uint32_t i = 0; i < 3; i++) {
		rep_fini(&r[i]);
	}
}

/* Encryption at rest: client plaintext is encrypted before fan-out, decrypted after read,
 * batches leave caller buffers untouched, rebuild copies raw ciphertext, and TRIM is refused. */
static void
test_encryption(void)
{
	const uint64_t blocks = 4096;
	struct rep r[2];
	struct nvx_nexus *n;
	uint8_t key[NVX_XTS_KEY_SIZE], buf[8 * BS], orig[8 * BS], out[8 * BS], expected[8 * BS];
	struct nvx_xts x;
	uint8_t b[2][4 * BS];
	struct nvx_nexus_wreq w[2];
	uint64_t left = 0;

	for (uint32_t i = 0; i < NVX_XTS_KEY_SIZE; i++) {
		key[i] = (uint8_t)(0x20 + i * 7);
	}
	CU_ASSERT_EQUAL(nvx_xts_init(&x, key), 0);
	rep_init(&r[0], 10, blocks);
	rep_init(&r[1], 11, blocks);
	n = repl_nexus_key(blocks, 1, r, 2, key);
	CU_ASSERT_TRUE(nvx_nexus_is_encrypted(n));

	for (uint32_t i = 0; i < 8; i++) {
		fill_block(buf + i * BS, 100 + i, 1);
	}
	memcpy(orig, buf, sizeof(buf));
	CU_ASSERT_EQUAL(nvx_nexus_write(n, 100, 8, buf, 0), 0);
	CU_ASSERT_EQUAL(memcmp(buf, orig, sizeof(buf)), 0);
	CU_ASSERT_EQUAL(nvx_xts_encrypt(&x, 100, 8, orig, expected), 0);
	CU_ASSERT_TRUE(memcmp(expected, orig, sizeof(expected)) != 0);
	for (uint32_t i = 0; i < 8; i++) {
		uint8_t got[BS];

		rep_get(&r[0], 100 + i, 1, got);
		CU_ASSERT_EQUAL(memcmp(got, expected + i * BS, BS), 0);
		rep_get(&r[1], 100 + i, 1, got);
		CU_ASSERT_EQUAL(memcmp(got, expected + i * BS, BS), 0);
	}
	CU_ASSERT_EQUAL(nvx_nexus_read(n, 100, 8, out), 0);
	CU_ASSERT_EQUAL(memcmp(out, orig, sizeof(out)), 0);

	/* Batch: two disjoint chunks, caller buffers unchanged, each LBA uses its own tweak. */
	for (uint32_t k = 0; k < 2; k++) {
		for (uint32_t i = 0; i < 4; i++) {
			fill_block(b[k] + i * BS, 200 + k * 8 + i, 2);
		}
		w[k] = (struct nvx_nexus_wreq){ .lba = 200 + k * 8, .nblocks = 4, .buf = b[k] };
	}
	uint8_t b0[4 * BS], b1[4 * BS];

	memcpy(b0, b[0], sizeof(b0));
	memcpy(b1, b[1], sizeof(b1));
	CU_ASSERT_EQUAL(nvx_nexus_write_batch(n, w, 2), 0);
	CU_ASSERT_EQUAL(w[0].rc, 0);
	CU_ASSERT_EQUAL(w[1].rc, 0);
	CU_ASSERT_EQUAL(memcmp(b[0], b0, sizeof(b0)), 0);
	CU_ASSERT_EQUAL(memcmp(b[1], b1, sizeof(b1)), 0);
	CU_ASSERT_EQUAL(nvx_xts_encrypt(&x, 200, 4, b0, expected), 0);
	for (uint32_t i = 0; i < 4; i++) {
		uint8_t got[BS];

		rep_get(&r[0], 200 + i, 1, got);
		CU_ASSERT_EQUAL(memcmp(got, expected + i * BS, BS), 0);
	}
	CU_ASSERT_EQUAL(nvx_xts_encrypt(&x, 208, 4, b1, expected), 0);
	for (uint32_t i = 0; i < 4; i++) {
		uint8_t got[BS];

		rep_get(&r[0], 208 + i, 1, got);
		CU_ASSERT_EQUAL(memcmp(got, expected + i * BS, BS), 0);
	}
	CU_ASSERT_EQUAL(nvx_nexus_read(n, 200, 4, out), 0);
	CU_ASSERT_EQUAL(memcmp(out, b0, sizeof(b0)), 0);
	CU_ASSERT_EQUAL(nvx_nexus_read(n, 208, 4, out), 0);
	CU_ASSERT_EQUAL(memcmp(out, b1, sizeof(b1)), 0);

	/* Rebuild copies ciphertext bit for bit; a later read still yields plaintext once. */
	r[1].broken = true;
	for (uint32_t i = 0; i < 8; i++) {
		fill_block(buf + i * BS, 1000 + i, 3);
	}
	CU_ASSERT_EQUAL(nvx_nexus_write(n, 1000, 8, buf, 0), 0);
	CU_ASSERT_EQUAL(state_of(n, 0, 11), NVX_NEXUS_OUT);
	r[1].broken = false;
	CU_ASSERT_EQUAL(nvx_nexus_rejoin(n, 0, 11), 0);
	while (left || state_of(n, 0, 11) == NVX_NEXUS_REBUILDING) {
		CU_ASSERT_EQUAL(nvx_nexus_rebuild(n, 0, 11, 16, &left), 0);
		if (!left) {
			break;
		}
	}
	CU_ASSERT_EQUAL(state_of(n, 0, 11), NVX_NEXUS_IN_SYNC);
	CU_ASSERT_TRUE(rep_equal(&r[0], &r[1], 0, blocks));
	CU_ASSERT_EQUAL(nvx_nexus_read(n, 1000, 8, out), 0);
	CU_ASSERT_EQUAL(memcmp(out, buf, sizeof(out)), 0);

	/* TRIM cannot preserve XTS plaintext zero semantics without re-encrypting. */
	CU_ASSERT_EQUAL(nvx_nexus_unmap(n, 0, 1), -ENOTSUP);
	nvx_nexus_destroy(n);
	nvx_xts_wipe(&x);
	rep_fini(&r[0]);
	rep_fini(&r[1]);
}

/* All in-sync members fail: the write fails and nothing is committed. A refused commit fences. */
static void
test_repl_all_fail_and_fence(void)
{
	const uint64_t blocks = 1024;
	struct rep r[2];
	struct nvx_nexus *n;
	uint8_t buf[BS] = { 1 };
	uint64_t left;

	rep_init(&r[0], 1, blocks);
	rep_init(&r[1], 2, blocks);
	n = repl_nexus(blocks, 1, r, 2);
	r[0].broken = r[1].broken = true;
	CU_ASSERT_EQUAL(nvx_nexus_write(n, 0, 1, buf, 0), -EIO);
	CU_ASSERT_EQUAL(nvx_nexus_read(n, 0, 1, buf), -EIO);
	CU_ASSERT_EQUAL(R.commits, 0);
	CU_ASSERT_EQUAL(state_of(n, 0, 1), NVX_NEXUS_IN_SYNC);
	CU_ASSERT_EQUAL(state_of(n, 0, 2), NVX_NEXUS_IN_SYNC);
	/* Request errors never eject. */
	r[0].broken = r[1].broken = false;
	CU_ASSERT_EQUAL(nvx_nexus_write(n, blocks, 1, buf, 0), -EINVAL);
	CU_ASSERT_EQUAL(R.commits, 0);
	/* One member fails and the commit is refused: fenced, the write is not acked. */
	r[1].broken = true;
	R.refuse = true;
	CU_ASSERT_EQUAL(nvx_nexus_write(n, 0, 1, buf, 0), -ESTALE);
	CU_ASSERT_TRUE(nvx_nexus_is_fenced(n));
	R.refuse = false;
	r[1].broken = false;
	CU_ASSERT_EQUAL(nvx_nexus_write(n, 0, 1, buf, 0), -ESTALE);
	CU_ASSERT_EQUAL(nvx_nexus_read(n, 0, 1, buf), -ESTALE);
	CU_ASSERT_EQUAL(nvx_nexus_flush(n), -ESTALE);
	CU_ASSERT_EQUAL(nvx_nexus_prepare_write(n, 0, 1), -ESTALE);
	CU_ASSERT_EQUAL(nvx_nexus_rebuild(n, 0, 2, 1, &left), -ESTALE);
	CU_ASSERT_EQUAL(R.empty_commits, 0);
	nvx_nexus_destroy(n);
	rep_fini(&r[0]);
	rep_fini(&r[1]);
}

/* Read failover from the local member; its failed range is rewritten on rebuild. */
static void
test_repl_read_failover(void)
{
	const uint64_t blocks = 1024;
	struct rep r[2];
	struct nvx_nexus *n;
	struct nvx_nexus_stats st;
	struct nvx_nexus_member_info mi[2];
	uint8_t buf[2 * BS], out[2 * BS];
	uint64_t left;

	rep_init(&r[0], 1, blocks);
	rep_init(&r[1], 2, blocks);
	n = repl_nexus(blocks, 1, r, 2);
	fill_block(buf, 40, 1);
	fill_block(buf + BS, 41, 1);
	CU_ASSERT_EQUAL(nvx_nexus_write(n, 40, 2, buf, 0), 0);
	CU_ASSERT_EQUAL(nvx_nexus_read(n, 40, 2, out), 0);
	CU_ASSERT_EQUAL(r[0].reads, 1);   /* local first */
	CU_ASSERT_EQUAL(r[1].reads, 0);
	r[0].broken = true;
	memset(out, 0, sizeof(out));
	CU_ASSERT_EQUAL(nvx_nexus_read(n, 40, 2, out), 0);
	CU_ASSERT_EQUAL(memcmp(buf, out, sizeof(buf)), 0);
	CU_ASSERT_EQUAL(state_of(n, 0, 1), NVX_NEXUS_OUT);
	CU_ASSERT_EQUAL(nvx_nexus_get_members(n, 0, mi, 2), 2);
	CU_ASSERT_EQUAL(mi[0].degraded_grains, 1);
	nvx_nexus_get_stats(n, &st);
	CU_ASSERT_EQUAL(st.read_failovers, 1);
	CU_ASSERT_EQUAL(st.read_repairs, 0);
	CU_ASSERT_EQUAL(st.read_repair_failures, 1);
	CU_ASSERT_EQUAL(st.read_repair_bytes, 0);
	/* The last in-sync member's errors are returned, never ejected. */
	r[1].broken = true;
	CU_ASSERT_EQUAL(nvx_nexus_read(n, 40, 2, out), -EIO);
	CU_ASSERT_EQUAL(state_of(n, 0, 2), NVX_NEXUS_IN_SYNC);
	r[0].broken = r[1].broken = false;
	CU_ASSERT_EQUAL(nvx_nexus_rejoin(n, 0, 1), 0);
	CU_ASSERT_EQUAL(nvx_nexus_rebuild(n, 0, 1, 10, &left), 0);
	CU_ASSERT_EQUAL(state_of(n, 0, 1), NVX_NEXUS_IN_SYNC);
	CU_ASSERT_EQUAL(R.bad_reads, 0);
	nvx_nexus_destroy(n);
	rep_fini(&r[0]);
	rep_fini(&r[1]);
}

/*
 * CRC/data errors on a read are repaired in place from another in-sync copy: the bad
 * members stay IN_SYNC, no degraded grain is marked, and a later read is local again.
 */
static void
test_repl_read_repair(void)
{
	const uint64_t blocks = 1024;
	struct rep r[3];
	struct nvx_nexus *n;
	struct nvx_nexus_stats st;
	struct nvx_nexus_member_info mi[3];
	uint8_t buf[2 * BS], out[2 * BS];

	for (uint32_t i = 0; i < 3; i++) {
		rep_init(&r[i], 10 + i, blocks);
	}
	n = repl_nexus(blocks, 1, r, 3);
	fill_block(buf, 40, 1);
	fill_block(buf + BS, 41, 1);
	CU_ASSERT_EQUAL(nvx_nexus_write(n, 40, 2, buf, 0), 0);
	CU_ASSERT_EQUAL(nvx_nexus_read(n, 40, 2, out), 0);
	CU_ASSERT_EQUAL(memcmp(buf, out, sizeof(buf)), 0);

	/* Corrupt the local copy and one remote copy; the third copy serves and repairs both. */
	r[0].corrupt = true;
	r[0].corrupt_lba = 40;
	r[1].corrupt = true;
	r[1].corrupt_lba = 41;
	memset(out, 0, sizeof(out));
	CU_ASSERT_EQUAL(nvx_nexus_read(n, 40, 2, out), 0);
	CU_ASSERT_EQUAL(memcmp(buf, out, sizeof(buf)), 0);
	CU_ASSERT_FALSE(r[0].corrupt);
	CU_ASSERT_FALSE(r[1].corrupt);
	CU_ASSERT_TRUE(rep_equal(&r[0], &r[1], 40, 2));
	CU_ASSERT_TRUE(rep_equal(&r[0], &r[2], 40, 2));
	CU_ASSERT_EQUAL(state_of(n, 0, 10), NVX_NEXUS_IN_SYNC);
	CU_ASSERT_EQUAL(state_of(n, 0, 11), NVX_NEXUS_IN_SYNC);
	CU_ASSERT_EQUAL(nvx_nexus_get_members(n, 0, mi, 3), 3);
	for (uint32_t i = 0; i < 3; i++) {
		CU_ASSERT_EQUAL(mi[i].state, NVX_NEXUS_IN_SYNC);
		CU_ASSERT_EQUAL(mi[i].degraded_grains, 0);
	}
	nvx_nexus_get_stats(n, &st);
	CU_ASSERT_EQUAL(st.ejections, 0);
	CU_ASSERT_EQUAL(st.read_failovers, 1);
	CU_ASSERT_EQUAL(st.read_repairs, 2);
	CU_ASSERT_EQUAL(st.read_repair_failures, 0);
	CU_ASSERT_EQUAL(st.read_repair_bytes, 4 * BS);

	/* The next read is served locally again and needs no repair. */
	memset(out, 0, sizeof(out));
	CU_ASSERT_EQUAL(nvx_nexus_read(n, 40, 2, out), 0);
	CU_ASSERT_EQUAL(memcmp(buf, out, sizeof(buf)), 0);
	nvx_nexus_get_stats(n, &st);
	CU_ASSERT_EQUAL(st.read_repairs, 2);
	CU_ASSERT_EQUAL(st.read_repair_failures, 0);
	nvx_nexus_destroy(n);
	for (uint32_t i = 0; i < 3; i++) {
		rep_fini(&r[i]);
	}
}

/* Read repair on an encrypted volume copies ciphertext and the caller still gets plaintext. */
static void
test_repl_read_repair_encrypted(void)
{
	const uint64_t blocks = 1024;
	uint8_t key[64], buf[2 * BS], out[2 * BS], raw[2 * BS], peer[2 * BS];
	struct nvx_nexus_stats st;
	struct rep r[2];
	struct nvx_nexus *n;

	for (uint64_t i = 0; i < sizeof(key); i++) {
		key[i] = (uint8_t)(0x21 + i * 17);
	}
	rep_init(&r[0], 1, blocks);
	rep_init(&r[1], 2, blocks);
	n = repl_nexus_key(blocks, 1, r, 2, key);
	fill_block(buf, 120, 4);
	fill_block(buf + BS, 121, 4);
	CU_ASSERT_EQUAL(nvx_nexus_write(n, 120, 2, buf, 0), 0);
	rep_get(&r[0], 120, 2, raw);
	CU_ASSERT_TRUE(memcmp(raw, buf, sizeof(buf)) != 0);
	r[0].corrupt = true;
	r[0].corrupt_lba = 120;
	memset(out, 0, sizeof(out));
	CU_ASSERT_EQUAL(nvx_nexus_read(n, 120, 2, out), 0);
	CU_ASSERT_EQUAL(memcmp(buf, out, sizeof(buf)), 0);
	CU_ASSERT_FALSE(r[0].corrupt);
	rep_get(&r[0], 120, 2, raw);
	rep_get(&r[1], 120, 2, peer);
	CU_ASSERT_EQUAL(memcmp(raw, peer, sizeof(peer)), 0);
	CU_ASSERT_TRUE(memcmp(raw, out, sizeof(out)) != 0);
	CU_ASSERT_EQUAL(state_of(n, 0, 1), NVX_NEXUS_IN_SYNC);
	nvx_nexus_get_stats(n, &st);
	CU_ASSERT_EQUAL(st.ejections, 0);
	CU_ASSERT_EQUAL(st.read_repairs, 1);
	CU_ASSERT_EQUAL(st.read_repair_failures, 0);
	CU_ASSERT_EQUAL(st.read_repair_bytes, 2 * BS);
	memset(out, 0, sizeof(out));
	CU_ASSERT_EQUAL(nvx_nexus_read(n, 120, 2, out), 0);
	CU_ASSERT_EQUAL(memcmp(buf, out, sizeof(buf)), 0);
	nvx_nexus_destroy(n);
	rep_fini(&r[0]);
	rep_fini(&r[1]);
}

/*
 * Striped layout (Phase 3.1): each PG has its own pair of the four replicas. Writes reach
 * only their PG's members, reads come back from them, and a grow keeps the PG count:
 * adding PGs would move segments into PGs whose members never stored them.
 */
static void
test_repl_striped_grow(void)
{
	const uint64_t nseg = 8, blocks = nseg * SEG_BLOCKS, grown = 2 * blocks;
	const uint32_t pgs = 4;
	struct rep r[4];
	struct nvx_nexus_opts o = { .size_blocks = blocks, .pg_count = pgs, .commit_in_sync = rep_commit };
	struct nvx_nexus *n = NULL;
	uint8_t buf[BS], out[BS];

	for (uint32_t i = 0; i < 4; i++) {
		rep_init(&r[i], 1 + i, grown);
	}
	memcpy(o.volume_uuid, g_uuid, sizeof(g_uuid));
	memset(&R, 0, sizeof(R));
	CU_ASSERT_EQUAL_FATAL(nvx_nexus_create(&n, &o), 0);
	for (uint32_t pg = 0; pg < pgs; pg++) {
		struct nvx_nexus_member m[2] = { rep_member(&r[pg], true), rep_member(&r[(pg + 1) % 4], false) };

		CU_ASSERT_EQUAL_FATAL(nvx_nexus_set_members(n, pg, m, 2), 0);
		R.cnt[pg] = 2;
		R.ids[pg][0] = m[0].id;
		R.ids[pg][1] = m[1].id;
	}
	R.n = n;
	for (uint64_t s = 0; s < nseg; s++) {
		uint64_t lba = s * SEG_BLOCKS + 7;
		uint32_t pg = nvx_nexus_segment_to_pg(g_uuid, s, pgs);

		fill_block(buf, lba, 1);
		CU_ASSERT_EQUAL(nvx_nexus_write(n, lba, 1, buf, 0), 0);
		for (uint32_t i = 0; i < 4; i++) {
			bool member = i == pg || i == (pg + 1) % 4;

			CU_ASSERT_EQUAL(r[i].grain[lba / GB] != NULL, member);
		}
		memset(out, 0, sizeof(out));
		CU_ASSERT_EQUAL(nvx_nexus_read(n, lba, 1, out), 0);
		CU_ASSERT_EQUAL(memcmp(buf, out, BS), 0);
	}
	/* Adding PGs to per-PG member sets is refused and changes nothing. */
	CU_ASSERT_EQUAL(nvx_nexus_grow_pgs(n, grown, pgs + 1), -EINVAL);
	CU_ASSERT_EQUAL(nvx_nexus_get_pg_count(n), pgs);
	CU_ASSERT_EQUAL(nvx_nexus_get_size_blocks(n), blocks);
	/* Growing with the same count keeps every old segment where it was. */
	CU_ASSERT_EQUAL(nvx_nexus_grow_pgs(n, grown, pgs), 0);
	CU_ASSERT_EQUAL(nvx_nexus_get_pg_count(n), pgs);
	CU_ASSERT_EQUAL(nvx_nexus_get_size_blocks(n), grown);
	for (uint64_t s = 0; s < 2 * nseg; s++) {
		uint64_t lba = s * SEG_BLOCKS + 7;

		if (s >= nseg) {
			fill_block(buf, lba, 2);
			CU_ASSERT_EQUAL(nvx_nexus_write(n, lba, 1, buf, 0), 0);
		} else {
			fill_block(buf, lba, 1);
		}
		memset(out, 0, sizeof(out));
		CU_ASSERT_EQUAL(nvx_nexus_read(n, lba, 1, out), 0);
		CU_ASSERT_EQUAL(memcmp(buf, out, BS), 0);
	}
	CU_ASSERT_EQUAL(R.bad_reads, 0);
	nvx_nexus_destroy(n);
	for (uint32_t i = 0; i < 4; i++) {
		rep_fini(&r[i]);
	}
}

/*
 * Striping and restore: a restored volume has a new uuid but its source's per-PG member
 * sets, so its Nexus must hash segments with the source's layout key. With its own uuid,
 * some segments would map to a PG whose members never held them and read back zeros.
 */
static void
test_repl_restore_layout(void)
{
	const uint64_t nseg = 8, blocks = nseg * SEG_BLOCKS;
	const uint32_t pgs = 4;
	struct rep r[4];
	struct nvx_nexus_opts o = { .size_blocks = blocks, .pg_count = pgs, .commit_in_sync = rep_commit };
	struct nvx_nexus *n = NULL;
	uint8_t buf[BS], out[BS], restored[16];
	bool moved = false;

	/* A restored uuid under which at least one segment changes PG (as in the e2e failure). */
	memcpy(restored, g_uuid, sizeof(restored));
	for (uint8_t k = 1; !moved && k; k++) {
		restored[15] = (uint8_t)(g_uuid[15] ^ k);
		for (uint64_t s = 0; s < nseg; s++) {
			moved |= nvx_nexus_segment_to_pg(restored, s, pgs) != nvx_nexus_segment_to_pg(g_uuid, s, pgs);
		}
	}
	CU_ASSERT_FATAL(moved);
	for (uint32_t i = 0; i < 4; i++) {
		rep_init(&r[i], 1 + i, blocks);
	}
	/* The source volume writes every segment to its PG's two members only. */
	memcpy(o.volume_uuid, g_uuid, sizeof(g_uuid));
	for (int pass = 0; pass < 2; pass++) {
		memset(&R, 0, sizeof(R));
		CU_ASSERT_EQUAL_FATAL(nvx_nexus_create(&n, &o), 0);
		for (uint32_t pg = 0; pg < pgs; pg++) {
			struct nvx_nexus_member m[2] = { rep_member(&r[pg], true), rep_member(&r[(pg + 1) % 4], false) };

			CU_ASSERT_EQUAL_FATAL(nvx_nexus_set_members(n, pg, m, 2), 0);
			R.cnt[pg] = 2;
			R.ids[pg][0] = m[0].id;
			R.ids[pg][1] = m[1].id;
		}
		R.n = n;
		CU_ASSERT_EQUAL(memcmp(nvx_nexus_get_layout_uuid(n), g_uuid, 16), 0);
		CU_ASSERT_EQUAL(memcmp(nvx_nexus_get_uuid(n), pass ? restored : g_uuid, 16), 0);
		for (uint64_t s = 0; s < nseg; s++) {
			uint64_t lba = s * SEG_BLOCKS + 7;

			fill_block(buf, lba, 1);
			if (pass == 0) {
				CU_ASSERT_EQUAL(nvx_nexus_write(n, lba, 1, buf, 0), 0);
			}
			memset(out, 0, sizeof(out));
			CU_ASSERT_EQUAL(nvx_nexus_read(n, lba, 1, out), 0);
			CU_ASSERT_EQUAL(memcmp(buf, out, BS), 0);
		}
		/* A new write of the restored volume reaches the source PG's members only. */
		if (pass == 1) {
			for (uint64_t s = 0; s < nseg; s++) {
				uint64_t lba = s * SEG_BLOCKS + 3 * GB;
				uint32_t pg = nvx_nexus_segment_to_pg(g_uuid, s, pgs);

				fill_block(buf, lba, 2);
				CU_ASSERT_EQUAL(nvx_nexus_write(n, lba, 1, buf, 0), 0);
				for (uint32_t i = 0; i < 4; i++) {
					CU_ASSERT_EQUAL(r[i].grain[lba / GB] != NULL, i == pg || i == (pg + 1) % 4);
				}
			}
		}
		CU_ASSERT_EQUAL(R.bad_reads, 0);
		nvx_nexus_destroy(n);
		n = NULL;
		/* Pass 1: the restored volume, new uuid, source layout key, same shards. */
		memcpy(o.volume_uuid, restored, sizeof(restored));
		memcpy(o.layout_uuid, g_uuid, sizeof(g_uuid));
	}
	for (uint32_t i = 0; i < 4; i++) {
		rep_fini(&r[i]);
	}
}

/*
 * Striping: a member that already serves PG 1 joins PG 0. Its shard may still hold PG 0
 * data from an earlier membership, so a grain that is zero on the in-sync copies must not
 * be skipped while the joining copy holds stale bytes there. A brand-new member still
 * skips zero grains without reading.
 */
static void
test_repl_shared_member_stale(void)
{
	const uint64_t blocks = 8 * SEG_BLOCKS;
	struct rep r[4];
	struct nvx_nexus_opts o = { .size_blocks = blocks, .pg_count = 2, .commit_in_sync = rep_commit };
	struct nvx_nexus *n = NULL;
	struct nvx_nexus_stats st;
	uint8_t buf[BS], junk[BS], zero[BS] = { 0 }, out[BS];
	uint64_t seg0 = UINT64_MAX, seg1 = UINT64_MAX, left = 1, checks;

	for (uint64_t s = 0; s < 8; s++) {
		uint32_t pg = nvx_nexus_segment_to_pg(g_uuid, s, 2);

		if (pg == 0 && seg0 == UINT64_MAX) {
			seg0 = s;
		} else if (pg == 1 && seg1 == UINT64_MAX) {
			seg1 = s;
		}
	}
	CU_ASSERT_FATAL(seg0 != UINT64_MAX && seg1 != UINT64_MAX);
	for (uint32_t i = 0; i < 4; i++) {
		rep_init(&r[i], 1 + i, blocks);
	}
	memcpy(o.volume_uuid, g_uuid, sizeof(g_uuid));
	memset(&R, 0, sizeof(R));
	CU_ASSERT_EQUAL_FATAL(nvx_nexus_create(&n, &o), 0);
	{
		struct nvx_nexus_member m0[2] = { rep_member(&r[0], true), rep_member(&r[1], false) };
		struct nvx_nexus_member m1[2] = { rep_member(&r[1], false), rep_member(&r[2], false) };

		CU_ASSERT_EQUAL_FATAL(nvx_nexus_set_members(n, 0, m0, 2), 0);
		CU_ASSERT_EQUAL_FATAL(nvx_nexus_set_members(n, 1, m1, 2), 0);
		R.cnt[0] = R.cnt[1] = 2;
		R.ids[0][0] = 1, R.ids[0][1] = 2, R.ids[1][0] = 2, R.ids[1][1] = 3;
	}
	R.n = n;
	const uint64_t la = seg0 * SEG_BLOCKS + 3 * GB, lb = seg0 * SEG_BLOCKS + 9 * GB;

	fill_block(buf, la, 1);
	CU_ASSERT_EQUAL(nvx_nexus_write(n, la, 1, buf, 0), 0);
	fill_block(junk, lb, 99);
	rep_put(&r[2], lb, 1, junk); /* stale PG 0 data left on member 3's shard */
	rep_put(&r[2], la, 1, junk);

	struct nvx_nexus_member m = rep_member(&r[2], false);

	CU_ASSERT_EQUAL(nvx_nexus_add_member(n, 0, &m), 0);
	while (left) {
		CU_ASSERT_EQUAL_FATAL(nvx_nexus_rebuild(n, 0, 3, 1000, &left), 0);
	}
	CU_ASSERT_EQUAL(state_of(n, 0, 3), NVX_NEXUS_IN_SYNC);
	rep_get(&r[2], lb, 1, out);
	CU_ASSERT_EQUAL(memcmp(out, zero, BS), 0);
	rep_get(&r[2], la, 1, out);
	CU_ASSERT_EQUAL(memcmp(out, buf, BS), 0);
	CU_ASSERT_TRUE(rep_equal(&r[0], &r[2], seg0 * SEG_BLOCKS, SEG_BLOCKS));
	nvx_nexus_get_stats(n, &st);
	CU_ASSERT_TRUE(st.rebuild_zero_checks > 0);
	CU_ASSERT_EQUAL(st.rebuild_zero_checks, R.check_reads);
	checks = st.rebuild_zero_checks;

	/* A member new to the volume skips zero grains without reading them. */
	m = rep_member(&r[3], false);
	left = 1;
	CU_ASSERT_EQUAL(nvx_nexus_add_member(n, 1, &m), 0);
	while (left) {
		CU_ASSERT_EQUAL_FATAL(nvx_nexus_rebuild(n, 1, 4, 1000, &left), 0);
	}
	nvx_nexus_get_stats(n, &st);
	CU_ASSERT_EQUAL(st.rebuild_zero_checks, checks);
	CU_ASSERT_TRUE(rep_equal(&r[1], &r[3], seg1 * SEG_BLOCKS, SEG_BLOCKS));
	CU_ASSERT_EQUAL(R.bad_reads, 0);
	nvx_nexus_destroy(n);
	for (uint32_t i = 0; i < 4; i++) {
		rep_fini(&r[i]);
	}
}

/* A new empty member copies every non-zero grain of its PG; zero grains are skipped. */
static void
test_repl_add_member(void)
{
	const uint64_t blocks = 2 * SEG_BLOCKS + 5;   /* partial last grain */
	struct rep r[3];
	struct nvx_nexus *n;
	struct nvx_nexus_member m;
	struct nvx_nexus_stats st;
	uint8_t buf[BS];
	uint64_t left = 1, grains = 0;
	uint32_t pgs;

	for (uint32_t i = 0; i < 3; i++) {
		rep_init(&r[i], i, blocks);
	}
	n = repl_nexus(blocks, 3, r, 2);
	pgs = nvx_nexus_get_pg_count(n);
	const uint64_t lbas[] = { 0, 17, SEG_BLOCKS - 1, SEG_BLOCKS, 2 * SEG_BLOCKS + 4 };

	for (size_t i = 0; i < sizeof(lbas) / sizeof(lbas[0]); i++) {
		fill_block(buf, lbas[i], 3);
		CU_ASSERT_EQUAL(nvx_nexus_write(n, lbas[i], 1, buf, 0), 0);
	}
	m = rep_member(&r[2], false);
	for (uint32_t pg = 0; pg < pgs; pg++) {
		CU_ASSERT_EQUAL(nvx_nexus_add_member(n, pg, &m), 0);
		CU_ASSERT_EQUAL(nvx_nexus_add_member(n, pg, &m), -EEXIST);
		CU_ASSERT_EQUAL(state_of(n, pg, 2), NVX_NEXUS_REBUILDING);
	}
	/* Writes during the rebuild also reach the new member. */
	fill_block(buf, 5000, 4);
	CU_ASSERT_EQUAL(nvx_nexus_write(n, 5000, 1, buf, 0), 0);
	for (uint32_t pg = 0; pg < pgs; pg++) {
		struct nvx_nexus_member_info mi[3];

		CU_ASSERT_EQUAL(nvx_nexus_get_members(n, pg, mi, 3), 3);
		grains += mi[2].degraded_grains;
		while (left) {
			CU_ASSERT_EQUAL_FATAL(nvx_nexus_rebuild(n, pg, 2, 1000, &left), 0);
		}
		left = 1;
		CU_ASSERT_EQUAL(state_of(n, pg, 2), NVX_NEXUS_IN_SYNC);
	}
	CU_ASSERT_EQUAL(grains, (blocks + GB - 1) / GB);
	CU_ASSERT_TRUE(rep_equal(&r[0], &r[2], 0, blocks));
	nvx_nexus_get_stats(n, &st);
	CU_ASSERT_EQUAL(st.rebuild_grains, grains);
	/* Grains 0, 1 (lba 17), 312 (lba 5000), 4095, 4096 and the last: 6 non-zero grains copied. */
	CU_ASSERT_EQUAL(st.rebuild_zero_skips, grains - 6);
	CU_ASSERT_EQUAL(R.bad_reads, 0);
	nvx_nexus_destroy(n);
	for (uint32_t i = 0; i < 3; i++) {
		rep_fini(&r[i]);
	}
}

/*
 * Phase 3.3 make-before-break move: a new member joins and rebuilds while the displaced
 * one stays in sync; retiring the displaced member commits the in-sync set without it
 * (never below `keep`) and removes it at once; a rebuilding member (cancelled move) just
 * stops; later writes no longer reach a retired member.
 */
static void
test_repl_move_member(void)
{
	const uint64_t blocks = 2 * SEG_BLOCKS;
	struct rep r[3];
	struct nvx_nexus *n;
	struct nvx_nexus_member m;
	uint8_t buf[BS], old[BS], got[BS];
	uint64_t left = 1;
	uint32_t pgs;

	for (uint32_t i = 0; i < 3; i++) {
		rep_init(&r[i], i, blocks);
	}
	n = repl_nexus(blocks, 2, r, 2);
	pgs = nvx_nexus_get_pg_count(n);
	for (uint64_t lba = 0; lba < blocks; lba += 997) {
		fill_block(buf, lba, 7);
		CU_ASSERT_EQUAL(nvx_nexus_write(n, lba, 1, buf, 0), 0);
	}
	/* Not a member / too few others in sync. */
	CU_ASSERT_EQUAL(nvx_nexus_retire_member(n, 0, r[2].id, 2), -ENOENT);
	CU_ASSERT_EQUAL(nvx_nexus_retire_member(n, 0, r[1].id, 2), -EBUSY);
	CU_ASSERT_EQUAL(state_of(n, 0, r[1].id), NVX_NEXUS_IN_SYNC);

	m = rep_member(&r[2], false);
	for (uint32_t pg = 0; pg < pgs; pg++) {
		CU_ASSERT_EQUAL(nvx_nexus_add_member(n, pg, &m), 0);
		/* The displaced member stays in sync while the copy runs. */
		CU_ASSERT_EQUAL(state_of(n, pg, r[1].id), NVX_NEXUS_IN_SYNC);
		while (left) {
			CU_ASSERT_EQUAL_FATAL(nvx_nexus_rebuild(n, pg, r[2].id, 1000, &left), 0);
		}
		left = 1;
		CU_ASSERT_EQUAL(state_of(n, pg, r[2].id), NVX_NEXUS_IN_SYNC);
		CU_ASSERT_EQUAL(R.cnt[pg], 3);
	}
	CU_ASSERT_TRUE(rep_equal(&r[1], &r[2], 0, blocks));
	for (uint32_t pg = 0; pg < pgs; pg++) {
		CU_ASSERT_EQUAL(nvx_nexus_retire_member(n, pg, r[1].id, 2), 0);
		CU_ASSERT_EQUAL((int)state_of(n, pg, r[1].id), -1);
		CU_ASSERT_EQUAL(R.cnt[pg], 2);
		for (uint32_t i = 0; i < R.cnt[pg]; i++) {
			CU_ASSERT_NOT_EQUAL(R.ids[pg][i], r[1].id);
		}
		CU_ASSERT_EQUAL(nvx_nexus_retire_member(n, pg, r[1].id, 2), -ENOENT);
	}
	/* New writes reach the remaining copies only; reads return them. */
	rep_get(&r[1], 5, 1, old);
	fill_block(buf, 5, 8);
	CU_ASSERT_EQUAL(nvx_nexus_write(n, 5, 1, buf, 0), 0);
	CU_ASSERT_EQUAL(nvx_nexus_read(n, 5, 1, got), 0);
	CU_ASSERT_EQUAL(memcmp(got, buf, BS), 0);
	CU_ASSERT_TRUE(rep_equal(&r[0], &r[2], 0, blocks));
	rep_get(&r[1], 5, 1, got);
	CU_ASSERT_EQUAL(memcmp(got, old, BS), 0);

	/* A cancelled move: the copy is still rebuilding when it is retired. */
	m = rep_member(&r[1], false);
	CU_ASSERT_EQUAL(nvx_nexus_add_member(n, 0, &m), 0);
	CU_ASSERT_EQUAL(state_of(n, 0, r[1].id), NVX_NEXUS_REBUILDING);
	CU_ASSERT_EQUAL(nvx_nexus_retire_member(n, 0, r[1].id, 2), 0);
	CU_ASSERT_EQUAL((int)state_of(n, 0, r[1].id), -1);
	CU_ASSERT_EQUAL(R.cnt[0], 2);
	CU_ASSERT_EQUAL(R.bad_reads, 0);
	nvx_nexus_destroy(n);
	for (uint32_t i = 0; i < 3; i++) {
		rep_fini(&r[i]);
	}
}

/* A failed flush may have lost acked writes: the member is ejected and fully rebuilt. */
static void
test_repl_flush_failure(void)
{
	const uint64_t blocks = 1024;
	struct rep r[2];
	struct nvx_nexus *n;
	struct nvx_nexus_member_info mi[2];
	uint64_t left;

	rep_init(&r[0], 1, blocks);
	rep_init(&r[1], 2, blocks);
	n = repl_nexus(blocks, 1, r, 2);
	r[1].fail_flush = -EIO;
	CU_ASSERT_EQUAL(nvx_nexus_flush(n), 0);
	CU_ASSERT_EQUAL(state_of(n, 0, 2), NVX_NEXUS_OUT);
	CU_ASSERT_EQUAL(nvx_nexus_get_members(n, 0, mi, 2), 2);
	CU_ASSERT_EQUAL(mi[1].degraded_grains, blocks / GB);
	r[1].fail_flush = 0;
	CU_ASSERT_EQUAL(nvx_nexus_rejoin(n, 0, 2), 0);
	CU_ASSERT_EQUAL(nvx_nexus_rebuild(n, 0, 2, 1000, &left), 0);
	CU_ASSERT_EQUAL(state_of(n, 0, 2), NVX_NEXUS_IN_SYNC);
	/* The last member's flush error is returned. */
	r[0].fail_flush = r[1].fail_flush = -EIO;
	CU_ASSERT_EQUAL(nvx_nexus_flush(n), -EIO);
	CU_ASSERT_EQUAL(state_of(n, 0, 1), NVX_NEXUS_IN_SYNC);
	CU_ASSERT_EQUAL(state_of(n, 0, 2), NVX_NEXUS_IN_SYNC);
	nvx_nexus_destroy(n);
	rep_fini(&r[0]);
	rep_fini(&r[1]);
}

/*
 * Randomized model test. Three members (a fourth joins empty mid-run) behind a 3-PG
 * Nexus spanning three segments; members break (optionally tearing writes), get
 * repaired, rejoin and rebuild in small steps while writes, reads and flushes run.
 * After every operation:
 *   - every in-sync member holds exactly the last acknowledged data of every block
 *     (blocks whose last write failed are unknown and skipped);
 *   - every read returned that data and was served by an in-sync member;
 *   - the committed in-sync set of every PG equals the Nexus's in-sync members.
 * A refused commit must fence the Nexus with -ESTALE.
 */
#define ZONES 4
#define ZONE_HALF 384

static uint64_t
zone_lba(struct nvx_rng *g, uint64_t blocks)
{
	const uint64_t centers[ZONES] = { ZONE_HALF, SEG_BLOCKS, 2 * SEG_BLOCKS, blocks - ZONE_HALF };
	uint64_t c = centers[nvx_rng_below(g, ZONES)];

	return c - ZONE_HALF + nvx_rng_below(g, 2 * ZONE_HALF);
}

static void
check_members(struct nvx_nexus *n, struct rep *reps, uint32_t nrep, const uint32_t *ver, const bool *unknown,
	      uint64_t blocks, int *fails)
{
	uint8_t want[BS], got[BS];
	const uint64_t centers[ZONES] = { ZONE_HALF, SEG_BLOCKS, 2 * SEG_BLOCKS, blocks - ZONE_HALF };
	uint32_t pgs = nvx_nexus_get_pg_count(n);

	for (uint32_t pg = 0; pg < pgs; pg++) {
		struct nvx_nexus_member_info mi[NVX_NEXUS_MAX_MEMBERS];
		int c = nvx_nexus_get_members(n, pg, mi, NVX_NEXUS_MAX_MEMBERS);
		uint32_t in = 0;

		for (int k = 0; k < c; k++) {
			if (mi[k].state != NVX_NEXUS_IN_SYNC) {
				continue;
			}
			bool found = false;

			for (uint32_t j = 0; j < R.cnt[pg]; j++) {
				found |= R.ids[pg][j] == mi[k].id;
			}
			if (!found && *fails < 5) {
				(*fails)++;
				fprintf(stderr, "pg %u: member %u in sync but not committed\n", pg, mi[k].id);
			}
			in++;
		}
		if (in != R.cnt[pg] && *fails < 5) {
			(*fails)++;
			fprintf(stderr, "pg %u: %u in sync, %u committed\n", pg, in, R.cnt[pg]);
		}
	}
	bool insync[NVX_NEXUS_MAX_PGS][MAXM];

	for (uint32_t pg = 0; pg < pgs; pg++) {
		for (uint32_t i = 0; i < nrep; i++) {
			insync[pg][i] = state_of(n, pg, reps[i].id) == NVX_NEXUS_IN_SYNC;
		}
	}
	for (int z = 0; z < ZONES; z++) {
		for (uint64_t lba = centers[z] - ZONE_HALF; lba < centers[z] + ZONE_HALF; lba++) {
			uint32_t pg = nvx_nexus_segment_to_pg(g_uuid, lba / SEG_BLOCKS, pgs);

			if (unknown[lba]) {
				continue;
			}
			if (ver[lba]) {
				fill_block(want, lba, ver[lba]);
			} else {
				memset(want, 0, BS);
			}
			for (uint32_t i = 0; i < nrep; i++) {
				if (!insync[pg][i] || reps[i].lost) {
					continue;   /* a powered-off member serves nothing until it is noticed */
				}
				rep_get(&reps[i], R.moff + lba, 1, got);
				if (memcmp(want, got, BS) && *fails < 5) {
					(*fails)++;
					fprintf(stderr, "member %u lba %" PRIu64 " differs from acked version %u\n",
						reps[i].id, lba, ver[lba]);
				}
			}
		}
	}
}

/*
 * A model step: a batch of 2-8 random writes, often overlapping (the zones are small).
 * Each acknowledged write sets its blocks' expected version, in batch order.
 */
static void
model_batch(struct nvx_nexus *n, struct nvx_rng *g, uint64_t blocks, uint32_t *next_ver, uint32_t *ver,
	    bool *unknown)
{
	struct nvx_nexus_wreq w[8];
	uint8_t *b[8];
	uint32_t v[8];
	uint32_t cnt = 2 + (uint32_t)nvx_rng_below(g, 7);
	int rc;

	for (uint32_t k = 0; k < cnt; k++) {
		uint64_t lba = zone_lba(g, blocks);
		uint32_t nb = 1 + (uint32_t)nvx_rng_below(g, 24);

		if (lba + nb > blocks) {
			nb = (uint32_t)(blocks - lba);
		}
		v[k] = (*next_ver)++;
		b[k] = malloc((size_t)nb * BS);
		CU_ASSERT_PTR_NOT_NULL_FATAL(b[k]);
		for (uint32_t i = 0; i < nb; i++) {
			fill_block(b[k] + (size_t)i * BS, lba + i, v[k]);
		}
		w[k] = (struct nvx_nexus_wreq){ .lba = lba, .nblocks = nb, .buf = b[k] };
	}
	rc = nvx_nexus_write_batch(n, w, cnt);
	CU_ASSERT(rc == 0 || rc == -ESTALE);
	for (uint32_t k = 0; k < cnt; k++) {
		int r = rc ? rc : w[k].rc;

		CU_ASSERT(r == 0 || r == -EIO || r == -ESTALE);
		for (uint32_t i = 0; i < w[k].nblocks; i++) {
			if (r == 0 && !R.frozen) {
				ver[w[k].lba + i] = v[k];
				unknown[w[k].lba + i] = false;
			} else {
				unknown[w[k].lba + i] = true;
			}
		}
		free(b[k]);
	}
}

static struct nvx_nexus_stats g_model_st;
static int g_model_fenced;

static int
repl_model_run(uint64_t seed, int ops)
{
	const uint64_t blocks = 3 * SEG_BLOCKS - 5;
	struct rep reps[MAXM];
	uint32_t nrep = 3;
	uint32_t *ver = calloc(blocks, sizeof(*ver));
	bool *unknown = calloc(blocks, sizeof(*unknown));
	uint8_t *buf = malloc(64 * BS), *out = malloc(64 * BS);
	struct nvx_rng g;
	struct nvx_nexus *n;
	uint32_t next_ver = 1, pgs;
	int fails = 0;
	bool added = false;

	CU_ASSERT_PTR_NOT_NULL_FATAL(ver && unknown && buf && out);
	nvx_rng_seed(&g, seed);
	for (uint32_t i = 0; i < MAXM; i++) {
		rep_init(&reps[i], 100 + i, blocks);
		reps[i].async = nvx_rng_pct(&g, 50);
	}
	n = repl_nexus(blocks, 3, reps, nrep);
	pgs = nvx_nexus_get_pg_count(n);
	for (int op = 0; op < ops && !fails; op++) {
		uint64_t r = nvx_rng_below(&g, 100);

		async_check();

		if (r < 3) {
			/* Break a member; sometimes its failing writes are torn. */
			struct rep *x = &reps[nvx_rng_below(&g, nrep)];

			x->broken = true;
			x->torn = nvx_rng_pct(&g, 50);
		} else if (r < 8) {
			/* Repair a member; it rejoins every PG where it is OUT. */
			struct rep *x = &reps[nvx_rng_below(&g, nrep)];

			x->broken = false;
			for (uint32_t pg = 0; pg < pgs; pg++) {
				if (state_of(n, pg, x->id) == NVX_NEXUS_OUT) {
					CU_ASSERT_EQUAL(nvx_nexus_rejoin(n, pg, x->id), 0);
				}
			}
		} else if (r < 18) {
			/* A small rebuild step for every rebuilding member. */
			for (uint32_t pg = 0; pg < pgs; pg++) {
				for (uint32_t i = 0; i < nrep; i++) {
					if (state_of(n, pg, reps[i].id) == NVX_NEXUS_REBUILDING) {
						uint64_t left;
						int rc = nvx_nexus_rebuild(n, pg, reps[i].id,
									   1 + (uint32_t)nvx_rng_below(&g, 8), &left);

						/* -ESTALE: fenced, checked below. */
						CU_ASSERT(rc == 0 || rc == -EIO || rc == -ESTALE);
					}
				}
			}
		} else if (r < 20) {
			reps[nvx_rng_below(&g, nrep)].fail_flush = nvx_rng_pct(&g, 50) ? -EIO : 0;
			int rc = nvx_nexus_flush(n);

			for (uint32_t i = 0; i < nrep; i++) {
				reps[i].fail_flush = 0;
			}
			CU_ASSERT(rc == 0 || rc == -EIO || rc == -ESTALE);
		} else if (r < 21 && !added) {
			/* A replacement node joins every PG empty. */
			struct nvx_nexus_member m = rep_member(&reps[3], false);

			nrep = 4;
			added = true;
			for (uint32_t pg = 0; pg < pgs; pg++) {
				CU_ASSERT_EQUAL(nvx_nexus_add_member(n, pg, &m), 0);
			}
		} else if (r < 30) {
			model_batch(n, &g, blocks, &next_ver, ver, unknown);
		} else if (r < 60) {
			uint64_t lba = zone_lba(&g, blocks);
			uint32_t cnt = 1 + (uint32_t)nvx_rng_below(&g, 40);
			uint32_t v = next_ver++;
			int rc;

			if (lba + cnt > blocks) {
				cnt = (uint32_t)(blocks - lba);
			}
			for (uint32_t i = 0; i < cnt; i++) {
				fill_block(buf + (size_t)i * BS, lba + i, v);
			}
			rc = nvx_nexus_write(n, lba, cnt, buf, 0);
			for (uint32_t i = 0; i < cnt; i++) {
				if (rc == 0) {
					ver[lba + i] = v;
					unknown[lba + i] = false;
				} else {
					unknown[lba + i] = true;
				}
			}
			CU_ASSERT(rc == 0 || rc == -EIO || rc == -ESTALE);
		} else {
			uint64_t lba = zone_lba(&g, blocks);
			uint32_t cnt = 1 + (uint32_t)nvx_rng_below(&g, 40);
			int rc;

			if (lba + cnt > blocks) {
				cnt = (uint32_t)(blocks - lba);
			}
			rc = nvx_nexus_read(n, lba, cnt, out);
			CU_ASSERT(rc == 0 || rc == -EIO || rc == -ESTALE);
			for (uint32_t i = 0; rc == 0 && i < cnt && fails < 5; i++) {
				uint8_t want[BS];

				if (unknown[lba + i]) {
					continue;
				}
				if (ver[lba + i]) {
					fill_block(want, lba + i, ver[lba + i]);
				} else {
					memset(want, 0, BS);
				}
				if (memcmp(want, out + (size_t)i * BS, BS)) {
					fails++;
					fprintf(stderr, "seed %" PRIu64 " op %d: read lba %" PRIu64 " stale\n", seed, op,
						lba + i);
				}
			}
		}
		if (nvx_rng_below(&g, 6000) == 0) {
			/* Another Nexus took over: the next membership change must fence us. */
			R.refuse = true;
		}
		if (nvx_nexus_is_fenced(n)) {
			uint8_t b[BS];

			CU_ASSERT_TRUE(R.refuse);
			CU_ASSERT_EQUAL(nvx_nexus_write(n, 0, 1, b, 0), -ESTALE);
			CU_ASSERT_EQUAL(nvx_nexus_read(n, 0, 1, b), -ESTALE);
			g_model_fenced++;
			break;
		}
		check_members(n, reps, nrep, ver, unknown, blocks, &fails);
		if (R.bad_reads || R.empty_commits) {
			fprintf(stderr, "seed %" PRIu64 " op %d: %d reads from a non-in-sync member, %d empty commits\n",
				seed, op, R.bad_reads, R.empty_commits);
			fails++;
		}
	}
	{
		struct nvx_nexus_stats st;

		nvx_nexus_get_stats(n, &st);
		g_model_st.ejections += st.ejections;
		g_model_st.rejoins += st.rejoins;
		g_model_st.read_failovers += st.read_failovers;
		g_model_st.rebuild_grains += st.rebuild_grains;
		g_model_st.rebuild_failures += st.rebuild_failures;
		g_model_st.rebuild_zero_skips += st.rebuild_zero_skips;
		g_model_st.writes += st.writes;
	}
	nvx_nexus_destroy(n);
	R.n = NULL;
	for (uint32_t i = 0; i < MAXM; i++) {
		rep_fini(&reps[i]);
	}
	free(ver);
	free(unknown);
	free(buf);
	free(out);
	return fails;
}

static void
test_repl_model(void)
{
	const char *e = getenv("NVX_NEXUS_REPL_RUNS");
	int runs = e ? atoi(e) : 40;
	int bad = 0;

	for (int i = 0; i < runs; i++) {
		if (repl_model_run(0x5eed0000ull + (uint64_t)i, 1500)) {
			fprintf(stderr, "replication model: seed %d failed\n", i);
			bad++;
			if (bad > 3) {
				break;
			}
		}
	}
	fprintf(stderr, "\n    %d runs: %" PRIu64 " writes, %" PRIu64 " ejections, %" PRIu64 " read failovers, "
		"%" PRIu64 " rejoins, %" PRIu64 " grains rebuilt (%" PRIu64 " zero), %" PRIu64
		" rebuild failures, %d fenced\n    ", runs, g_model_st.writes, g_model_st.ejections,
		g_model_st.read_failovers, g_model_st.rejoins, g_model_st.rebuild_grains, g_model_st.rebuild_zero_skips,
		g_model_st.rebuild_failures, g_model_fenced);
	CU_ASSERT_EQUAL(bad, 0);
}

/* ================================================================ persistent bitmaps (spec 5.6) */
#define META NVX_NEXUS_META_BLOCKS

/* A persist-mode Nexus over reps[0..nrep); in_sync NULL = new volume. */
static uint32_t g_ichunk;   /* intent_chunk_grains for pnexus (0: one grain) */

static struct nvx_nexus *
pnexus(uint64_t blocks, uint32_t pg_count, struct rep *reps, uint32_t nrep,
       const struct nvx_nexus_pg_in_sync *in_sync, struct nvx_nexus_recovery *rec, int *start_rc)
{
	struct nvx_nexus_opts o = { .size_blocks = blocks, .pg_count = pg_count, .commit_in_sync = rep_commit,
				    .persist = true, .intent_chunk_grains = g_ichunk };

	if (R.conc) {
		o.yield = t_yield;
		o.self = t_self;
	}
	struct nvx_nexus_member m[NVX_NEXUS_MAX_MEMBERS];
	struct nvx_nexus *n = NULL;
	int rc;

	memcpy(o.volume_uuid, g_uuid, sizeof(g_uuid));
	R.n = NULL;
	R.moff = META;
	CU_ASSERT_EQUAL_FATAL(nvx_nexus_create(&n, &o), 0);
	for (uint32_t i = 0; i < nrep; i++) {
		m[i] = rep_member(&reps[i], i == 0);
	}
	for (uint32_t pg = 0; pg < nvx_nexus_get_pg_count(n); pg++) {
		CU_ASSERT_EQUAL_FATAL(nvx_nexus_set_members(n, pg, m, nrep), 0);
		if (!in_sync) {
			R.cnt[pg] = nrep;
			for (uint32_t i = 0; i < nrep; i++) {
				R.ids[pg][i] = m[i].id;
			}
		}
	}
	{
		uint8_t b[BS];

		CU_ASSERT_EQUAL(nvx_nexus_read(n, 0, 1, b), -EAGAIN);
	}
	rc = nvx_nexus_start(n, in_sync, rec);
	if (start_rc) {
		*start_rc = rc;
	} else {
		CU_ASSERT_EQUAL_FATAL(rc, 0);
	}
	R.n = n;
	return n;
}

/* The control plane's committed sets, as rep_commit recorded them. */
static void
committed(uint32_t pgs, struct nvx_nexus_pg_in_sync *is)
{
	for (uint32_t pg = 0; pg < pgs; pg++) {
		is[pg].count = R.cnt[pg];
		memcpy(is[pg].ids, R.ids[pg], sizeof(is[pg].ids));
	}
}

/* Simulated Nexus crash and restart on the same replicas. */
static struct nvx_nexus *
restart(struct nvx_nexus *old, uint64_t blocks, uint32_t pg_count, struct rep *reps, uint32_t nrep,
	struct nvx_nexus_recovery *rec, int *start_rc)
{
	struct nvx_nexus_pg_in_sync is[NVX_NEXUS_MAX_PGS];

	R.n = NULL;
	nvx_nexus_destroy(old);
	R.frozen = false;
	R.crash_in = 0;
	committed(pg_count, is);
	return pnexus(blocks, pg_count, reps, nrep, is, rec, start_rc);
}

static void
prep_init(struct rep *r, uint32_t n, uint64_t blocks)
{
	memset(&R, 0, sizeof(R));
	for (uint32_t i = 0; i < n; i++) {
		rep_init(&r[i], 10 + i, META + blocks);
	}
}

static void
write_ver(struct nvx_nexus *n, uint64_t lba, uint32_t cnt, uint32_t ver, int want)
{
	uint8_t *buf = malloc((size_t)cnt * BS);

	CU_ASSERT_PTR_NOT_NULL_FATAL(buf);
	for (uint32_t i = 0; i < cnt; i++) {
		fill_block(buf + (size_t)i * BS, lba + i, ver);
	}
	CU_ASSERT_EQUAL(nvx_nexus_write(n, lba, cnt, buf, 0), want);
	free(buf);
}

static uint64_t
degraded_of(struct nvx_nexus *n, uint32_t pg, uint32_t id)
{
	struct nvx_nexus_member_info mi[NVX_NEXUS_MAX_MEMBERS];
	int c = nvx_nexus_get_members(n, pg, mi, NVX_NEXUS_MAX_MEMBERS);

	for (int k = 0; k < c; k++) {
		if (mi[k].id == id) {
			return mi[k].degraded_grains;
		}
	}
	return UINT64_MAX;
}

/* Client range of two replicas: equal grain by grain (unallocated = zeroes). */
static bool
grains_equal(struct rep *a, struct rep *b, uint64_t lba, uint64_t nblocks)
{
	static const uint8_t zero[GB * BS];

	for (uint64_t g = (R.moff + lba) / GB; g < (R.moff + lba + nblocks) / GB; g++) {
		const uint8_t *x = a->grain[g] ? a->grain[g] : zero;
		const uint8_t *y = b->grain[g] ? b->grain[g] : zero;

		if (x != y && memcmp(x, y, GB * BS)) {
			return false;
		}
	}
	return true;
}


/* ---------------------------------------------------------------- fencing (spec 10.1) */
/*
 * One Nexus's view of a replica: its reservation key. The replica refuses reads and writes
 * of a view whose key does not hold it (an NVMe reservation conflict, -ESTALE), and a
 * reservation goes only to a key at least as large as the holder's (pr_acquire).
 */
struct pv {
	struct rep *r;
	uint64_t key;
};

static bool
pv_ok(struct pv *v)
{
	if (v->r->pr_holder == 0 || v->r->pr_holder == v->key) {
		return true;
	}
	v->r->pr_refused++;
	return false;
}

static int
pv_read(void *ctx, uint64_t lba, uint32_t n, void *buf)
{
	struct pv *v = ctx;

	return pv_ok(v) ? rep_read(v->r, lba, n, buf) : -ESTALE;
}

static int
pv_write(void *ctx, uint64_t lba, uint32_t n, const void *buf, unsigned flags)
{
	struct pv *v = ctx;

	return pv_ok(v) ? rep_write(v->r, lba, n, buf, flags) : -ESTALE;
}

static int
pv_flush(void *ctx)
{
	struct pv *v = ctx;

	return pv_ok(v) ? rep_flush(v->r) : -ESTALE;
}

static int
pv_acquire(void *ctx, uint64_t key)
{
	struct pv *v = ctx;

	CU_ASSERT_EQUAL(key, v->key);
	if (v->r->broken) {
		return -EIO;
	}
	if (v->r->pr_holder > key) {
		return -ESTALE;
	}
	if (v->r->pr_holder == key) {
		return 0;
	}
	v->r->pr_holder = key;
	v->r->pr_takes++;
	return 1;
}

/* A persist-mode Nexus of generation `key` over reps (one PG), through views[]. */
static struct nvx_nexus *
prnexus(uint64_t blocks, struct rep *reps, struct pv *views, uint32_t nrep, uint64_t key,
	const struct nvx_nexus_pg_in_sync *in_sync, int *start_rc)
{
	struct nvx_nexus_opts o = { .size_blocks = blocks, .pg_count = 1, .commit_in_sync = rep_commit,
				    .persist = true, .pr_key = key };
	struct nvx_nexus_member m[NVX_NEXUS_MAX_MEMBERS];
	struct nvx_nexus *n = NULL;
	int rc;

	memcpy(o.volume_uuid, g_uuid, sizeof(g_uuid));
	R.n = NULL;
	R.moff = META;
	CU_ASSERT_EQUAL_FATAL(nvx_nexus_create(&n, &o), 0);
	for (uint32_t i = 0; i < nrep; i++) {
		views[i] = (struct pv){ .r = &reps[i], .key = key };
		m[i] = (struct nvx_nexus_member){ .id = reps[i].id, .local = i == 0, .target = {
				.ctx = &views[i], .read = pv_read, .write = pv_write, .flush = pv_flush,
				.pr_acquire = pv_acquire } };
	}
	CU_ASSERT_EQUAL_FATAL(nvx_nexus_set_members(n, 0, m, nrep), 0);
	if (!in_sync) {
		R.cnt[0] = nrep;
		for (uint32_t i = 0; i < nrep; i++) {
			R.ids[0][i] = m[i].id;
		}
	}
	rc = nvx_nexus_start(n, in_sync, NULL);
	if (start_rc) {
		*start_rc = rc;
	} else {
		CU_ASSERT_EQUAL_FATAL(rc, 0);
	}
	R.n = n;
	return n;
}

static bool
holds(const struct rep *r, uint32_t nrep, uint64_t key)
{
	for (uint32_t i = 0; i < nrep; i++) {
		if (r[i].pr_holder != key) {
			return false;
		}
	}
	return true;
}

static bool
reads_ver(struct nvx_nexus *n, uint64_t lba, uint32_t cnt, uint32_t ver)
{
	uint8_t got[BS], want[BS];

	for (uint32_t i = 0; i < cnt; i++) {
		fill_block(want, lba + i, ver);
		if (nvx_nexus_read(n, lba + i, 1, got) || memcmp(got, want, BS)) {
			return false;
		}
	}
	return true;
}

/*
 * Failover: a new generation takes every replica's reservation before it serves I/O; the
 * old Nexus, which never heard of it, is refused by the replicas themselves (no ack, no
 * ejection, no commit); an older generation can never take a replica back; a replica that
 * was down at the takeover is taken over when it rejoins, before the rebuild writes it.
 */
static void
test_pr_failover(void)
{
	const uint64_t blocks = 4096;
	struct rep r[3];
	struct pv va[3], vb[3], vc[3], vd[3];
	struct nvx_nexus *a, *b, *c, *d;
	struct nvx_nexus_pg_in_sync is[1];
	struct nvx_nexus_stats st;
	uint64_t writes[3], left = 0;
	int commits, rc;

	prep_init(r, 3, blocks);
	/* Generation 5 creates the volume and holds every replica. */
	a = prnexus(blocks, r, va, 3, 5, NULL, NULL);
	CU_ASSERT_TRUE(holds(r, 3, 5));
	nvx_nexus_get_stats(a, &st);
	CU_ASSERT_EQUAL(st.pr_acquires, 3);
	write_ver(a, 0, 8, 1, 0);

	/* Generation 6 starts on another node from the committed sets: it preempts all three. */
	committed(1, is);
	b = prnexus(blocks, r, vb, 3, 6, is, NULL);
	CU_ASSERT_TRUE(holds(r, 3, 6));
	CU_ASSERT_TRUE(reads_ver(b, 0, 8, 1));

	/* The old Nexus writes on: every replica refuses it. Fenced, not acked, nobody ejected. */
	commits = R.commits;
	for (uint32_t i = 0; i < 3; i++) {
		writes[i] = r[i].writes;
	}
	write_ver(a, 0, 8, 2, -ESTALE);
	CU_ASSERT_TRUE(nvx_nexus_is_fenced(a));
	CU_ASSERT_EQUAL(R.commits, commits);
	for (uint32_t i = 0; i < 3; i++) {
		CU_ASSERT_EQUAL(r[i].writes, writes[i]);   /* not one block reached a replica */
	}
	nvx_nexus_get_stats(a, &st);
	CU_ASSERT_EQUAL(st.ejections, 0);
	CU_ASSERT_TRUE(st.pr_conflicts >= 1);
	{
		uint8_t out[BS];

		CU_ASSERT_EQUAL(nvx_nexus_read(a, 0, 1, out), -ESTALE);
	}
	CU_ASSERT_EQUAL(nvx_nexus_flush(a), -ESTALE);
	CU_ASSERT_TRUE(reads_ver(b, 0, 8, 1));
	write_ver(b, 8, 8, 3, 0);
	CU_ASSERT_TRUE(reads_ver(b, 8, 8, 3));

	/* An older generation (a Nexus that restarts late) can never take a replica back. */
	committed(1, is);
	c = prnexus(blocks, r, vc, 3, 4, is, &rc);
	CU_ASSERT_EQUAL(rc, -ESTALE);
	CU_ASSERT_TRUE(nvx_nexus_is_fenced(c));
	CU_ASSERT_TRUE(holds(r, 3, 6));
	nvx_nexus_destroy(c);
	R.n = b;
	write_ver(b, 16, 8, 4, 0);

	/* Generation 7 starts while replica 12 is down: it holds the two it reaches, 12 goes OUT. */
	r[2].broken = true;
	committed(1, is);
	d = prnexus(blocks, r, vd, 3, 7, is, NULL);
	CU_ASSERT_EQUAL(r[0].pr_holder, 7);
	CU_ASSERT_EQUAL(r[1].pr_holder, 7);
	CU_ASSERT_EQUAL(r[2].pr_holder, 6);
	CU_ASSERT_EQUAL(state_of(d, 0, 12), NVX_NEXUS_OUT);
	/* 12 still refuses 7 (held by 6): that is not a newer owner, so 7 is not fenced. */
	CU_ASSERT_FALSE(nvx_nexus_is_fenced(d));
	write_ver(d, 0, 8, 5, 0);
	/*
	 * 12 comes back still reserved by 6, and 6 (which never heard of 7) writes: 7's replicas
	 * refuse it, so it is fenced and never acknowledged, but 12 took what reached it.
	 */
	r[2].broken = false;
	writes[2] = r[2].writes;
	write_ver(b, 24, 8, 6, -ESTALE);
	CU_ASSERT_TRUE(nvx_nexus_is_fenced(b));
	CU_ASSERT_TRUE(r[2].writes > writes[2]);
	CU_ASSERT_TRUE(degraded_of(d, 0, 12) >= 1);
	/* Its rejoin takes the reservation over from 6, so the rebuild copies all of it. */
	CU_ASSERT_EQUAL(nvx_nexus_rejoin(d, 0, 12), 0);
	CU_ASSERT_EQUAL(r[2].pr_holder, 7);
	do {
		CU_ASSERT_EQUAL_FATAL(nvx_nexus_rebuild(d, 0, 12, 64, &left), 0);
	} while (left > 0);
	CU_ASSERT_EQUAL(state_of(d, 0, 12), NVX_NEXUS_IN_SYNC);
	CU_ASSERT_TRUE(grains_equal(&r[0], &r[2], 0, blocks));
	CU_ASSERT_TRUE(grains_equal(&r[0], &r[1], 0, blocks));
	CU_ASSERT_TRUE(reads_ver(d, 0, 8, 5));
	CU_ASSERT_TRUE(reads_ver(d, 8, 8, 3));
	CU_ASSERT_TRUE(reads_ver(d, 16, 8, 4));
	CU_ASSERT_EQUAL(R.bad_reads, 0);

	R.n = NULL;
	nvx_nexus_destroy(a);
	nvx_nexus_destroy(b);
	nvx_nexus_destroy(d);
	for (uint32_t i = 0; i < 3; i++) {
		rep_fini(&r[i]);
	}
}

/* Without a key the Nexus never asks for reservations (single node, tests). */
static void
test_pr_off(void)
{
	const uint64_t blocks = 1024;
	struct rep r[2];
	struct pv v[2];
	struct nvx_nexus *n;
	struct nvx_nexus_stats st;

	prep_init(r, 2, blocks);
	n = prnexus(blocks, r, v, 2, 0, NULL, NULL);
	CU_ASSERT_TRUE(holds(r, 2, 0));
	write_ver(n, 0, 4, 1, 0);
	nvx_nexus_get_stats(n, &st);
	CU_ASSERT_EQUAL(st.pr_acquires, 0);
	CU_ASSERT_EQUAL(st.pr_conflicts, 0);
	R.n = NULL;
	nvx_nexus_destroy(n);
	rep_fini(&r[0]);
	rep_fini(&r[1]);
}

/* Intent chunks: one durable update covers the whole aligned chunk, which is re-synced. */
static void
test_persist_intent_chunk(void)
{
	const uint64_t blocks = 4096 + GB;      /* 257 grains: the last chunk is cut short */
	struct rep r[3];
	struct nvx_nexus *n;
	struct nvx_nexus_recovery rec;
	struct nvx_nexus_stats st;
	struct nvx_nexus_opts bad = { .size_blocks = blocks, .persist = true };
	uint8_t b[BS];

	bad.intent_chunk_grains = 3;
	CU_ASSERT_EQUAL(nvx_nexus_create(&n, &bad), -EINVAL);
	bad.intent_chunk_grains = NVX_NEXUS_INTENT_CHUNK_MAX * 2;
	CU_ASSERT_EQUAL(nvx_nexus_create(&n, &bad), -EINVAL);

	g_ichunk = 4;
	prep_init(r, 3, blocks);
	n = pnexus(blocks, 1, r, 3, NULL, &rec, NULL);
	write_ver(n, 6 * GB + 3, 1, 1, 0);      /* grain 6: chunk 4..7 */
	write_ver(n, 4 * GB, 2, 2, 0);          /* grain 4: same chunk, no new durable update */
	nvx_nexus_get_stats(n, &st);
	CU_ASSERT_EQUAL(st.intent_sets, 4);
	CU_ASSERT_EQUAL(st.intent_persists, 1);
	write_ver(n, 9 * GB, 1, 3, 0);          /* chunk 8..11 */
	write_ver(n, 256 * GB, 1, 4, 0);        /* chunk 256..259, only grain 256 exists */
	nvx_nexus_get_stats(n, &st);
	CU_ASSERT_EQUAL(st.intent_sets, 9);
	CU_ASSERT_EQUAL(st.intent_persists, 3);
	/* Crash with a write in flight on member 10 only, in a grain of the chunk never written. */
	fill_block(b, 5 * GB, 7);
	rep_put(&r[0], META + 5 * GB, 1, b);
	n = restart(n, blocks, 1, r, 3, &rec, NULL);
	CU_ASSERT_EQUAL(rec.intent_grains, 9);
	CU_ASSERT_EQUAL(rec.resync_grains, 9);
	CU_ASSERT_TRUE(grains_equal(&r[0], &r[1], 0, blocks) && grains_equal(&r[0], &r[2], 0, blocks));
	g_ichunk = 0;
	R.n = NULL;
	nvx_nexus_destroy(n);
	for (uint32_t i = 0; i < 3; i++) {
		rep_fini(&r[i]);
	}
}

/* An in-flight write that reached one member only is made identical on every member. */
static void
test_persist_intent_resync(void)
{
	const uint64_t blocks = 4096;
	struct rep r[3];
	struct nvx_nexus *n;
	struct nvx_nexus_recovery rec;
	struct nvx_nexus_stats st;
	uint8_t b[8 * BS];

	prep_init(r, 3, blocks);
	n = pnexus(blocks, 1, r, 3, NULL, &rec, NULL);
	write_ver(n, 100, 8, 1, 0);
	write_ver(n, 104, 4, 2, 0);
	nvx_nexus_get_stats(n, &st);
	CU_ASSERT_EQUAL(st.intent_sets, 1);       /* grain 6, once */
	CU_ASSERT_EQUAL(st.intent_persists, 1);
	/* Crash with a write in flight on member 10 only, and garbage outside any intent grain. */
	for (uint32_t i = 0; i < 8; i++) {
		fill_block(b + i * BS, 100 + i, 3);
	}
	rep_put(&r[0], META + 100, 8, b);
	fill_block(b, 2000, 9);
	rep_put(&r[1], META + 2000, 1, b);
	n = restart(n, blocks, 1, r, 3, &rec, NULL);
	CU_ASSERT_EQUAL(rec.intent_grains, 1);
	CU_ASSERT_EQUAL(rec.resync_grains, 1);
	CU_ASSERT_EQUAL(rec.ejected, 0);
	CU_ASSERT_EQUAL(rec.header_seq, 1);
	CU_ASSERT_TRUE(rep_equal(&r[0], &r[1], META + 96, 16) && rep_equal(&r[0], &r[2], META + 96, 16));
	/* Only intent grains are touched. */
	CU_ASSERT_FALSE(rep_equal(&r[0], &r[1], META + 2000, 1));
	/* The restart cleared every intent bit: a second crash has nothing to re-sync. */
	n = restart(n, blocks, 1, r, 3, &rec, NULL);
	CU_ASSERT_EQUAL(rec.intent_grains, 0);
	/* A torn intent block reads as "every grain in its range": all of them are re-synced. */
	write_ver(n, 0, 1, 4, 0);
	for (uint32_t i = 0; i < 3; i++) {
		uint8_t *blk = rep_block(&r[i], 1024, false);      /* intent slot, bitmap block 0 */

		CU_ASSERT_PTR_NOT_NULL_FATAL(blk);
		blk[100] ^= 0x40;
	}
	n = restart(n, blocks, 1, r, 3, &rec, NULL);
	CU_ASSERT_EQUAL(rec.torn_blocks, 3);
	CU_ASSERT_EQUAL(rec.intent_grains, blocks / GB);
	CU_ASSERT_EQUAL(rec.resync_grains, blocks / GB);
	CU_ASSERT_TRUE(grains_equal(&r[0], &r[1], 0, blocks) && grains_equal(&r[0], &r[2], 0, blocks));
	R.n = NULL;
	nvx_nexus_destroy(n);
	for (uint32_t i = 0; i < 3; i++) {
		rep_fini(&r[i]);
	}
}

/* Intent bits clear after 5 s idle, and only after a flush of every member. */
static void
test_persist_tick(void)
{
	const uint64_t blocks = 4096;
	struct rep r[3];
	struct nvx_nexus *n;
	struct nvx_nexus_recovery rec;
	struct nvx_nexus_stats st;

	prep_init(r, 3, blocks);
	n = pnexus(blocks, 1, r, 3, NULL, &rec, NULL);
	CU_ASSERT_EQUAL(nvx_nexus_tick(n, 1000), 0);
	write_ver(n, 0, 4, 1, 0);
	CU_ASSERT_EQUAL(nvx_nexus_tick(n, 5999), 0);
	nvx_nexus_get_stats(n, &st);
	CU_ASSERT_EQUAL(st.intent_clears, 0);
	write_ver(n, 16, 4, 1, 0);                 /* same bitmap block: idle again from 5999 */
	CU_ASSERT_EQUAL(nvx_nexus_tick(n, 10000), 0);
	nvx_nexus_get_stats(n, &st);
	CU_ASSERT_EQUAL(st.intent_clears, 0);
	CU_ASSERT_EQUAL(st.flushes, 0);
	CU_ASSERT_EQUAL(nvx_nexus_tick(n, 11000), 0);
	nvx_nexus_get_stats(n, &st);
	CU_ASSERT_EQUAL(st.intent_clears, 1);
	CU_ASSERT_EQUAL(st.flushes, 1);
	/* Cleared on disk too. */
	n = restart(n, blocks, 1, r, 3, &rec, NULL);
	CU_ASSERT_EQUAL(rec.intent_grains, 0);
	/* A write after the clear sets (and persists) the bit again. */
	write_ver(n, 0, 1, 2, 0);
	n = restart(n, blocks, 1, r, 3, &rec, NULL);
	CU_ASSERT_EQUAL(rec.intent_grains, 1);
	R.n = NULL;
	nvx_nexus_destroy(n);
	for (uint32_t i = 0; i < 3; i++) {
		rep_fini(&r[i]);
	}
}

/* The grains an OUT member misses survive restarts, before and after the intent bits clear. */
static void
test_persist_degraded_restart(void)
{
	const uint64_t blocks = 4096;
	struct rep r[3];
	struct nvx_nexus *n;
	struct nvx_nexus_recovery rec;
	uint64_t left = 1;

	prep_init(r, 3, blocks);
	n = pnexus(blocks, 1, r, 3, NULL, &rec, NULL);
	write_ver(n, 0, 32, 1, 0);
	r[2].broken = true;
	write_ver(n, 100, 8, 2, 0);                /* ejects member 12 */
	write_ver(n, 3000, 1, 2, 0);
	CU_ASSERT_EQUAL(state_of(n, 0, 12), NVX_NEXUS_OUT);
	/* Grains 6 and 187, plus 0 and 1: written before, not flushed yet (intent), so 12 may have lost them. */
	CU_ASSERT_EQUAL(degraded_of(n, 0, 12), 4);
	r[2].broken = false;
	/* 1: crash before any clear: the intent bits alone carry the marks. */
	n = restart(n, blocks, 1, r, 3, &rec, NULL);
	CU_ASSERT_EQUAL(state_of(n, 0, 12), NVX_NEXUS_OUT);
	CU_ASSERT_EQUAL(degraded_of(n, 0, 12), 4);  /* + grains 0 and 1, written before (intent) */
	CU_ASSERT_EQUAL(rec.resync_grains, 4);
	/* 2: more writes, a clear, then a crash: the degraded bitmap was persisted first. */
	write_ver(n, 2000, 1, 3, 0);
	CU_ASSERT_EQUAL(nvx_nexus_tick(n, 100000), 0);
	n = restart(n, blocks, 1, r, 3, &rec, NULL);
	CU_ASSERT_EQUAL(rec.intent_grains, 0);
	CU_ASSERT_EQUAL(degraded_of(n, 0, 12), 5);
	/* Rejoin: exactly those grains are copied and the member is identical. */
	CU_ASSERT_EQUAL(nvx_nexus_rejoin(n, 0, 12), 0);
	CU_ASSERT_EQUAL(nvx_nexus_rebuild(n, 0, 12, 100, &left), 0);
	CU_ASSERT_EQUAL(left, 0);
	CU_ASSERT_EQUAL(state_of(n, 0, 12), NVX_NEXUS_IN_SYNC);
	CU_ASSERT_TRUE(grains_equal(&r[0], &r[2], 0, blocks));
	/* The rejoined member got the bitmaps: it alone can recover the volume. */
	write_ver(n, 500, 1, 4, 0);
	r[0].broken = r[1].broken = true;
	write_ver(n, 600, 1, 4, 0);                /* 10 and 11 are ejected */
	r[0].broken = r[1].broken = false;
	n = restart(n, blocks, 1, r, 3, &rec, NULL);
	CU_ASSERT_EQUAL(state_of(n, 0, 10), NVX_NEXUS_OUT);
	CU_ASSERT_EQUAL(degraded_of(n, 0, 10), 2);  /* 500 (intent) and 600 */
	R.n = NULL;
	nvx_nexus_destroy(n);
	for (uint32_t i = 0; i < 3; i++) {
		rep_fini(&r[i]);
	}
}

/*
 * A crash cuts an add short: the new member reached one PG, not the other. The restart
 * lists it in both; in the other the header has no bits for it, which must not mean "nothing missing".
 */
static void
test_persist_partial_add_restart(void)
{
	const uint64_t blocks = 2 * SEG_BLOCKS;
	struct rep r[4];
	struct nvx_nexus *n;
	struct nvx_nexus_recovery rec;
	struct nvx_nexus_member m;

	prep_init(r, 4, blocks);
	n = pnexus(blocks, 2, r, 3, NULL, &rec, NULL);
	write_ver(n, 0, 64, 1, 0);
	write_ver(n, SEG_BLOCKS, 64, 1, 0);
	CU_ASSERT_EQUAL(nvx_nexus_tick(n, 100000), 0);   /* intent bits cleared: they hide nothing */
	m = rep_member(&r[3], false);
	/* Added only to the PG that does not hold segment 0, whose data it then misses. */
	CU_ASSERT_EQUAL(nvx_nexus_add_member(n, 1 - nvx_nexus_segment_to_pg(g_uuid, 0, 2), &m), 0);
	n = restart(n, blocks, 2, r, 4, &rec, NULL);
	for (uint32_t pg = 0; pg < 2; pg++) {
		uint64_t left = 1;

		CU_ASSERT_EQUAL(state_of(n, pg, 13), NVX_NEXUS_OUT);
		CU_ASSERT_EQUAL(nvx_nexus_rejoin(n, pg, 13), 0);
		CU_ASSERT_EQUAL(nvx_nexus_rebuild(n, pg, 13, UINT32_MAX, &left), 0);
		CU_ASSERT_EQUAL(left, 0);
		CU_ASSERT_EQUAL(state_of(n, pg, 13), NVX_NEXUS_IN_SYNC);
	}
	CU_ASSERT_TRUE(grains_equal(&r[0], &r[3], 0, blocks));
	R.n = NULL;
	nvx_nexus_destroy(n);
	for (uint32_t i = 0; i < 4; i++) {
		rep_fini(&r[i]);
	}
}

/*
 * A member that rejoins gets the bitmaps it missed while OUT: once it is the only in-sync
 * member, a restart must still know every grain another OUT member misses.
 */
static void
test_persist_rejoin_gets_bitmaps(void)
{
	const uint64_t blocks = 4096;
	struct rep r[3];
	struct nvx_nexus *n;
	struct nvx_nexus_recovery rec;
	uint64_t left = 1;

	prep_init(r, 3, blocks);
	n = pnexus(blocks, 1, r, 3, NULL, &rec, NULL);
	r[2].broken = true;
	write_ver(n, 100, 1, 1, 0);                /* 12 OUT, misses grain 6 */
	r[1].broken = true;
	write_ver(n, 200, 1, 1, 0);                /* 11 OUT; both miss grain 12 */
	CU_ASSERT_EQUAL(nvx_nexus_tick(n, 100000), 0);   /* bitmaps reach member 10 only */
	r[1].broken = false;
	CU_ASSERT_EQUAL(nvx_nexus_rejoin(n, 0, 11), 0);
	CU_ASSERT_EQUAL(nvx_nexus_rebuild(n, 0, 11, 100, &left), 0);
	CU_ASSERT_EQUAL(state_of(n, 0, 11), NVX_NEXUS_IN_SYNC);
	r[0].broken = true;
	write_ver(n, 300, 1, 1, 0);                /* 10 OUT: 11 is the only in-sync member */
	r[0].broken = false;
	r[2].broken = false;
	n = restart(n, blocks, 1, r, 3, &rec, NULL);
	CU_ASSERT_EQUAL(state_of(n, 0, 11), NVX_NEXUS_IN_SYNC);
	CU_ASSERT_EQUAL(degraded_of(n, 0, 12), 3);  /* grains 6, 12 and 18 */
	CU_ASSERT_EQUAL(degraded_of(n, 0, 10), 1);  /* grain 18 */
	CU_ASSERT_EQUAL(nvx_nexus_rejoin(n, 0, 12), 0);
	CU_ASSERT_EQUAL(nvx_nexus_rebuild(n, 0, 12, 100, &left), 0);
	CU_ASSERT_TRUE(grains_equal(&r[1], &r[2], 0, blocks));
	R.n = NULL;
	nvx_nexus_destroy(n);
	for (uint32_t i = 0; i < 3; i++) {
		rep_fini(&r[i]);
	}
}

/* A failed flush means "rebuild everything", and that survives a restart. */
static void
test_persist_flush_failure(void)
{
	const uint64_t blocks = 4096;
	struct rep r[3];
	struct nvx_nexus *n;
	struct nvx_nexus_recovery rec;
	uint64_t left = 1;

	prep_init(r, 3, blocks);
	n = pnexus(blocks, 1, r, 3, NULL, &rec, NULL);
	write_ver(n, 0, 64, 1, 0);
	r[2].fail_flush = -EIO;
	CU_ASSERT_EQUAL(nvx_nexus_flush(n), 0);
	r[2].fail_flush = 0;
	CU_ASSERT_EQUAL(degraded_of(n, 0, 12), blocks / GB);
	n = restart(n, blocks, 1, r, 3, &rec, NULL);
	CU_ASSERT_EQUAL(degraded_of(n, 0, 12), blocks / GB);
	/* Expanded bits stay "all" until durable: a crash in between still rebuilds everything. */
	CU_ASSERT_EQUAL(nvx_nexus_rejoin(n, 0, 12), 0);
	CU_ASSERT_EQUAL(nvx_nexus_rebuild(n, 0, 12, 10, &left), 0);
	n = restart(n, blocks, 1, r, 3, &rec, NULL);
	CU_ASSERT_EQUAL(degraded_of(n, 0, 12), blocks / GB);
	CU_ASSERT_EQUAL(nvx_nexus_rejoin(n, 0, 12), 0);
	CU_ASSERT_EQUAL(nvx_nexus_rebuild(n, 0, 12, 10, &left), 0);
	CU_ASSERT_EQUAL(nvx_nexus_tick(n, 100000), 0);   /* nothing idle to clear: no flush */
	write_ver(n, 4000, 1, 2, 0);
	CU_ASSERT_EQUAL(nvx_nexus_tick(n, 200000), 0);   /* now the expanded bits are durable */
	n = restart(n, blocks, 1, r, 3, &rec, NULL);
	CU_ASSERT_EQUAL(degraded_of(n, 0, 12), blocks / GB - 10);
	R.n = NULL;
	nvx_nexus_destroy(n);
	for (uint32_t i = 0; i < 3; i++) {
		rep_fini(&r[i]);
	}
}

/* A member that cannot store metadata is ejected from every PG before the data goes out. */
static void
test_persist_meta_failure(void)
{
	const uint64_t blocks = 2 * SEG_BLOCKS;
	struct rep r[3];
	struct nvx_nexus *n;
	struct nvx_nexus_recovery rec;
	struct nvx_nexus_stats st;
	uint32_t pg0;

	prep_init(r, 3, blocks);
	n = pnexus(blocks, 2, r, 3, NULL, &rec, NULL);
	pg0 = nvx_nexus_segment_to_pg(g_uuid, 0, 2);
	r[1].fail_meta = true;
	write_ver(n, 0, 4, 1, 0);
	nvx_nexus_get_stats(n, &st);
	CU_ASSERT_EQUAL(st.meta_failures, 1);
	for (uint32_t pg = 0; pg < 2; pg++) {
		CU_ASSERT_EQUAL(state_of(n, pg, 11), NVX_NEXUS_OUT);
		CU_ASSERT_EQUAL(R.cnt[pg], 2);
	}
	CU_ASSERT_EQUAL(degraded_of(n, pg0, 11), 1);
	r[1].fail_meta = false;
	/* Not every member may fail: the last in-sync one cannot be ejected. */
	r[0].fail_meta = r[2].fail_meta = true;
	write_ver(n, 16, 1, 1, -EIO);
	r[0].fail_meta = r[2].fail_meta = false;
	R.n = NULL;
	nvx_nexus_destroy(n);
	for (uint32_t i = 0; i < 3; i++) {
		rep_fini(&r[i]);
	}
}

/*
 * Randomized crash model: the model of repl_model_run plus clock ticks and Nexus crashes at
 * a random member write (data or metadata). After every restart: the committed sets equal
 * the in-sync sets, in-sync members are identical over the whole volume, every acknowledged
 * write is there; at the end every member is repaired and rebuilt from the persisted
 * bitmaps alone and must equal the in-sync copy.
 */
static struct {
	uint64_t crashes, resync, intent, clears, meta_failures, rebuilt, writes, ejections, power_losses;
} g_pm;

static int
persist_check(struct nvx_nexus *n, struct rep *reps, uint32_t nrep, const uint32_t *ver, const bool *unknown,
	      uint64_t blocks, int *fails)
{
	uint32_t pgs = nvx_nexus_get_pg_count(n);

	check_members(n, reps, nrep, ver, unknown, blocks, fails);
	for (uint64_t s = 0; s * SEG_BLOCKS < blocks; s++) {
		uint32_t pg = nvx_nexus_segment_to_pg(g_uuid, s, pgs);
		uint64_t len = blocks - s * SEG_BLOCKS < SEG_BLOCKS ? blocks - s * SEG_BLOCKS : SEG_BLOCKS;
		int first = -1;

		for (uint32_t i = 0; i < nrep; i++) {
			if (state_of(n, pg, reps[i].id) != NVX_NEXUS_IN_SYNC || reps[i].lost) {
				continue;
			}
			if (first < 0) {
				first = (int)i;
			} else if (!grains_equal(&reps[first], &reps[i], s * SEG_BLOCKS, len & ~(uint64_t)(GB - 1)) &&
				   *fails < 5) {
				(*fails)++;
				fprintf(stderr, "segment %" PRIu64 ": in-sync members %u and %u differ\n", s,
					reps[first].id, reps[i].id);
			}
		}
	}
	return *fails;
}

/*
 * The Nexus restarts and connects to every member afresh. A member that lost power without
 * the old Nexus noticing is in its committed set again; acknowledged but unflushed writes
 * it lost may legitimately be lost (write-cache semantics) if it is the re-sync source,
 * so those blocks are no longer checked for one exact version.
 */
static void
power_restart(struct rep *reps, uint32_t nrep, bool *unknown)
{
	for (uint32_t i = 0; i < nrep; i++) {
		if (reps[i].lost) {
			for (uint64_t k = 0; k < reps[i].nlost; k++) {
				unknown[reps[i].lostb[k]] = true;
			}
			reps[i].lost = false;
			reps[i].nlost = 0;
		}
		reps[i].broken = reps[i].fail_meta = false;
	}
}

static int
persist_model_run(uint64_t seed, int ops)
{
	const uint64_t blocks = 3 * SEG_BLOCKS - 5;
	const uint32_t pgs = 3;
	struct rep reps[MAXM];
	uint32_t nrep = 3;
	uint32_t *ver = calloc(blocks, sizeof(*ver));
	bool *unknown = calloc(blocks, sizeof(*unknown));
	uint8_t *buf = malloc(64 * BS);
	struct nvx_rng g;
	struct nvx_nexus *n;
	struct nvx_nexus_recovery rec;
	uint32_t next_ver = 1;
	uint64_t now = 0;
	int fails = 0;
	bool added = false;

	CU_ASSERT_PTR_NOT_NULL_FATAL(ver && unknown && buf);
	nvx_rng_seed(&g, seed);
	memset(&R, 0, sizeof(R));
	for (uint32_t i = 0; i < MAXM; i++) {
		rep_init(&reps[i], 100 + i, META + blocks);
		reps[i].async = nvx_rng_pct(&g, 50);
	}
	n = pnexus(blocks, pgs, reps, nrep, NULL, &rec, NULL);
	for (int op = 0; op < ops && !fails; op++) {
		uint64_t r = nvx_rng_below(&g, 100);
		uint64_t wlba = 0;
		uint32_t wcnt = 0;
		int rc = 0;

		async_check();

		if (R.crash_in == 0 && nvx_rng_below(&g, 40) == 0) {
			R.crash_in = 1 + (int)nvx_rng_below(&g, 12);
		}
		if (r < 3) {
			struct rep *x = &reps[nvx_rng_below(&g, nrep)];

			x->broken = true;
			x->torn = nvx_rng_pct(&g, 50);
			if (nvx_rng_pct(&g, 40)) {
				/* Its node loses power: unflushed writes are gone. */
				rep_power_loss(x);
				g_pm.power_losses++;
			}
		} else if (r < 5) {
			reps[nvx_rng_below(&g, nrep)].fail_meta = true;
		} else if (r < 10) {
			struct rep *x = &reps[nvx_rng_below(&g, nrep)];

			if (x->lost) {
				/* Back after a power loss: only once the Nexus saw it fail everywhere. */
				for (uint32_t pg = 0; pg < pgs; pg++) {
					if (state_of(n, pg, x->id) != NVX_NEXUS_OUT) {
						x = NULL;
						break;
					}
				}
				if (!x) {
					continue;
				}
				x->lost = false;
				x->nlost = 0;
			}
			x->broken = false;
			x->fail_meta = false;
			for (uint32_t pg = 0; pg < pgs; pg++) {
				if (state_of(n, pg, x->id) == NVX_NEXUS_OUT) {
					CU_ASSERT_EQUAL(nvx_nexus_rejoin(n, pg, x->id), 0);
				}
			}
		} else if (r < 20) {
			for (uint32_t pg = 0; pg < pgs; pg++) {
				for (uint32_t i = 0; i < nrep; i++) {
					if (state_of(n, pg, reps[i].id) == NVX_NEXUS_REBUILDING) {
						uint64_t left;

						rc = nvx_nexus_rebuild(n, pg, reps[i].id, 1 + (uint32_t)nvx_rng_below(&g, 8),
								       &left);
						CU_ASSERT(rc == 0 || rc == -EIO);
					}
				}
			}
		} else if (r < 22) {
			reps[nvx_rng_below(&g, nrep)].fail_flush = nvx_rng_pct(&g, 50) ? -EIO : 0;
			rc = nvx_nexus_flush(n);
			for (uint32_t i = 0; i < nrep; i++) {
				reps[i].fail_flush = 0;
			}
			CU_ASSERT(rc == 0 || rc == -EIO);
		} else if (r < 27) {
			now += nvx_rng_below(&g, 4000);
			rc = nvx_nexus_tick(n, now);
			CU_ASSERT(rc == 0 || rc == -EIO);
		} else if (r < 28 && !added) {
			struct nvx_nexus_member m = rep_member(&reps[3], false);

			nrep = 4;
			added = true;
			for (uint32_t pg = 0; pg < pgs; pg++) {
				rc = nvx_nexus_add_member(n, pg, &m);
				CU_ASSERT(rc == 0 || rc == -EIO);
			}
		} else if (r < 40) {
			model_batch(n, &g, blocks, &next_ver, ver, unknown);
		} else if (r < 70) {
			uint32_t v = next_ver++;

			wlba = zone_lba(&g, blocks);
			wcnt = 1 + (uint32_t)nvx_rng_below(&g, 40);
			if (wlba + wcnt > blocks) {
				wcnt = (uint32_t)(blocks - wlba);
			}
			for (uint32_t i = 0; i < wcnt; i++) {
				fill_block(buf + (size_t)i * BS, wlba + i, v);
			}
			rc = nvx_nexus_write(n, wlba, wcnt, buf, 0);
			CU_ASSERT(rc == 0 || rc == -EIO);
			for (uint32_t i = 0; i < wcnt; i++) {
				if (rc == 0 && !R.frozen) {
					ver[wlba + i] = v;
					unknown[wlba + i] = false;
				} else {
					unknown[wlba + i] = true;
				}
			}
		} else {
			uint64_t lba = zone_lba(&g, blocks);
			uint32_t cnt = 1 + (uint32_t)nvx_rng_below(&g, 40);

			if (lba + cnt > blocks) {
				cnt = (uint32_t)(blocks - lba);
			}
			rc = nvx_nexus_read(n, lba, cnt, buf);
			CU_ASSERT(rc == 0 || rc == -EIO);
		}
		if (R.frozen) {
			/* The Nexus died mid-operation. Its node restarts; replicas are reachable. */
			struct nvx_nexus_stats st;
			int src;

			nvx_nexus_get_stats(n, &st);
			g_pm.meta_failures += st.meta_failures;
			g_pm.writes += st.writes;
			g_pm.ejections += st.ejections;
			g_pm.crashes++;
			power_restart(reps, nrep, unknown);
			n = restart(n, blocks, pgs, reps, nrep, &rec, &src);
			if (src) {
				fprintf(stderr, "seed %" PRIu64 " op %d: start failed %d\n", seed, op, src);
				fails++;
				break;
			}
			g_pm.resync += rec.resync_grains;
			g_pm.intent += rec.intent_grains;
		}
		persist_check(n, reps, nrep, ver, unknown, blocks, &fails);
		if (R.bad_reads || R.empty_commits) {
			fprintf(stderr, "seed %" PRIu64 " op %d: %d reads from a non-in-sync member, %d empty commits\n",
				seed, op, R.bad_reads, R.empty_commits);
			fails++;
		}
		if (fails) {
			fprintf(stderr, "seed %" PRIu64 " failed at op %d (r=%" PRIu64 ")\n", seed, op, r);
		}
	}
	/* Final: one more crash, then repair everything and rebuild from the persisted bitmaps. */
	if (!fails) {
		struct nvx_nexus_stats st;
		int src = 0;

		nvx_nexus_get_stats(n, &st);
		g_pm.meta_failures += st.meta_failures;
		g_pm.writes += st.writes;
		g_pm.ejections += st.ejections;
		power_restart(reps, nrep, unknown);
		n = restart(n, blocks, pgs, reps, nrep, &rec, &src);
		CU_ASSERT_EQUAL(src, 0);
		for (uint32_t pg = 0; pg < pgs && !src; pg++) {
			for (uint32_t i = 0; i < nrep; i++) {
				uint64_t left = 1;

				if (state_of(n, pg, reps[i].id) == NVX_NEXUS_OUT) {
					CU_ASSERT_EQUAL(nvx_nexus_rejoin(n, pg, reps[i].id), 0);
				}
				if (state_of(n, pg, reps[i].id) == NVX_NEXUS_REBUILDING) {
					CU_ASSERT_EQUAL(nvx_nexus_rebuild(n, pg, reps[i].id, UINT32_MAX, &left), 0);
					CU_ASSERT_EQUAL(left, 0);
				}
				if (state_of(n, pg, reps[i].id) != NVX_NEXUS_IN_SYNC && fails < 5) {
					fails++;
					fprintf(stderr, "seed %" PRIu64 ": member %u not in sync after rebuild\n", seed,
						reps[i].id);
				}
			}
		}
		persist_check(n, reps, nrep, ver, unknown, blocks, &fails);
		nvx_nexus_get_stats(n, &st);
		g_pm.rebuilt += st.rebuild_grains;
	}
	R.n = NULL;
	nvx_nexus_destroy(n);
	for (uint32_t i = 0; i < MAXM; i++) {
		rep_fini(&reps[i]);
	}
	free(ver);
	free(unknown);
	free(buf);
	return fails;
}

static void
test_persist_model(void)
{
	const char *e = getenv("NVX_NEXUS_PERSIST_RUNS");
	const char *one = getenv("NVX_NEXUS_PERSIST_SEED");
	int runs = e ? atoi(e) : 30;
	int first = one ? atoi(one) : 0;
	int bad = 0;

	if (one) {
		runs = 1;
	}
	for (int i = first; i < first + runs; i++) {
		if (persist_model_run(0xc0a50000ull + (uint64_t)i, 1500)) {
			fprintf(stderr, "persist model: seed %d failed\n", i);
			if (++bad > 3) {
				break;
			}
		}
	}
	fprintf(stderr, "\n    %d runs: %" PRIu64 " writes, %" PRIu64 " crashes, %" PRIu64 " intent grains at restart, "
		"%" PRIu64 " re-synced, %" PRIu64 " ejections (%" PRIu64 " metadata), %" PRIu64
		" grains rebuilt at the end, %" PRIu64 " member power losses\n    ", runs, g_pm.writes, g_pm.crashes,
		g_pm.intent, g_pm.resync, g_pm.ejections, g_pm.meta_failures, g_pm.rebuilt, g_pm.power_losses);
	CU_ASSERT_EQUAL(bad, 0);
}

/*
 * Concurrent crash model: the persist model with up to PC_ULTS operations in flight at
 * once, each an Argobots ULT; member commands complete in a random order (rep_wait yields
 * first), so writes, batches, reads, flushes, ticks, rejoins and rebuild steps interleave
 * at every wait. The same invariants are checked whenever no operation is in flight:
 * committed sets = in-sync sets, in-sync members identical, every acknowledged write there,
 * and after a crash the restart re-syncs every divergence.
 */
#define PC_ULTS 8

static ABT_thread_attr g_pc_attr;

struct pc {
	struct nvx_nexus *n;
	struct rep *reps;
	uint32_t nrep, pgs;
	uint64_t blocks;
	uint32_t *ver, next_ver;
	bool *unknown;
	uint64_t now;
	bool added;
	int active;
	struct nvx_rng g;
};

struct pc_op {
	struct pc *c;
	uint64_t r, a, b;     /* the kind and its random arguments, drawn at spawn */
};

static void
pc_write(struct pc *c, uint64_t lba, uint32_t cnt)
{
	uint32_t v = c->next_ver++;
	uint8_t *buf = malloc((size_t)cnt * BS);
	int rc;

	CU_ASSERT_PTR_NOT_NULL_FATAL(buf);
	for (uint32_t i = 0; i < cnt; i++) {
		fill_block(buf + (size_t)i * BS, lba + i, v);
	}
	rc = nvx_nexus_write(c->n, lba, cnt, buf, 0);
	CU_ASSERT(rc == 0 || rc == -EIO || rc == -ESTALE);
	for (uint32_t i = 0; i < cnt; i++) {
		if (rc == 0 && !R.frozen) {
			c->ver[lba + i] = v;
			c->unknown[lba + i] = false;
		} else {
			c->unknown[lba + i] = true;
		}
	}
	free(buf);
}

static void
pc_run(void *arg)
{
	struct pc_op *o = arg;
	struct pc *c = o->c;
	struct nvx_nexus *n = c->n;
	int rc;

	if (o->r < 8) {
		for (uint32_t pg = 0; pg < c->pgs; pg++) {
			for (uint32_t i = 0; i < c->nrep; i++) {
				if (state_of(n, pg, c->reps[i].id) == NVX_NEXUS_REBUILDING) {
					uint64_t left;

					rc = nvx_nexus_rebuild(n, pg, c->reps[i].id, 1 + (uint32_t)(o->a % 8), &left);
					CU_ASSERT(rc == 0 || rc == -EIO || rc == -EINVAL || rc == -ESTALE);
				}
			}
		}
	} else if (o->r < 10) {
		rc = nvx_nexus_flush(n);
		CU_ASSERT(rc == 0 || rc == -EIO || rc == -ESTALE);
	} else if (o->r < 15) {
		c->now += o->a % 4000;
		rc = nvx_nexus_tick(n, c->now);
		CU_ASSERT(rc == 0 || rc == -EIO || rc == -ESTALE);
	} else if (o->r < 30) {
		model_batch(n, &c->g, c->blocks, &c->next_ver, c->ver, c->unknown);
	} else if (o->r < 75) {
		uint64_t lba = o->a % c->blocks;
		uint32_t cnt = 1 + (uint32_t)(o->b % 40);

		/* Half of the writes land in one small hot zone: overlapping writes in flight. */
		if (o->b & 64) {
			lba = (o->a % 96) + 4 * SEG_BLOCKS / 3;
			lba = lba < c->blocks ? lba : c->blocks - 1;
		}
		if (lba + cnt > c->blocks) {
			cnt = (uint32_t)(c->blocks - lba);
		}
		pc_write(c, lba, cnt);
	} else {
		uint64_t lba = o->a % c->blocks;
		uint32_t cnt = 1 + (uint32_t)(o->b % 40);
		uint8_t *buf;

		if (lba + cnt > c->blocks) {
			cnt = (uint32_t)(c->blocks - lba);
		}
		buf = malloc((size_t)cnt * BS);
		CU_ASSERT_PTR_NOT_NULL_FATAL(buf);
		rc = nvx_nexus_read(n, lba, cnt, buf);
		CU_ASSERT(rc == 0 || rc == -EIO || rc == -ESTALE);
		free(buf);
	}
	c->active--;
	free(o);
}

static void
pc_quiesce(struct pc *c)
{
	while (c->active) {
		ABT_thread_yield();
	}
}

static int
persist_conc_run(uint64_t seed, int ops)
{
	struct pc c = { .pgs = 3, .nrep = 3, .blocks = 3 * SEG_BLOCKS - 5, .next_ver = 1 };
	struct rep reps[MAXM];
	struct nvx_nexus_recovery rec;
	ABT_xstream xs;
	ABT_pool pool;
	int fails = 0;

	c.reps = reps;
	c.ver = calloc(c.blocks, sizeof(*c.ver));
	c.unknown = calloc(c.blocks, sizeof(*c.unknown));
	CU_ASSERT_PTR_NOT_NULL_FATAL(c.ver && c.unknown);
	CU_ASSERT_EQUAL_FATAL(ABT_xstream_self(&xs), ABT_SUCCESS);
	CU_ASSERT_EQUAL_FATAL(ABT_xstream_get_main_pools(xs, 1, &pool), ABT_SUCCESS);
	nvx_rng_seed(&c.g, seed);
	memset(&R, 0, sizeof(R));
	R.conc = true;
	nvx_rng_seed(&R.yr, seed ^ 0x5eedull);
	for (uint32_t i = 0; i < MAXM; i++) {
		rep_init(&reps[i], 100 + i, META + c.blocks);
		reps[i].async = nvx_rng_pct(&c.g, 75);
	}
	c.n = pnexus(c.blocks, c.pgs, reps, c.nrep, NULL, &rec, NULL);
	for (int op = 0; op < ops && !fails; op++) {
		uint64_t r = nvx_rng_below(&c.g, 100);
		bool check = false;

		if (R.crash_in == 0 && nvx_rng_below(&c.g, 60) == 0) {
			R.crash_in = 1 + (int)nvx_rng_below(&c.g, 30);
		}
		if (r < 3) {
			struct rep *x = &reps[nvx_rng_below(&c.g, c.nrep)];

			x->broken = true;
			x->torn = nvx_rng_pct(&c.g, 50);
		} else if (r < 5) {
			reps[nvx_rng_below(&c.g, c.nrep)].fail_meta = true;
		} else if (r < 10) {
			/* Repair a member and let it rejoin: an exclusive operation, as a ULT too. */
			struct rep *x = &reps[nvx_rng_below(&c.g, c.nrep)];

			x->broken = false;
			x->fail_meta = false;
			for (uint32_t pg = 0; pg < c.pgs; pg++) {
				if (state_of(c.n, pg, x->id) == NVX_NEXUS_OUT) {
					int rc = nvx_nexus_rejoin(c.n, pg, x->id);

					CU_ASSERT(rc == 0 || rc == -EINVAL);
				}
			}
		} else if (r < 11 && !c.added) {
			struct nvx_nexus_member m = rep_member(&reps[3], false);

			c.added = true;
			c.nrep = 4;
			for (uint32_t pg = 0; pg < c.pgs; pg++) {
				int rc = nvx_nexus_add_member(c.n, pg, &m);

				CU_ASSERT(rc == 0 || rc == -EIO || rc == -ESTALE);
			}
		} else {
			struct pc_op *o = malloc(sizeof(*o));

			CU_ASSERT_PTR_NOT_NULL_FATAL(o);
			*o = (struct pc_op){ .c = &c, .r = nvx_rng_below(&c.g, 100), .a = nvx_rng_next(&c.g),
					     .b = nvx_rng_next(&c.g) };
			while (c.active >= PC_ULTS) {
				ABT_thread_yield();
			}
			c.active++;
			CU_ASSERT_EQUAL_FATAL(ABT_thread_create(pool, pc_run, o, g_pc_attr, NULL),
					      ABT_SUCCESS);
		}
		/* Let the ULTs run a little; check at quiet points (and after a crash). */
		for (uint64_t k = nvx_rng_below(&c.g, 6); k > 0; k--) {
			ABT_thread_yield();
		}
		check = R.frozen || op % 25 == 24 || nvx_nexus_is_fenced(c.n);
		if (!check) {
			continue;
		}
		pc_quiesce(&c);
		async_check();
		if (R.frozen || nvx_nexus_is_fenced(c.n)) {
			struct nvx_nexus_stats st;
			int src;

			nvx_nexus_get_stats(c.n, &st);
			g_pm.writes += st.writes;
			g_pm.ejections += st.ejections;
			g_pm.crashes++;
			for (uint32_t i = 0; i < c.nrep; i++) {
				reps[i].broken = reps[i].fail_meta = false;
			}
			c.n = restart(c.n, c.blocks, c.pgs, reps, c.nrep, &rec, &src);
			if (src) {
				fprintf(stderr, "conc seed %" PRIu64 " op %d: start failed %d\n", seed, op, src);
				fails++;
				break;
			}
			g_pm.resync += rec.resync_grains;
			g_pm.intent += rec.intent_grains;
		}
		persist_check(c.n, reps, c.nrep, c.ver, c.unknown, c.blocks, &fails);
		if (R.bad_reads || R.empty_commits) {
			fprintf(stderr, "conc seed %" PRIu64 " op %d: %d bad reads, %d empty commits\n", seed, op,
				R.bad_reads, R.empty_commits);
			fails++;
		}
		if (fails) {
			fprintf(stderr, "conc seed %" PRIu64 " failed at op %d\n", seed, op);
		}
	}
	pc_quiesce(&c);
	if (!fails) {
		int src = 0;

		for (uint32_t i = 0; i < c.nrep; i++) {
			reps[i].broken = reps[i].fail_meta = false;
		}
		c.n = restart(c.n, c.blocks, c.pgs, reps, c.nrep, &rec, &src);
		CU_ASSERT_EQUAL(src, 0);
		for (uint32_t pg = 0; pg < c.pgs && !src; pg++) {
			for (uint32_t i = 0; i < c.nrep; i++) {
				uint64_t left = 1;

				if (state_of(c.n, pg, reps[i].id) == NVX_NEXUS_OUT) {
					CU_ASSERT_EQUAL(nvx_nexus_rejoin(c.n, pg, reps[i].id), 0);
				}
				if (state_of(c.n, pg, reps[i].id) == NVX_NEXUS_REBUILDING) {
					CU_ASSERT_EQUAL(nvx_nexus_rebuild(c.n, pg, reps[i].id, UINT32_MAX, &left), 0);
					CU_ASSERT_EQUAL(left, 0);
				}
				if (state_of(c.n, pg, reps[i].id) != NVX_NEXUS_IN_SYNC && fails < 5) {
					fails++;
					fprintf(stderr, "conc seed %" PRIu64 ": member %u not in sync after rebuild\n",
						seed, reps[i].id);
				}
			}
		}
		persist_check(c.n, reps, c.nrep, c.ver, c.unknown, c.blocks, &fails);
	}
	R.n = NULL;
	nvx_nexus_destroy(c.n);
	R.conc = false;
	for (uint32_t i = 0; i < MAXM; i++) {
		rep_fini(&reps[i]);
	}
	free(c.ver);
	free(c.unknown);
	return fails;
}

static void
test_persist_conc(void)
{
	const char *e = getenv("NVX_NEXUS_CONC_RUNS");
	const char *one = getenv("NVX_NEXUS_CONC_SEED");
	int runs = e ? atoi(e) : 20;
	int first = one ? atoi(one) : 0;
	int bad = 0;

	if (one) {
		runs = 1;
	}
	memset(&g_pm, 0, sizeof(g_pm));
	CU_ASSERT_EQUAL_FATAL(ABT_init(0, NULL), ABT_SUCCESS);
	/* The data plane's ULT stack (rvol.c RV_ULT_STACK), not Argobots' 16 KiB default. */
	CU_ASSERT_EQUAL_FATAL(ABT_thread_attr_create(&g_pc_attr), ABT_SUCCESS);
	CU_ASSERT_EQUAL_FATAL(ABT_thread_attr_set_stacksize(g_pc_attr, 256u << 10), ABT_SUCCESS);
	for (int i = first; i < first + runs; i++) {
		if (persist_conc_run(0xc0c00000ull + (uint64_t)i, 1500)) {
			fprintf(stderr, "concurrent model: seed %d failed\n", i);
			if (++bad > 3) {
				break;
			}
		}
	}
	ABT_thread_attr_free(&g_pc_attr);
	ABT_finalize();
	fprintf(stderr, "\n    %d runs: %" PRIu64 " writes, %" PRIu64 " crashes or fences, %" PRIu64
		" intent grains at restart, %" PRIu64 " re-synced, %" PRIu64 " ejections\n    ", runs, g_pm.writes,
		g_pm.crashes, g_pm.intent, g_pm.resync, g_pm.ejections);
	CU_ASSERT_EQUAL(bad, 0);
}

/* ================================================================ parallel rebuild (Phase 3.2) */
#define PR_GRAINS 24u   /* grains with data at the start of each segment */

struct prb {
	struct nvx_nexus *n;
	uint32_t pg, id;
	int rc;
	uint64_t steps;
	bool done;
	uint64_t other_steps_at_done; /* steps the other rebuild had made when this one finished */
	struct prb *other;
};

static void
prb_run(void *arg)
{
	struct prb *b = arg;
	uint64_t left = 1;

	while (left && !b->rc) {
		b->rc = nvx_nexus_rebuild(b->n, b->pg, b->id, 2, &left);
		b->steps++;
	}
	b->other_steps_at_done = b->other->done ? UINT64_MAX : b->other->steps;
	b->done = true;
}

struct pwr {
	struct nvx_nexus *n;
	uint64_t seg[2];
	uint32_t *ver;          /* per data block (seg index * PR_GRAINS * GB + offset) */
	int writes, rc;
	bool done;
	uint64_t lba;           /* single-write mode: this block, version 900 */
	bool single;
};

static uint64_t
pwr_lba(const struct pwr *w, uint64_t i)
{
	return w->seg[i / ((uint64_t)PR_GRAINS * GB)] * SEG_BLOCKS + i % ((uint64_t)PR_GRAINS * GB);
}

static void
pwr_run(void *arg)
{
	struct pwr *w = arg;
	uint8_t buf[BS];

	if (w->single) {
		fill_block(buf, w->lba, 900);
		w->rc = nvx_nexus_write(w->n, w->lba, 1, buf, 0);
		w->done = true;
		return;
	}
	for (int k = 0; k < w->writes && !w->rc; k++) {
		uint64_t i = nvx_rng_below(&R.yr, 2ull * PR_GRAINS * GB);
		uint64_t lba = pwr_lba(w, i);

		fill_block(buf, lba, w->ver[i] + 1);
		w->rc = nvx_nexus_write(w->n, lba, 1, buf, 0);
		if (!w->rc) {
			w->ver[i]++;
		}
		ABT_thread_yield();
	}
	w->done = true;
}

/* Argobots for one test (the concurrent crash model finalizes it when done). */
static void
prb_abt_begin(ABT_pool *pool)
{
	ABT_xstream xs;

	CU_ASSERT_EQUAL_FATAL(ABT_init(0, NULL), ABT_SUCCESS);
	CU_ASSERT_EQUAL_FATAL(ABT_thread_attr_create(&g_pc_attr), ABT_SUCCESS);
	CU_ASSERT_EQUAL_FATAL(ABT_thread_attr_set_stacksize(g_pc_attr, 256u << 10), ABT_SUCCESS);
	CU_ASSERT_EQUAL_FATAL(ABT_xstream_self(&xs), ABT_SUCCESS);
	CU_ASSERT_EQUAL_FATAL(ABT_xstream_get_main_pools(xs, 1, pool), ABT_SUCCESS);
}

static void
prb_abt_end(void)
{
	ABT_thread_attr_free(&g_pc_attr);
	ABT_finalize();
}

/* Two PGs with one segment each in the first eight segments, or -1. */
static int
two_pg_segments(uint64_t seg[2])
{
	seg[0] = seg[1] = UINT64_MAX;
	for (uint64_t s = 0; s < 8; s++) {
		uint32_t pg = nvx_nexus_segment_to_pg(g_uuid, s, 2);

		if (seg[pg] == UINT64_MAX) {
			seg[pg] = s;
		}
	}
	return seg[0] == UINT64_MAX || seg[1] == UINT64_MAX ? -1 : 0;
}

/* Persist-mode Nexus with two PGs, members reps[0..1] in sync with data, reps[2] added to
 * the given PGs (REBUILDING). The caller runs the rebuilds. */
static struct nvx_nexus *
prb_setup(struct rep *reps, uint64_t seg[2], uint32_t *ver, uint64_t blocks, bool add_pg[2])
{
	struct nvx_nexus_recovery rec;
	struct nvx_nexus *n;
	struct nvx_nexus_member m;
	uint8_t buf[BS];

	for (uint32_t i = 0; i < 3; i++) {
		rep_init(&reps[i], 200 + i, META + blocks);
	}
	reps[1].async = true;
	n = pnexus(blocks, 2, reps, 2, NULL, &rec, NULL);
	for (uint64_t i = 0; i < 2ull * PR_GRAINS * GB; i += 7) {
		struct pwr w = { .seg = { seg[0], seg[1] } };
		uint64_t lba = pwr_lba(&w, i);

		ver[i] = 1;
		fill_block(buf, lba, 1);
		CU_ASSERT_EQUAL_FATAL(nvx_nexus_write(n, lba, 1, buf, 0), 0);
	}
	m = rep_member(&reps[2], false);
	for (uint32_t pg = 0; pg < 2; pg++) {
		if (add_pg[pg]) {
			CU_ASSERT_EQUAL_FATAL(nvx_nexus_add_member(n, pg, &m), 0);
			CU_ASSERT_EQUAL(state_of(n, pg, reps[2].id), NVX_NEXUS_REBUILDING);
		}
	}
	R.sync_yield = true;
	return n;
}

/* The rebuilt member holds the newest version of every data block. */
static void
prb_check(struct rep *reps, const uint64_t seg[2], const uint32_t *ver)
{
	struct pwr w = { .seg = { seg[0], seg[1] } };
	uint8_t out[BS], want[BS];
	struct nvx_nexus *saved = R.n;
	int bad = 0;

	R.n = NULL;     /* direct reads of the member: no state invariant */
	R.sync_yield = false;
	for (uint64_t i = 0; i < 2ull * PR_GRAINS * GB; i++) {
		uint64_t lba = pwr_lba(&w, i);

		CU_ASSERT_EQUAL_FATAL(rep_read(&reps[2], META + lba, 1, out), 0);
		if (ver[i]) {
			fill_block(want, lba, ver[i]);
		} else {
			memset(want, 0, BS);
		}
		bad += memcmp(out, want, BS) != 0;
	}
	CU_ASSERT_EQUAL(bad, 0);
	R.n = saved;
}

/*
 * Two PGs rebuild onto the same new member at once, each in its own ULT, while a third ULT
 * keeps writing to both: the rebuilds interleave (one has made steps when the other
 * finishes), every write completes, and the rebuilt copy holds the newest data of every
 * block (a copy never overwrote a newer client write).
 */
static void
test_parallel_rebuild(void)
{
	const uint64_t blocks = 8 * SEG_BLOCKS;
	struct rep reps[3];
	uint64_t seg[2];
	uint32_t *ver = calloc(2ull * PR_GRAINS * GB, sizeof(*ver));
	bool add[2] = { true, true };
	ABT_pool pool;
	struct nvx_nexus *n;

	CU_ASSERT_PTR_NOT_NULL_FATAL(ver);
	CU_ASSERT_EQUAL_FATAL(two_pg_segments(seg), 0);
	prb_abt_begin(&pool);
	for (uint64_t seed = 1; seed <= 6; seed++) {
		struct prb b[2];
		struct pwr w;

		memset(&R, 0, sizeof(R));
		R.conc = true;
		nvx_rng_seed(&R.yr, seed);
		memset(ver, 0, 2ull * PR_GRAINS * GB * sizeof(*ver));
		n = prb_setup(reps, seg, ver, blocks, add);
		for (uint32_t pg = 0; pg < 2; pg++) {
			b[pg] = (struct prb){ .n = n, .pg = pg, .id = reps[2].id, .other = &b[1 - pg] };
		}
		w = (struct pwr){ .n = n, .seg = { seg[0], seg[1] }, .ver = ver, .writes = 400 };
		CU_ASSERT_EQUAL_FATAL(ABT_thread_create(pool, prb_run, &b[0], g_pc_attr, NULL), ABT_SUCCESS);
		CU_ASSERT_EQUAL_FATAL(ABT_thread_create(pool, prb_run, &b[1], g_pc_attr, NULL), ABT_SUCCESS);
		CU_ASSERT_EQUAL_FATAL(ABT_thread_create(pool, pwr_run, &w, g_pc_attr, NULL), ABT_SUCCESS);
		while (!b[0].done || !b[1].done || !w.done) {
			ABT_thread_yield();
		}
		CU_ASSERT_EQUAL(b[0].rc, 0);
		CU_ASSERT_EQUAL(b[1].rc, 0);
		CU_ASSERT_EQUAL(w.rc, 0);
		CU_ASSERT_EQUAL(state_of(n, 0, reps[2].id), NVX_NEXUS_IN_SYNC);
		CU_ASSERT_EQUAL(state_of(n, 1, reps[2].id), NVX_NEXUS_IN_SYNC);
		/* Whichever finished first, the other had already made progress. */
		CU_ASSERT(b[0].other_steps_at_done > 0 && b[1].other_steps_at_done > 0);
		prb_check(reps, seg, ver);
		CU_ASSERT_EQUAL(R.bad_reads, 0);
		nvx_nexus_destroy(n);
		for (uint32_t i = 0; i < 3; i++) {
			rep_fini(&reps[i]);
		}
	}
	prb_abt_end();
	free(ver);
}

/*
 * A rebuild copy holds only its grain's range: while the copy of grain G waits on the new
 * member, a client write elsewhere completes (the old exclusive step blocked every write),
 * a client write to G waits for the copy, and afterwards the member has the newer data.
 */
static void
test_rebuild_range_lock(void)
{
	const uint64_t blocks = 8 * SEG_BLOCKS;
	struct rep reps[3];
	uint64_t seg[2];
	uint32_t *ver = calloc(2ull * PR_GRAINS * GB, sizeof(*ver));
	bool add[2] = { true, false };
	ABT_pool pool;
	struct nvx_nexus *n;
	struct prb b, none = { .done = true };
	struct pwr other, same;
	uint8_t out[BS], want[BS];
	int k;

	CU_ASSERT_PTR_NOT_NULL_FATAL(ver);
	CU_ASSERT_EQUAL_FATAL(two_pg_segments(seg), 0);
	prb_abt_begin(&pool);
	memset(&R, 0, sizeof(R));
	R.conc = true;
	nvx_rng_seed(&R.yr, 77);
	n = prb_setup(reps, seg, ver, blocks, add);
	R.sync_yield = false;
	/* Hold the copy of PG 0's first data grain on the new member. */
	R.hold_rep = &reps[2];
	R.hold_lba = META + seg[0] * SEG_BLOCKS;
	R.hold = true;
	b = (struct prb){ .n = n, .pg = 0, .id = reps[2].id, .other = &none };
	CU_ASSERT_EQUAL_FATAL(ABT_thread_create(pool, prb_run, &b, g_pc_attr, NULL), ABT_SUCCESS);
	for (k = 0; k < 100000 && !R.held; k++) {
		ABT_thread_yield();
	}
	CU_ASSERT_FATAL(R.held);
	/* A write to PG 1 and one to another grain of PG 0 (it reaches the new member too). */
	other = (struct pwr){ .n = n, .single = true, .lba = seg[1] * SEG_BLOCKS + 3 };
	CU_ASSERT_EQUAL_FATAL(ABT_thread_create(pool, pwr_run, &other, g_pc_attr, NULL), ABT_SUCCESS);
	for (k = 0; k < 100000 && !other.done; k++) {
		ABT_thread_yield();
	}
	CU_ASSERT(other.done && other.rc == 0);
	other = (struct pwr){ .n = n, .single = true, .lba = seg[0] * SEG_BLOCKS + 5 * GB + 1 };
	CU_ASSERT_EQUAL_FATAL(ABT_thread_create(pool, pwr_run, &other, g_pc_attr, NULL), ABT_SUCCESS);
	for (k = 0; k < 100000 && !other.done; k++) {
		ABT_thread_yield();
	}
	CU_ASSERT(other.done && other.rc == 0);
	CU_ASSERT(!b.done);
	/* A write to the held grain waits for the copy. */
	same = (struct pwr){ .n = n, .single = true, .lba = seg[0] * SEG_BLOCKS + 2 };
	CU_ASSERT_EQUAL_FATAL(ABT_thread_create(pool, pwr_run, &same, g_pc_attr, NULL), ABT_SUCCESS);
	for (k = 0; k < 2000; k++) {
		ABT_thread_yield();
	}
	CU_ASSERT(!same.done);
	R.hold = false;
	while (!b.done || !same.done) {
		ABT_thread_yield();
	}
	CU_ASSERT_EQUAL(b.rc, 0);
	CU_ASSERT_EQUAL(same.rc, 0);
	CU_ASSERT_EQUAL(state_of(n, 0, reps[2].id), NVX_NEXUS_IN_SYNC);
	R.n = NULL;
	CU_ASSERT_EQUAL(rep_read(&reps[2], META + seg[0] * SEG_BLOCKS + 2, 1, out), 0);
	fill_block(want, seg[0] * SEG_BLOCKS + 2, 900);
	CU_ASSERT_EQUAL(memcmp(out, want, BS), 0);
	CU_ASSERT_EQUAL(R.bad_reads, 0);
	nvx_nexus_destroy(n);
	for (uint32_t i = 0; i < 3; i++) {
		rep_fini(&reps[i]);
	}
	prb_abt_end();
	free(ver);
}

/*
 * Two volumes on one thread flush at once: each must wait for its own members' commands.
 * (The list of targets was once shared by every volume of a thread, so the second flush
 * overwrote the first one's: a wrong result, -EINVAL or a flush reported too early.)
 */
struct vfl {
	uint64_t gen, open_tag;       /* the command in flight, 0 = none */
	uint32_t delay;               /* yields until it completes */
	int rc;                       /* its result */
	uint32_t waited, bad;
};

struct vfl_job {
	struct nvx_nexus *n;
	int rc;
	bool done;
};

static int
vfl_start(void *ctx, uint64_t *tag)
{
	struct vfl *t = ctx;

	t->bad += t->open_tag != 0;
	*tag = t->open_tag = ++t->gen;
	return 0;
}

static int
vfl_wait(void *ctx, uint64_t tag)
{
	struct vfl *t = ctx;

	if (!t->open_tag || tag != t->open_tag) {
		t->bad++;
		return -EINVAL;
	}
	for (uint32_t i = 0; i < t->delay; i++) {
		ABT_thread_yield();
	}
	t->open_tag = 0;
	t->waited++;
	return t->rc;
}

static void
vfl_run(void *arg)
{
	struct vfl_job *j = arg;

	j->rc = nvx_nexus_flush(j->n);
	j->done = true;
}

static void
test_two_volume_flush(void)
{
	/* Two volumes with two targets each; the second volume's first target fails. */
	struct vfl t[2][2] = { { { .delay = 5 }, { .delay = 5 } }, { { .delay = 2, .rc = -EIO }, { .delay = 9 } } };
	struct vfl_job j[2];
	ABT_pool pool;

	prb_abt_begin(&pool);
	for (uint32_t i = 0; i < 2; i++) {
		struct nvx_nexus_opts o = { .size_blocks = 8 * SEG_BLOCKS, .pg_count = 2, .yield = t_yield,
					    .self = t_self };

		memcpy(o.volume_uuid, g_uuid, 16);
		o.volume_uuid[0] ^= (uint8_t)i;
		j[i] = (struct vfl_job){ 0 };
		CU_ASSERT_EQUAL_FATAL(nvx_nexus_create(&j[i].n, &o), 0);
		for (uint32_t pg = 0; pg < 2; pg++) {
			struct nvx_nexus_target tg = { .ctx = &t[i][pg], .start_flush = vfl_start,
						       .wait = vfl_wait };

			CU_ASSERT_EQUAL_FATAL(nvx_nexus_set_target(j[i].n, pg, &tg), 0);
		}
	}
	for (uint32_t i = 0; i < 2; i++) {
		CU_ASSERT_EQUAL_FATAL(ABT_thread_create(pool, vfl_run, &j[i], g_pc_attr, NULL), ABT_SUCCESS);
	}
	while (!j[0].done || !j[1].done) {
		ABT_thread_yield();
	}
	CU_ASSERT_EQUAL(j[0].rc, 0);
	CU_ASSERT_EQUAL(j[1].rc, -EIO);         /* its own member's failure, not the other's */
	for (uint32_t i = 0; i < 2; i++) {
		for (uint32_t pg = 0; pg < 2; pg++) {
			CU_ASSERT_EQUAL(t[i][pg].bad, 0);
			CU_ASSERT_EQUAL(t[i][pg].waited, 1);
			CU_ASSERT_EQUAL(t[i][pg].open_tag, 0);
		}
		nvx_nexus_destroy(j[i].n);
	}
	prb_abt_end();
}

int
main(void)
{
	CU_pSuite s;

	if (CU_initialize_registry() != CUE_SUCCESS) {
		return 1;
	}
	s = CU_add_suite("nexus", NULL, NULL);
	CU_add_test(s, "hash parity with the Go control plane", test_hash_parity);
	CU_add_test(s, "pg_count from volume size", test_pg_count);
	CU_add_test(s, "I/O split across a segment boundary", test_split_at_segment_boundary);
	CU_add_test(s, "prepare split, flush de-duplication", test_prepare_split_and_flush_dedup);
	CU_add_test(s, "per-PG targets route to different volumes", test_multiple_targets);
	CU_add_test(s, "random I/O in a 2 MiB window across a boundary", test_random_window);
	CU_add_test(s, "errors, read-only, missing target", test_errors);
	CU_add_test(s, "getters and fresh statistics", test_getters);
	CU_add_test(s, "online grow: size and PG count", test_grow);
	CU_add_test(s, "replication: eject before ack, rejoin copies missed grains", test_repl_eject_rejoin);
	CU_add_test(s, "replication: full rejoin rebuilds even an in-sync member", test_repl_rejoin_full);
	CU_add_test(s, "replication: all members fail, refused commit fences", test_repl_all_fail_and_fence);
	CU_add_test(s, "replication: read failover from the local member", test_repl_read_failover);
	CU_add_test(s, "replication: read repair from an in-sync peer", test_repl_read_repair);
	CU_add_test(s, "encryption: read repair copies ciphertext", test_repl_read_repair_encrypted);
	CU_add_test(s, "striping: per-PG members, grow keeps the PG count", test_repl_striped_grow);
	CU_add_test(s, "striping: shared member never keeps stale data", test_repl_shared_member_stale);
	CU_add_test(s, "striping: a restored volume keeps its source's segment layout", test_repl_restore_layout);
	CU_add_test(s, "replication: empty member joins and rebuilds", test_repl_add_member);
	CU_add_test(s, "rebalance: make-before-break move, retire never below keep", test_repl_move_member);
	CU_add_test(s, "replication: failed flush forces a full rebuild", test_repl_flush_failure);
	CU_add_test(s, "replication: remote members get writes in parallel", test_repl_async_fanout);
	CU_add_test(s, "replication: batched writes go out together, in order", test_repl_batch);
	CU_add_test(s, "encryption: XTS write/read/batch/rebuild", test_encryption);
	CU_add_test(s, "replication: randomized fault model", test_repl_model);
	CU_add_test(s, "persist: in-flight write re-synced after a crash", test_persist_intent_resync);
	CU_add_test(s, "persist: intent chunks: one update per chunk, whole chunk re-synced", test_persist_intent_chunk);
	CU_add_test(s, "persist: intent bits clear after 5 s idle", test_persist_tick);
	CU_add_test(s, "persist: degraded grains survive restarts", test_persist_degraded_restart);
	CU_add_test(s, "persist: a crash during an add leaves no blind PG", test_persist_partial_add_restart);
	CU_add_test(s, "persist: a rejoined member carries the bitmaps", test_persist_rejoin_gets_bitmaps);
	CU_add_test(s, "persist: failed flush rebuilds everything across a restart", test_persist_flush_failure);
	CU_add_test(s, "persist: metadata write failure ejects everywhere", test_persist_meta_failure);
	CU_add_test(s, "persist: randomized crash model", test_persist_model);
	CU_add_test(s, "fencing: failover by reservation, stale Nexus refused", test_pr_failover);
	CU_add_test(s, "fencing: no key, no reservations", test_pr_off);
	CU_add_test(s, "persist: concurrent crash model (Argobots ULTs)", test_persist_conc);
	CU_add_test(s, "flush: two volumes at once keep their own results", test_two_volume_flush);
	CU_add_test(s, "parallel rebuild: two PGs at once beside client writes", test_parallel_rebuild);
	CU_add_test(s, "parallel rebuild: a copy locks only its grain's range", test_rebuild_range_lock);
	CU_basic_set_mode(CU_BRM_VERBOSE);
	CU_basic_run_tests();
	int failed = CU_get_number_of_failures();
	CU_cleanup_registry();
	return failed ? 1 : 0;
}
