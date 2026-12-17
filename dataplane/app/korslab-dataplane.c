/*
 * korslab-dataplane: the storage node daemon. An SPDK target with the standard bdev
 * modules, the pool/volume module (nvx_pool_open, nvx_vol_*), the NVMe-oF target
 * (nvmf_* RPCs, TCP transport) and the crash-simulator bdev (development builds),
 * driven entirely over JSON-RPC. Later phases add replication and the Nexus.
 *
 *   korslab-dataplane [SPDK options] -r /path/to/rpc.sock
 */
#include "spdk/stdinc.h"
#include "spdk/event.h"
#include "spdk/log.h"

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
	rc = spdk_app_parse_args(argc, argv, &opts, NULL, NULL, NULL, NULL);
	if (rc != SPDK_APP_PARSE_ARGS_SUCCESS) {
		return rc == SPDK_APP_PARSE_ARGS_HELP ? 0 : 1;
	}
	rc = spdk_app_start(&opts, started, NULL);
	spdk_app_fini();
	return rc ? 1 : 0;
}
