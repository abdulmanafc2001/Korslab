/*
 * SPDK bdev module "sds_vol": serves the thin volumes of one storage pool as SPDK
 * block devices, so the NVMe-oF/TCP target (or any SPDK consumer) can export them.
 *
 * Threading: the pool engine (sds/pool.h) is synchronous and single-owner. It runs on
 * a dedicated worker thread; reactors only queue requests (bdev_io driver context, no
 * allocation) and receive completions by spdk_thread_send_msg. Reactors never block.
 *
 * JSON-RPC (all runtime):
 *   sds_pool_open   {path, create?, checkpoint_interval_ms?}
 *                                       open (recover) the pool; registers one bdev per volume
 *   sds_pool_info   {}                  pool statistics
 *   sds_vol_create  {name, size_mb}     new thin volume -> bdev <name>
 *   sds_vol_delete  {name}              unregister the bdev, delete the volume
 *   sds_vol_list    {}
 */
#ifndef SDS_BDEV_SDSVOL_H
#define SDS_BDEV_SDSVOL_H

#include "spdk/stdinc.h"

struct spdk_jsonrpc_request;

typedef void (*bdev_sdsvol_cb)(void *arg, int rc);

int bdev_sdsvol_pool_open(const char *path, bool create, uint32_t ckpt_interval_ms,
			  struct spdk_jsonrpc_request *req);
void bdev_sdsvol_pool_info(struct spdk_jsonrpc_request *req);
void bdev_sdsvol_vol_create(const char *name, uint64_t size_bytes, struct spdk_jsonrpc_request *req);
void bdev_sdsvol_vol_delete(const char *name, struct spdk_jsonrpc_request *req);
void bdev_sdsvol_vol_list(struct spdk_jsonrpc_request *req);

#endif
