/*
 * SPDK bdev module "nvx_vol" (see korslab/bdev_nvxvol.h). Thin volumes served over
 * NVMe/TCP. One pool per process (one Tier 0 disk plus data disks); the pool engine
 * runs on one worker pthread. Every bdev is a Nexus (korslab/nexus.h): client I/O is split
 * at 256 MiB segment boundaries and routed through the volume's PGs to its local shard
 * (Phase 1 is single-replica, so every PG names the same shard).
 *
 * Known limits of this first version (tracked for Phase 1 follow-up):
 *   - pool disks are files or kernel block devices accessed with pread/pwrite;
 *     the asynchronous SPDK bdev_nvme path replaces it later;
 *   - one worker thread serialises all I/O of the pool. It runs on every CPU of the
 *     process except the reactor cores (see sv_leave_reactor_cores).
 */
#include "korslab/bdev_nvxvol.h"
#include "bdev_nvxvol_internal.h"
#include "korslab/blkdev.h"
#include "korslab/nexus.h"
#include "korslab/pool.h"

#include "spdk/bdev_module.h"
#include "spdk/env.h"
#include "spdk/json.h"
#include "spdk/jsonrpc.h"
#include "spdk/log.h"
#include "spdk/string.h"
#include "spdk/thread.h"
#include "spdk/util.h"
#include "spdk/uuid.h"

#include <pthread.h>
#include <sched.h>

#define CKPT_INTERVAL_MS 5000 /* spec 3.5: checkpoint every 5 s */
#define DRAIN_BUSY_GAP_MS 10  /* under client I/O, move at most one extent (4 MB) per 10 ms */
#define FLATTEN_BUSY_GAP_MS 50   /* under client I/O, flatten at most one extent per 50 ms */
#define FLATTEN_IDLE_SCAN_MS 1000 /* idle: look for extents to flatten once a second */
#define FLATTEN_ERR_BACKOFF_MS 10000
#define UNMAP_MAX_BLOCKS (1u << 18) /* 1 GiB per UNMAP child I/O: bounds one worker call */

struct sv_vol {
	struct spdk_bdev bdev;
	uint64_t vol_id;
	bool snap;                     /* read-only snapshot: writes are not supported */
	bool thick;                    /* all extents were reserved at creation */
	uint32_t shard_users;          /* replicated volumes using it as their local shard */
	struct nvx_nexus *nexus;       /* client-facing router for this volume */
	TAILQ_ENTRY(sv_vol) link;
};

static struct {
	bool open;
	bool adding;                   /* an add_disk is in flight (devs[ndevs] is being added) */
	char *paths[NVX_POOL_MAX_DISKS];  /* [0]: the path given to nvx_pool_open */
	struct nvx_blkdev devs[NVX_POOL_MAX_DISKS];
	uint32_t ndevs;
	struct nvx_pool *pool;
	uint8_t uuid[16];
	pthread_t thr;
	pthread_mutex_t mu;
	pthread_cond_t cv;
	bool stop;
	TAILQ_HEAD(sv_work_q, sv_work) q;
	TAILQ_HEAD(, sv_vol) vols;
	uint64_t writes_since_ckpt;    /* worker only */
	uint32_t ckpt_interval_ms;
	int drain_err;                 /* worker: the drain stopped (until the next drain request) */
	uint64_t drain_last_ms;        /* worker */
	uint64_t flatten_next_ms;      /* worker: earliest next background flatten (or scan) */
	bool allow_missing;            /* opened degraded: kept in the saved config */
	char *skipped[NVX_POOL_MAX_DISKS]; /* data paths that could not be opened (degraded open) */
	uint32_t nskipped;
	uint64_t fail_epoch;           /* bumped when a member is marked failed */
	uint64_t replace_epoch;        /* bumped when a member disk is replaced */
} g = {
	.mu = PTHREAD_MUTEX_INITIALIZER,
	.cv = PTHREAD_COND_INITIALIZER,
	.q = TAILQ_HEAD_INITIALIZER(g.q),
	.vols = TAILQ_HEAD_INITIALIZER(g.vols),
};

static int sv_init(void);
static void sv_fini(void);
static int sv_ctx_size(void);
static int sv_config_json(struct spdk_json_write_ctx *w);

static struct spdk_bdev_module sv_if = {
	.name = "nvx_vol",
	.module_init = sv_init,
	.module_fini = sv_fini,
	.get_ctx_size = sv_ctx_size,
	.config_json = sv_config_json,
};

SPDK_BDEV_MODULE_REGISTER(nvx_vol, &sv_if)

/* ---------------------------------------------------------------- worker */
static void
done_msg(void *arg)
{
	struct sv_work *w = arg;

	w->done(w);
}

static uint64_t
now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static void io_run(struct sv_work *w);

TAILQ_HEAD(sv_work_list, sv_work);

/*
 * Group commit (korslab/pool.h): DIRTY marks of every queued write are journaled and
 * flushed once (none for grains already dirty or carried by the last checkpoint), then
 * requests run in order. First writes to grains are flushed, and their OWN records
 * journaled, at the next FLUSH command or checkpoint, not at the end of every batch: the
 * bdev reports a volatile write cache, so only FLUSH promises durability.
 */
static void
run_batch(void *list)
{
	struct sv_work_list *batch = list;
	struct sv_work *w;
	int rc;

	nvx_pool_batch_begin(g.pool);
	TAILQ_FOREACH(w, batch, link) {
		if (w->run == io_run) {
			struct spdk_bdev_io *io = w->arg;

			if (io->type == SPDK_BDEV_IO_TYPE_WRITE) {
				struct sv_vol *v = io->bdev->ctxt;

				/* Errors surface again when the write itself runs. */
				(void)nvx_nexus_prepare_write(v->nexus, io->u.bdev.offset_blocks,
							      (uint32_t)io->u.bdev.num_blocks);
			}
		}
	}
	(void)nvx_pool_sync_marks(g.pool);
	TAILQ_FOREACH(w, batch, link) {
		w->run(w);
	}
	rc = nvx_pool_batch_end(g.pool);
	if (rc) {
		/* The pool is now failed: do not acknowledge writes of this batch. */
		TAILQ_FOREACH(w, batch, link) {
			if (w->run == io_run && ((struct spdk_bdev_io *)w->arg)->type == SPDK_BDEV_IO_TYPE_WRITE &&
			    w->rc == 0) {
				w->rc = rc;
			}
		}
	}
}

/*
 * Periodic checkpoint (spec 3.5: every 5 s), after writes or as soon as a data disk
 * failure must be persisted. Worker thread, no lock.
 */
static void
periodic_checkpoint(uint64_t *last_ckpt)
{
	bool dirty = nvx_pool_failure_dirty(g.pool);

	if (!dirty && (!g.writes_since_ckpt || now_ms() - *last_ckpt < g.ckpt_interval_ms)) {
		return;
	}
	if (nvx_pool_checkpoint(g.pool) != 0) {
		SPDK_ERRLOG("nvx_vol: periodic checkpoint failed\n");
	}
	if (dirty) {
		__atomic_fetch_add(&g.fail_epoch, 1, __ATOMIC_RELEASE);
	}
	g.writes_since_ckpt = 0;
	*last_ckpt = now_ms();
}

/*
 * The worker is created from a reactor thread and would inherit its single-core mask,
 * sharing that core with the busy-polling reactor: on dev-22 this held reads at ~7.5k
 * IOPS, against ~200k+ off the reactor core. Move it to every CPU the process may use
 * except the reactors' cores; keep the inherited mask when no other CPU is left (a
 * one-core box).
 */
void
sv_leave_reactor_cores(void)
{
	cpu_set_t set;
	long ncpu = sysconf(_SC_NPROCESSORS_CONF);
	uint32_t core;
	int rc;

	CPU_ZERO(&set);
	for (long c = 0; c < ncpu && c < CPU_SETSIZE; c++) {
		CPU_SET((int)c, &set);
	}
	SPDK_ENV_FOREACH_CORE(core) {
		if (core < CPU_SETSIZE) {
			CPU_CLR((int)core, &set);
		}
	}
	/* The kernel keeps only the CPUs of our cpuset; EINVAL when none is left. */
	rc = CPU_COUNT(&set) ? pthread_setaffinity_np(pthread_self(), sizeof(set), &set) : EINVAL;
	if (rc) {
		SPDK_NOTICELOG("nvx_vol: pool worker shares the reactor cores (%s)\n", spdk_strerror(rc));
	}
}

/*
 * Background drain (korslab/pool.h): one extent per call, between batches. Idle, back to
 * back; under client I/O, at most one per DRAIN_BUSY_GAP_MS. An error (no room left, a
 * bad block on the source) stops it until the next drain request. Worker only.
 */
static bool
drain_tick(bool idle)
{
	uint32_t moved = 0;
	int rc;

	if (g.drain_err || nvx_pool_drain_pending(g.pool) == 0) {
		return false;
	}
	if (!idle && now_ms() - g.drain_last_ms < DRAIN_BUSY_GAP_MS) {
		return false;
	}
	rc = nvx_pool_drain_step(g.pool, 1, &moved);
	g.drain_last_ms = now_ms();
	if (rc) {
		g.drain_err = rc;
		SPDK_ERRLOG("nvx_vol: disk drain stopped: %s (%u extents left)\n", spdk_strerror(-rc),
			    nvx_pool_drain_pending(g.pool));
		return false;
	}
	if (moved) {
		g.writes_since_ckpt++;
		if (nvx_pool_drain_pending(g.pool) == 0) {
			SPDK_NOTICELOG("nvx_vol: drain complete: the disk holds no data and can be removed\n");
		}
	}
	return moved > 0;
}

