/*
 * Private interface between the nvx_vol module (pool worker, local volumes) and the
 * nvx_rvol module (replicated volumes on the Nexus thread).
 */
#ifndef NVX_BDEV_NVXVOL_INTERNAL_H
#define NVX_BDEV_NVXVOL_INTERNAL_H

#include "korslab/pool.h"

#include "spdk/stdinc.h"
#include "spdk/queue.h"

struct spdk_thread;
struct sv_work;
typedef void (*sv_fn)(struct sv_work *w);

/* Request for the pool worker. Lives in the bdev_io driver context for I/O. */
struct sv_work {
	sv_fn run;               /* on the worker */
	sv_fn done;              /* back on `thread`; NULL thread (sv_call): on the worker */
	struct spdk_thread *thread;
	int rc;
	void *arg;               /* bdev_io or jsonrpc request */
	char name[NVX_VOL_NAME_MAX + 1];
	uint64_t size_bytes, vol_id;
	uint64_t src_id;         /* snapshot / clone / restore source */
	char src_name[NVX_VOL_NAME_MAX + 1];
	bool snap;
	uint8_t tier;
	bool thick;
	uint16_t disk_id;
	bool require_empty;      /* pool_add_disk: refuse a disk with data in its first/last MiB */
	TAILQ_ENTRY(sv_work) link;
};

/*
 * Queue `run` for the pool worker from any thread. `done` then runs on the worker right
 * after it; it must only signal the caller (which may reuse w at once).
 */
void sv_call(struct sv_work *w, sv_fn run, sv_fn done, void *arg);
/* The pool; only for use inside `run` on the worker. */
struct nvx_pool *sv_pool(void);
/* Change counters for the Nexus thread: member failure and disk replacement. */
uint64_t sv_pool_failure_epoch(void);
uint64_t sv_pool_replace_epoch(void);
/*
 * Reactor (app) thread: claim local volume `name` as the shard of a replicated volume.
 * It cannot be deleted until sv_shard_put. -ENOENT, -ENODEV (no pool), -EROFS (snapshot).
 */
int sv_shard_get(const char *name, uint64_t *vol_id, uint64_t *blocks);
void sv_shard_put(uint64_t vol_id);
/* Move the calling pthread off the reactor cores (see bdev_nvxvol.c). */
void sv_leave_reactor_cores(void);

/*
 * Reservation state of an exported volume (pr.c, spec 10.1), by bdev uuid string. The
 * slot lives for the process. nvx_pr_slot_allows (any thread): may the Nexus with key
 * `key` (0: none) read or write the volume locally? Yes when nobody holds a reservation,
 * or this host holds it with that key. nvx_pr_forget: the volume is gone.
 */
struct nvx_pr_slot;
struct nvx_pr_slot *nvx_pr_slot_get(const char *bdev_uuid);
bool nvx_pr_slot_allows(const struct nvx_pr_slot *s, uint64_t key);
void nvx_pr_forget(const char *bdev_uuid);

#endif
