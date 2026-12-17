/*
 * Week-1 smoke test: start SPDK, open a bdev, write one 4 KB block with a known
 * pattern, read it back and compare CRC32C. Exit code 0 on success.
 *
 *   korslab-smoke --no-huge -s 512 --json tests/smoke/malloc.json [-b Malloc0]
 */
#include "spdk/stdinc.h"
#include "spdk/bdev.h"
#include "spdk/crc32.h"
#include "spdk/env.h"
#include "spdk/event.h"
#include "spdk/log.h"
#include "spdk/string.h"
#include "spdk/thread.h"

#define BLOCK_SIZE 4096u
#define TEST_LBA   7u

static const char *g_bdev_name = "Malloc0";

struct smoke_ctx {
	struct spdk_bdev_desc *desc;
	struct spdk_io_channel *ch;
	uint8_t *wbuf;
	uint8_t *rbuf;
	uint32_t wcrc;
	int rc;
};

static void
smoke_finish(struct smoke_ctx *s, int rc)
{
	s->rc = rc;
	if (s->ch) {
		spdk_put_io_channel(s->ch);
	}
	if (s->desc) {
		spdk_bdev_close(s->desc);
	}
	spdk_dma_free(s->wbuf);
	spdk_dma_free(s->rbuf);
	spdk_app_stop(rc);
}

static void
read_done(struct spdk_bdev_io *io, bool success, void *arg)
{
	struct smoke_ctx *s = arg;
	uint32_t rcrc;

	spdk_bdev_free_io(io);
	if (!success) {
		SPDK_ERRLOG("read failed\n");
		smoke_finish(s, -EIO);
		return;
	}
	rcrc = spdk_crc32c_update(s->rbuf, BLOCK_SIZE, ~0u) ^ ~0u;
	if (rcrc != s->wcrc || memcmp(s->wbuf, s->rbuf, BLOCK_SIZE) != 0) {
		SPDK_ERRLOG("data mismatch: wrote crc %08x, read crc %08x\n", s->wcrc, rcrc);
		smoke_finish(s, -EILSEQ);
		return;
	}
	printf("SMOKE OK: bdev=%s lba=%u size=%u crc32c=%08x\n", g_bdev_name, TEST_LBA, BLOCK_SIZE, rcrc);
	smoke_finish(s, 0);
}

static void
write_done(struct spdk_bdev_io *io, bool success, void *arg)
{
	struct smoke_ctx *s = arg;
	int rc;

	spdk_bdev_free_io(io);
	if (!success) {
		SPDK_ERRLOG("write failed\n");
		smoke_finish(s, -EIO);
		return;
	}
	rc = spdk_bdev_read_blocks(s->desc, s->ch, s->rbuf, TEST_LBA, 1, read_done, s);
	if (rc) {
		SPDK_ERRLOG("submit read: %s\n", spdk_strerror(-rc));
		smoke_finish(s, rc);
	}
}

static void
bdev_event(enum spdk_bdev_event_type type, struct spdk_bdev *bdev, void *ctx)
{
	(void)bdev;
	(void)ctx;
	SPDK_NOTICELOG("unhandled bdev event %d\n", type);
}

static void
smoke_start(void *arg)
{
	struct smoke_ctx *s = arg;
	struct spdk_bdev *bdev;
	int rc;

	rc = spdk_bdev_open_ext(g_bdev_name, true, bdev_event, NULL, &s->desc);
	if (rc) {
		SPDK_ERRLOG("open bdev %s: %s\n", g_bdev_name, spdk_strerror(-rc));
		smoke_finish(s, rc);
		return;
	}
	bdev = spdk_bdev_desc_get_bdev(s->desc);
	if (spdk_bdev_get_block_size(bdev) != BLOCK_SIZE) {
		SPDK_ERRLOG("expected %u-byte blocks, got %u\n", BLOCK_SIZE, spdk_bdev_get_block_size(bdev));
		smoke_finish(s, -EINVAL);
		return;
	}
	s->ch = spdk_bdev_get_io_channel(s->desc);
	s->wbuf = spdk_dma_zmalloc(BLOCK_SIZE, BLOCK_SIZE, NULL);
	s->rbuf = spdk_dma_zmalloc(BLOCK_SIZE, BLOCK_SIZE, NULL);
	if (!s->ch || !s->wbuf || !s->rbuf) {
		smoke_finish(s, -ENOMEM);
		return;
	}
	for (uint32_t i = 0; i < BLOCK_SIZE; i++) {
		s->wbuf[i] = (uint8_t)(i * 31u + 7u);
	}
	s->wcrc = spdk_crc32c_update(s->wbuf, BLOCK_SIZE, ~0u) ^ ~0u;

	rc = spdk_bdev_write_blocks(s->desc, s->ch, s->wbuf, TEST_LBA, 1, write_done, s);
	if (rc) {
		SPDK_ERRLOG("submit write: %s\n", spdk_strerror(-rc));
		smoke_finish(s, rc);
	}
}

static int
parse_arg(int ch, char *arg)
{
	if (ch == 'b') {
		g_bdev_name = arg;
		return 0;
	}
	return -EINVAL;
}

static void
usage(void)
{
	printf(" -b <name>                bdev to test (default Malloc0)\n");
}

int
main(int argc, char **argv)
{
	struct spdk_app_opts opts = {};
	struct smoke_ctx s = {};
	int rc;

	spdk_app_opts_init(&opts, sizeof(opts));
	opts.name = "korslab-smoke";
	rc = spdk_app_parse_args(argc, argv, &opts, "b:", NULL, parse_arg, usage);
	if (rc != SPDK_APP_PARSE_ARGS_SUCCESS) {
		return rc == SPDK_APP_PARSE_ARGS_HELP ? 0 : 1;
	}
	rc = spdk_app_start(&opts, smoke_start, &s);
	spdk_app_fini();
	if (rc == 0) {
		rc = s.rc;
	}
	return rc == 0 ? 0 : 1;
}
