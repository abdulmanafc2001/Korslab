/*
 * SPDK bdev module "sds_vol": serves the thin volumes of one storage pool as SPDK
 * block devices, so the NVMe-oF/TCP target (or any SPDK consumer) can export them.
 * Every registered bdev is a Nexus (spec Section 5.4): client I/O is routed through
 * 256 MiB segments to placement groups, and each PG points at its volume shard. In
 * Phase 1 every PG of a volume points at that same local shard (single replica).
 *
 * Threading: the pool engine (sds/pool.h) is synchronous and single-owner. It runs on
 * a dedicated worker thread; reactors only queue requests (bdev_io driver context, no
 * allocation) and receive completions by spdk_thread_send_msg. Reactors never block.
 *
 * JSON-RPC (all runtime):
 *   sds_pool_open   {path, data_paths?, create?, checkpoint_interval_ms?}
 *                                       open (recover) the pool: path = Tier 0 disk, data_paths =
 *                                       the other members (any order); registers one bdev per volume
 *   sds_pool_add_disk {path, tier: nvme|ssd|hdd, label?, metadata_mirror?}
 *                                       format path as a data disk and add it to the pool;
 *                                       metadata_mirror: it also keeps a second copy of the
 *                                       journal and checkpoints (one mirror per pool)
 *   sds_pool_info   {}                  pool statistics, per-disk usage
 *   sds_vol_create  {name, size_mb, tier?, thick?}  new volume -> bdev <name>; tier = preferred
 *                                       media (default: any disk); thick reserves all extents
 *   sds_vol_grow    {name, size_mb}     grow a volume online (no shrink); durable, then the
 *                                       bdev resize makes NVMe-oF hosts see the new size
 *                                       -> {name, size_mb, pg_count}
 *   sds_vol_snapshot {volume, name}     read-only point-in-time copy -> bdev <name>
 *                                       (writes not supported); shares data, costs no space
 *   sds_vol_clone   {snapshot, name}    writable volume starting as a copy of a snapshot
 *   sds_vol_restore {volume, snapshot}  roll a volume (or clone) back to a snapshot of the
 *                                       same size; durable on return; stop host I/O first
 *   sds_vol_delete  {name}              unregister the bdev, delete the volume or snapshot
 *                                       (the others that share its data are unaffected)
 *   sds_vol_list    {}                  with snapshot, origin, shared_mb
 *   sds_nexus_info  {name}              routing of one volume: UUID, segment size,
 *                                       pg_count and the target of every PG
 *   sds_nexus_list  {}                  the same for every volume
 */
#ifndef SDS_BDEV_SDSVOL_H
#define SDS_BDEV_SDSVOL_H

#include "spdk/stdinc.h"

struct spdk_jsonrpc_request;

typedef void (*bdev_sdsvol_cb)(void *arg, int rc);

int bdev_sdsvol_pool_open(const char *path, char *const *data_paths, size_t ndata, bool create,
			  uint32_t ckpt_interval_ms, struct spdk_jsonrpc_request *req);
void bdev_sdsvol_pool_add_disk(const char *path, uint8_t tier, const char *label, bool mirror,
			       struct spdk_jsonrpc_request *req);
void bdev_sdsvol_pool_info(struct spdk_jsonrpc_request *req);
void bdev_sdsvol_vol_create(const char *name, uint64_t size_bytes, uint8_t tier, int thick,
					      struct spdk_jsonrpc_request *req);
void bdev_sdsvol_vol_grow(const char *name, uint64_t size_bytes, struct spdk_jsonrpc_request *req);
/* "nvme" / "ssd" / "hdd" -> enum sds_media_tier, "any" or NULL -> SDS_TIER_ANY; -1 if unknown. */
int bdev_sdsvol_parse_tier(const char *s);
void bdev_sdsvol_vol_delete(const char *name, struct spdk_jsonrpc_request *req);
void bdev_sdsvol_vol_snapshot(const char *volume, const char *name, struct spdk_jsonrpc_request *req);
void bdev_sdsvol_vol_clone(const char *snapshot, const char *name, struct spdk_jsonrpc_request *req);
void bdev_sdsvol_vol_restore(const char *volume, const char *snapshot, struct spdk_jsonrpc_request *req);
void bdev_sdsvol_vol_list(struct spdk_jsonrpc_request *req);
void bdev_sdsvol_nexus_info(const char *name, struct spdk_jsonrpc_request *req);
void bdev_sdsvol_nexus_list(struct spdk_jsonrpc_request *req);

#endif