/*
 * Background flattener (spec 4.2, korslab/pool.h): one extent per call, between batches.
 * Idle, back to back while there is work (a scan at most once a second when there is
 * none); under client I/O, at most one per FLATTEN_BUSY_GAP_MS. Worker only.
 */
static bool
flatten_tick(bool idle)
{
	uint64_t now = now_ms();
	uint32_t done = 0;
	int rc;

	if (now < g.flatten_next_ms) {
		return false;
	}
	rc = nvx_pool_flatten_step(g.pool, 1, &done);
	g.flatten_next_ms = now + (idle ? 0 : FLATTEN_BUSY_GAP_MS);
	if (rc) {
		g.flatten_next_ms = now + FLATTEN_ERR_BACKOFF_MS;
		SPDK_ERRLOG("nvx_vol: background flatten failed: %s (retrying in %u s)\n", spdk_strerror(-rc),
			    FLATTEN_ERR_BACKOFF_MS / 1000);
		return false;
	}
	if (!done) {
		/* Nothing to do: the next scan in a second, not at once. */
		g.flatten_next_ms = now + FLATTEN_IDLE_SCAN_MS;
		return false;
	}
	g.writes_since_ckpt++;
	return true;
}

static void *
worker(void *arg)
{
	struct sv_work_list batch = TAILQ_HEAD_INITIALIZER(batch);
	uint64_t last_ckpt = now_ms();
	struct sv_work *w;

	(void)arg;
	pthread_setname_np(pthread_self(), "nvx_pool");
	sv_leave_reactor_cores();
	pthread_mutex_lock(&g.mu);
	for (;;) {
		while (TAILQ_EMPTY(&g.q) && !g.stop) {
			struct timespec ts;
			bool moved;

			pthread_mutex_unlock(&g.mu);
			moved = drain_tick(true);
			moved = flatten_tick(true) || moved;
			if (moved) {
				periodic_checkpoint(&last_ckpt);
			}
			pthread_mutex_lock(&g.mu);
			if (moved) {
				continue;
			}
			clock_gettime(CLOCK_REALTIME, &ts);
			ts.tv_sec += 1;
			pthread_cond_timedwait(&g.cv, &g.mu, &ts);
			if (TAILQ_EMPTY(&g.q)) {
				pthread_mutex_unlock(&g.mu);
				periodic_checkpoint(&last_ckpt);
				pthread_mutex_lock(&g.mu);
			}
		}
		if (TAILQ_EMPTY(&g.q) && g.stop) {
			break;
		}
		TAILQ_CONCAT(&batch, &g.q, link);
		pthread_mutex_unlock(&g.mu);
		run_batch((void *)&batch);
		while ((w = TAILQ_FIRST(&batch)) != NULL) {
			TAILQ_REMOVE(&batch, w, link);
			if (w->thread) {
				spdk_thread_send_msg(w->thread, done_msg, w);
			} else {
				w->done(w);     /* sv_call: the caller polls; w is not touched after */
			}
		}
		drain_tick(false);
		flatten_tick(false);
		/* Under constant load too: the timer bounds recovery work (journal, dirty grains). */
		periodic_checkpoint(&last_ckpt);
		pthread_mutex_lock(&g.mu);
	}
	pthread_mutex_unlock(&g.mu);
	return NULL;
}

static void
submit(struct sv_work *w, sv_fn run, sv_fn done, void *arg)
{
	w->run = run;
	w->done = done;
	w->arg = arg;
	w->thread = spdk_get_thread();
	pthread_mutex_lock(&g.mu);
	TAILQ_INSERT_TAIL(&g.q, w, link);
	pthread_cond_signal(&g.cv);
	pthread_mutex_unlock(&g.mu);
}

void
sv_call(struct sv_work *w, sv_fn run, sv_fn done, void *arg)
{
	w->run = run;
	w->done = done;
	w->arg = arg;
	w->thread = NULL;
	pthread_mutex_lock(&g.mu);
	TAILQ_INSERT_TAIL(&g.q, w, link);
	pthread_cond_signal(&g.cv);
	pthread_mutex_unlock(&g.mu);
}

struct nvx_pool *
sv_pool(void)
{
	return g.pool;
}

uint64_t
sv_pool_failure_epoch(void)
{
	return __atomic_load_n(&g.fail_epoch, __ATOMIC_ACQUIRE);
}

uint64_t
sv_pool_replace_epoch(void)
{
	return __atomic_load_n(&g.replace_epoch, __ATOMIC_ACQUIRE);
}

/* ---------------------------------------------------------------- I/O */
static int
sv_ctx_size(void)
{
	return sizeof(struct sv_work);
}

static int
nexus_register_key(void *ctx, uint64_t key)
{
	(void)ctx;	(void)key;	/* file-backed pool: no NVMe PR device, registration always succeeds */
	return 0;
}

static int
nexus_reserve(void *ctx, uint64_t key, uint8_t type)
{
	(void)ctx;	(void)key;	(void)type;	/* file-backed pool: reservation always granted */
	return 0;
}

static int
nexus_preempt(void *ctx, uint64_t old_key, uint64_t new_key)
{
	(void)ctx;	(void)old_key;	(void)new_key;	/* file-backed pool: no holder to preempt */
	return 0;
}

/* Nexus target callbacks: the Phase 1 target is the volume's local pool shard. */
static int
nexus_read(void *ctx, uint64_t lba, uint32_t nblocks, void *buf)
{
	struct sv_vol *v = ctx;

	return nvx_vol_read(g.pool, v->vol_id, lba, nblocks, buf);
}

static int
nexus_write(void *ctx, uint64_t lba, uint32_t nblocks, const void *buf, unsigned flags)
{
	struct sv_vol *v = ctx;

	return nvx_vol_write(g.pool, v->vol_id, lba, nblocks, buf, flags);
}

static int
nexus_prepare_write(void *ctx, uint64_t lba, uint32_t nblocks)
{
	struct sv_vol *v = ctx;

	return nvx_vol_prepare_write(g.pool, v->vol_id, lba, nblocks);
}

static int
nexus_flush(void *ctx)
{
	(void)ctx;
	return nvx_vol_flush(g.pool);
}

static int
nexus_unmap(void *ctx, uint64_t lba, uint32_t nblocks)
{
	struct sv_vol *v = ctx;

	return nvx_vol_unmap(g.pool, v->vol_id, lba, nblocks);
}

/* UNMAP and WRITE_ZEROES: both leave the range reading as zeroes (spec 4.5). */
static int
io_unmap(struct sv_vol *v, struct spdk_bdev_io *io)
{
	uint64_t lba = io->u.bdev.offset_blocks, left = io->u.bdev.num_blocks;
	int rc = 0;

	while (left && !rc) {
		uint32_t cnt = left < UNMAP_MAX_BLOCKS ? (uint32_t)left : UNMAP_MAX_BLOCKS;

		rc = nvx_nexus_unmap(v->nexus, lba, cnt);
		lba += cnt;
		left -= cnt;
	}
	g.writes_since_ckpt++;
	return rc;
}

static int
io_rw(struct sv_vol *v, struct spdk_bdev_io *io)
{
	uint64_t lba = io->u.bdev.offset_blocks;
	uint32_t n = (uint32_t)io->u.bdev.num_blocks;
	size_t len = (size_t)n * NVX_BLOCK_SIZE;
	struct iovec *iov = io->u.bdev.iovs;
	bool direct = io->u.bdev.iovcnt == 1 && iov[0].iov_len >= len;
	void *buf = direct ? iov[0].iov_base : malloc(len);
	int rc;

	if (!buf) {
		return -ENOMEM;
	}
	if (io->type == SPDK_BDEV_IO_TYPE_READ) {
		rc = nvx_nexus_read(v->nexus, lba, n, buf);
		if (rc == 0 && !direct) {
			spdk_copy_buf_to_iovs(iov, io->u.bdev.iovcnt, buf, len);
		}
	} else {
		if (!direct) {
			spdk_copy_iovs_to_buf(buf, len, iov, io->u.bdev.iovcnt);
		}
		rc = nvx_nexus_write(v->nexus, lba, n, buf, 0);
		g.writes_since_ckpt++;
	}
	if (!direct) {
		free(buf);
	}
	return rc;
}

static void
io_run(struct sv_work *w)
{
	struct spdk_bdev_io *io = w->arg;
	struct sv_vol *v = io->bdev->ctxt;

	switch (io->type) {
	case SPDK_BDEV_IO_TYPE_READ:
	case SPDK_BDEV_IO_TYPE_WRITE:
		w->rc = io_rw(v, io);
		break;
	case SPDK_BDEV_IO_TYPE_FLUSH:
		w->rc = nvx_nexus_flush(v->nexus);
		break;
	case SPDK_BDEV_IO_TYPE_UNMAP:
	case SPDK_BDEV_IO_TYPE_WRITE_ZEROES:
		w->rc = io_unmap(v, io);
		break;
	default:
		w->rc = -ENOTSUP;
	}
}

