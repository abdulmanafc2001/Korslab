/*
 * Crash-cycle stress through the full SPDK bdev stack:
 *   random writes + flushes (spdk_bdev_*) -> power cut -> read back -> ackcheck.
 *
 *   nvx_crashsim_stress --no-huge -s 512 --json tests/crashsim/crashsim.json \
 *                       [--cycles 2000] [--seed N] [--tear] [--bdev Crash0]
 *
 * --tear  tear 512 B sectors at each crash and EXPECT the checker to find damage
 *     (proves the checker works end to end). Exit 0 = expectation met.
 */
#include "korslab/ackcheck.h"
#include "korslab/bdev_crashsim.h"
#include "korslab/crashsim.h"
#include "korslab/rng.h"

#include "spdk/stdinc.h"
#include "spdk/bdev.h"
#include "spdk/env.h"
#include "spdk/event.h"
#include "spdk/log.h"
#include "spdk/string.h"
#include "spdk/thread.h"

#define BS        NVX_CS_BLOCK_SIZE
#define MAX_WRITE 4u

static const char *g_name = "Crash0";
static unsigned g_cycles = 2000;
static uint64_t g_seed = 0x5EED;
static bool g_tear;

struct stress {
	struct spdk_bdev_desc *desc;
	struct spdk_io_channel *ch;
	struct nvx_ackcheck *ac;
	struct nvx_rng rng;
	uint8_t *wbuf, *img;
	uint64_t nblocks, cur_lba, violations, writes, flushes;
	uint32_t cur_n;
	unsigned cycle, op, nops;
	int rc;
};

static void next_op(struct stress *s);
static void next_cycle(struct stress *s);

static void
finish(struct stress *s, int rc)
{
	s->rc = rc;
	if (s->ch) {
		spdk_put_io_channel(s->ch);
	}
	if (s->desc) {
		spdk_bdev_close(s->desc);
	}
	nvx_ackcheck_destroy(s->ac);
	spdk_dma_free(s->wbuf);
	spdk_dma_free(s->img);
	spdk_app_stop(rc);
}

static int
img_read(void *ctx, uint64_t lba, void *buf)
{
	struct stress *s = ctx;

	memcpy(buf, s->img + lba * BS, BS);
	return 0;
}

static void
read_done(struct spdk_bdev_io *io, bool ok, void *arg)
{
	struct stress *s = arg;
	struct nvx_ackcheck_report rep;
	int rc;

	spdk_bdev_free_io(io);
	if (!ok) {
		SPDK_ERRLOG("read-back failed\n");
		finish(s, -EIO);
		return;
	}
	rc = nvx_ackcheck_verify(s->ac, 1, img_read, s, &rep);
	if (rc && rc != -EIO) {
		finish(s, rc);
		return;
	}
	if (rep.violations && !g_tear) {
		SPDK_ERRLOG("cycle %u: %" PRIu64 " violations, first lba %" PRIu64 " crc %08x (flushed %08x)\n",
			    s->cycle, rep.violations, rep.first_bad_lba, rep.first_bad_crc, rep.first_expected_crc);
	}
	s->violations += rep.violations;
	if (++s->cycle % 500 == 0) {
		printf("  %u/%u cycles, %" PRIu64 " writes, %" PRIu64 " flushes, %" PRIu64 " violations\n",
		       s->cycle, g_cycles, s->writes, s->flushes, s->violations);
	}
	next_cycle(s);
}

static void
crash_and_check(struct stress *s)
{
	int rc = bdev_crashsim_crash(g_name, nvx_rng_next(&s->rng), (unsigned)nvx_rng_below(&s->rng, 101),
				     g_tear ? NVX_CS_CRASH_TEAR_SECTORS : 0);

	if (rc == 0) {
		rc = spdk_bdev_read_blocks(s->desc, s->ch, s->img, 0, s->nblocks, read_done, s);
	}
	if (rc) {
		finish(s, rc);
	}
}

static void
write_done(struct spdk_bdev_io *io, bool ok, void *arg)
{
	struct stress *s = arg;

	spdk_bdev_free_io(io);
	if (!ok) {
		finish(s, -EIO);
		return;
	}
	nvx_ackcheck_on_write_ack(s->ac, s->cur_lba, s->cur_n, s->wbuf, 0);
	s->writes++;
	s->op++;
	next_op(s);
}

static void
flush_done(struct spdk_bdev_io *io, bool ok, void *arg)
{
	struct stress *s = arg;

	spdk_bdev_free_io(io);
	if (!ok) {
		finish(s, -EIO);
		return;
	}
	nvx_ackcheck_on_flush_ack(s->ac);
	s->flushes++;
	s->op++;
	next_op(s);
}

