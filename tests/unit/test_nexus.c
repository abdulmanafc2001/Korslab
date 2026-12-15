/*
 * Nexus routing engine: hash parity with the Go control plane, segment splitting,
 * per-PG target routing, group-commit preparation, flush de-duplication and errors.
 */
#include "sds/nexus.h"

#include <CUnit/Basic.h>
#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BS SDS_BLOCK_SIZE
#define SEG_BLOCKS SDS_NEXUS_SEGMENT_BLOCKS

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

static struct sds_nexus_target
fake_target(struct fake *f)
{
	return (struct sds_nexus_target){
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
	CU_ASSERT_EQUAL(sds_nexus_segment_key(g_uuid, 0), 0x36a4ef80e265da4dull);
	CU_ASSERT_EQUAL(sds_nexus_segment_key(g_uuid, 1), 0xd2d246315fd93ddcull);
	CU_ASSERT_EQUAL(sds_nexus_segment_key(g_uuid, 2), 0x82603a7172a1a9afull);
	CU_ASSERT_EQUAL(sds_nexus_segment_key(g_uuid, 3), 0x369fe085029c641aull);
	CU_ASSERT_EQUAL(sds_nexus_segment_key(g_uuid, 7), 0x94e17aa8ca34a1a3ull);
	CU_ASSERT_EQUAL(sds_nexus_segment_key(g_uuid, 15), 0x715a0e3d160bccfeull);
	CU_ASSERT_EQUAL(sds_nexus_segment_key(g_uuid, 16), 0x618a2013a2343c9cull);
	CU_ASSERT_EQUAL(sds_nexus_segment_key(g_uuid, 255), 0x9c611f77e7722bbcull);
	CU_ASSERT_EQUAL(sds_nexus_segment_key(g_uuid, 256), 0x0649c034d21e95c9ull);
	CU_ASSERT_EQUAL(sds_nexus_segment_key(g_uuid, 4096), 0x6232d74438a64a5eull);

	CU_ASSERT_EQUAL(sds_nexus_jump_hash(0, 0), -1);
	CU_ASSERT_EQUAL(sds_nexus_jump_hash(12345, 1), 0);

	static const uint64_t segs[] = { 0, 1, 2, 3, 7, 15, 16, 255, 256, 4096 };
	static const uint32_t pg16[] = { 1, 0, 5, 9, 6, 7, 12, 4, 4, 3 };
	static const uint32_t pg256[] = { 215, 194, 205, 33, 24, 7, 86, 224, 37, 201 };

	for (size_t i = 0; i < sizeof(segs) / sizeof(segs[0]); i++) {
		CU_ASSERT_EQUAL(sds_nexus_segment_to_pg(g_uuid, segs[i], 16), pg16[i]);
		CU_ASSERT_EQUAL(sds_nexus_segment_to_pg(g_uuid, segs[i], 256), pg256[i]);
	}
}

static void
test_pg_count(void)
{
	CU_ASSERT_EQUAL(sds_nexus_pg_count(0), 1);
	CU_ASSERT_EQUAL(sds_nexus_pg_count(1), 1);
	CU_ASSERT_EQUAL(sds_nexus_pg_count(64ull << 30), 1);
	CU_ASSERT_EQUAL(sds_nexus_pg_count((64ull << 30) + 1), 2);
	CU_ASSERT_EQUAL(sds_nexus_pg_count(1ull << 40), 16);
	CU_ASSERT_EQUAL(sds_nexus_pg_count(100ull << 40), 256);
}

/* ================================================================ routing */
static void
test_split_at_segment_boundary(void)
{
	struct fake f = {
		.window_start = SEG_BLOCKS - 100,
		.window_blocks = 200,
	};
	struct sds_nexus_target t = fake_target(&f);
	struct sds_nexus_opts o = {
		.size_blocks = 4 * SEG_BLOCKS,
		.target = &t,
	};
	struct sds_nexus *n = NULL;
	struct sds_nexus_stats st;
	uint8_t *in = malloc(200 * BS), *out = malloc(200 * BS);

	CU_ASSERT_PTR_NOT_NULL_FATAL(in);
	CU_ASSERT_PTR_NOT_NULL_FATAL(out);
	f.data = calloc(200, BS);
	CU_ASSERT_PTR_NOT_NULL_FATAL(f.data);
	memcpy(o.volume_uuid, g_uuid, sizeof(g_uuid));
	CU_ASSERT_EQUAL_FATAL(sds_nexus_create(&n, &o), 0);
	fill_pattern(in, 200 * BS, 3);

	CU_ASSERT_EQUAL(sds_nexus_write(n, f.window_start, 200, in, 0), 0);
	CU_ASSERT_EQUAL(f.nwrite, 2);
	CU_ASSERT_EQUAL(f.write_log[0].lba, f.window_start);
	CU_ASSERT_EQUAL(f.write_log[0].nblocks, 100);
	CU_ASSERT_EQUAL(f.write_log[1].lba, SEG_BLOCKS);
	CU_ASSERT_EQUAL(f.write_log[1].nblocks, 100);
	CU_ASSERT_EQUAL(memcmp(f.data, in, 200 * BS), 0);

	memset(out, 0, 200 * BS);
	CU_ASSERT_EQUAL(sds_nexus_read(n, f.window_start, 200, out), 0);
	CU_ASSERT_EQUAL(f.nread, 2);
	CU_ASSERT_EQUAL(f.read_log[0].lba, f.window_start);
	CU_ASSERT_EQUAL(f.read_log[0].nblocks, 100);
	CU_ASSERT_EQUAL(f.read_log[1].lba, SEG_BLOCKS);
	CU_ASSERT_EQUAL(f.read_log[1].nblocks, 100);
	CU_ASSERT_EQUAL(memcmp(out, in, 200 * BS), 0);

	sds_nexus_get_stats(n, &st);
	CU_ASSERT_EQUAL(st.reads, 1);
	CU_ASSERT_EQUAL(st.writes, 1);
	CU_ASSERT_EQUAL(st.split_ios, 2);
	CU_ASSERT_EQUAL(st.child_ios, 4);
	CU_ASSERT_EQUAL(st.segments, 4);
	CU_ASSERT_EQUAL(st.bytes_written, 200ull * BS);
	CU_ASSERT_EQUAL(st.bytes_read, 200ull * BS);

	sds_nexus_destroy(n);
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
	struct sds_nexus_target t = fake_target(&f);
	struct sds_nexus_opts o = {
		.size_blocks = 4 * SEG_BLOCKS,
		.pg_count = 4,
		.target = &t,
	};
	struct sds_nexus *n = NULL;
	struct sds_nexus_stats st;

	CU_ASSERT_PTR_NOT_NULL_FATAL(f.data = calloc(20, BS));
	memcpy(o.volume_uuid, g_uuid, sizeof(g_uuid));
	CU_ASSERT_EQUAL_FATAL(sds_nexus_create(&n, &o), 0);

	CU_ASSERT_EQUAL(sds_nexus_prepare_write(n, f.window_start, 20), 0);
	CU_ASSERT_EQUAL(f.nprepare, 2);
	CU_ASSERT_EQUAL(f.prepare_log[0].lba, f.window_start);
	CU_ASSERT_EQUAL(f.prepare_log[0].nblocks, 10);
	CU_ASSERT_EQUAL(f.prepare_log[1].lba, SEG_BLOCKS);
	CU_ASSERT_EQUAL(f.prepare_log[1].nblocks, 10);

	/* Four PGs, all pointing at the same target: one flush is enough. */
	CU_ASSERT_EQUAL(sds_nexus_flush(n), 0);
	CU_ASSERT_EQUAL(f.nflush, 1);

	sds_nexus_get_stats(n, &st);
	CU_ASSERT_EQUAL(st.prepares, 1);
	CU_ASSERT_EQUAL(st.flushes, 1);
	CU_ASSERT_EQUAL(st.segments, 2); /* two prepare children; flush does not route */

	sds_nexus_destroy(n);
	free(f.data);
}

static void
test_multiple_targets(void)
{
	struct fake f[4] = {};
	struct sds_nexus_target t[4];
	struct sds_nexus_opts o = {
		.size_blocks = 64 * SEG_BLOCKS,
		.pg_count = 4,
	};
	struct sds_nexus *n = NULL;
	uint64_t seg_for_pg[4];
	uint8_t data[4][BS], out[BS];

	memcpy(o.volume_uuid, g_uuid, sizeof(g_uuid));
	for (int i = 0; i < 4; i++) {
		seg_for_pg[i] = UINT64_MAX;
		t[i] = fake_target(&f[i]);
	}
	for (uint64_t s = 0; s < 64; s++) {
		uint32_t pg = sds_nexus_segment_to_pg(g_uuid, s, 4);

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
	CU_ASSERT_EQUAL_FATAL(sds_nexus_create(&n, &o), 0);
	for (uint32_t pg = 0; pg < 4; pg++) {
		CU_ASSERT_EQUAL_FATAL(sds_nexus_set_target(n, pg, &t[pg]), 0);
	}

	for (int i = 0; i < 4; i++) {
		CU_ASSERT_EQUAL(sds_nexus_write(n, f[i].window_start, 1, data[i], 0), 0);
		CU_ASSERT_EQUAL(f[i].nwrite, 1);
		CU_ASSERT_EQUAL(f[i].write_log[0].lba, f[i].window_start);
		CU_ASSERT_EQUAL(memcmp(f[i].data, data[i], BS), 0);
	}
	for (int i = 0; i < 4; i++) {
		CU_ASSERT_EQUAL(sds_nexus_read(n, f[i].window_start, 1, out), 0);
		CU_ASSERT_EQUAL(f[i].nread, 1);
		CU_ASSERT_EQUAL(memcmp(out, data[i], BS), 0);
	}
	/* Distinct targets: a flush reaches every one. */
	CU_ASSERT_EQUAL(sds_nexus_flush(n), 0);
	for (int i = 0; i < 4; i++) {
		CU_ASSERT_EQUAL(f[i].nflush, 1);
	}

	sds_nexus_destroy(n);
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
	struct sds_nexus_target t = fake_target(&f);
	struct sds_nexus_opts o = {
		.size_blocks = 4 * SEG_BLOCKS,
		.target = &t,
	};
	struct sds_nexus *n = NULL;
	uint8_t *ref, *io;
	uint32_t seed = 0x9e3779b9;

	CU_ASSERT_PTR_NOT_NULL_FATAL(ref = calloc(f.window_blocks, BS));
	CU_ASSERT_PTR_NOT_NULL_FATAL(io = calloc(f.window_blocks, BS));
	f.data = ref;
	memcpy(o.volume_uuid, g_uuid, sizeof(g_uuid));
	CU_ASSERT_EQUAL_FATAL(sds_nexus_create(&n, &o), 0);

	for (int i = 0; i < 2000; i++) {
		uint64_t off = (seed = seed * 1664525u + 1013904223u) % (f.window_blocks - 64);
		uint32_t len = 1 + (seed >> 8) % 64;
		uint64_t lba = f.window_start + off;
		uint8_t *b = io + off * BS;

		if (seed & 1) {
			fill_pattern(b, (size_t)len * BS, (unsigned)i);
			CU_ASSERT_EQUAL_FATAL(sds_nexus_write(n, lba, len, b, 0), 0);
			memcpy(ref + off * BS, b, (size_t)len * BS);
		} else {
			memset(b, 0, (size_t)len * BS);
			CU_ASSERT_EQUAL_FATAL(sds_nexus_read(n, lba, len, b), 0);
			CU_ASSERT_EQUAL(memcmp(b, ref + off * BS, (size_t)len * BS), 0);
		}
	}
	CU_ASSERT_EQUAL(sds_nexus_flush(n), 0);

	sds_nexus_destroy(n);
	free(ref);
	free(io);
}

/* ================================================================ errors */
static void
test_errors(void)
{
	struct fake f = { .window_start = 0, .window_blocks = 8 };
	struct sds_nexus_target t = fake_target(&f);
	struct sds_nexus_opts o = {
		.size_blocks = 8,
		.target = &t,
	};
	struct sds_nexus *n = NULL;
	uint8_t buf[8 * BS];

	CU_ASSERT_PTR_NOT_NULL_FATAL(f.data = calloc(8, BS));
	memcpy(o.volume_uuid, g_uuid, sizeof(g_uuid));

	CU_ASSERT_EQUAL(sds_nexus_create(NULL, &o), -EINVAL);
	o.size_blocks = 0;
	CU_ASSERT_EQUAL(sds_nexus_create(&n, &o), -EINVAL);
	o.size_blocks = 8;
	o.pg_count = SDS_NEXUS_MAX_PGS + 1;
	CU_ASSERT_EQUAL(sds_nexus_create(&n, &o), -EINVAL);
	o.pg_count = 0;
	CU_ASSERT_EQUAL_FATAL(sds_nexus_create(&n, &o), 0);
	CU_ASSERT_EQUAL(memcmp(sds_nexus_get_uuid(n), g_uuid, 16), 0);

	CU_ASSERT_EQUAL(sds_nexus_read(n, 8, 1, buf), -EINVAL);
	CU_ASSERT_EQUAL(sds_nexus_write(n, 0, 9, buf, 0), -EINVAL);
	CU_ASSERT_EQUAL(sds_nexus_prepare_write(n, 8, 1), -EINVAL);
	CU_ASSERT_EQUAL(sds_nexus_read(n, UINT64_MAX, 2, buf), -EINVAL);
	CU_ASSERT_EQUAL(sds_nexus_set_target(n, 1, &t), -EINVAL);

	f.fail_write = -EIO;
	CU_ASSERT_EQUAL(sds_nexus_write(n, 0, 1, buf, 0), -EIO);
	f.fail_write = 0;
	f.fail_read = -EIO;
	CU_ASSERT_EQUAL(sds_nexus_read(n, 0, 1, buf), -EIO);
	f.fail_read = 0;
	f.fail_prepare = -ENOSPC;
	CU_ASSERT_EQUAL(sds_nexus_prepare_write(n, 0, 1), -ENOSPC);
	f.fail_prepare = 0;
	f.fail_flush = -EIO;
	CU_ASSERT_EQUAL(sds_nexus_flush(n), -EIO);
	f.fail_flush = 0;

	/* A read-only Nexus refuses writes and preparation but still reads. */
	struct sds_nexus *ro = NULL;
	o.read_only = true;
	CU_ASSERT_EQUAL_FATAL(sds_nexus_create(&ro, &o), 0);
	CU_ASSERT_TRUE(sds_nexus_is_read_only(ro));
	CU_ASSERT_EQUAL(sds_nexus_write(ro, 0, 1, buf, 0), -EROFS);
	CU_ASSERT_EQUAL(sds_nexus_prepare_write(ro, 0, 1), -EROFS);
	CU_ASSERT_EQUAL(sds_nexus_read(ro, 0, 1, buf), 0);
	sds_nexus_destroy(ro);

	/* No target installed: I/O and flush fail with -ENODEV. */
	struct sds_nexus *empty = NULL;
	o.read_only = false;
	o.target = NULL;
	CU_ASSERT_EQUAL_FATAL(sds_nexus_create(&empty, &o), 0);
	CU_ASSERT_EQUAL(sds_nexus_read(empty, 0, 1, buf), -ENODEV);
	CU_ASSERT_EQUAL(sds_nexus_write(empty, 0, 1, buf, 0), -ENODEV);
	CU_ASSERT_EQUAL(sds_nexus_prepare_write(empty, 0, 1), -ENODEV);
	CU_ASSERT_EQUAL(sds_nexus_flush(empty), -ENODEV);
	CU_ASSERT_EQUAL_FATAL(sds_nexus_set_target(empty, 0, &t), 0);
	CU_ASSERT_EQUAL(sds_nexus_read(empty, 0, 1, buf), 0);
	sds_nexus_destroy(empty);

	sds_nexus_destroy(n);
	free(f.data);
}

static void
test_getters(void)
{
	struct fake f = { .window_start = 0, .window_blocks = 1 };
	struct sds_nexus_target t = fake_target(&f);
	struct sds_nexus_opts o = { .size_blocks = 3 };
	struct sds_nexus *n = NULL;
	struct sds_nexus_stats st;
	struct sds_nexus_stats zero = {};

	CU_ASSERT_PTR_NOT_NULL_FATAL(f.data = calloc(1, BS));
	memcpy(o.volume_uuid, g_uuid, sizeof(g_uuid));
	o.target = &t;
	o.pg_count = 7;
	CU_ASSERT_EQUAL_FATAL(sds_nexus_create(&n, &o), 0);
	CU_ASSERT_EQUAL(sds_nexus_get_pg_count(n), 7);
	CU_ASSERT_EQUAL(sds_nexus_get_size_blocks(n), 3);
	CU_ASSERT_FALSE(sds_nexus_is_read_only(n));
	CU_ASSERT_EQUAL(memcmp(sds_nexus_get_uuid(n), g_uuid, 16), 0);
	sds_nexus_get_stats(n, &st);
	CU_ASSERT_EQUAL(memcmp(&st, &zero, sizeof(st)), 0);
	sds_nexus_destroy(n);
	free(f.data);
}

/* Online grow (spec 4.4): size and pg_count match a fresh Nexus of the new size. */
static void
test_grow(void)
{
	const uint64_t GIB = (1ull << 30) / BS;
	struct fake f = { .window_start = 80 * GIB, .window_blocks = 1 };
	struct sds_nexus_target t = fake_target(&f);
	struct sds_nexus_opts o = { .size_blocks = 10 * GIB };
	struct sds_nexus *n = NULL;
	uint8_t in[BS], out[BS];

	CU_ASSERT_PTR_NOT_NULL_FATAL(f.data = calloc(1, BS));
	memcpy(o.volume_uuid, g_uuid, sizeof(g_uuid));
	o.target = &t;
	CU_ASSERT_EQUAL_FATAL(sds_nexus_create(&n, &o), 0);
	CU_ASSERT_EQUAL(sds_nexus_get_pg_count(n), 1);
	fill_pattern(in, BS, 9);
	/* Past the end before the grow. */
	CU_ASSERT_EQUAL(sds_nexus_write(n, 80 * GIB, 1, in, 0), -EINVAL);
	/* Shrink is refused and changes nothing. */
	CU_ASSERT_EQUAL(sds_nexus_grow(n, 5 * GIB), -EINVAL);
	CU_ASSERT_EQUAL(sds_nexus_get_size_blocks(n), 10 * GIB);
	/* 10 GiB -> 100 GiB: 2 PGs (ceil(100 / 64)), both routed to the target. */
	CU_ASSERT_EQUAL(sds_nexus_grow(n, 100 * GIB), 0);
	CU_ASSERT_EQUAL(sds_nexus_get_size_blocks(n), 100 * GIB);
	CU_ASSERT_EQUAL(sds_nexus_get_pg_count(n), sds_nexus_pg_count(100ull << 30));
	CU_ASSERT_EQUAL(sds_nexus_get_pg_count(n), 2);
	CU_ASSERT_EQUAL(sds_nexus_write(n, 80 * GIB, 1, in, 0), 0);
	CU_ASSERT_EQUAL(sds_nexus_read(n, 80 * GIB, 1, out), 0);
	CU_ASSERT_EQUAL(memcmp(in, out, BS), 0);
	CU_ASSERT_EQUAL(sds_nexus_write(n, 100 * GIB, 1, in, 0), -EINVAL);
	/* An explicit pg_count is never reduced by a small grow. */
	sds_nexus_destroy(n);
	o.pg_count = 7;
	CU_ASSERT_EQUAL_FATAL(sds_nexus_create(&n, &o), 0);
	CU_ASSERT_EQUAL(sds_nexus_grow(n, 20 * GIB), 0);
	CU_ASSERT_EQUAL(sds_nexus_get_pg_count(n), 7);
	sds_nexus_destroy(n);
	free(f.data);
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
	CU_basic_set_mode(CU_BRM_VERBOSE);
	CU_basic_run_tests();
	int failed = CU_get_number_of_failures();
	CU_cleanup_registry();
	return failed ? 1 : 0;
}