static void
io_done(struct sv_work *w)
{
	struct spdk_bdev_io *io = w->arg;

	if (w->rc == -ENOMEM) {
		spdk_bdev_io_complete(io, SPDK_BDEV_IO_STATUS_NOMEM);
	} else {
		if (w->rc) {
			SPDK_ERRLOG("nvx_vol %s: I/O type %d at %" PRIu64 " failed: %s\n", io->bdev->name, io->type,
				    io->u.bdev.offset_blocks, spdk_strerror(-w->rc));
		}
		spdk_bdev_io_complete(io, w->rc ? SPDK_BDEV_IO_STATUS_FAILED : SPDK_BDEV_IO_STATUS_SUCCESS);
	}
}

static void
read_buf_ready(struct spdk_io_channel *ch, struct spdk_bdev_io *io, bool success)
{
	(void)ch;
	if (!success) {
		spdk_bdev_io_complete(io, SPDK_BDEV_IO_STATUS_FAILED);
		return;
	}
	submit((struct sv_work *)io->driver_ctx, io_run, io_done, io);
}

static void
sv_submit(struct spdk_io_channel *ch, struct spdk_bdev_io *io)
{
	(void)ch;
	switch (io->type) {
	case SPDK_BDEV_IO_TYPE_READ:
		spdk_bdev_io_get_buf(io, read_buf_ready, io->u.bdev.num_blocks * io->bdev->blocklen);
		return;
	case SPDK_BDEV_IO_TYPE_WRITE:
	case SPDK_BDEV_IO_TYPE_FLUSH:
	case SPDK_BDEV_IO_TYPE_UNMAP:
	case SPDK_BDEV_IO_TYPE_WRITE_ZEROES:
		submit((struct sv_work *)io->driver_ctx, io_run, io_done, io);
		return;
	case SPDK_BDEV_IO_TYPE_RESET:
		spdk_bdev_io_complete(io, SPDK_BDEV_IO_STATUS_SUCCESS);
		return;
	default:
		spdk_bdev_io_complete(io, SPDK_BDEV_IO_STATUS_FAILED);
	}
}

static bool
sv_io_type_supported(void *ctx, enum spdk_bdev_io_type t)
{
	struct sv_vol *v = ctx;

	/* TRIM (spec 4.5): UNMAP and WRITE_ZEROES give space back instead of writing zeroes. */
	if (t == SPDK_BDEV_IO_TYPE_WRITE || t == SPDK_BDEV_IO_TYPE_UNMAP || t == SPDK_BDEV_IO_TYPE_WRITE_ZEROES) {
		return !v->snap;
	}
	return t == SPDK_BDEV_IO_TYPE_READ || t == SPDK_BDEV_IO_TYPE_FLUSH || t == SPDK_BDEV_IO_TYPE_RESET;
}

static struct spdk_io_channel *
sv_get_io_channel(void *ctx)
{
	(void)ctx;
	return spdk_get_io_channel(&g);
}

static int
ch_create(void *io_device, void *ctx)
{
	(void)io_device;
	(void)ctx;
	return 0;
}

static void
ch_destroy(void *io_device, void *ctx)
{
	(void)io_device;
	(void)ctx;
}

static int
sv_destruct(void *ctx)
{
	struct sv_vol *v = ctx;

	TAILQ_REMOVE(&g.vols, v, link);
	nvx_nexus_destroy(v->nexus);
	free(v->bdev.name);
	free(v);
	return 0;
}

static int
sv_dump_info(void *ctx, struct spdk_json_write_ctx *w)
{
	struct sv_vol *v = ctx;

	spdk_json_write_named_object_begin(w, "nvx_vol");
	spdk_json_write_named_uint64(w, "vol_id", v->vol_id);
	spdk_json_write_named_bool(w, "snapshot", v->snap);
	spdk_json_write_named_bool(w, "thick", v->thick);
	spdk_json_write_named_uint32(w, "pg_count", nvx_nexus_get_pg_count(v->nexus));
	spdk_json_write_named_uint64(w, "segment_mb", NVX_NEXUS_SEGMENT_SIZE >> 20);
	spdk_json_write_named_bool(w, "read_only", nvx_nexus_is_read_only(v->nexus));
	spdk_json_write_named_string(w, "pool", g.paths[0]);
	spdk_json_write_object_end(w);
	return 0;
}

static const struct spdk_bdev_fn_table sv_fn_table = {
	.destruct = sv_destruct,
	.submit_request = sv_submit,
	.io_type_supported = sv_io_type_supported,
	.get_io_channel = sv_get_io_channel,
	.dump_info_json = sv_dump_info,
};

static int
vol_register(uint64_t vol_id, const char *name, uint64_t blocks, bool snap, bool thick)
{
	struct nvx_nexus_target target = {
		.read = nexus_read,
		.write = nexus_write,
		.prepare_write = nexus_prepare_write,
		.flush = nexus_flush,
		.unmap = nexus_unmap,
		.register_key = nexus_register_key,
		.reserve = nexus_reserve,
		.preempt = nexus_preempt,
	};
	struct nvx_nexus_opts nopts = {
		.size_blocks = blocks,
		.read_only = snap,
		.target = &target,
	};
	struct sv_vol *v = calloc(1, sizeof(*v));
	uint8_t uuid[16];
	int rc;

	if (!v || !(v->bdev.name = strdup(name))) {
		free(v);
		return -ENOMEM;
	}
	v->vol_id = vol_id;
	v->snap = snap;
	v->thick = thick;
	target.ctx = v;
	v->bdev.product_name = thick ? "Korslab Thick Volume" : snap ? "Korslab Snapshot" : "Korslab Thin Volume";
	v->bdev.module = &sv_if;
	v->bdev.blocklen = NVX_BLOCK_SIZE;
	v->bdev.blockcnt = blocks;
	v->bdev.write_cache = 1;   /* acknowledged writes are durable after FLUSH */
	v->bdev.max_unmap = UNMAP_MAX_BLOCKS;
	v->bdev.max_unmap_segments = 1;
	v->bdev.max_write_zeroes = UNMAP_MAX_BLOCKS;
	v->bdev.ctxt = v;
	v->bdev.fn_table = &sv_fn_table;
	/*
	 * Stable volume UUID (NVMe namespace UUID/NGUID): the pool UUID with the volume id
	 * mixed in. Phase 1 derives it locally; Phase 2 takes the control plane's UUID.
	 */
	memcpy(uuid, g.uuid, sizeof(uuid));
	for (int i = 0; i < 8; i++) {
		uuid[8 + i] ^= (uint8_t)(vol_id >> (8 * i));
	}
	memcpy(&v->bdev.uuid, uuid, sizeof(uuid));
	memcpy(nopts.volume_uuid, uuid, sizeof(uuid));
	rc = nvx_nexus_create(&v->nexus, &nopts);
	if (rc) {
		free(v->bdev.name);
		free(v);
		return rc;
	}
	rc = spdk_bdev_register(&v->bdev);
	if (rc) {
		nvx_nexus_destroy(v->nexus);
		free(v->bdev.name);
		free(v);
		return rc;
	}
	TAILQ_INSERT_TAIL(&g.vols, v, link);
	return 0;
}

/* ---------------------------------------------------------------- module */
static void
close_devs(void)
{
	for (uint32_t i = 0; i < g.ndevs; i++) {
		nvx_blkdev_close_file(&g.devs[i]);
		free(g.paths[i]);
		g.paths[i] = NULL;
	}
	g.ndevs = 0;
	for (uint32_t i = 0; i < g.nskipped; i++) {
		free(g.skipped[i]);
		g.skipped[i] = NULL;
	}
	g.nskipped = 0;
}

static int
sv_init(void)
{
	return 0;
}

static void
sv_fini(void)
{
	if (!g.open) {
		return;
	}
	pthread_mutex_lock(&g.mu);
	g.stop = true;
	pthread_cond_signal(&g.cv);
	pthread_mutex_unlock(&g.mu);
	pthread_join(g.thr, NULL);
	if (nvx_pool_close(g.pool) == 0) {
		SPDK_NOTICELOG("nvx_vol: pool %s closed cleanly\n", g.paths[0]);
	} else {
		SPDK_ERRLOG("nvx_vol: final checkpoint failed; the journal will be replayed on next open\n");
	}
	spdk_io_device_unregister(&g, NULL);
	close_devs();
	g.open = false;
}

static int
sv_config_json(struct spdk_json_write_ctx *w)
{
	if (g.open) {
		spdk_json_write_object_begin(w);
		spdk_json_write_named_string(w, "method", "nvx_pool_open");
		spdk_json_write_named_object_begin(w, "params");
		spdk_json_write_named_string(w, "path", g.paths[0]);
		if (g.ndevs > 1 || g.nskipped) {
			spdk_json_write_named_array_begin(w, "data_paths");
			for (uint32_t i = 1; i < g.ndevs; i++) {
				if (g.paths[i]) { /* NULL: a removed disk */
					spdk_json_write_string(w, g.paths[i]);
				}
			}
			for (uint32_t i = 0; i < g.nskipped; i++) {
				spdk_json_write_string(w, g.skipped[i]); /* missing now; may be back next time */
			}
			spdk_json_write_array_end(w);
		}
		if (g.allow_missing) {
			spdk_json_write_named_bool(w, "allow_missing", true);
		}
		spdk_json_write_named_uint32(w, "checkpoint_interval_ms", g.ckpt_interval_ms);
		spdk_json_write_object_end(w);
		spdk_json_write_object_end(w);
	}
	return 0;
}

/* ---------------------------------------------------------------- admin API (app thread) */
static void
send_err(struct spdk_jsonrpc_request *req, int rc)
{
	spdk_jsonrpc_send_error_response(req, rc, spdk_strerror(-rc));
}

