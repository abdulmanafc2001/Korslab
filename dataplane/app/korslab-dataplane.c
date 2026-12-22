/*
 * korslab-dataplane: the storage node daemon. An SPDK target with the standard bdev
 * modules, the pool/volume module (nvx_pool_open, nvx_vol_*), the NVMe-oF target
 * (nvmf_* RPCs, TCP transport) and the crash-simulator bdev (development builds),
 * driven entirely over JSON-RPC. Later phases add replication and the Nexus.
 *
 *   korslab-dataplane [SPDK options] [pool sizes] -r /path/to/rpc.sock
 *
 * Hugepage memory is mostly fixed pools created at start (scripts/measure-footprint.sh
 * measures them). SPDK's defaults use about 390 MiB per node; Korslab's defaults below
 * use about 155 MiB at the same throughput (measured on dev-22, Phase 3 step 3.2a):
 *   --io-pool N      bdev I/O descriptors: 16383 (SPDK 65535, ~1.6 KiB each). Only client
 *                    I/O to the node's volumes uses them; member I/O does not. An empty
 *                    pool makes SPDK queue and retry, never fail, the request.
 *   --small-bufs N   8 KiB data buffers: 4096 (SPDK 8192)
 *   --large-bufs N   132 KiB data buffers: 512 (SPDK 1024); at least the NVMe/TCP
 *                    transport's 511 shared buffers
 *   --msg-mempool-size N  SPDK's own option: 65535 (SPDK 262143, ~192 B each)
 * Each volume adds about 3 MiB on its Nexus node and 1.5 MiB per shard.
 */
#include "spdk/stdinc.h"
#include "spdk/bdev.h"
#include "spdk/event.h"
#include "spdk/log.h"
#include "spdk/string.h"
#include "spdk/thread.h"

enum { OPT_IO_POOL = 1000, OPT_SMALL_BUFS, OPT_LARGE_BUFS };

#define KORSLAB_IO_POOL     16383
#define KORSLAB_SMALL_BUFS  4096
#define KORSLAB_LARGE_BUFS  512
#define KORSLAB_MSG_POOL    65535

static const struct option g_long_opts[] = {
	{"io-pool", required_argument, NULL, OPT_IO_POOL},
	{"small-bufs", required_argument, NULL, OPT_SMALL_BUFS},
	{"large-bufs", required_argument, NULL, OPT_LARGE_BUFS},
	{NULL, 0, NULL, 0},
};

static uint64_t g_io_pool = KORSLAB_IO_POOL, g_small_bufs = KORSLAB_SMALL_BUFS, g_large_bufs = KORSLAB_LARGE_BUFS;

static int
parse_arg(int ch, char *arg)
{
	long long v = spdk_strtoll(arg, 10);

	if (v <= 0) {
		fprintf(stderr, "invalid value %s\n", arg);
		return -EINVAL;
	}
	switch (ch) {
	case OPT_IO_POOL:
		g_io_pool = (uint64_t)v;
		break;
	case OPT_SMALL_BUFS:
		g_small_bufs = (uint64_t)v;
		break;
	case OPT_LARGE_BUFS:
		g_large_bufs = (uint64_t)v;
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static void
usage(void)
{
	printf(" --io-pool <n>             bdev I/O descriptors (default %d)\n", KORSLAB_IO_POOL);
	printf(" --small-bufs <n>          8 KiB data buffers (default %d)\n", KORSLAB_SMALL_BUFS);
	printf(" --large-bufs <n>          132 KiB data buffers (default %d)\n", KORSLAB_LARGE_BUFS);
	printf(" (--msg-mempool-size defaults to %d here)\n", KORSLAB_MSG_POOL);
}

/* Set before the framework starts: the pools are created when the subsystems initialize. */
static int
apply_pool_sizes(void)
{
	struct spdk_iobuf_opts io = {};
	struct spdk_bdev_opts bd = {};

	spdk_iobuf_get_opts(&io, sizeof(io));
	io.small_pool_count = g_small_bufs;
	io.large_pool_count = g_large_bufs;
	if (spdk_iobuf_set_opts(&io) != 0) {
		return -EINVAL;
	}
	spdk_bdev_get_opts(&bd, sizeof(bd));
	bd.bdev_io_pool_size = (uint32_t)spdk_min(g_io_pool, UINT32_MAX);
	return spdk_bdev_set_opts(&bd) != 0 ? -EINVAL : 0;
}

static void
started(void *arg)
{
	(void)arg;
	SPDK_NOTICELOG("korslab-dataplane ready\n");
}

int
main(int argc, char **argv)
{
	struct spdk_app_opts opts = {};
	int rc;

	spdk_app_opts_init(&opts, sizeof(opts));
	opts.name = "korslab-dataplane";
	opts.msg_mempool_size = KORSLAB_MSG_POOL; /* --msg-mempool-size overrides */
	rc = spdk_app_parse_args(argc, argv, &opts, "", g_long_opts, parse_arg, usage);
	if (rc != SPDK_APP_PARSE_ARGS_SUCCESS) {
		return rc == SPDK_APP_PARSE_ARGS_HELP ? 0 : 1;
	}
	if (apply_pool_sizes() != 0) {
		fprintf(stderr, "invalid pool sizes\n");
		return 1;
	}
	rc = spdk_app_start(&opts, started, NULL);
	spdk_app_fini();
	return rc ? 1 : 0;
}