static void
next_op(struct stress *s)
{
	int rc;

	if (s->op == s->nops) {
		crash_and_check(s);
		return;
	}
	if (nvx_rng_below(&s->rng, 100) < 20) {
		rc = spdk_bdev_flush_blocks(s->desc, s->ch, 0, s->nblocks, flush_done, s);
	} else {
		struct nvx_rng fill;

		s->cur_n = 1 + (uint32_t)nvx_rng_below(&s->rng, MAX_WRITE);
		s->cur_lba = nvx_rng_below(&s->rng, s->nblocks - s->cur_n + 1);
		nvx_rng_seed(&fill, nvx_rng_next(&s->rng));
		for (size_t i = 0; i < (size_t)s->cur_n * BS; i += 8) {
			uint64_t v = nvx_rng_next(&fill);
			memcpy(s->wbuf + i, &v, 8);
		}
		rc = spdk_bdev_write_blocks(s->desc, s->ch, s->wbuf, s->cur_lba, s->cur_n, write_done, s);
	}
	if (rc) {
		SPDK_ERRLOG("submit: %s\n", spdk_strerror(-rc));
		finish(s, rc);
	}
}

static void
next_cycle(struct stress *s)
{
	if (s->cycle == g_cycles) {
		bool pass = g_tear ? s->violations > 0 : s->violations == 0;

		printf("CRASHSIM %s: %u crash cycles via SPDK bdev, %" PRIu64 " writes, %" PRIu64 " flushes, "
		       "%" PRIu64 " violations%s\n", pass ? "OK" : "FAILED", s->cycle, s->writes, s->flushes,
		       s->violations, g_tear ? " (tearing mode: violations expected)" : "");
		finish(s, pass ? 0 : -EIO);
		return;
	}
	s->nops = 1 + (unsigned)nvx_rng_below(&s->rng, 20);
	s->op = 0;
	next_op(s);
}

static void
bdev_event(enum spdk_bdev_event_type type, struct spdk_bdev *bdev, void *ctx)
{
	(void)type;
	(void)bdev;
	(void)ctx;
}

static void
start(void *arg)
{
	struct stress *s = arg;
	struct spdk_bdev *bdev;
	int rc = spdk_bdev_open_ext(g_name, true, bdev_event, NULL, &s->desc);

	if (rc) {
		SPDK_ERRLOG("open %s: %s\n", g_name, spdk_strerror(-rc));
		finish(s, rc);
		return;
	}
	bdev = spdk_bdev_desc_get_bdev(s->desc);
	s->nblocks = spdk_bdev_get_num_blocks(bdev);
	s->ch = spdk_bdev_get_io_channel(s->desc);
	s->ac = nvx_ackcheck_create(s->nblocks);
	s->wbuf = spdk_dma_zmalloc(MAX_WRITE * BS, BS, NULL);
	s->img = spdk_dma_zmalloc(s->nblocks * BS, BS, NULL);
	if (!s->ch || !s->ac || !s->wbuf || !s->img || spdk_bdev_get_block_size(bdev) != BS) {
		finish(s, -ENOMEM);
		return;
	}
	nvx_rng_seed(&s->rng, g_seed);
	printf("crashsim stress: bdev %s, %" PRIu64 " blocks, %u cycles, seed %#" PRIx64 "%s\n", g_name,
	       s->nblocks, g_cycles, g_seed, g_tear ? ", 512 B tearing" : "");
	next_cycle(s);
}

/* long options only: SPDK reserves most single letters */
enum { OPT_BDEV = 0x1000, OPT_CYCLES, OPT_SEED, OPT_TEAR }; /* SPDK uses 256..~300 */

static const struct option g_long_opts[] = {
	{"bdev", required_argument, NULL, OPT_BDEV},
	{"cycles", required_argument, NULL, OPT_CYCLES},
	{"seed", required_argument, NULL, OPT_SEED},
	{"tear", no_argument, NULL, OPT_TEAR},
	{NULL, 0, NULL, 0},
};

static int
parse_arg(int ch, char *arg)
{
	switch (ch) {
	case OPT_BDEV:
		g_name = arg;
		return 0;
	case OPT_CYCLES:
		g_cycles = (unsigned)strtoul(arg, NULL, 0);
		return 0;
	case OPT_SEED:
		g_seed = strtoull(arg, NULL, 0);
		return 0;
	case OPT_TEAR:
		g_tear = true;
		return 0;
	default:
		return -EINVAL;
	}
}

static void
usage(void)
{
	printf(" --bdev <name>   crashsim bdev (default Crash0)\n"
	       " --cycles <num>  crash cycles (default 2000)\n"
	       " --seed <n>      PRNG seed\n"
	       " --tear          tear 512 B sectors and expect violations\n");
}

int
main(int argc, char **argv)
{
	struct spdk_app_opts opts = {};
	struct stress s = {};
	int rc;

	spdk_app_opts_init(&opts, sizeof(opts));
	opts.name = "nvx_crashsim_stress";
	opts.print_level = SPDK_LOG_WARN;
	rc = spdk_app_parse_args(argc, argv, &opts, "", g_long_opts, parse_arg, usage);
	if (rc != SPDK_APP_PARSE_ARGS_SUCCESS) {
		return rc == SPDK_APP_PARSE_ARGS_HELP ? 0 : 1;
	}
	rc = spdk_app_start(&opts, start, &s);
	spdk_app_fini();
	return (rc == 0 && s.rc == 0) ? 0 : 1;
}