int
bdev_nvxvol_pool_open(const char *path, char *const *data_paths, size_t ndata, bool create, uint32_t ckpt_interval_ms,
		      bool allow_missing, struct spdk_jsonrpc_request *req)
{
	struct nvx_pool_opts opts = { .allow_missing = allow_missing };
	struct nvx_blkdev *devs[NVX_POOL_MAX_DISKS];
	struct nvx_recovery_stats rs;
	struct nvx_pool_stats st;
	struct nvx_vol_info *vi = NULL;
	struct spdk_json_write_ctx *w;
	int rc, n;

	if (g.open) {
		return -EALREADY;
	}
	if (ndata >= NVX_POOL_MAX_DISKS || (create && ndata)) {
		return -EINVAL; /* a new pool starts on its Tier 0 disk; add data disks with nvx_pool_add_disk */
	}
	for (size_t i = 0; i <= ndata; i++) {
		const char *pth = i == 0 ? path : data_paths[i - 1];
		uint32_t k = g.ndevs;

		rc = nvx_blkdev_open_file(&g.devs[k], pth, 0, 0);
		if (rc && allow_missing && i > 0 && !create) {
			/* Degraded open: the pool decides whether that member may be missing. */
			SPDK_WARNLOG("nvx_vol: cannot open %s: %s; opening without it\n", pth, spdk_strerror(-rc));
			if (!(g.skipped[g.nskipped] = strdup(pth))) {
				rc = -ENOMEM;
				goto fail;
			}
			g.nskipped++;
			continue;
		}
		if (rc) {
			SPDK_ERRLOG("nvx_vol: cannot open %s: %s\n", pth, spdk_strerror(-rc));
			goto fail;
		}
		g.paths[k] = strdup(pth);
		g.ndevs++;
		devs[k] = &g.devs[k];
		if (!g.paths[k]) {
			rc = -ENOMEM;
			goto fail;
		}
	}
	if (create) {
		rc = nvx_pool_create(&g.devs[0]);
		if (rc) {
			goto fail;
		}
	}
	/* Recovery runs here, synchronously: an admin step at node start, before export. */
	rc = nvx_pool_open(devs, g.ndevs, &opts, &g.pool, &rs);
	if (rc) {
		if (rc == -ENODEV) {
			SPDK_ERRLOG("nvx_vol: pool disk %u is missing (pass every member in data_paths%s)\n",
				    rs.missing_disk_id, allow_missing ? "; the Tier 0 disk and the metadata mirror are always needed"
							: ", or open degraded with allow_missing");
		}
		goto fail;
	}
	g.allow_missing = allow_missing;
	g.flatten_next_ms = 0;
	if (rs.disks_missing) {
		SPDK_WARNLOG("nvx_vol: DEGRADED: %u pool disk(s) missing (first: disk %u); data on them cannot be read "
			     "or written until the pool is opened with them again\n", rs.disks_missing, rs.missing_disk_id);
	}
	if (rs.disks_failed) {
		SPDK_WARNLOG("nvx_vol: DEGRADED: %u pool disk(s) failed; replace them with nvx_pool_replace_disk\n",
			     rs.disks_failed);
	}
	nvx_pool_get_uuid(g.pool, g.uuid);
	g.stop = false;
	g.writes_since_ckpt = 0;
	g.ckpt_interval_ms = ckpt_interval_ms ? ckpt_interval_ms : CKPT_INTERVAL_MS;
	spdk_io_device_register(&g, ch_create, ch_destroy, 0, "nvx_pool");
	if (pthread_create(&g.thr, NULL, worker, NULL) != 0) {
		spdk_io_device_unregister(&g, NULL);
		nvx_pool_close(g.pool);
		rc = -EAGAIN;
		goto fail;
	}
	g.open = true;

	n = nvx_vol_list(g.pool, NULL, 0);
	vi = calloc(n ? (size_t)n : 1, sizeof(*vi));
	n = vi ? nvx_vol_list(g.pool, vi, n) : 0;
	for (int i = 0; i < n; i++) {
		rc = vol_register(vi[i].id, vi[i].name, vi[i].size_blocks, vi[i].snapshot, vi[i].thick);
		if (rc) {
			SPDK_ERRLOG("nvx_vol: cannot register volume %s: %s\n", vi[i].name, spdk_strerror(-rc));
		}
	}
	free(vi);
	nvx_pool_get_stats(g.pool, &st);
	SPDK_NOTICELOG("nvx_vol: pool %s open: %u disk%s, generation %" PRIu64 ", %u volumes, recovery replayed %" PRIu64
		       " journal records, rescanned %" PRIu64 " grains in %" PRIu64 " ms\n",
		       path, st.disks, st.disks == 1 ? "" : "s", st.generation, st.volumes, rs.journal_records,
		       rs.grains_rescanned, rs.ms);
	if (rs.meta_copies > 1) {
		SPDK_NOTICELOG("nvx_vol: metadata mirrored on 2 disks; checkpoint loaded from disk %u, journal replayed "
			       "from disk %u%s\n", rs.checkpoint_disk_id, rs.journal_disk_id,
			       rs.meta_fallbacks ? " (a damaged checkpoint copy was skipped)" : "");
	}
	if (rs.disks_ignored) {
		SPDK_WARNLOG("nvx_vol: %u device(s) are not pool members (an interrupted add?); not used\n",
			     rs.disks_ignored);
	}

	w = spdk_jsonrpc_begin_result(req);
	spdk_json_write_object_begin(w);
	spdk_json_write_named_uint64(w, "generation", st.generation);
	spdk_json_write_named_uint32(w, "disks", st.disks);
	spdk_json_write_named_uint32(w, "disks_missing", st.disks_missing);
	spdk_json_write_named_uint32(w, "disks_failed", st.disks_failed);
	spdk_json_write_named_uint32(w, "volumes", st.volumes);
	spdk_json_write_named_uint32(w, "extents_total", st.extents_total);
	spdk_json_write_named_uint32(w, "extents_used", st.extents_used);
	spdk_json_write_named_object_begin(w, "recovery");
	spdk_json_write_named_uint64(w, "checkpoint_generation", rs.checkpoint_generation);
	spdk_json_write_named_uint64(w, "journal_blocks", rs.journal_blocks);
	spdk_json_write_named_uint64(w, "journal_records", rs.journal_records);
	spdk_json_write_named_uint64(w, "grains_rescanned", rs.grains_rescanned);
	spdk_json_write_named_uint64(w, "ms", rs.ms);
	spdk_json_write_named_uint32(w, "metadata_copies", rs.meta_copies);
	spdk_json_write_named_uint32(w, "checkpoint_disk_id", rs.checkpoint_disk_id);
	spdk_json_write_named_uint32(w, "journal_disk_id", rs.journal_disk_id);
	spdk_json_write_named_uint32(w, "metadata_fallbacks", rs.meta_fallbacks);
	spdk_json_write_named_uint32(w, "disks_missing", rs.disks_missing);
	spdk_json_write_named_uint32(w, "disks_failed", rs.disks_failed);
	spdk_json_write_named_uint32(w, "missing_disk_id", rs.missing_disk_id);
	spdk_json_write_named_uint64(w, "grains_stale", rs.grains_stale);
	spdk_json_write_object_end(w);
	spdk_json_write_object_end(w);
	spdk_jsonrpc_end_result(req, w);
	return 0;
fail:
	close_devs();
	return rc;
}

/* pool_info */
static const char *const tier_names[] = { "nvme", "ssd", "hdd" };

static const char *
tier_str(uint8_t t)
{
	return t < 3 ? tier_names[t] : t == NVX_TIER_ANY ? "any" : "?";
}

/* Path of the device behind a pool member (members are in pool order, not open order). */
static const char *
dev_path(const struct nvx_blkdev *dev)
{
	if (!dev) {
		return ""; /* removed or missing member */
	}
	for (uint32_t i = 0; i < g.ndevs; i++) {
		if (&g.devs[i] == dev && g.paths[i]) {
			return g.paths[i];
		}
	}
	return "?";
}

struct info_res {
	struct nvx_pool_stats st;
	int ndisks;
	struct nvx_disk_info di[NVX_POOL_MAX_DISKS];
	uint32_t drain_pending;
	int drain_err;
};

static void
info_run(struct sv_work *w)
{
	struct info_res *ir = (struct info_res *)(w + 1);

	nvx_pool_get_stats(g.pool, &ir->st);
	ir->ndisks = nvx_pool_list_disks(g.pool, ir->di, NVX_POOL_MAX_DISKS);
	ir->drain_pending = nvx_pool_drain_pending(g.pool);
	ir->drain_err = g.drain_err;
}

static void
info_done(struct sv_work *w)
{
	const struct info_res *ir = (const struct info_res *)(w + 1);
	const struct nvx_pool_stats *st = &ir->st;
	struct spdk_json_write_ctx *j = spdk_jsonrpc_begin_result(w->arg);

	char uuid[37];
	const uint8_t *u = g.uuid;

	/* The superblock's bytes in order, as nuvctl disk probe and the agent print them. */
	snprintf(uuid, sizeof(uuid), "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", u[0], u[1],
		 u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
	spdk_json_write_object_begin(j);
	spdk_json_write_named_string(j, "uuid", uuid);
	spdk_json_write_named_string(j, "path", ir->ndisks > 0 ? dev_path(ir->di[0].dev) : g.paths[0]);
	spdk_json_write_named_uint32(j, "ndisks", st->disks);
	spdk_json_write_named_uint64(j, "generation", st->generation);
	spdk_json_write_named_uint32(j, "volumes", st->volumes);
	spdk_json_write_named_uint32(j, "slabs_total", st->slabs_total);
	spdk_json_write_named_uint32(j, "slabs_used", st->slabs_used);
	spdk_json_write_named_uint32(j, "extents_total", st->extents_total);
	spdk_json_write_named_uint32(j, "extents_used", st->extents_used);
	spdk_json_write_named_uint64(j, "checkpoints", st->checkpoints);
	spdk_json_write_named_uint64(j, "journal_records", st->journal_records);
	spdk_json_write_named_uint64(j, "journal_block_writes", st->journal_block_writes);
	spdk_json_write_named_uint64(j, "journal_used_blocks", st->journal_used_blocks);
	spdk_json_write_named_uint64(j, "journal_ring_blocks", st->journal_ring_blocks);
	spdk_json_write_named_uint64(j, "dirty_marks", st->dirty_marks);
	spdk_json_write_named_uint64(j, "grain_first_writes", st->grain_first_writes);
	spdk_json_write_named_uint64(j, "grain_zero_fills", st->grain_zero_fills);
	spdk_json_write_named_uint64(j, "dirty_extent_marks", st->dirty_extent_marks);
	spdk_json_write_named_uint64(j, "reads", st->reads);
	spdk_json_write_named_uint64(j, "writes", st->writes);
	spdk_json_write_named_uint64(j, "flushes", st->flushes);
	spdk_json_write_named_uint64(j, "crc_errors", st->crc_errors);
	spdk_json_write_named_uint64(j, "tier_fallbacks", st->tier_fallbacks);
	spdk_json_write_named_uint64(j, "extents_moved", st->extents_moved);
	spdk_json_write_named_uint32(j, "drain_pending", ir->drain_pending);
	spdk_json_write_named_uint32(j, "disks_missing", st->disks_missing);
	spdk_json_write_named_uint32(j, "disks_failed", st->disks_failed);
	spdk_json_write_named_uint64(j, "unmaps", st->unmaps);
	spdk_json_write_named_uint64(j, "unmap_grains", st->unmap_grains);
	spdk_json_write_named_uint64(j, "unmap_extents", st->unmap_extents);
	spdk_json_write_named_uint64(j, "unmap_partial", st->unmap_partial);
	spdk_json_write_named_uint64(j, "flattens", st->flattens);
	spdk_json_write_named_uint64(j, "bg_flattens", st->bg_flattens);
	spdk_json_write_named_uint32(j, "flatten_pending", st->flatten_pending);
	if (ir->drain_err) {
		spdk_json_write_named_string(j, "drain_error", spdk_strerror(-ir->drain_err));
	}
	spdk_json_write_named_array_begin(j, "disks");
	for (int i = 0; i < ir->ndisks && i < (int)NVX_POOL_MAX_DISKS; i++) {
		const struct nvx_disk_info *d = &ir->di[i];

		spdk_json_write_object_begin(j);
		spdk_json_write_named_uint32(j, "disk_id", d->disk_id);
		spdk_json_write_named_string(j, "path", dev_path(d->dev));
		spdk_json_write_named_string(j, "tier", tier_str(d->media_tier));
		spdk_json_write_named_bool(j, "tier0", d->tier0);
		spdk_json_write_named_bool(j, "metadata_mirror", d->meta_mirror);
		spdk_json_write_named_string(j, "label", d->label);
		spdk_json_write_named_uint32(j, "extents_total", d->extents_total);
		spdk_json_write_named_uint32(j, "extents_used", d->extents_used);
		spdk_json_write_named_bool(j, "failed", d->failed);
		spdk_json_write_named_string(j, "state", d->removed ? "removed" : d->missing ? "missing" :
						    d->failed ? "failed" : d->draining ? "draining" : "active");
		spdk_json_write_named_uint32(j, "data_extents", d->data_extents);
		spdk_json_write_named_uint64(j, "read_ios", d->read_ios);
		spdk_json_write_named_uint64(j, "write_ios", d->write_ios);
		spdk_json_write_named_uint64(j, "flushes", d->flushes);
		spdk_json_write_object_end(j);
	}
	spdk_json_write_array_end(j);
	spdk_json_write_object_end(j);
	spdk_jsonrpc_end_result(w->arg, j);
	free(w);
}

void
bdev_nvxvol_pool_info(struct spdk_jsonrpc_request *req)
{
	struct sv_work *w;

	if (!g.open) {
		send_err(req, -ENODEV);
		return;
	}
	w = calloc(1, sizeof(*w) + sizeof(struct info_res));
	if (!w) {
		send_err(req, -ENOMEM);
		return;
	}
	submit(w, info_run, info_done, req);
}

int
bdev_nvxvol_parse_tier(const char *s)
{
	if (!s || !strcmp(s, "any")) {
		return NVX_TIER_ANY;
	}
	for (int i = 0; i < 3; i++) {
		if (!strcmp(s, tier_names[i])) {
			return i;
		}
	}
	return -1;
}

/* 0 if the first and last MiB of dev read as zero, -ENOTEMPTY if not. */
static int
dev_ends_zero(struct nvx_blkdev *dev)
{
	const uint32_t span = (1u << 20) / NVX_BLOCK_SIZE;
	uint32_t n = (uint32_t)spdk_min((uint64_t)span, dev->num_blocks);
	uint64_t *buf;
	int rc = 0;

	if (n == 0) {
		return -EINVAL;
	}
	buf = calloc(n, NVX_BLOCK_SIZE);
	if (!buf) {
		return -ENOMEM;
	}
	for (int end = 0; end < 2 && !rc; end++) {
		rc = dev->read(dev->ctx, end ? dev->num_blocks - n : 0, n, buf);
		for (size_t i = 0; !rc && i < (size_t)n * NVX_BLOCK_SIZE / sizeof(*buf); i++) {
			if (buf[i]) {
				rc = -ENOTEMPTY;
			}
		}
	}
	free(buf);
	return rc;
}

/* pool_add_disk: open the file here, format + add on the worker (outside the batch) */
static void
add_run(struct sv_work *w)
{
	int rc = w->require_empty ? dev_ends_zero(&g.devs[g.ndevs]) : 0;

	if (rc) {
		w->rc = rc;
		return;
	}
	rc = nvx_pool_batch_end(g.pool);

	if (!rc) {
		rc = w->snap ? nvx_pool_add_mirror(g.pool, &g.devs[g.ndevs], w->tier, w->name, &w->disk_id)
			     : nvx_pool_add_disk(g.pool, &g.devs[g.ndevs], w->tier, w->name, &w->disk_id);
	}
	w->rc = rc;
	nvx_pool_batch_begin(g.pool);
}

static void
add_done(struct sv_work *w)
{
	if (w->rc) {
		nvx_blkdev_close_file(&g.devs[g.ndevs]);
		free(g.paths[g.ndevs]);
		g.paths[g.ndevs] = NULL;
		send_err(w->arg, w->rc);
	} else {
		struct spdk_json_write_ctx *j = spdk_jsonrpc_begin_result(w->arg);

		SPDK_NOTICELOG("nvx_vol: added disk %u (%s, %s%s)\n", w->disk_id, g.paths[g.ndevs], tier_str(w->tier),
			       w->snap ? ", metadata mirror" : "");
		g.ndevs++;
		spdk_json_write_object_begin(j);
		spdk_json_write_named_uint32(j, "disk_id", w->disk_id);
		spdk_json_write_named_bool(j, "metadata_mirror", w->snap);
		spdk_json_write_object_end(j);
		spdk_jsonrpc_end_result(w->arg, j);
	}
	g.adding = false;
	free(w);
}

void
bdev_nvxvol_pool_add_disk(const char *path, uint8_t tier, const char *label, bool mirror,
			  bool require_empty, struct spdk_jsonrpc_request *req)
{
	struct sv_work *w;
	int rc;

	if (!g.open) {
		send_err(req, -ENODEV);
		return;
	}
	if (g.adding || g.ndevs == NVX_POOL_MAX_DISKS) {
		send_err(req, g.adding ? -EBUSY : -E2BIG);
		return;
	}
	for (uint32_t i = 0; i < g.ndevs; i++) {
		if (g.paths[i] && strcmp(g.paths[i], path) == 0) {
			send_err(req, -EBUSY);
			return;
		}
	}
	w = calloc(1, sizeof(*w));
	if (!w) {
		send_err(req, -ENOMEM);
		return;
	}
	rc = nvx_blkdev_open_file(&g.devs[g.ndevs], path, 0, 0);
	if (!rc && !(g.paths[g.ndevs] = strdup(path))) {
		nvx_blkdev_close_file(&g.devs[g.ndevs]);
		rc = -ENOMEM;
	}
	if (rc) {
		send_err(req, rc);
		free(w);
		return;
	}
	g.adding = true;
	w->tier = tier;
	w->snap = mirror; /* add_run: metadata mirror */
	w->require_empty = require_empty;
	snprintf(w->name, sizeof(w->name), "%s", label ? label : "");
	submit(w, add_run, add_done, req);
}

/*
 * pool_drain_disk / pool_remove_disk (korslab/pool.h). The drain itself runs in the
 * background on the worker (drain_tick); remove takes the device out of use and, with
 * wipe, zeroes its first and last MiB (both superblock copies) so the disk reads as empty.
 */
static void
drain_run(struct sv_work *w)
{
	int rc = nvx_pool_batch_end(g.pool);

	if (!rc) {
		rc = w->snap ? nvx_pool_undrain_disk(g.pool, w->disk_id)
			     : nvx_pool_drain_disk(g.pool, w->disk_id, w->thick);
	}
	if (!rc) {
		g.drain_err = 0; /* a new request restarts a stopped drain */
	}
	w->rc = rc;
	w->size_bytes = nvx_pool_drain_pending(g.pool);
	nvx_pool_batch_begin(g.pool);
}

static void
drain_done(struct sv_work *w)
{
	if (w->rc) {
		send_err(w->arg, w->rc);
	} else {
		struct spdk_json_write_ctx *j = spdk_jsonrpc_begin_result(w->arg);

		SPDK_NOTICELOG("nvx_vol: disk %u %s\n", w->disk_id,
			       w->snap ? "is no longer draining" : "is draining: moving its data to other disks");
		spdk_json_write_object_begin(j);
		spdk_json_write_named_uint32(j, "disk_id", w->disk_id);
		spdk_json_write_named_bool(j, "draining", !w->snap);
		spdk_json_write_named_uint64(j, "drain_pending", w->size_bytes);
		spdk_json_write_object_end(j);
		spdk_jsonrpc_end_result(w->arg, j);
	}
	free(w);
}

void
bdev_nvxvol_pool_drain_disk(uint16_t disk_id, bool any_tier, bool cancel, struct spdk_jsonrpc_request *req)
{
	struct sv_work *w;

	if (!g.open) {
		send_err(req, -ENODEV);
		return;
	}
	w = calloc(1, sizeof(*w));
	if (!w) {
		send_err(req, -ENOMEM);
		return;
	}
	w->disk_id = disk_id;
	w->thick = any_tier;
	w->snap = cancel;
	submit(w, drain_run, drain_done, req);
}

static int
wipe_ends(struct nvx_blkdev *dev)
{
	const uint64_t span = (1u << 20) / NVX_BLOCK_SIZE;
	uint64_t n = spdk_min(span, dev->num_blocks);
	int rc = nvx_blkdev_write_zeroes(dev, 0, (uint32_t)n);

	if (!rc) {
		rc = nvx_blkdev_write_zeroes(dev, dev->num_blocks - n, (uint32_t)n);
	}
	return rc ? rc : dev->flush(dev->ctx);
}

static void
remove_run(struct sv_work *w)
{
	struct nvx_disk_info di[NVX_POOL_MAX_DISKS];
	int n, rc = nvx_pool_batch_end(g.pool);
	const struct nvx_blkdev *dev = NULL;

	w->src_id = UINT64_MAX;
	n = nvx_pool_list_disks(g.pool, di, NVX_POOL_MAX_DISKS);
	for (int i = 0; i < n; i++) {
		if (di[i].disk_id == w->disk_id) {
			dev = di[i].dev;
		}
	}
	for (uint32_t k = 0; k < g.ndevs; k++) {
		if (&g.devs[k] == dev) {
			w->src_id = k;
		}
	}
	if (!rc) {
		rc = nvx_pool_remove_disk(g.pool, w->disk_id);
	}
	/* The pool no longer uses the device: wipe it here, before the app thread closes it. */
	if (!rc && w->snap && w->src_id != UINT64_MAX) {
		int wrc = wipe_ends(&g.devs[w->src_id]);

		if (wrc) {
			SPDK_ERRLOG("nvx_vol: removed disk %u, but wiping it failed: %s\n", w->disk_id, spdk_strerror(-wrc));
			w->snap = false;
		}
	}
	w->rc = rc;
	nvx_pool_batch_begin(g.pool);
}

static void
remove_done(struct sv_work *w)
{
	if (w->rc) {
		send_err(w->arg, w->rc);
	} else {
		struct spdk_json_write_ctx *j = spdk_jsonrpc_begin_result(w->arg);
		const char *path = w->src_id != UINT64_MAX ? g.paths[w->src_id] : NULL;

		SPDK_NOTICELOG("nvx_vol: removed disk %u (%s)%s\n", w->disk_id, path ? path : "?",
			       w->snap ? ", wiped" : "");
		spdk_json_write_object_begin(j);
		spdk_json_write_named_uint32(j, "disk_id", w->disk_id);
		spdk_json_write_named_string(j, "path", path ? path : "");
		spdk_json_write_named_bool(j, "wiped", w->snap);
		spdk_json_write_object_end(j);
		spdk_jsonrpc_end_result(w->arg, j);
		if (w->src_id != UINT64_MAX) {
			nvx_blkdev_close_file(&g.devs[w->src_id]);
			free(g.paths[w->src_id]);
			g.paths[w->src_id] = NULL; /* a hole: other members keep their devices */
		}
	}
	free(w);
}

void
bdev_nvxvol_pool_remove_disk(uint16_t disk_id, bool wipe, struct spdk_jsonrpc_request *req)
{
	struct sv_work *w;

	if (!g.open) {
		send_err(req, -ENODEV);
		return;
	}
	if (g.adding) {
		send_err(req, -EBUSY);
		return;
	}
	w = calloc(1, sizeof(*w));
	if (!w) {
		send_err(req, -ENOMEM);
		return;
	}
	w->disk_id = disk_id;
	w->snap = wipe;
	submit(w, remove_run, remove_done, req);
}

/* pool_mark_disk_failed (M4.5d): isolate a bad disk and persist the failure. */
static void
mark_failed_run(struct sv_work *w)
{
	int rc = nvx_pool_batch_end(g.pool);

	if (!rc) {
		rc = nvx_pool_mark_disk_failed(g.pool, w->disk_id);
	}
	if (!rc) {
		__atomic_fetch_add(&g.fail_epoch, 1, __ATOMIC_RELEASE);
	}
	w->rc = rc;
	nvx_pool_batch_begin(g.pool);
}

static void
mark_failed_done(struct sv_work *w)
{
	if (w->rc) {
		send_err(w->arg, w->rc);
	} else {
		struct spdk_json_write_ctx *j = spdk_jsonrpc_begin_result(w->arg);

		SPDK_WARNLOG("nvx_vol: disk %u marked failed: no I/O until it is replaced\n", w->disk_id);
		spdk_json_write_object_begin(j);
		spdk_json_write_named_uint32(j, "disk_id", w->disk_id);
		spdk_json_write_named_bool(j, "failed", true);
		spdk_json_write_object_end(j);
		spdk_jsonrpc_end_result(w->arg, j);
	}
	free(w);
}

void
bdev_nvxvol_pool_mark_disk_failed(uint16_t disk_id, struct spdk_jsonrpc_request *req)
{
	struct sv_work *w;

	if (!g.open) {
		send_err(req, -ENODEV);
		return;
	}
	if (g.adding) {
		send_err(req, -EBUSY);
		return;
	}
	w = calloc(1, sizeof(*w));
	if (!w) {
		send_err(req, -ENOMEM);
		return;
	}
	w->disk_id = disk_id;
	submit(w, mark_failed_run, mark_failed_done, req);
}

/* pool_replace_disk (M4.5d): open the new device, then swap it into the failed slot. */
static void
replace_run(struct sv_work *w)
{
	struct nvx_disk_info di[NVX_POOL_MAX_DISKS];
	int n, rc = w->require_empty ? dev_ends_zero(&g.devs[g.ndevs]) : 0;

	if (rc) {
		w->rc = rc;
		return;
	}
	rc = nvx_pool_batch_end(g.pool);
	w->src_id = UINT64_MAX;
	n = nvx_pool_list_disks(g.pool, di, NVX_POOL_MAX_DISKS);
	for (int i = 0; i < n; i++) {
		if (di[i].disk_id == w->disk_id && di[i].dev) {
			for (uint32_t k = 0; k < g.ndevs; k++) {
				if (&g.devs[k] == di[i].dev) {
					w->src_id = k;
				}
			}
		}
	}
	if (!rc) {
		rc = nvx_pool_replace_disk(g.pool, w->disk_id, &g.devs[g.ndevs], w->name);
	}
	if (!rc) {
		__atomic_fetch_add(&g.replace_epoch, 1, __ATOMIC_RELEASE);
	}
	w->rc = rc;
	nvx_pool_batch_begin(g.pool);
}

static void
replace_done(struct sv_work *w)
{
	if (w->rc) {
		nvx_blkdev_close_file(&g.devs[g.ndevs]);
		free(g.paths[g.ndevs]);
		g.paths[g.ndevs] = NULL;
		send_err(w->arg, w->rc);
	} else {
		struct spdk_json_write_ctx *j = spdk_jsonrpc_begin_result(w->arg);
		const char *old_path = w->src_id != UINT64_MAX ? g.paths[w->src_id] : NULL;
		const char *new_path = g.paths[g.ndevs];

		SPDK_NOTICELOG("nvx_vol: disk %u replaced (%s -> %s); rebuild is up to the replicated volume layer\n",
			       w->disk_id, old_path ? old_path : "no device", new_path);
		g.ndevs++;
		spdk_json_write_object_begin(j);
		spdk_json_write_named_uint32(j, "disk_id", w->disk_id);
		spdk_json_write_named_string(j, "path", new_path);
		spdk_json_write_named_bool(j, "replaced", true);
		spdk_json_write_object_end(j);
		spdk_jsonrpc_end_result(w->arg, j);
		if (w->src_id != UINT64_MAX) {
			nvx_blkdev_close_file(&g.devs[w->src_id]);
			free(g.paths[w->src_id]);
			g.paths[w->src_id] = NULL; /* a hole: the member lives at the new slot */
		}
	}
	g.adding = false;
	free(w);
}

void
bdev_nvxvol_pool_replace_disk(uint16_t disk_id, const char *path, const char *label, bool require_empty,
			      struct spdk_jsonrpc_request *req)
{
	struct sv_work *w;
	uint32_t k = g.ndevs;
	int rc;

	if (!g.open) {
		send_err(req, -ENODEV);
		return;
	}
	if (g.adding || k == NVX_POOL_MAX_DISKS) {
		send_err(req, g.adding ? -EBUSY : -E2BIG);
		return;
	}
	for (uint32_t i = 0; i < g.ndevs; i++) {
		if (g.paths[i] && strcmp(g.paths[i], path) == 0) {
			send_err(req, -EBUSY);
			return;
		}
	}
	w = calloc(1, sizeof(*w));
	if (!w) {
		send_err(req, -ENOMEM);
		return;
	}
	rc = nvx_blkdev_open_file(&g.devs[k], path, 0, 0);
	if (!rc && !(g.paths[k] = strdup(path))) {
		nvx_blkdev_close_file(&g.devs[k]);
		rc = -ENOMEM;
	}
	if (rc) {
		send_err(req, rc);
		free(w);
		return;
	}
	g.adding = true;
	w->disk_id = disk_id;
	w->require_empty = require_empty;
	snprintf(w->name, sizeof(w->name), "%s", label ? label : "");
	submit(w, replace_run, replace_done, req);
}

/* vol_create */
static void
create_run(struct sv_work *w)
{
	w->rc = nvx_vol_create_ex(g.pool, w->name, w->size_bytes, w->tier, w->thick, &w->vol_id);
}

static void
create_done(struct sv_work *w)
{
	int rc = w->rc;

	if (!rc) {
		rc = vol_register(w->vol_id, w->name, (w->size_bytes + NVX_BLOCK_SIZE - 1) / NVX_BLOCK_SIZE, w->snap,
				  w->thick);
	}
	if (rc) {
		send_err(w->arg, rc);
	} else {
		struct spdk_json_write_ctx *j = spdk_jsonrpc_begin_result(w->arg);

		spdk_json_write_string(j, w->name);
		spdk_jsonrpc_end_result(w->arg, j);
		SPDK_NOTICELOG("nvx_vol: created volume %s (id %" PRIu64 ", %" PRIu64 " MiB)\n", w->name, w->vol_id,
			       w->size_bytes >> 20);
	}
	free(w);
}

static struct sv_vol *vol_by_name(const char *name);

/*
 * vol_grow (spec 4.4): the pool commits the new size on the worker; then, on the SPDK
 * thread that owns the volume list, the Nexus and the bdev grow. The bdev resize event
 * makes the NVMe-oF target send a Namespace Attribute Changed AEN to connected hosts.
 */
static void
grow_run(struct sv_work *w)
{
	uint64_t blocks = 0;

	w->rc = nvx_vol_grow(g.pool, w->vol_id, w->size_bytes, &blocks);
	w->size_bytes = blocks * NVX_BLOCK_SIZE;
}

static void
grow_done(struct sv_work *w)
{
	struct sv_vol *v = vol_by_name(w->name);
	uint64_t blocks = w->size_bytes / NVX_BLOCK_SIZE;
	int rc = w->rc;

	if (!rc && (!v || v->vol_id != w->vol_id)) {
		rc = -ENOENT; /* deleted while the grow was queued */
	}
	if (!rc) {
		rc = nvx_nexus_grow(v->nexus, blocks);
	}
	if (!rc) {
		rc = spdk_bdev_notify_blockcnt_change(&v->bdev, blocks);
	}
	if (rc) {
		if (!w->rc) {
			SPDK_ERRLOG("nvx_vol %s: grown in the pool but not on the bdev: %s\n",
				    w->name, spdk_strerror(-rc));
		}
		send_err(w->arg, rc);
	} else {
		struct spdk_json_write_ctx *j = spdk_jsonrpc_begin_result(w->arg);

		spdk_json_write_object_begin(j);
		spdk_json_write_named_string(j, "name", w->name);
		spdk_json_write_named_uint64(j, "size_mb", w->size_bytes >> 20);
		spdk_json_write_named_uint32(j, "pg_count", nvx_nexus_get_pg_count(v->nexus));
		spdk_json_write_object_end(j);
		spdk_jsonrpc_end_result(w->arg, j);
		SPDK_NOTICELOG("nvx_vol: grew %s to %" PRIu64 " MiB\n", w->name, w->size_bytes >> 20);
	}
	free(w);
}

void
bdev_nvxvol_vol_create(const char *name, uint64_t size_bytes, uint8_t tier, int thick, struct spdk_jsonrpc_request *req)
{
	struct sv_work *w;

	if (!g.open) {
		send_err(req, -ENODEV);
		return;
	}
	if (!name || strlen(name) > NVX_VOL_NAME_MAX || spdk_bdev_get_by_name(name)) {
		send_err(req, name && spdk_bdev_get_by_name(name) ? -EEXIST : -EINVAL);
		return;
	}
	w = calloc(1, sizeof(*w));
	if (!w) {
		send_err(req, -ENOMEM);
		return;
	}
	snprintf(w->name, sizeof(w->name), "%s", name);
	w->size_bytes = size_bytes;
	w->tier = tier;
	w->thick = thick ? 1 : 0;
	submit(w, create_run, create_done, req);
}

void
bdev_nvxvol_vol_grow(const char *name, uint64_t size_bytes, struct spdk_jsonrpc_request *req)
{
	struct sv_vol *v;
	struct sv_work *w;

	if (!g.open) {
		send_err(req, -ENODEV);
		return;
	}
	v = name ? vol_by_name(name) : NULL;
	if (!v) {
		send_err(req, -ENOENT);
		return;
	}
	if (v->snap || size_bytes <= v->bdev.blockcnt * NVX_BLOCK_SIZE) {
		send_err(req, -EINVAL); /* snapshots are fixed; shrink is not supported online */
		return;
	}
	w = calloc(1, sizeof(*w));
	if (!w) {
		send_err(req, -ENOMEM);
		return;
	}
	snprintf(w->name, sizeof(w->name), "%s", name);
	w->vol_id = v->vol_id;
	w->size_bytes = size_bytes;
	submit(w, grow_run, grow_done, req);
}

/*
 * vol_snapshot / vol_clone: run in queue order on the worker, so a snapshot holds every
 * write acknowledged before the request (crash-consistent point in time).
 */
static void
snap_run(struct sv_work *w)
{
	w->rc = w->snap ? nvx_vol_snapshot(g.pool, w->src_id, w->name, &w->vol_id)
			: nvx_vol_clone(g.pool, w->src_id, w->name, &w->vol_id);
}

static void
snap_done(struct sv_work *w)
{
	int rc = w->rc;

	if (!rc) {
		rc = vol_register(w->vol_id, w->name, w->size_bytes / NVX_BLOCK_SIZE, w->snap, 0);
	}
	if (rc) {
		send_err(w->arg, rc);
	} else {
		struct spdk_json_write_ctx *j = spdk_jsonrpc_begin_result(w->arg);

		spdk_json_write_string(j, w->name);
		spdk_jsonrpc_end_result(w->arg, j);
		SPDK_NOTICELOG("nvx_vol: created %s %s (id %" PRIu64 ")\n", w->snap ? "snapshot" : "clone", w->name,
			       w->vol_id);
	}
	free(w);
}

static struct sv_vol *
vol_by_name(const char *name)
{
	struct sv_vol *v;

	TAILQ_FOREACH(v, &g.vols, link) {
		if (strcmp(v->bdev.name, name) == 0) {
			return v;
		}
	}
	return NULL;
}

static void
snap_or_clone(const char *src, const char *name, bool snap, struct spdk_jsonrpc_request *req)
{
	struct sv_vol *v;
	struct sv_work *w;

	if (!g.open) {
		send_err(req, -ENODEV);
		return;
	}
	if (!name || !*name || strlen(name) > NVX_VOL_NAME_MAX) {
		send_err(req, -EINVAL);
		return;
	}
	if (spdk_bdev_get_by_name(name)) {
		send_err(req, -EEXIST);
		return;
	}
	v = vol_by_name(src);
	if (!v) {
		send_err(req, -ENOENT);
		return;
	}
	if (v->snap == snap) {
		send_err(req, -EINVAL); /* snapshots are taken of volumes; clones are made of snapshots */
		return;
	}
	w = calloc(1, sizeof(*w));
	if (!w) {
		send_err(req, -ENOMEM);
		return;
	}
	snprintf(w->name, sizeof(w->name), "%s", name);
	w->src_id = v->vol_id;
	w->snap = snap;
	w->size_bytes = v->bdev.blockcnt * NVX_BLOCK_SIZE;
	submit(w, snap_run, snap_done, req);
}

void
bdev_nvxvol_vol_snapshot(const char *volume, const char *name, struct spdk_jsonrpc_request *req)
{
	snap_or_clone(volume, name, true, req);
}

void
bdev_nvxvol_vol_clone(const char *snapshot, const char *name, struct spdk_jsonrpc_request *req)
{
	snap_or_clone(snapshot, name, false, req);
}

/*
 * vol_restore: roll a volume back to a snapshot, in queue order on the worker like a
 * snapshot. The bdev stays registered; hosts should stop I/O and drop their caches
 * (unmount, disconnect) first, as the data under them changes at once.
 */
static void
restore_run(struct sv_work *w)
{
	w->rc = nvx_vol_restore(g.pool, w->vol_id, w->src_id);
}

static void
restore_done(struct sv_work *w)
{
	if (w->rc) {
		send_err(w->arg, w->rc);
	} else {
		spdk_jsonrpc_send_bool_response(w->arg, true);
		SPDK_NOTICELOG("nvx_vol: restored %s from snapshot %s\n", w->name, w->src_name);
	}
	free(w);
}

void
bdev_nvxvol_vol_restore(const char *volume, const char *snapshot, struct spdk_jsonrpc_request *req)
{
	struct sv_vol *v, *s;
	struct sv_work *w;

	if (!g.open) {
		send_err(req, -ENODEV);
		return;
	}
	v = volume ? vol_by_name(volume) : NULL;
	s = snapshot ? vol_by_name(snapshot) : NULL;
	if (!v || !s) {
		send_err(req, -ENOENT);
		return;
	}
	if (v->snap || !s->snap || v->bdev.blockcnt != s->bdev.blockcnt) {
		send_err(req, -EINVAL); /* a volume or clone, from a snapshot of the same size */
		return;
	}
	w = calloc(1, sizeof(*w));
	if (!w) {
		send_err(req, -ENOMEM);
		return;
	}
	snprintf(w->name, sizeof(w->name), "%s", volume);
	snprintf(w->src_name, sizeof(w->src_name), "%s", snapshot);
	w->vol_id = v->vol_id;
	w->src_id = s->vol_id;
	submit(w, restore_run, restore_done, req);
}

/* vol_delete: unregister the bdev (consumers detach), then delete the volume */
static void
delete_run(struct sv_work *w)
{
	w->rc = nvx_vol_delete(g.pool, w->vol_id);
}

static void
delete_done(struct sv_work *w)
{
	if (w->rc) {
		send_err(w->arg, w->rc);
	} else {
		spdk_jsonrpc_send_bool_response(w->arg, true);
	}
	free(w);
}

static void
unregistered(void *arg, int rc)
{
	struct sv_work *w = arg;

	if (rc) {
		send_err(w->arg, rc);
		free(w);
		return;
	}
	submit(w, delete_run, delete_done, w->arg);
}

void
bdev_nvxvol_vol_delete(const char *name, struct spdk_jsonrpc_request *req)
{
	struct sv_work *w;
	struct sv_vol *v;
	int rc;

	if (!g.open) {
		send_err(req, -ENODEV);
		return;
	}
	v = vol_by_name(name);
	if (!v) {
		send_err(req, -ENOENT);
		return;
	}
	if (v->shard_users) {
		send_err(req, -EBUSY);
		return;
	}
	w = calloc(1, sizeof(*w));
	if (!w) {
		send_err(req, -ENOMEM);
		return;
	}
	w->vol_id = v->vol_id;
	w->arg = req;
	rc = spdk_bdev_unregister_by_name(name, &sv_if, unregistered, w);
	if (rc) {
		send_err(req, rc);
		free(w);
	}
}

/* vol_list */
struct list_res {
	int n;
	struct nvx_vol_info vi[NVX_MAX_VOLUMES];
};

static void
list_run(struct sv_work *w)
{
	struct list_res *lr = (struct list_res *)(w + 1);

	lr->n = nvx_vol_list(g.pool, lr->vi, NVX_MAX_VOLUMES);
}

static void
list_done(struct sv_work *w)
{
	struct list_res *lr = (struct list_res *)(w + 1);
	struct spdk_json_write_ctx *j = spdk_jsonrpc_begin_result(w->arg);

	spdk_json_write_array_begin(j);
	for (int i = 0; i < lr->n && i < (int)NVX_MAX_VOLUMES; i++) {
		struct sv_vol *v = vol_by_name(lr->vi[i].name);

		spdk_json_write_object_begin(j);
		spdk_json_write_named_string(j, "name", lr->vi[i].name);
		spdk_json_write_named_uint64(j, "id", lr->vi[i].id);
		spdk_json_write_named_uint64(j, "size_mb", lr->vi[i].size_blocks * NVX_BLOCK_SIZE >> 20);
		spdk_json_write_named_uint64(j, "allocated_mb", lr->vi[i].mapped_extents * 4);
		spdk_json_write_named_string(j, "tier", tier_str(lr->vi[i].tier));
		spdk_json_write_named_bool(j, "snapshot", lr->vi[i].snapshot);
		spdk_json_write_named_bool(j, "thick", lr->vi[i].thick);
		spdk_json_write_named_uint64(j, "shared_mb", lr->vi[i].shared_extents * 4);
		spdk_json_write_named_uint32(j, "pg_count", v ? nvx_nexus_get_pg_count(v->nexus) : 0);
		if (lr->vi[i].origin_id) {
			/* The origin may have been deleted since: then only its id is known. */
			spdk_json_write_named_uint64(j, "origin_id", lr->vi[i].origin_id);
			for (int k = 0; k < lr->n && k < (int)NVX_MAX_VOLUMES; k++) {
				if (lr->vi[k].id == lr->vi[i].origin_id) {
					spdk_json_write_named_string(j, "origin", lr->vi[k].name);
				}
			}
		}
		spdk_json_write_object_end(j);
	}
	spdk_json_write_array_end(j);
	spdk_jsonrpc_end_result(w->arg, j);
	free(w);
}

void
bdev_nvxvol_vol_list(struct spdk_jsonrpc_request *req)
{
	struct sv_work *w;

	if (!g.open) {
		send_err(req, -ENODEV);
		return;
	}
	w = calloc(1, sizeof(*w) + sizeof(struct list_res));
	if (!w) {
		send_err(req, -ENOMEM);
		return;
	}
	submit(w, list_run, list_done, req);
}

/* ---------------------------------------------------------------- Nexus routing */
/*
 * Phase 1 has one target per volume (its local pool shard), so every PG of a volume
 * points at that same shard. The per-PG array is real routing data: Phase 2 only
 * replaces entries with remote node names; the I/O path and this report stay the same.
 */
static void
write_nexus(struct spdk_json_write_ctx *j, const struct sv_vol *v)
{
	char uuid[SPDK_UUID_STRING_LEN];
	uint32_t pgs = nvx_nexus_get_pg_count(v->nexus);

	spdk_uuid_fmt_lower(uuid, sizeof(uuid), &v->bdev.uuid);
	spdk_json_write_object_begin(j);
	spdk_json_write_named_string(j, "name", v->bdev.name);
	spdk_json_write_named_string(j, "uuid", uuid);
	spdk_json_write_named_uint64(j, "id", v->vol_id);
	spdk_json_write_named_uint64(j, "size_mb", v->bdev.blockcnt * NVX_BLOCK_SIZE >> 20);
	spdk_json_write_named_bool(j, "snapshot", v->snap);
	spdk_json_write_named_bool(j, "read_only", nvx_nexus_is_read_only(v->nexus));
	spdk_json_write_named_uint64(j, "segment_mb", NVX_NEXUS_SEGMENT_SIZE >> 20);
	spdk_json_write_named_uint32(j, "pg_count", pgs);
	spdk_json_write_named_array_begin(j, "targets");
	for (uint32_t pg = 0; pg < pgs; pg++) {
		spdk_json_write_string(j, "local");
	}
	spdk_json_write_array_end(j);
	spdk_json_write_object_end(j);
}

void
bdev_nvxvol_nexus_list(struct spdk_jsonrpc_request *req)
{
	struct sv_vol *v;
	struct spdk_json_write_ctx *j;

	if (!g.open) {
		send_err(req, -ENODEV);
		return;
	}
	j = spdk_jsonrpc_begin_result(req);
	spdk_json_write_array_begin(j);
	TAILQ_FOREACH(v, &g.vols, link) {
		write_nexus(j, v);
	}
	spdk_json_write_array_end(j);
	spdk_jsonrpc_end_result(req, j);
}

void
bdev_nvxvol_nexus_info(const char *name, struct spdk_jsonrpc_request *req)
{
	struct sv_vol *v;
	struct spdk_json_write_ctx *j;

	if (!g.open) {
		send_err(req, -ENODEV);
		return;
	}
	v = name ? vol_by_name(name) : NULL;
	if (!v) {
		send_err(req, -ENOENT);
		return;
	}
	j = spdk_jsonrpc_begin_result(req);
	write_nexus(j, v);
	spdk_jsonrpc_end_result(req, j);
}

/* ---------------------------------------------------------------- shards of replicated volumes */
int
sv_shard_get(const char *name, uint64_t *vol_id, uint64_t *blocks)
{
	struct sv_vol *v;

	if (!g.open) {
		return -ENODEV;
	}
	v = vol_by_name(name);
	if (!v) {
		return -ENOENT;
	}
	if (v->snap) {
		return -EROFS;
	}
	v->shard_users++;
	*vol_id = v->vol_id;
	*blocks = v->bdev.blockcnt;
	return 0;
}

void
sv_shard_put(uint64_t vol_id)
{
	struct sv_vol *v;

	TAILQ_FOREACH(v, &g.vols, link) {
		if (v->vol_id == vol_id && v->shard_users) {
			v->shard_users--;
			return;
		}
	}
}
