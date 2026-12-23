/*
 * SPDK bdev module "nvx_rvol": replicated volumes (spec 5.4-5.8, Phase 2 M3).
 *
 * A replicated volume is a persist-mode Nexus (korslab/nexus.h) whose members are volume
 * shards: the local one (a nvx_vol volume of this pool, reached through the pool worker)
 * and remote ones (nvx_vol volumes of other nodes, exported over NVMe/TCP and reached with
 * the SPDK initiator, korslab/nexus_remote.h). Each shard holds NVX_NEXUS_META_BLOCKS of
 * metadata in front of the client data, so it must be that much larger than the volume.
 *
 * Threading: every replicated volume runs on one "Nexus thread" per process, never on the
 * pool worker. The pool worker serves local shard I/O, including writes that other nodes'
 * Nexus threads send here; if it also waited for remote replies, two nodes replicating to
 * each other could wait on each other forever. The Nexus thread blocks only on its own
 * members. Between client requests it polls remote keep-alives, ticks every Nexus (intent
 * bits), reconnects lost remote members every 5 s and lets them rejoin, and copies
 * degraded grains to rebuilding members a few at a time.
 *
 * Membership commits (spec 5.5): with commit_socket set, every in-sync change is sent to
 * the node agent (a Unix socket, one JSON line each way), which applies it to etcd as a
 * compare-and-swap on the volume generation. The Nexus waits for the answer (its ULT
 * yields, other I/O continues); a refusal (stale generation: another Nexus owns the
 * volume) or no answer within RV_COMMIT_TIMEOUT_MS fences the volume, so a write is never
 * acknowledged after a membership change etcd did not record. Without commit_socket the
 * sets are committed in memory (tests) and reported by nvx_rvol_info.
 *   request:  {"op":"commit","uuid":"...","generation":N,"pg":P,"in_sync":[ids]}
 *   reply:    {"ok":true} | {"ok":false,"stale":true|false,"error":"..."}
 *
 * JSON-RPC (all runtime):
 *   nvx_rvol_create {name, size_mb, uuid?, members: [{id, shard? | trid?, pr_trid?}],
 *                    in_sync?: [[id...] per PG], io_timeout_ms?, no_digest?, intent_chunk_kib?,
 *                    commit_socket?, generation?, encrypted?, dek?, key_id?}
 *       encrypted+dek (128 hex chars, a 64-byte AES-256-XTS key)+key_id: encrypt client
 *       data at rest. The DEK is copied into the Nexus and wiped here immediately; it is
 *       never stored in the volume record or returned by nvx_rvol_info.
 *       generation > 0 turns fencing on (spec 10.1): the Nexus takes an Exclusive Access
 *       reservation keyed by the generation on every shard before it uses it, preempting
 *       older generations; a newer one fences it. A local shard's reservation is taken
 *       over its own export, pr_trid; the pool worker refuses its I/O once another host
 *       holds it (pr.c).
 *       intent_chunk_kib: area one write-intent bit update covers (default 4096 = 4 MiB,
 *       64 = one grain, a power of two up to 65536); larger means fewer durable intent
 *       updates on the write path and a larger re-sync after a Nexus crash
 *       shard = a local nvx_vol volume, trid = "trtype:TCP adrfam:IPv4 traddr:... trsvcid:... subnqn:..."
 *       in_sync absent: a new volume (all members in sync, fresh metadata)
 *       pg_count: explicit PG count (default: derived from the size, spec 3.1)
 *   nvx_rvol_delete {name}
 *   nvx_rvol_info   {name}   members, per-PG states and degraded grains, committed sets, stats, qos
 *   nvx_rvol_qos    {name, max_iops?, max_bytes_per_sec?, burst_iops?}  change client I/O limits
 *   nvx_rvol_grow   {name, size_mb, pg_count?}  grow every local shard's view and the Nexus
 *                                    online; pg_count is the target PG count (never reduced;
 *                                    adding PGs needs the same members in every PG)
 *   nvx_rvol_freeze {name, timeout_ms?}  stop new client writes and wait for in-flight writes
 *                                    to drain (snapshot I/O barrier); timeout_ms auto-thaws
 *   nvx_rvol_thaw   {name}   lift the write barrier
 */
#include "bdev_nvxvol_internal.h"
#include "korslab/nexus.h"
#include "korslab/nexus_remote.h"
#include "korslab/pool.h"
#include "korslab/crypto.h"
#include "korslab/qos.h"

#include "spdk/bdev_module.h"
#include "spdk/json.h"
#include "spdk/jsonrpc.h"
#include "spdk/log.h"
#include "spdk/rpc.h"
#include "spdk/string.h"
#include "spdk/thread.h"
#include "spdk/util.h"
#include "spdk/uuid.h"

#include <abt.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/un.h>

#define RV_TICK_MS        1000u
#define RV_RECONNECT_MS   5000u
#define RV_IDLE_WAIT_MS   20u
#define RV_REBUILD_STEP   16u     /* grains per rebuild step: ~1 MiB, each under its range lock */
#define RV_REBUILD_PARALLEL 8u    /* default rebuild tasks at once per data plane (Phase 3.2) */
#define RV_RB_MAX         64u     /* rebuild tasks tracked at once */
#define RV_RBQ_MAX        64u     /* rebuild QoS buckets: one per target node */
#define RV_RB_RETRY_MS    200u    /* a failed rebuild task waits this long before it is retried */
#define RV_LOCAL_OPS      512u    /* local shard commands in flight: a whole write batch */
#define RV_BATCH_MAX      128u    /* client writes per nvx_nexus_write_batch */
#define RV_MAX_MEMBERS    NVX_NEXUS_MAX_TRACKED /* distinct volume members (ids 1..16) */
#define RV_INTENT_CHUNK_KIB 4096u /* default write-intent chunk: 4 MiB */
#define RV_COMMIT_TIMEOUT_MS 15000u /* agent unreachable this long: fence */
/* ULT stack: Argobots defaults to 16 KiB with no guard page, too little for Nexus start
 * (restore_tracks + start: ~10 KiB) plus SPDK logging and NVMe/TCP submission. */
#define RV_ULT_STACK      (256u << 10)

struct rv_vol;
struct rv_member;

/* A command for the local shard, run by the pool worker while the Nexus thread polls. */
struct rv_lop {
	struct sv_work w;
	struct rv_member *m;
	int op;                       /* 0 read, 1 write, 2 flush */
	uint64_t lba;
	uint32_t n;
	void *buf;
	unsigned flags;
	uint32_t gen;
	bool used;
	int fin;
};

struct rv_member {
	uint32_t id;
	uint32_t lnext;               /* next local command slot to try */
	char *shard;                  /* local shard volume, or NULL */
	uint64_t vol_id;
	uint64_t shard_blocks;
	bool claimed;
	char *trid;                   /* remote shard, or NULL */
	struct nvx_remote *remote;
	/* Fencing (spec 10.1), local shard: its export (reservation commands only) and state. */
	char *pr_trid;
	struct nvx_remote *pr_remote;
	struct nvx_pr_slot *pr;
	uint64_t pr_key;              /* the Nexus's key (0: no reservations) */
	struct rv_lop lop[RV_LOCAL_OPS];
	struct nvx_nexus_target t;
};

/*
 * Client I/O latency per volume (Phase 3.10), from bdev submit to completion as the host
 * sees it (QoS waits included). Fixed buckets so the agent can export a Prometheus
 * histogram; updated with relaxed atomics because several SPDK threads complete I/O.
 */
#define RV_LAT_BUCKETS 16
static const uint64_t rv_lat_bounds_us[RV_LAT_BUCKETS - 1] = {
	50, 100, 250, 500, 1000, 2500, 5000, 10000, 25000, 50000, 100000, 250000, 500000, 1000000, 5000000,
};
enum { RV_LAT_READ, RV_LAT_WRITE, RV_LAT_FLUSH, RV_LAT_OPS };

struct rv_lat {
	uint64_t counts[RV_LAT_BUCKETS]; /* last bucket: above the largest bound */
	uint64_t sum_us;
	uint64_t count;
	uint64_t bytes;
	uint64_t errors;
};

struct rv_vol {
	struct spdk_bdev bdev;
	char *name;
	struct nvx_nexus *nexus;
	uint8_t uuid[16];
	uint8_t layout_uuid[16]; /* segment -> PG hash key; zero: uuid */
	uint64_t size_blocks;
	uint32_t pg_count;
	uint32_t pg_count_req;                   /* create argument, 0 = derive from size */
	struct rv_member mem[RV_MAX_MEMBERS];
	uint32_t nmem;
	struct nvx_nexus_pg_in_sync *committed;  /* NVX_NEXUS_MAX_PGS entries; Nexus thread */
	struct nvx_nexus_pg_in_sync *in_sync;    /* create argument, NULL: new volume */
	uint32_t in_sync_n;
	struct nvx_nexus_pg_in_sync *pg_members; /* create argument: assigned members per PG */
	uint32_t pg_members_n;
	uint32_t rebuild_qos_mbps;               /* rebuild cap per target node in MB/s, 0 = unlimited */
	uint32_t rebuild_parallel;               /* rebuild tasks at once, 0 = default */
	int rb_refs;                            /* rebuild tasks using this volume (Nexus thread) */
	bool rb_dead;                           /* torn down: rebuild tasks stop */
	struct nvx_qos qos;                     /* client I/O token buckets (M9) */
	struct rv_lat lat[RV_LAT_OPS];          /* client I/O latency (3.10) */
	bool encrypted;                       /* Nexus encrypts every 4 KiB data unit */
	uint8_t dek[NVX_XTS_KEY_SIZE];         /* consumed by rv_create_run, then wiped */
	char *key_id;                         /* lineage id, for nvx_rvol_info only */
	uint32_t io_timeout_ms;
	bool no_digest;
	uint32_t intent_chunk_grains;
	bool frozen;                    /* write barrier (snapshot) */
	uint64_t freeze_deadline;       /* auto-thaw if the agent dies holding the barrier */
	int writes_active;              /* write batches executing (Nexus thread) */
	struct nvx_nexus_recovery rec;
	uint64_t commits;
	char *commit_sock;                      /* agent socket, NULL: commit in memory */
	uint64_t generation;                    /* etcd generation this Nexus claimed */
	uint64_t pr_key;                        /* reservation key: the generation, 0 = none */
	struct spdk_jsonrpc_request *req;
	TAILQ_ENTRY(rv_vol) app_link;           /* app thread: lookup by name */
	TAILQ_ENTRY(rv_vol) nx_link;            /* Nexus thread: housekeeping */
};

struct rv_req;
typedef void (*rv_fn)(struct rv_req *r);
static void rv_io_run(struct rv_req *r);

/* A request for the Nexus thread; lives in the bdev_io driver context for I/O. */
struct rv_req {
	rv_fn run;                    /* on the Nexus thread */
	rv_fn done;                   /* on `thread` (NULL: run completes it) */
	struct spdk_thread *thread;
	struct rv_vol *v;
	void *arg;
	int rc;
	uint64_t start_ns;            /* client I/O: bdev submit time (3.10) */
	TAILQ_ENTRY(rv_req) link;
};
TAILQ_HEAD(rv_req_list, rv_req);

static struct {
	pthread_t thr;
	bool started;
	pthread_mutex_t mu;
	pthread_cond_t cv;
	bool stop;
	TAILQ_HEAD(, rv_req) q;
	TAILQ_HEAD(, rv_vol) app_vols;
	TAILQ_HEAD(, rv_vol) nx_vols;
	/* Nexus (ULT) thread state */
	ABT_pool pool;
	ABT_thread_attr attr;          /* RV_ULT_STACK */
	ABT_mutex vlock;              /* serializes nx_vols list access and housekeeping */
	int active;                   /* ULTs queued or running; atomic (same OS thread) */
	bool tick_busy, conn_busy, rebuild_busy, rebuild_pending;
	/* Parallel rebuild (Phase 3.2): one task per (volume, PG, member), Nexus thread only. */
	struct rv_rb {
		struct rv_vol *v;             /* NULL: free slot */
		uint32_t pg, id;
		bool running;
		char target[64];              /* QoS bucket key: the member's node */
		uint64_t total, left;         /* grains at start, grains still to copy */
		uint64_t written;             /* bytes written to the member */
		uint64_t start_ms, rate_ms, rate_bytes;
		uint64_t bps;                 /* recent rate in bytes per second */
		uint64_t retry_ms;            /* failed: not before this time */
	} rb[RV_RB_MAX];
	uint32_t rb_running;
	struct rv_rbq {
		char key[64];
		uint64_t next_ns;             /* debt: when the bucket is empty again */
	} rbq[RV_RBQ_MAX];
	uint64_t replace_epoch;       /* last pool replacement epoch handled */
} X = {
	.mu = PTHREAD_MUTEX_INITIALIZER,
	.cv = PTHREAD_COND_INITIALIZER,
	.q = TAILQ_HEAD_INITIALIZER(X.q),
	.app_vols = TAILQ_HEAD_INITIALIZER(X.app_vols),
	.nx_vols = TAILQ_HEAD_INITIALIZER(X.nx_vols),
};

static void
rv_sched_yield(void *ctx)
{
	(void)ctx;
	ABT_thread_yield();
}

static void *
rv_sched_self(void *ctx)
{
	ABT_thread t = ABT_THREAD_NULL;

	(void)ctx;
	ABT_self_get_thread(&t);
	return (void *)t;
}

static int rv_init(void);
static void rv_fini(void);
static int rv_ctx_size(void);

static struct spdk_bdev_module rv_if = {
	.name = "nvx_rvol",
	.module_init = rv_init,
	.module_fini = rv_fini,
	.get_ctx_size = rv_ctx_size,
};

SPDK_BDEV_MODULE_REGISTER(nvx_rvol, &rv_if)

static uint64_t
now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static uint64_t
now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* ---------------------------------------------------------------- local shard target */
static void
lop_run(struct sv_work *w)
{
	struct rv_lop *o = SPDK_CONTAINEROF(w, struct rv_lop, w);
	struct nvx_pool *p = sv_pool();

	/* Here, on the pool worker, in order with the fabric's I/O: a newer Nexus holds the shard. */
	if (o->op != 2 && !nvx_pr_slot_allows(o->m->pr, o->m->pr_key)) {
		w->rc = -ESTALE;
		return;
	}
	switch (o->op) {
	case 0:
		w->rc = nvx_vol_read(p, o->m->vol_id, o->lba, o->n, o->buf);
		break;
	case 1:
		w->rc = nvx_vol_write(p, o->m->vol_id, o->lba, o->n, o->buf, o->flags);
		break;
	default:
		w->rc = nvx_vol_flush(p);
	}
}

static void
lop_done(struct sv_work *w)
{
	struct rv_lop *o = SPDK_CONTAINEROF(w, struct rv_lop, w);

	__atomic_store_n(&o->fin, 1, __ATOMIC_RELEASE);
}

static int
l_start(struct rv_member *m, int op, uint64_t lba, uint32_t n, const void *buf, unsigned flags, uint64_t *tag)
{
	/*
	 * Every slot busy: wait for one (other ULTs' l_wait free them). Failing with -EBUSY
	 * would read as a member failure and eject a healthy local shard.
	 */
	for (uint32_t k = 0;; k++) {
		uint32_t i = (m->lnext + k) % RV_LOCAL_OPS;
		struct rv_lop *o = &m->lop[i];

		if (k && k % RV_LOCAL_OPS == 0) {
			nvx_remote_poll_all();
			ABT_thread_yield();
		}
		if (o->used) {
			continue;
		}
		m->lnext = (i + 1) % RV_LOCAL_OPS;
		if (op != 2 && lba + n > m->shard_blocks) {
			return -EINVAL;
		}
		o->used = true;
		o->m = m;
		o->op = op;
		o->lba = lba;
		o->n = n;
		o->buf = (void *)buf;
		o->flags = flags;
		o->gen++;
		o->fin = 0;
		*tag = (uint64_t)o->gen << 32 | i;
		sv_call(&o->w, lop_run, lop_done, NULL);
		return 0;
	}
}

static int
l_wait(void *ctx, uint64_t tag)
{
	struct rv_member *m = ctx;
	uint32_t i = (uint32_t)tag;
	struct rv_lop *o;

	if (i >= RV_LOCAL_OPS || !m->lop[i].used || m->lop[i].gen != (uint32_t)(tag >> 32)) {
		return -EINVAL;
	}
	o = &m->lop[i];
	while (!__atomic_load_n(&o->fin, __ATOMIC_ACQUIRE)) {
		/* Keep remote transfers moving while the local shard works. */
		nvx_remote_poll_all();
		ABT_thread_yield();
	}
	o->used = false;
	return o->w.rc;
}

static int
l_start_write(void *ctx, uint64_t lba, uint32_t n, const void *buf, unsigned flags, uint64_t *tag)
{
	return l_start(ctx, 1, lba, n, buf, flags, tag);
}

static int
l_start_flush(void *ctx, uint64_t *tag)
{
	return l_start(ctx, 2, 0, 0, NULL, 0, tag);
}

static int
l_read(void *ctx, uint64_t lba, uint32_t n, void *buf)
{
	uint64_t tag;
	int rc = l_start(ctx, 0, lba, n, buf, 0, &tag);

	return rc ? rc : l_wait(ctx, tag);
}

static int
l_write(void *ctx, uint64_t lba, uint32_t n, const void *buf, unsigned flags)
{
	uint64_t tag;
	int rc = l_start(ctx, 1, lba, n, buf, flags, &tag);

	return rc ? rc : l_wait(ctx, tag);
}

static int
l_flush(void *ctx)
{
	uint64_t tag;
	int rc = l_start(ctx, 2, 0, 0, NULL, 0, &tag);

	return rc ? rc : l_wait(ctx, tag);
}

/* The local shard's reservation is taken over its own export (loopback), like a remote one. */
static int
l_pr_acquire(void *ctx, uint64_t key)
{
	struct rv_member *m = ctx;

	return m->pr_remote ? nvx_remote_pr_acquire(m->pr_remote, key) : -ENOTSUP;
}

/* ---------------------------------------------------------------- Nexus thread */
static void
rv_done_msg(void *arg)
{
	struct rv_req *r = arg;

	r->done(r);
}

static void
rv_submit(struct rv_req *r, rv_fn run, rv_fn done, struct rv_vol *v, void *arg)
{
	r->run = run;
	r->done = done;
	r->v = v;
	r->arg = arg;
	r->rc = 0;
	r->thread = spdk_get_thread();
	pthread_mutex_lock(&X.mu);
	TAILQ_INSERT_TAIL(&X.q, r, link);
	pthread_cond_signal(&X.cv);
	pthread_mutex_unlock(&X.mu);
}

static bool
reachable(struct rv_member *m)
{
	return !m->remote || nvx_remote_connect(m->remote) == 0;
}

/*
 * A member in sync whose connection is lost (its node restarted, or switched to TLS). A
 * write would eject it; on an idle volume nothing would, and it would count as a good copy
 * out of reach. It cannot just be connected again: it may have lost writes it never
 * flushed. The ejection marks those, so it catches up by a short rebuild. The last member
 * in sync stays.
 */
static void
rv_eject_lost(struct rv_vol *v)
{
	struct nvx_nexus_member_info mi[NVX_NEXUS_MAX_MEMBERS];
	bool lost[RV_MAX_MEMBERS] = {}, any = false;

	if (v->frozen) {
		return;   /* a snapshot barrier: at the next pass */
	}
	for (uint32_t j = 0; j < v->nmem; j++) {
		lost[j] = v->mem[j].remote && !nvx_remote_connected(v->mem[j].remote);
		any |= lost[j];
	}
	for (uint32_t pg = 0; any && pg < v->pg_count; pg++) {
		int c = nvx_nexus_get_members(v->nexus, pg, mi, NVX_NEXUS_MAX_MEMBERS);

		for (int k = 0; k < c; k++) {
			if (mi[k].state != NVX_NEXUS_IN_SYNC) {
				continue;
			}
			for (uint32_t j = 0; j < v->nmem; j++) {
				if (lost[j] && v->mem[j].id == mi[k].id &&
				    nvx_nexus_eject_member(v->nexus, pg, mi[k].id) == 0) {
					SPDK_NOTICELOG("nvx_rvol %s: member %u of PG %u is out of reach\n",
						       v->name, mi[k].id, pg);
				}
			}
		}
	}
}

/* Lost remote members come back: connect again, and rejoin the PGs where they are OUT. */
static void
rv_reconnect(struct rv_vol *v)
{
	struct nvx_nexus_member_info mi[NVX_NEXUS_MAX_MEMBERS];
	bool tried[RV_MAX_MEMBERS] = {}, ok[RV_MAX_MEMBERS] = {};

	if (nvx_nexus_is_fenced(v->nexus)) {
		return;
	}
	rv_eject_lost(v);
	for (uint32_t pg = 0; pg < v->pg_count; pg++) {
		int c = nvx_nexus_get_members(v->nexus, pg, mi, NVX_NEXUS_MAX_MEMBERS);

		for (int k = 0; k < c; k++) {
			uint32_t j;

			if (mi[k].state != NVX_NEXUS_OUT) {
				continue;
			}
			for (j = 0; j < v->nmem && v->mem[j].id != mi[k].id; j++) {
			}
			if (j == v->nmem) {
				continue;
			}
			if (!tried[j]) {
				tried[j] = true;
				ok[j] = reachable(&v->mem[j]);
			}
			if (ok[j] && nvx_nexus_rejoin(v->nexus, pg, mi[k].id) == 0) {
				SPDK_NOTICELOG("nvx_rvol %s: member %u rejoins PG %u (%" PRIu64 " grains to copy)\n",
					       v->name, mi[k].id, pg, mi[k].degraded_grains);
				__atomic_store_n(&X.rebuild_pending, true, __ATOMIC_RELEASE);
			}
		}
	}
}

/* Some member of some PG is waiting to be rebuilt. */
static bool
rv_needs_rebuild(struct rv_vol *v)
{
	struct nvx_nexus_member_info mi[NVX_NEXUS_MAX_MEMBERS];

	if (nvx_nexus_is_fenced(v->nexus)) {
		return false;
	}
	for (uint32_t pg = 0; pg < v->pg_count; pg++) {
		int c = nvx_nexus_get_members(v->nexus, pg, mi, NVX_NEXUS_MAX_MEMBERS);

		for (int k = 0; k < c; k++) {
			if (mi[k].state == NVX_NEXUS_REBUILDING) {
				return true;
			}
		}
	}
	return false;
}

static void rv_pause(uint32_t ms);
static void rv_ult_done(void);

/* The QoS bucket key of a member: its node's NVMe/TCP address (or "local"). */
static void
rv_rb_target(struct rv_vol *v, uint32_t id, char *key, size_t len)
{
	const char *a = NULL, *b = NULL;

	snprintf(key, len, "local");
	for (uint32_t j = 0; j < v->nmem; j++) {
		if (v->mem[j].id != id || !v->mem[j].trid) {
			continue;
		}
		a = strstr(v->mem[j].trid, "traddr:");
		b = strstr(v->mem[j].trid, "trsvcid:");
		if (a && b) {
			snprintf(key, len, "%.*s:%.*s", (int)strcspn(a + 7, " "), a + 7, (int)strcspn(b + 8, " "), b + 8);
		} else {
			snprintf(key, len, "%s", v->mem[j].trid);
		}
		return;
	}
}

static struct rv_rbq *
rv_rbq_get(const char *key)
{
	struct rv_rbq *free_q = NULL;

	for (uint32_t i = 0; i < RV_RBQ_MAX; i++) {
		if (!strcmp(X.rbq[i].key, key)) {
			return &X.rbq[i];
		}
		if (!free_q && !X.rbq[i].key[0]) {
			free_q = &X.rbq[i];
		}
	}
	if (!free_q) {
		/* Full: reuse the bucket that went idle first. */
		free_q = &X.rbq[0];
		for (uint32_t i = 1; i < RV_RBQ_MAX; i++) {
			if (X.rbq[i].next_ns < free_q->next_ns) {
				free_q = &X.rbq[i];
			}
		}
	}
	snprintf(free_q->key, sizeof(free_q->key), "%s", key);
	free_q->next_ns = 0;
	return free_q;
}

/* Charge bytes written to a target node's bucket and wait while it is over the cap. */
static void
rv_rbq_charge(const char *key, uint64_t bytes, uint32_t mbps)
{
	struct rv_rbq *q;
	uint64_t now, cost;

	if (!mbps || !bytes) {
		return;
	}
	q = rv_rbq_get(key);
	now = now_ns();
	cost = bytes * 1000ull / mbps;          /* ns at mbps MB/s */
	/* An idle bucket starts at now (no saved-up burst beyond one step). */
	q->next_ns = (q->next_ns > now ? q->next_ns : now) + cost;
	while (q->next_ns > now_ns() + 1000000ull) {
		uint64_t ms = (q->next_ns - now_ns()) / 1000000ull;

		rv_pause((uint32_t)(ms > 50 ? 50 : ms ? ms : 1));
	}
}

static uint32_t
rv_rb_parallel(void)
{
	uint32_t p = 0;
	struct rv_vol *v;

	TAILQ_FOREACH(v, &X.nx_vols, nx_link) {
		if (v->rebuild_parallel > p) {
			p = v->rebuild_parallel;
		}
	}
	return p ? p : RV_REBUILD_PARALLEL;
}

static struct rv_rb *
rv_rb_find(const struct rv_vol *v, uint32_t pg, uint32_t id)
{
	for (uint32_t i = 0; i < RV_RB_MAX; i++) {
		if (X.rb[i].v == v && X.rb[i].pg == pg && X.rb[i].id == id) {
			return &X.rb[i];
		}
	}
	return NULL;
}

/* Track every rebuilding member as a task; drop tasks whose member stopped rebuilding.
 * True while some task is left. Called with X.vlock held. */
static bool
rv_rb_scan(void)
{
	struct nvx_nexus_member_info mi[NVX_NEXUS_MAX_MEMBERS];
	struct rv_vol *v;
	bool any = false;

	for (uint32_t i = 0; i < RV_RB_MAX; i++) {
		struct rv_rb *t = &X.rb[i];

		if (t->v && !t->running) {
			struct nvx_nexus_member_info m[NVX_NEXUS_MAX_MEMBERS];
			int c = t->v->rb_dead || nvx_nexus_is_fenced(t->v->nexus) ? 0 :
				nvx_nexus_get_members(t->v->nexus, t->pg, m, NVX_NEXUS_MAX_MEMBERS);
			bool live = false;

			for (int k = 0; k < c; k++) {
				live |= m[k].id == t->id && m[k].state == NVX_NEXUS_REBUILDING;
			}
			if (!live) {
				t->v->rb_refs--;
				memset(t, 0, sizeof(*t));
			}
		}
	}
	TAILQ_FOREACH(v, &X.nx_vols, nx_link) {
		if (v->rb_dead || nvx_nexus_is_fenced(v->nexus)) {
			continue;
		}
		for (uint32_t pg = 0; pg < v->pg_count; pg++) {
			int c = nvx_nexus_get_members(v->nexus, pg, mi, NVX_NEXUS_MAX_MEMBERS);

			for (int k = 0; k < c; k++) {
				struct rv_rb *t;

				if (mi[k].state != NVX_NEXUS_REBUILDING || rv_rb_find(v, pg, mi[k].id)) {
					continue;
				}
				if (!(t = rv_rb_find(NULL, 0, 0))) {
					break;  /* table full: the rest waits for a free slot */
				}
				memset(t, 0, sizeof(*t));
				t->v = v;
				t->pg = pg;
				t->id = mi[k].id;
				t->total = t->left = mi[k].degraded_grains;
				t->start_ms = t->rate_ms = now_ms();
				rv_rb_target(v, t->id, t->target, sizeof(t->target));
				v->rb_refs++;
			}
		}
	}
	for (uint32_t i = 0; i < RV_RB_MAX; i++) {
		any |= X.rb[i].v != NULL;
	}
	return any;
}

/* One rebuild task: copy steps until the member is in sync, fails, or must stop. */
static void
rv_rb_worker(void *arg)
{
	struct rv_rb *t = arg;
	struct rv_vol *v = t->v;
	int rc = 0;

	for (;;) {
		uint64_t left = 0, written = 0, now;

		if (__atomic_load_n(&X.stop, __ATOMIC_ACQUIRE) || v->rb_dead || nvx_nexus_is_fenced(v->nexus)) {
			break;
		}
		rc = nvx_nexus_rebuild_ex(v->nexus, t->pg, t->id, RV_REBUILD_STEP, &left, &written);
		t->left = left;
		if (left > t->total) {
			t->total = left;        /* "all degraded" was expanded into bits */
		}
		t->written += written;
		t->rate_bytes += written;
		now = now_ms();
		if (now - t->rate_ms >= 1000) {
			t->bps = t->rate_bytes * 1000ull / (now - t->rate_ms);
			t->rate_ms = now;
			t->rate_bytes = 0;
		}
		if (rc) {
			SPDK_ERRLOG("nvx_rvol %s: rebuild of member %u in PG %u: %s\n", v->name, t->id, t->pg,
				    spdk_strerror(-rc));
			t->retry_ms = now_ms() + RV_RB_RETRY_MS;
			break;
		}
		if (left == 0) {
			SPDK_NOTICELOG("nvx_rvol %s: member %u back in sync in PG %u (%" PRIu64 " MiB copied in %"
				       PRIu64 " ms)\n", v->name, t->id, t->pg, t->written >> 20, now_ms() - t->start_ms);
			break;
		}
		rv_rbq_charge(t->target, written, v->rebuild_qos_mbps);
		ABT_thread_yield();
	}
	t->running = false;
	X.rb_running--;
	rv_ult_done();
}

static bool
rv_is_write(const struct rv_req *r)
{
	return r->run == rv_io_run && ((struct spdk_bdev_io *)r->arg)->type == SPDK_BDEV_IO_TYPE_WRITE;
}

/*
 * Group commit: the consecutive client writes at the head of the queue (one volume) go
 * through one nvx_nexus_write_batch: one durable intent update, and every write in flight
 * to every member at once instead of one write after the other. Runs as a ULT.
 */
struct rv_wbatch {
	struct rv_vol *v;
	uint32_t count;
	struct rv_req *rq[RV_BATCH_MAX];
	struct nvx_nexus_wreq w[RV_BATCH_MAX];
	void *bounce[RV_BATCH_MAX];
};

static void
rv_qos_wait(struct rv_vol *v, uint64_t ops, uint64_t bytes)
{
	uint64_t wait_ns = 0, start = now_ns();
	bool throttled = false;

	while (!nvx_qos_acquire(&v->qos, ops, bytes, now_ns(), &wait_ns)) {
		throttled = true;
		if (wait_ns < 20ull * 1000000ull) {
			nvx_remote_poll_all();
			ABT_thread_yield();
		} else {
			uint32_t ms = (uint32_t)((wait_ns + 999999ull) / 1000000ull);

			rv_pause(ms > 20 || ms == 0 ? 20 : ms);
		}
	}
	if (throttled) {
		nvx_qos_note_throttle(&v->qos, ops, bytes, now_ns() - start);
	}
}

static void
rv_wbatch_exec(struct rv_wbatch *b)
{
	uint32_t c = b->count;
	uint64_t bytes = 0;
	int rc;

	for (uint32_t i = 0; i < c; i++) {
		bytes += (uint64_t)((struct spdk_bdev_io *)b->rq[i]->arg)->u.bdev.num_blocks * NVX_BLOCK_SIZE;
	}
	rv_qos_wait(b->v, c, bytes);
	for (uint32_t i = 0; i < c; i++) {
		struct rv_req *r = b->rq[i];
		struct spdk_bdev_io *io = r->arg;
		uint32_t n = (uint32_t)io->u.bdev.num_blocks;
		size_t len = (size_t)n * NVX_BLOCK_SIZE;
		struct iovec *iov = io->u.bdev.iovs;
		bool direct = io->u.bdev.iovcnt == 1 && iov[0].iov_len >= len;

		b->bounce[i] = direct ? NULL : malloc(len);
		if (!direct && b->bounce[i]) {
			spdk_copy_iovs_to_buf(b->bounce[i], len, iov, io->u.bdev.iovcnt);
		}
		b->w[i] = (struct nvx_nexus_wreq){ .lba = io->u.bdev.offset_blocks, .nblocks = n,
						  .buf = direct ? iov[0].iov_base : b->bounce[i] };
		r->rc = (!direct && !b->bounce[i]) ? -ENOMEM : 0;
		if (r->rc) {
			b->w[i].nblocks = 0;       /* skipped by the batch */
		}
	}
	rc = nvx_nexus_write_batch(b->v->nexus, b->w, c);
	for (uint32_t i = 0; i < c; i++) {
		struct rv_req *r = b->rq[i];

		if (!r->rc) {
			r->rc = rc ? rc : b->w[i].rc;
		}
		free(b->bounce[i]);
		spdk_thread_send_msg(r->thread, rv_done_msg, r);
	}
}

static void
rv_ult_done(void)
{
	(void)__atomic_sub_fetch(&X.active, 1, __ATOMIC_SEQ_CST);
}

static int
rv_ult_spawn(void (*fn)(void *), void *arg)
{
	int rc = ABT_thread_create(X.pool, fn, arg, X.attr, NULL);

	if (rc == 0) {
		(void)__atomic_add_fetch(&X.active, 1, __ATOMIC_SEQ_CST);
	}
	return rc;
}

static void
rv_req_exec(struct rv_req *r)
{
	r->run(r);
	if (r->done) {
		spdk_thread_send_msg(r->thread, rv_done_msg, r);
	}
}

static void
rv_req_ult(void *arg)
{
	rv_req_exec(arg);
	rv_ult_done();
}

static void
rv_wbatch_ult(void *arg)
{
	struct rv_wbatch *b = arg;

	/* Snapshot barrier: new client writes wait here until the barrier lifts. */
	while (b->v->frozen) {
		ABT_thread_yield();
	}
	__atomic_add_fetch(&b->v->writes_active, 1, __ATOMIC_SEQ_CST);
	rv_wbatch_exec(b);
	__atomic_sub_fetch(&b->v->writes_active, 1, __ATOMIC_SEQ_CST);
	free(b);
	rv_ult_done();
}

/* Peel consecutive writes of one volume into a batch ULT; every other request is a ULT. */
static void
rv_dispatch(struct rv_req_list *batch)
{
	struct rv_req *r;

	while ((r = TAILQ_FIRST(batch)) != NULL) {
		if (rv_is_write(r)) {
			struct rv_vol *v = r->v;
			struct rv_wbatch *b = calloc(1, sizeof(*b));
			struct rv_req *rr;
			uint32_t c = 0;
			int rc;

			if (!b) {
				TAILQ_REMOVE(batch, r, link);
				r->rc = -ENOMEM;
				spdk_thread_send_msg(r->thread, rv_done_msg, r);
				continue;
			}
			while ((rr = TAILQ_FIRST(batch)) != NULL && c < RV_BATCH_MAX && rv_is_write(rr) &&
			       rr->v == v) {
				TAILQ_REMOVE(batch, rr, link);
				b->rq[c++] = rr;
			}
			b->v = v;
			b->count = c;
			rc = rv_ult_spawn(rv_wbatch_ult, b);
			if (rc) {
				SPDK_ERRLOG("nvx_rvol %s: write ULT create failed: %s\n", v->name,
					    spdk_strerror(-rc));
				rv_wbatch_exec(b);
				free(b);
			}
		} else {
			int rc;

			TAILQ_REMOVE(batch, r, link);
			rc = rv_ult_spawn(rv_req_ult, r);
			if (rc) {
				SPDK_ERRLOG("nvx_rvol: request ULT create failed: %s\n", spdk_strerror(-rc));
				rv_req_exec(r);
			}
		}
	}
}

/* A member disk was replaced: rebuild the full local members on the new device. */
static void
rv_rejoin_replaced(struct rv_vol *v)
{
	if (nvx_nexus_is_fenced(v->nexus)) {
		return;
	}
	for (uint32_t pg = 0; pg < v->pg_count; pg++) {
		for (uint32_t j = 0; j < v->nmem; j++) {
			if (v->mem[j].remote || !v->mem[j].shard) {
				continue;
			}
			if (nvx_nexus_rejoin_full(v->nexus, pg, v->mem[j].id) == 0) {
				SPDK_NOTICELOG("nvx_rvol %s: local member %u rejoins PG %u after disk replacement\n",
					       v->name, v->mem[j].id, pg);
				__atomic_store_n(&X.rebuild_pending, true, __ATOMIC_RELEASE);
			}
		}
	}
}

static void
rv_tick_ult(void *arg)
{
	struct rv_vol *v;
	uint64_t now = now_ms();
	uint64_t epoch = sv_pool_replace_epoch();
	bool replaced = epoch != X.replace_epoch;

	(void)arg;
	ABT_mutex_lock(X.vlock);
	X.replace_epoch = epoch;
	TAILQ_FOREACH(v, &X.nx_vols, nx_link) {
		int rc;

		if (v->frozen && now >= v->freeze_deadline) {
			v->frozen = false;
			SPDK_WARNLOG("nvx_rvol %s: snapshot barrier timed out, writes resume\n", v->name);
		}
		rc = nvx_nexus_tick(v->nexus, now);
		if (rc) {
			SPDK_ERRLOG("nvx_rvol %s: tick: %s\n", v->name, spdk_strerror(-rc));
		}
		if (replaced) {
			rv_rejoin_replaced(v);
		}
		/* A member left REBUILDING (a failed step, recovery at start): restart the copy. */
		if (rv_needs_rebuild(v)) {
			__atomic_store_n(&X.rebuild_pending, true, __ATOMIC_RELEASE);
		}
	}
	ABT_mutex_unlock(X.vlock);
	__atomic_store_n(&X.tick_busy, false, __ATOMIC_RELEASE);
	rv_ult_done();
}

static void
rv_conn_ult(void *arg)
{
	struct rv_vol *v;

	(void)arg;
	ABT_mutex_lock(X.vlock);
	TAILQ_FOREACH(v, &X.nx_vols, nx_link) {
		rv_reconnect(v);
	}
	ABT_mutex_unlock(X.vlock);
	__atomic_store_n(&X.conn_busy, false, __ATOMIC_RELEASE);
	rv_ult_done();
}

/* Rebuild coordinator: keeps up to rebuild_parallel tasks running until none is left. */
static void
rv_rebuild_ult(void *arg)
{
	(void)arg;
	for (;;) {
		bool any;
		uint32_t par;

		ABT_mutex_lock(X.vlock);
		any = rv_rb_scan();
		par = rv_rb_parallel();
		for (uint32_t i = 0; i < RV_RB_MAX && X.rb_running < par; i++) {
			struct rv_rb *t = &X.rb[i];

			if (!t->v || t->running || now_ms() < t->retry_ms || __atomic_load_n(&X.stop, __ATOMIC_ACQUIRE)) {
				continue;
			}
			t->running = true;
			X.rb_running++;
			if (rv_ult_spawn(rv_rb_worker, t)) {
				t->running = false;
				X.rb_running--;
				break;
			}
		}
		ABT_mutex_unlock(X.vlock);
		if ((!any && X.rb_running == 0) ||
		    (__atomic_load_n(&X.stop, __ATOMIC_ACQUIRE) && X.rb_running == 0)) {
			break;
		}
		rv_pause(10);
	}
	ABT_mutex_lock(X.vlock);
	(void)rv_rb_scan();     /* release tasks whose member is done */
	ABT_mutex_unlock(X.vlock);
	__atomic_store_n(&X.rebuild_busy, false, __ATOMIC_RELEASE);
	rv_ult_done();
}

static void *
rv_thread(void *arg)
{
	ABT_xstream xs;
	uint64_t last_tick = 0, last_conn = now_ms();

	(void)arg;
	pthread_setname_np(pthread_self(), "nvx_nexus");
	sv_leave_reactor_cores();
	if (ABT_init(0, NULL) != ABT_SUCCESS) {
		SPDK_ERRLOG("nvx_rvol: Argobots initialization failed\n");
		return NULL;
	}
	ABT_xstream_self(&xs);
	ABT_xstream_get_main_pools(xs, 1, &X.pool);
	ABT_mutex_create(&X.vlock);
	if (ABT_thread_attr_create(&X.attr) != ABT_SUCCESS ||
	    ABT_thread_attr_set_stacksize(X.attr, RV_ULT_STACK) != ABT_SUCCESS) {
		SPDK_ERRLOG("nvx_rvol: Argobots thread attributes failed\n");
		return NULL;
	}
	nvx_remote_set_yield(rv_sched_yield, NULL);
	for (;;) {
		struct rv_req_list batch = TAILQ_HEAD_INITIALIZER(batch);
		struct rv_req *r;
		bool stop;
		uint64_t now;

		pthread_mutex_lock(&X.mu);
		if (TAILQ_EMPTY(&X.q) && !X.stop &&
		    __atomic_load_n(&X.active, __ATOMIC_ACQUIRE) == 0) {
			struct timespec ts;

			clock_gettime(CLOCK_REALTIME, &ts);
			ts.tv_nsec += RV_IDLE_WAIT_MS * 1000000L;
			if (ts.tv_nsec >= 1000000000L) {
				ts.tv_sec++;
				ts.tv_nsec -= 1000000000L;
			}
			pthread_cond_timedwait(&X.cv, &X.mu, &ts);
		}
		stop = X.stop;
		TAILQ_CONCAT(&batch, &X.q, link);
		pthread_mutex_unlock(&X.mu);

		if ((r = TAILQ_FIRST(&batch)) != NULL) {
			rv_dispatch(&batch);
		}
		nvx_remote_poll_all();
		now = now_ms();
		if (!stop) {
			if (now - last_tick >= RV_TICK_MS &&
			    !__atomic_load_n(&X.tick_busy, __ATOMIC_ACQUIRE)) {
				__atomic_store_n(&X.tick_busy, true, __ATOMIC_RELEASE);
				if (rv_ult_spawn(rv_tick_ult, NULL)) {
					__atomic_store_n(&X.tick_busy, false, __ATOMIC_RELEASE);
				} else {
					last_tick = now;
				}
			}
			if (now - last_conn >= RV_RECONNECT_MS &&
			    !__atomic_load_n(&X.conn_busy, __ATOMIC_ACQUIRE)) {
				__atomic_store_n(&X.conn_busy, true, __ATOMIC_RELEASE);
				if (rv_ult_spawn(rv_conn_ult, NULL)) {
					__atomic_store_n(&X.conn_busy, false, __ATOMIC_RELEASE);
				} else {
					last_conn = now;
				}
			}
			if (!__atomic_load_n(&X.rebuild_busy, __ATOMIC_ACQUIRE) &&
			    __atomic_exchange_n(&X.rebuild_pending, false, __ATOMIC_ACQ_REL)) {
				__atomic_store_n(&X.rebuild_busy, true, __ATOMIC_RELEASE);
				if (rv_ult_spawn(rv_rebuild_ult, NULL)) {
					__atomic_store_n(&X.rebuild_busy, false, __ATOMIC_RELEASE);
					__atomic_store_n(&X.rebuild_pending, true, __ATOMIC_RELEASE);
				}
			}
		}
		if (stop && __atomic_load_n(&X.active, __ATOMIC_ACQUIRE) == 0) {
			bool done;

			pthread_mutex_lock(&X.mu);
			done = TAILQ_EMPTY(&X.q);
			pthread_mutex_unlock(&X.mu);
			if (done) {
				break;
			}
		}
		if (__atomic_load_n(&X.active, __ATOMIC_ACQUIRE) > 0) {
			ABT_thread_yield();
		}
	}
	nvx_remote_set_yield(NULL, NULL);
	ABT_thread_attr_free(&X.attr);
	ABT_mutex_free(&X.vlock);
	ABT_finalize();
	return NULL;
}

/* ---------------------------------------------------------------- I/O */
static int
rv_ctx_size(void)
{
	return sizeof(struct rv_req);
}

static int
rv_io_rw(struct rv_vol *v, struct spdk_bdev_io *io)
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
	}
	if (!direct) {
		free(buf);
	}
	return rc;
}

static void
rv_io_run(struct rv_req *r)
{
	struct spdk_bdev_io *io = r->arg;

	switch (io->type) {
	case SPDK_BDEV_IO_TYPE_WRITE:
		r->rc = rv_io_rw(r->v, io);
		break;
	case SPDK_BDEV_IO_TYPE_READ:
		rv_qos_wait(r->v, 1, (uint64_t)io->u.bdev.num_blocks * NVX_BLOCK_SIZE);
		r->rc = rv_io_rw(r->v, io);
		break;
	case SPDK_BDEV_IO_TYPE_FLUSH:
		r->rc = nvx_nexus_flush(r->v->nexus);
		break;
	default:
		r->rc = -ENOTSUP;
	}
}

static void
rv_lat_record(struct rv_vol *v, struct spdk_bdev_io *io, uint64_t start_ns, int rc)
{
	int op = io->type == SPDK_BDEV_IO_TYPE_READ ? RV_LAT_READ :
		 io->type == SPDK_BDEV_IO_TYPE_WRITE ? RV_LAT_WRITE : RV_LAT_FLUSH;
	struct rv_lat *l = &v->lat[op];
	uint64_t now = now_ns(), us = now > start_ns ? (now - start_ns) / 1000 : 0;
	uint32_t b = 0;

	if (rc) {
		__atomic_fetch_add(&l->errors, 1, __ATOMIC_RELAXED);
		return;
	}
	while (b < RV_LAT_BUCKETS - 1 && us > rv_lat_bounds_us[b]) {
		b++;
	}
	__atomic_fetch_add(&l->counts[b], 1, __ATOMIC_RELAXED);
	__atomic_fetch_add(&l->sum_us, us, __ATOMIC_RELAXED);
	__atomic_fetch_add(&l->count, 1, __ATOMIC_RELAXED);
	if (op != RV_LAT_FLUSH) {
		__atomic_fetch_add(&l->bytes, io->u.bdev.num_blocks * io->bdev->blocklen, __ATOMIC_RELAXED);
	}
}

static void
rv_io_done(struct rv_req *r)
{
	struct spdk_bdev_io *io = r->arg;

	if (r->rc != -ENOMEM) {
		rv_lat_record(r->v, io, r->start_ns, r->rc);
	}
	if (r->rc == -ENOMEM) {
		spdk_bdev_io_complete(io, SPDK_BDEV_IO_STATUS_NOMEM);
		return;
	}
	if (r->rc) {
		SPDK_ERRLOG("nvx_rvol %s: I/O type %d at %" PRIu64 " failed: %s\n", io->bdev->name, io->type,
			    io->u.bdev.offset_blocks, spdk_strerror(-r->rc));
	}
	spdk_bdev_io_complete(io, r->rc ? SPDK_BDEV_IO_STATUS_FAILED : SPDK_BDEV_IO_STATUS_SUCCESS);
}

static void
rv_read_buf_ready(struct spdk_io_channel *ch, struct spdk_bdev_io *io, bool success)
{
	(void)ch;
	if (!success) {
		spdk_bdev_io_complete(io, SPDK_BDEV_IO_STATUS_FAILED);
		return;
	}
	rv_submit((struct rv_req *)io->driver_ctx, rv_io_run, rv_io_done, io->bdev->ctxt, io);
}

static void
rv_submit_request(struct spdk_io_channel *ch, struct spdk_bdev_io *io)
{
	(void)ch;
	((struct rv_req *)io->driver_ctx)->start_ns = now_ns();
	switch (io->type) {
	case SPDK_BDEV_IO_TYPE_READ:
		spdk_bdev_io_get_buf(io, rv_read_buf_ready, io->u.bdev.num_blocks * io->bdev->blocklen);
		return;
	case SPDK_BDEV_IO_TYPE_WRITE:
	case SPDK_BDEV_IO_TYPE_FLUSH:
		rv_submit((struct rv_req *)io->driver_ctx, rv_io_run, rv_io_done, io->bdev->ctxt, io);
		return;
	case SPDK_BDEV_IO_TYPE_RESET:
		spdk_bdev_io_complete(io, SPDK_BDEV_IO_STATUS_SUCCESS);
		return;
	default:
		spdk_bdev_io_complete(io, SPDK_BDEV_IO_STATUS_FAILED);
	}
}

static bool
rv_io_type_supported(void *ctx, enum spdk_bdev_io_type t)
{
	(void)ctx;
	return t == SPDK_BDEV_IO_TYPE_READ || t == SPDK_BDEV_IO_TYPE_WRITE || t == SPDK_BDEV_IO_TYPE_FLUSH ||
	       t == SPDK_BDEV_IO_TYPE_RESET;
}

static struct spdk_io_channel *
rv_get_io_channel(void *ctx)
{
	(void)ctx;
	return spdk_get_io_channel(&X);
}

static int
rv_ch_create(void *io_device, void *ctx)
{
	(void)io_device;
	(void)ctx;
	return 0;
}

static void
rv_ch_destroy(void *io_device, void *ctx)
{
	(void)io_device;
	(void)ctx;
}

/* ---------------------------------------------------------------- lifecycle */
static void
rv_secure_zero(void *p, size_t n)
{
	volatile uint8_t *v = p;

	while (n--) {
		*v++ = 0;
	}
}

static void
rv_free(struct rv_vol *v)
{
	for (uint32_t i = 0; i < v->nmem; i++) {
		if (v->mem[i].claimed) {
			sv_shard_put(v->mem[i].vol_id);
		}
		free(v->mem[i].shard);
		free(v->mem[i].trid);
		free(v->mem[i].pr_trid);
	}
	free(v->committed);
	free(v->in_sync);
	free(v->pg_members);
	free(v->commit_sock);
	free(v->key_id);
	rv_secure_zero(v->dek, sizeof(v->dek));
	free(v->name);
	free(v);
}

/* Nexus thread: release the engine and the connections. */
static void
rv_teardown(struct rv_vol *v)
{
	if (v->nexus) {
		if (!nvx_nexus_is_fenced(v->nexus)) {
			(void)nvx_nexus_flush(v->nexus);
		}
		nvx_nexus_destroy(v->nexus);
		v->nexus = NULL;
	}
	for (uint32_t i = 0; i < v->nmem; i++) {
		nvx_remote_destroy(v->mem[i].remote);
		v->mem[i].remote = NULL;
		nvx_remote_destroy(v->mem[i].pr_remote);
		v->mem[i].pr_remote = NULL;
	}
}

/* Yield to other ULTs for about ms milliseconds. */
static void
rv_pause(uint32_t ms)
{
	uint64_t end = now_ms() + ms;

	while (now_ms() < end) {
		nvx_remote_poll_all();
		ABT_thread_yield();
	}
}

/*
 * One request/reply exchange with the agent. 0 and the reply line in buf, or -errno for
 * a transport failure (worth retrying). The socket is non-blocking: waits yield.
 */
static int
rv_agent_call(const char *path, const char *msg, char *buf, size_t cap, uint64_t end)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	size_t len = strlen(msg), off = 0, got = 0;
	int fd, rc = 0;

	if (strlen(path) >= sizeof(a.sun_path)) {
		return -ENAMETOOLONG;
	}
	memcpy(a.sun_path, path, strlen(path) + 1);
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		return -errno;
	}
	if (connect(fd, (struct sockaddr *)&a, sizeof(a)) && errno != EINPROGRESS && errno != EAGAIN) {
		rc = -errno;
		goto out;
	}
	while (off < len) {
		ssize_t n = send(fd, msg + off, len - off, MSG_NOSIGNAL);

		if (n > 0) {
			off += (size_t)n;
		} else if (n < 0 && errno != EAGAIN && errno != EINTR && errno != ENOTCONN) {
			rc = -errno;
			goto out;
		} else if (now_ms() >= end) {
			rc = -ETIMEDOUT;
			goto out;
		} else {
			ABT_thread_yield();
		}
	}
	for (;;) {
		ssize_t n = recv(fd, buf + got, cap - 1 - got, 0);

		if (n > 0) {
			got += (size_t)n;
			buf[got] = '\0';
			if (memchr(buf, '\n', got)) {
				break;
			}
			if (got == cap - 1) {
				rc = -EMSGSIZE;
				goto out;
			}
		} else if (n == 0) {
			rc = -ECONNRESET;
			goto out;
		} else if (errno != EAGAIN && errno != EINTR) {
			rc = -errno;
			goto out;
		} else if (now_ms() >= end) {
			rc = -ETIMEDOUT;
			goto out;
		} else {
			nvx_remote_poll_all();
			ABT_thread_yield();
		}
	}
out:
	close(fd);
	return rc;
}

/*
 * The etcd commit through the agent: 0 when etcd recorded the set, nonzero (fence) when
 * it was refused or the agent did not answer in time.
 */
static int
rv_commit_agent(struct rv_vol *v, uint32_t pg, const uint32_t *ids, uint32_t count)
{
	char msg[512], reply[512], u[SPDK_UUID_STRING_LEN];
	uint64_t end = now_ms() + RV_COMMIT_TIMEOUT_MS;
	size_t o;
	int rc;

	spdk_uuid_fmt_lower(u, sizeof(u), (const struct spdk_uuid *)v->uuid);
	o = (size_t)snprintf(msg, sizeof(msg), "{\"op\":\"commit\",\"uuid\":\"%s\",\"generation\":%" PRIu64
			     ",\"pg\":%u,\"in_sync\":[", u, v->generation, pg);
	for (uint32_t i = 0; i < count; i++) {
		o += (size_t)snprintf(msg + o, sizeof(msg) - o, "%s%u", i ? "," : "", ids[i]);
	}
	snprintf(msg + o, sizeof(msg) - o, "]}\n");
	for (;;) {
		rc = rv_agent_call(v->commit_sock, msg, reply, sizeof(reply), end);
		if (rc == 0) {
			break;
		}
		if (now_ms() >= end) {
			SPDK_ERRLOG("nvx_rvol %s: agent at %s unreachable for %u ms (%s): fencing\n", v->name,
				    v->commit_sock, RV_COMMIT_TIMEOUT_MS, spdk_strerror(-rc));
			return -ETIMEDOUT;
		}
		rv_pause(200);
	}
	if (strstr(reply, "\"ok\":true")) {
		return 0;
	}
	reply[strcspn(reply, "\n")] = '\0';
	SPDK_ERRLOG("nvx_rvol %s: PG %u in-sync commit refused (generation %" PRIu64 "): %s\n", v->name, pg,
		    v->generation, reply);
	return strstr(reply, "\"stale\":true") ? -ESTALE : -EIO;
}

static int
rv_commit(void *ctx, uint32_t pg, const uint32_t *ids, uint32_t count)
{
	struct rv_vol *v = ctx;
	char s[64] = "";
	size_t o = 0;

	if (v->commit_sock) {
		int rc = rv_commit_agent(v, pg, ids, count);

		if (rc) {
			return rc;
		}
	}
	v->committed[pg].count = count;
	memcpy(v->committed[pg].ids, ids, count * sizeof(*ids));
	v->commits++;
	for (uint32_t i = 0; i < count && o < sizeof(s); i++) {
		o += (size_t)snprintf(s + o, sizeof(s) - o, "%s%u", i ? "," : "", ids[i]);
	}
	SPDK_NOTICELOG("nvx_rvol %s: PG %u in-sync set {%s}\n", v->name, pg, s);
	return 0;
}

static void
rv_create_run(struct rv_req *r)
{
	struct rv_vol *v = r->v;
	struct nvx_nexus_opts o = {
		.size_blocks = v->size_blocks,
		.commit_in_sync = rv_commit,
		.commit_ctx = v,
		.persist = true,
		.intent_chunk_grains = v->intent_chunk_grains,
		.yield = rv_sched_yield,
		.self = rv_sched_self,
		.pr_key = v->pr_key,
		.xts_key = v->encrypted ? v->dek : NULL,
	};
	/* One per distinct volume member: a striped volume spreads over up to RV_MAX_MEMBERS
	 * nodes, while each PG holds at most NVX_NEXUS_MAX_MEMBERS of them. */
	struct nvx_nexus_member m[RV_MAX_MEMBERS];
	const uint64_t need = NVX_NEXUS_META_BLOCKS + v->size_blocks;
	int rc;

	memcpy(o.volume_uuid, v->uuid, sizeof(v->uuid));
	memcpy(o.layout_uuid, v->layout_uuid, sizeof(v->layout_uuid));
	v->pg_count = nvx_nexus_pg_count(v->size_blocks * NVX_BLOCK_SIZE);
	if (v->pg_count_req) {
		/*
		 * The control plane's count wins: a striped volume keeps the count it was created
		 * with when it grows, so it may be below what the size alone would give.
		 */
		if (v->pg_count_req > NVX_NEXUS_MAX_PGS) {
			SPDK_ERRLOG("nvx_rvol %s: pg_count %u is above %u\n", v->name, v->pg_count_req,
				    NVX_NEXUS_MAX_PGS);
			r->rc = -EINVAL;
			return;
		}
		v->pg_count = v->pg_count_req;
	}
	o.pg_count = v->pg_count;
	if (v->in_sync && v->in_sync_n != v->pg_count) {
		SPDK_ERRLOG("nvx_rvol %s: in_sync has %u sets, the volume has %u PGs\n", v->name, v->in_sync_n,
			    v->pg_count);
		r->rc = -EINVAL;
		return;
	}
	/* Sized for the maximum: a grow may add PGs, and their commits land here. */
	if (!(v->committed = calloc(NVX_NEXUS_MAX_PGS, sizeof(*v->committed)))) {
		r->rc = -ENOMEM;
		return;
	}
	if (v->nmem > RV_MAX_MEMBERS) {
		r->rc = -EINVAL;
		goto fail;
	}
	for (uint32_t i = 0; i < v->nmem; i++) {
		struct rv_member *mm = &v->mem[i];

		if (mm->trid) {
			struct nvx_remote_opts ro = { .trid = mm->trid, .io_timeout_ms = v->io_timeout_ms,
						      .no_digest = v->no_digest };

			rc = nvx_remote_create(&mm->remote, &ro);
			if (!mm->remote) {
				r->rc = rc;
				goto fail;
			}
			if (rc) {
				SPDK_WARNLOG("nvx_rvol %s: member %u (%s) not reachable: %s\n", v->name, mm->id, mm->trid,
					     spdk_strerror(-rc));
			} else if (nvx_remote_blocks(mm->remote) < need) {
				SPDK_ERRLOG("nvx_rvol %s: member %u has %" PRIu64 " blocks, needs %" PRIu64 "\n", v->name,
					    mm->id, nvx_remote_blocks(mm->remote), need);
				r->rc = -ENOSPC;
				goto fail;
			}
			nvx_remote_target(mm->remote, &mm->t);
		} else {
			if (mm->shard_blocks < need) {
				SPDK_ERRLOG("nvx_rvol %s: shard %s has %" PRIu64 " blocks, needs %" PRIu64 "\n", v->name,
					    mm->shard, mm->shard_blocks, need);
				r->rc = -ENOSPC;
				goto fail;
			}
			mm->t = (struct nvx_nexus_target){
				.ctx = mm, .read = l_read, .write = l_write, .flush = l_flush,
				.start_write = l_start_write, .start_flush = l_start_flush, .wait = l_wait,
			};
			mm->pr_key = v->pr_key;
			if (v->pr_key && mm->pr_trid) {
				struct nvx_remote_opts ro = { .trid = mm->pr_trid, .io_timeout_ms = v->io_timeout_ms,
							      .no_digest = v->no_digest };

				rc = nvx_remote_create(&mm->pr_remote, &ro);
				if (!mm->pr_remote) {
					r->rc = rc;
					goto fail;
				}
				mm->t.pr_acquire = l_pr_acquire;
			} else if (v->pr_key) {
				SPDK_WARNLOG("nvx_rvol %s: local member %u has no pr_trid: its shard is not reserved\n",
					     v->name, mm->id);
			}
		}
		m[i] = (struct nvx_nexus_member){ .id = mm->id, .local = mm->shard != NULL, .target = mm->t };
	}
	rc = nvx_nexus_create(&v->nexus, &o);
	rv_secure_zero(v->dek, sizeof(v->dek));
	if (rc) {
		r->rc = rc;
		goto fail;
	}
	if (v->pg_members && v->pg_members_n != v->pg_count) {
		SPDK_ERRLOG("nvx_rvol %s: pg_members has %u sets, the volume has %u PGs\n", v->name,
			    v->pg_members_n, v->pg_count);
		r->rc = -EINVAL;
		goto fail;
	}
	for (uint32_t pg = 0; pg < v->pg_count; pg++) {
		struct nvx_nexus_member pm[NVX_NEXUS_MAX_MEMBERS];
		uint32_t pc = 0;

		if (v->pg_members) {
			struct nvx_nexus_pg_in_sync *set = &v->pg_members[pg];

			if (set->count == 0 || set->count > NVX_NEXUS_MAX_MEMBERS) {
				r->rc = -EINVAL;
				goto fail;
			}
			for (uint32_t k = 0; k < set->count; k++) {
				uint32_t j;

				for (j = 0; j < v->nmem && v->mem[j].id != set->ids[k]; j++) {
				}
				if (j == v->nmem) {
					r->rc = -EINVAL;
					goto fail;
				}
				pm[pc++] = m[j];
			}
		} else {
			if (v->nmem > NVX_NEXUS_MAX_MEMBERS) {
				r->rc = -EINVAL;
				goto fail;
			}
			memcpy(pm, m, v->nmem * sizeof(*pm));
			pc = v->nmem;
		}
		if ((rc = nvx_nexus_set_members(v->nexus, pg, pm, pc))) {
			r->rc = rc;
			goto fail;
		}
		if (v->in_sync) {
			v->committed[pg] = v->in_sync[pg];
		} else {
			v->committed[pg].count = pc;
			for (uint32_t i = 0; i < pc; i++) {
				v->committed[pg].ids[i] = pm[i].id;
			}
		}
	}
	(void)nvx_nexus_tick(v->nexus, now_ms());
	if ((rc = nvx_nexus_start(v->nexus, v->in_sync, &v->rec))) {
		SPDK_ERRLOG("nvx_rvol %s: start failed: %s\n", v->name, spdk_strerror(-rc));
		r->rc = rc;
		goto fail;
	}
	SPDK_NOTICELOG("nvx_rvol %s: started, %u members, %u PGs, header seq %" PRIu64 ", %" PRIu64
		       " intent grains (%" PRIu64 " re-synced), %" PRIu64 " degraded grains\n", v->name, v->nmem,
		       v->pg_count, v->rec.header_seq, v->rec.intent_grains, v->rec.resync_grains,
		       v->rec.degraded_grains);
	ABT_mutex_lock(X.vlock);
	TAILQ_INSERT_TAIL(&X.nx_vols, v, nx_link);
	ABT_mutex_unlock(X.vlock);
	return;
fail:
	rv_teardown(v);
}

static void
rv_teardown_run(struct rv_req *r)
{
	struct rv_vol *v = r->v;
	struct rv_vol *it;

	ABT_mutex_lock(X.vlock);
	TAILQ_FOREACH(it, &X.nx_vols, nx_link) {
		if (it == v) {
			TAILQ_REMOVE(&X.nx_vols, v, nx_link);
			break;
		}
	}
	/* Rebuild tasks: idle ones are dropped now, running ones stop after their step. */
	v->rb_dead = true;
	for (uint32_t i = 0; i < RV_RB_MAX; i++) {
		if (X.rb[i].v == v && !X.rb[i].running) {
			memset(&X.rb[i], 0, sizeof(X.rb[i]));
			v->rb_refs--;
		}
	}
	ABT_mutex_unlock(X.vlock);
	while (__atomic_load_n(&v->rb_refs, __ATOMIC_ACQUIRE) > 0) {
		ABT_mutex_lock(X.vlock);
		for (uint32_t i = 0; i < RV_RB_MAX; i++) {
			if (X.rb[i].v == v && !X.rb[i].running) {
				memset(&X.rb[i], 0, sizeof(X.rb[i]));
				v->rb_refs--;
			}
		}
		ABT_mutex_unlock(X.vlock);
		if (v->rb_refs > 0) {
			rv_pause(1);
		}
	}
	rv_teardown(v);
}

static void
rv_destruct_done(struct rv_req *r)
{
	struct rv_vol *v = r->v;

	spdk_bdev_destruct_done(&v->bdev, 0);
	free(r);
	rv_free(v);
}

static int
rv_destruct(void *ctx)
{
	struct rv_vol *v = ctx;
	struct rv_req *r = calloc(1, sizeof(*r));

	TAILQ_REMOVE(&X.app_vols, v, app_link);
	if (!r) {
		/* Leak the volume rather than free it under the Nexus thread. */
		return 0;
	}
	rv_submit(r, rv_teardown_run, rv_destruct_done, v, NULL);
	return 1;
}

static int
rv_dump_info(void *ctx, struct spdk_json_write_ctx *w)
{
	struct rv_vol *v = ctx;

	spdk_json_write_named_object_begin(w, "nvx_rvol");
	spdk_json_write_named_uint32(w, "members", v->nmem);
	spdk_json_write_named_uint32(w, "pg_count", v->pg_count);
	spdk_json_write_object_end(w);
	return 0;
}

static const struct spdk_bdev_fn_table rv_fn_table = {
	.destruct = rv_destruct,
	.submit_request = rv_submit_request,
	.io_type_supported = rv_io_type_supported,
	.get_io_channel = rv_get_io_channel,
	.dump_info_json = rv_dump_info,
};

static void
rv_create_free(struct rv_req *r)
{
	free(r);
}

static void
rv_reg_fail_done(struct rv_req *r)
{
	struct rv_vol *v = r->v;

	free(r);
	rv_free(v);
}

static void
rv_create_done(struct rv_req *r)
{
	struct rv_vol *v = r->v;
	struct spdk_jsonrpc_request *req = v->req;
	struct spdk_json_write_ctx *w;
	int rc = r->rc;

	if (rc == 0) {
		v->bdev.name = v->name;
		v->bdev.product_name = "Korslab Replicated Volume";
		v->bdev.module = &rv_if;
		v->bdev.blocklen = NVX_BLOCK_SIZE;
		v->bdev.blockcnt = v->size_blocks;
		v->bdev.write_cache = 1;
		v->bdev.ctxt = v;
		v->bdev.fn_table = &rv_fn_table;
		memcpy(&v->bdev.uuid, v->uuid, sizeof(v->uuid));
		rc = spdk_bdev_register(&v->bdev);
		if (rc == 0) {
			TAILQ_INSERT_TAIL(&X.app_vols, v, app_link);
			free(r);
			w = spdk_jsonrpc_begin_result(req);
			spdk_json_write_object_begin(w);
			spdk_json_write_named_string(w, "name", v->name);
			spdk_json_write_named_uint32(w, "pg_count", v->pg_count);
			spdk_json_write_named_uint64(w, "header_seq", v->rec.header_seq);
			spdk_json_write_named_uint64(w, "intent_grains", v->rec.intent_grains);
			spdk_json_write_named_uint64(w, "resync_grains", v->rec.resync_grains);
			spdk_json_write_named_uint64(w, "degraded_grains", v->rec.degraded_grains);
			spdk_json_write_named_uint32(w, "ejected", v->rec.ejected);
			spdk_json_write_object_end(w);
			spdk_jsonrpc_end_result(req, w);
			return;
		}
		/* Registered nothing: take the engine down, then fail the call. */
		spdk_jsonrpc_send_error_response(req, rc, spdk_strerror(-rc));
		rv_submit(r, rv_teardown_run, rv_reg_fail_done, v, NULL);
		return;
	}
	spdk_jsonrpc_send_error_response(req, rc, spdk_strerror(-rc));
	free(r);
	rv_free(v);
}

/* ---------------------------------------------------------------- RPC */
struct rpc_member {
	uint32_t id;
	char *shard;
	char *trid;
	char *pr_trid;
};

static const struct spdk_json_object_decoder rpc_member_dec[] = {
	{"id", offsetof(struct rpc_member, id), spdk_json_decode_uint32, false},
	{"shard", offsetof(struct rpc_member, shard), spdk_json_decode_string, true},
	{"trid", offsetof(struct rpc_member, trid), spdk_json_decode_string, true},
	{"pr_trid", offsetof(struct rpc_member, pr_trid), spdk_json_decode_string, true},
};

static int
decode_member(const struct spdk_json_val *val, void *out)
{
	return spdk_json_decode_object(val, rpc_member_dec, SPDK_COUNTOF(rpc_member_dec), out);
}

static int
decode_pgset(const struct spdk_json_val *val, void *out)
{
	struct nvx_nexus_pg_in_sync *e = out;
	size_t c = 0;
	int rc = spdk_json_decode_array(val, spdk_json_decode_uint32, e->ids, NVX_NEXUS_MAX_MEMBERS, &c,
					sizeof(uint32_t));

	e->count = (uint32_t)c;
	return rc;
}

struct rpc_create {
	char *name;
	uint64_t size_mb;
	bool encrypted;
	char *dek;
	char *key_id;
	char *uuid;
	char *layout_uuid;
	size_t nmem;
	struct rpc_member mem[RV_MAX_MEMBERS];
	size_t nsets;
	struct nvx_nexus_pg_in_sync sets[NVX_NEXUS_MAX_PGS];
	bool has_sets;
	size_t npgm;
	struct nvx_nexus_pg_in_sync pg_members[NVX_NEXUS_MAX_PGS];
	bool has_pg_members;
	uint32_t io_timeout_ms;
	bool no_digest;
	uint32_t intent_chunk_kib;
	uint32_t rebuild_qos_mbps;
	uint32_t rebuild_parallel;
	uint64_t max_iops;
	uint64_t max_bytes_per_sec;
	uint64_t burst_iops;
	char *commit_socket;
	uint64_t generation;
	uint32_t pg_count;
};

static int
decode_members(const struct spdk_json_val *val, void *out)
{
	struct rpc_create *c = SPDK_CONTAINEROF(out, struct rpc_create, nmem);

	return spdk_json_decode_array(val, decode_member, c->mem, RV_MAX_MEMBERS, &c->nmem,
				      sizeof(struct rpc_member));
}

static int
decode_sets(const struct spdk_json_val *val, void *out)
{
	struct rpc_create *c = SPDK_CONTAINEROF(out, struct rpc_create, nsets);

	c->has_sets = true;
	return spdk_json_decode_array(val, decode_pgset, c->sets, NVX_NEXUS_MAX_PGS, &c->nsets,
				      sizeof(struct nvx_nexus_pg_in_sync));
}

static int
decode_pg_members(const struct spdk_json_val *val, void *out)
{
	struct rpc_create *c = SPDK_CONTAINEROF(out, struct rpc_create, npgm);

	c->has_pg_members = true;
	return spdk_json_decode_array(val, decode_pgset, c->pg_members, NVX_NEXUS_MAX_PGS, &c->npgm,
				      sizeof(struct nvx_nexus_pg_in_sync));
}

static const struct spdk_json_object_decoder rpc_create_dec[] = {
	{"name", offsetof(struct rpc_create, name), spdk_json_decode_string, false},
	{"size_mb", offsetof(struct rpc_create, size_mb), spdk_json_decode_uint64, false},
	{"uuid", offsetof(struct rpc_create, uuid), spdk_json_decode_string, true},
	{"layout_uuid", offsetof(struct rpc_create, layout_uuid), spdk_json_decode_string, true},
	{"members", offsetof(struct rpc_create, nmem), decode_members, false},
	{"in_sync", offsetof(struct rpc_create, nsets), decode_sets, true},
	{"pg_members", offsetof(struct rpc_create, npgm), decode_pg_members, true},
	{"io_timeout_ms", offsetof(struct rpc_create, io_timeout_ms), spdk_json_decode_uint32, true},
	{"no_digest", offsetof(struct rpc_create, no_digest), spdk_json_decode_bool, true},
	{"intent_chunk_kib", offsetof(struct rpc_create, intent_chunk_kib), spdk_json_decode_uint32, true},
	{"rebuild_qos_mbps", offsetof(struct rpc_create, rebuild_qos_mbps), spdk_json_decode_uint32, true},
	{"rebuild_parallel", offsetof(struct rpc_create, rebuild_parallel), spdk_json_decode_uint32, true},
	{"max_iops", offsetof(struct rpc_create, max_iops), spdk_json_decode_uint64, true},
	{"max_bytes_per_sec", offsetof(struct rpc_create, max_bytes_per_sec), spdk_json_decode_uint64, true},
	{"burst_iops", offsetof(struct rpc_create, burst_iops), spdk_json_decode_uint64, true},
	{"commit_socket", offsetof(struct rpc_create, commit_socket), spdk_json_decode_string, true},
	{"generation", offsetof(struct rpc_create, generation), spdk_json_decode_uint64, true},
	{"pg_count", offsetof(struct rpc_create, pg_count), spdk_json_decode_uint32, true},
	{"encrypted", offsetof(struct rpc_create, encrypted), spdk_json_decode_bool, true},
	{"dek", offsetof(struct rpc_create, dek), spdk_json_decode_string, true},
	{"key_id", offsetof(struct rpc_create, key_id), spdk_json_decode_string, true},
};

static int
decode_dek(const char *hex, uint8_t out[NVX_XTS_KEY_SIZE])
{
	if (!hex || strlen(hex) != NVX_XTS_KEY_SIZE * 2) {
		return -EINVAL;
	}
	for (uint32_t i = 0; i < NVX_XTS_KEY_SIZE; i++) {
		int hi, lo, a = (unsigned char)hex[2 * i], b = (unsigned char)hex[2 * i + 1];

		hi = a >= '0' && a <= '9' ? a - '0' : a >= 'a' && a <= 'f' ? a - 'a' + 10 : a >= 'A' && a <= 'F' ? a - 'A' + 10 : -1;
		lo = b >= '0' && b <= '9' ? b - '0' : b >= 'a' && b <= 'f' ? b - 'a' + 10 : b >= 'A' && b <= 'F' ? b - 'A' + 10 : -1;
		if (hi < 0 || lo < 0) {
			rv_secure_zero(out, NVX_XTS_KEY_SIZE);
			return -EINVAL;
		}
		out[i] = (uint8_t)(hi << 4 | lo);
	}
	return 0;
}

static void
rpc_create_free(struct rpc_create *c)
{
	free(c->name);
	free(c->uuid);
	free(c->layout_uuid);
	free(c->commit_socket);
	free(c->key_id);
	if (c->dek) {
		rv_secure_zero(c->dek, strlen(c->dek));
		free(c->dek);
	}
	for (size_t i = 0; i < c->nmem; i++) {
		free(c->mem[i].shard);
		free(c->mem[i].trid);
		free(c->mem[i].pr_trid);
	}
	free(c);
}

/* Default volume UUID: a hash of the name, so a reopen by name finds its metadata. */
static void
uuid_from_name(const char *name, uint8_t out[16])
{
	uint64_t h1 = 1469598103934665603ull, h2 = 0x9e3779b97f4a7c15ull;

	for (const char *p = name; *p; p++) {
		h1 = (h1 ^ (uint8_t)*p) * 1099511628211ull;
		h2 = (h2 ^ (uint8_t)*p) * 0x100000001b3ull + 0x7f4a7c15;
	}
	memcpy(out, &h1, 8);
	memcpy(out + 8, &h2, 8);
	out[6] = (uint8_t)((out[6] & 0x0f) | 0x40);
	out[8] = (uint8_t)((out[8] & 0x3f) | 0x80);
}

static struct rv_vol *
rv_by_name(const char *name)
{
	struct rv_vol *v;

	TAILQ_FOREACH(v, &X.app_vols, app_link) {
		if (strcmp(v->name, name) == 0) {
			return v;
		}
	}
	return NULL;
}

static void
rpc_nvx_rvol_create(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	struct rpc_create *c = calloc(1, sizeof(*c));
	struct rv_vol *v = NULL;
	struct rv_req *r = NULL;
	int rc = -EINVAL;

	if (!c) {
		spdk_jsonrpc_send_error_response(req, -ENOMEM, spdk_strerror(ENOMEM));
		return;
	}
	if (spdk_json_decode_object(params, rpc_create_dec, SPDK_COUNTOF(rpc_create_dec), c) || !c->nmem ||
	    !c->size_mb) {
		spdk_jsonrpc_send_error_response(req, SPDK_JSONRPC_ERROR_INVALID_PARAMS, "Invalid parameters");
		rpc_create_free(c);
		return;
	}
	if (c->burst_iops && !c->max_iops) {
		rc = -EINVAL;
		goto err;
	}
	if (rv_by_name(c->name) || spdk_bdev_get_by_name(c->name)) {
		rc = -EEXIST;
		goto err;
	}
	v = calloc(1, sizeof(*v));
	r = calloc(1, sizeof(*r));
	if (!v || !r || !(v->name = strdup(c->name))) {
		rc = -ENOMEM;
		goto err;
	}
	v->size_blocks = c->size_mb * (1024 * 1024 / NVX_BLOCK_SIZE);
	if (v->size_blocks > NVX_NEXUS_MAX_PERSIST_BLOCKS) {
		rc = -EFBIG;
		goto err;
	}
	if (c->uuid) {
		struct spdk_uuid u;

		if (spdk_uuid_parse(&u, c->uuid)) {
			goto err;
		}
		memcpy(v->uuid, &u, sizeof(v->uuid));
	} else {
		uuid_from_name(c->name, v->uuid);
	}
	if (c->layout_uuid) {
		struct spdk_uuid u;

		if (spdk_uuid_parse(&u, c->layout_uuid)) {
			goto err;
		}
		memcpy(v->layout_uuid, &u, sizeof(v->layout_uuid));
	}
	v->io_timeout_ms = c->io_timeout_ms;
	v->no_digest = c->no_digest;
	v->rebuild_qos_mbps = c->rebuild_qos_mbps;
	v->rebuild_parallel = c->rebuild_parallel;
	nvx_qos_init(&v->qos, c->max_iops, c->max_bytes_per_sec, c->burst_iops, now_ns());
	v->generation = c->generation;
	v->pg_count_req = c->pg_count;
	v->pr_key = c->generation;      /* fencing key: the etcd generation (spec 10.1) */
	if (c->commit_socket) {
		if (!c->generation) {
			goto err;       /* an etcd-backed volume needs the generation it claimed */
		}
		if (!(v->commit_sock = strdup(c->commit_socket))) {
			rc = -ENOMEM;
			goto err;
		}
	}
	{
		uint32_t kib = c->intent_chunk_kib ? c->intent_chunk_kib : RV_INTENT_CHUNK_KIB;
		uint32_t grain_kib = NVX_NEXUS_GRAIN_BLOCKS * NVX_BLOCK_SIZE / 1024;

		if (kib % grain_kib || (kib & (kib - 1)) || kib / grain_kib > NVX_NEXUS_INTENT_CHUNK_MAX) {
			rc = -EINVAL;
			goto err;
		}
		v->intent_chunk_grains = kib / grain_kib;
	}
	if (c->encrypted) {
		if (decode_dek(c->dek, v->dek) || !c->key_id || !c->key_id[0]) {
			rc = -EINVAL;
			goto err;
		}
		if (!(v->key_id = strdup(c->key_id))) {
			rc = -ENOMEM;
			goto err;
		}
		v->encrypted = true;
	} else if (c->dek || c->key_id) {
		rc = -EINVAL;
		goto err;
	}
	v->req = req;
	for (size_t i = 0; i < c->nmem; i++) {
		struct rv_member *m = &v->mem[i];

		if (!c->mem[i].shard == !c->mem[i].trid) {
			goto err;       /* exactly one of shard and trid */
		}
		for (size_t j = 0; j < i; j++) {
			if (c->mem[j].id == c->mem[i].id) {
				goto err;
			}
		}
		m->id = c->mem[i].id;
		v->nmem++;
		if (c->mem[i].shard) {
			m->shard = strdup(c->mem[i].shard);
			if (!m->shard) {
				rc = -ENOMEM;
				goto err;
			}
			if ((rc = sv_shard_get(m->shard, &m->vol_id, &m->shard_blocks))) {
				goto err;
			}
			m->claimed = true;
			{
				struct spdk_bdev *b = spdk_bdev_get_by_name(m->shard);
				char u[SPDK_UUID_STRING_LEN];

				if (!b) {
					rc = -ENOENT;
					goto err;
				}
				spdk_uuid_fmt_lower(u, sizeof(u), spdk_bdev_get_uuid(b));
				if (!(m->pr = nvx_pr_slot_get(u))) {
					rc = -ENOMEM;
					goto err;
				}
			}
			if (c->mem[i].pr_trid && !(m->pr_trid = strdup(c->mem[i].pr_trid))) {
				rc = -ENOMEM;
				goto err;
			}
		} else if (!(m->trid = strdup(c->mem[i].trid))) {
			rc = -ENOMEM;
			goto err;
		}
	}
	if (c->has_sets) {
		v->in_sync_n = (uint32_t)c->nsets;
		v->in_sync = calloc(c->nsets ? c->nsets : 1, sizeof(*v->in_sync));
		if (!v->in_sync) {
			rc = -ENOMEM;
			goto err;
		}
		memcpy(v->in_sync, c->sets, c->nsets * sizeof(*v->in_sync));
	}
	if (c->has_pg_members) {
		v->pg_members_n = (uint32_t)c->npgm;
		v->pg_members = calloc(c->npgm ? c->npgm : 1, sizeof(*v->pg_members));
		if (!v->pg_members) {
			rc = -ENOMEM;
			goto err;
		}
		memcpy(v->pg_members, c->pg_members, c->npgm * sizeof(*v->pg_members));
	}
	rpc_create_free(c);
	rv_submit(r, rv_create_run, rv_create_done, v, NULL);
	return;
err:
	spdk_jsonrpc_send_error_response(req, rc, spdk_strerror(-rc));
	rpc_create_free(c);
	free(r);
	if (v) {
		rv_free(v);
	}
}
SPDK_RPC_REGISTER("nvx_rvol_create", rpc_nvx_rvol_create, SPDK_RPC_RUNTIME)

struct rpc_name {
	char *name;
};

static const struct spdk_json_object_decoder rpc_name_dec[] = {
	{"name", offsetof(struct rpc_name, name), spdk_json_decode_string, false},
};

static void
rv_unregistered(void *arg, int rc)
{
	struct spdk_jsonrpc_request *req = arg;

	if (rc) {
		spdk_jsonrpc_send_error_response(req, rc, spdk_strerror(-rc));
	} else {
		spdk_jsonrpc_send_bool_response(req, true);
	}
}

static void
rpc_nvx_rvol_delete(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	struct rpc_name n = {};
	int rc;

	if (spdk_json_decode_object(params, rpc_name_dec, SPDK_COUNTOF(rpc_name_dec), &n)) {
		spdk_jsonrpc_send_error_response(req, SPDK_JSONRPC_ERROR_INVALID_PARAMS, "Invalid parameters");
		return;
	}
	if (!rv_by_name(n.name)) {
		rc = -ENOENT;
	} else {
		rc = spdk_bdev_unregister_by_name(n.name, &rv_if, rv_unregistered, req);
	}
	if (rc) {
		spdk_jsonrpc_send_error_response(req, rc, spdk_strerror(-rc));
	}
	free(n.name);
}
SPDK_RPC_REGISTER("nvx_rvol_delete", rpc_nvx_rvol_delete, SPDK_RPC_RUNTIME)

static const char *
state_str(enum nvx_nexus_member_state s)
{
	return s == NVX_NEXUS_IN_SYNC ? "in_sync" : s == NVX_NEXUS_OUT ? "out" : "rebuilding";
}

/* Nexus thread: the engine is single-owner, so the answer is written here. */
static void
rv_info_run(struct rv_req *r)
{
	struct rv_vol *v = r->v;
	struct spdk_jsonrpc_request *req = r->arg;
	struct spdk_json_write_ctx *w = spdk_jsonrpc_begin_result(req);
	struct nvx_nexus_member_info mi[NVX_NEXUS_MAX_MEMBERS];
	struct nvx_nexus_stats st;

	nvx_nexus_get_stats(v->nexus, &st);
	spdk_json_write_object_begin(w);
	spdk_json_write_named_string(w, "name", v->name);
	spdk_json_write_named_uint64(w, "size_mb", v->size_blocks * NVX_BLOCK_SIZE >> 20);
	spdk_json_write_named_uint32(w, "pg_count", v->pg_count);
	spdk_json_write_named_bool(w, "fenced", nvx_nexus_is_fenced(v->nexus));
	spdk_json_write_named_bool(w, "frozen", v->frozen);
	spdk_json_write_named_uint64(w, "commits", v->commits);
	spdk_json_write_named_uint64(w, "generation", v->generation);
	spdk_json_write_named_bool(w, "etcd", v->commit_sock != NULL);
	spdk_json_write_named_uint64(w, "pr_key", v->pr_key);
	spdk_json_write_named_bool(w, "encrypted", v->encrypted);
	spdk_json_write_named_string(w, "key_id", v->key_id ? v->key_id : "");
	spdk_json_write_named_array_begin(w, "members");
	for (uint32_t i = 0; i < v->nmem; i++) {
		struct rv_member *m = &v->mem[i];

		spdk_json_write_object_begin(w);
		spdk_json_write_named_uint32(w, "id", m->id);
		if (m->shard) {
			spdk_json_write_named_string(w, "shard", m->shard);
		} else {
			struct nvx_remote_stats rs;

			nvx_remote_get_stats(m->remote, &rs);
			spdk_json_write_named_string(w, "trid", m->trid);
			spdk_json_write_named_bool(w, "connected", nvx_remote_connected(m->remote));
			spdk_json_write_named_bool(w, "tls", rs.tls);
			spdk_json_write_named_uint64(w, "timeouts", rs.timeouts);
			spdk_json_write_named_uint64(w, "errors", rs.errors);
			spdk_json_write_named_uint64(w, "connects", rs.connects);
			spdk_json_write_named_uint64(w, "disconnects", rs.disconnects);
			spdk_json_write_named_uint64(w, "conflicts", rs.conflicts);
		}
		spdk_json_write_object_end(w);
	}
	spdk_json_write_array_end(w);
	/* in_sync is in the shape nvx_rvol_create takes back. */
	spdk_json_write_named_array_begin(w, "in_sync");
	for (uint32_t pg = 0; pg < v->pg_count; pg++) {
		spdk_json_write_array_begin(w);
		for (uint32_t i = 0; i < v->committed[pg].count; i++) {
			spdk_json_write_uint32(w, v->committed[pg].ids[i]);
		}
		spdk_json_write_array_end(w);
	}
	spdk_json_write_array_end(w);
	spdk_json_write_named_array_begin(w, "pgs");
	for (uint32_t pg = 0; pg < v->pg_count; pg++) {
		int c = nvx_nexus_get_members(v->nexus, pg, mi, NVX_NEXUS_MAX_MEMBERS);

		spdk_json_write_array_begin(w);
		for (int k = 0; k < c; k++) {
			spdk_json_write_object_begin(w);
			spdk_json_write_named_uint32(w, "id", mi[k].id);
			spdk_json_write_named_string(w, "state", state_str(mi[k].state));
			spdk_json_write_named_uint64(w, "degraded_grains", mi[k].degraded_grains);
			const struct rv_rb *t = rv_rb_find(v, pg, mi[k].id);

			if (t && mi[k].state == NVX_NEXUS_REBUILDING) {
				/* Rebuild progress (Phase 3.2), published to etcd by the agent. */
				spdk_json_write_named_object_begin(w, "rebuild");
				spdk_json_write_named_bool(w, "running", t->running);
				spdk_json_write_named_string(w, "target", t->target);
				spdk_json_write_named_uint64(w, "total_grains", t->total);
				spdk_json_write_named_uint64(w, "left_grains", t->left);
				spdk_json_write_named_uint64(w, "written_bytes", t->written);
				spdk_json_write_named_uint64(w, "bytes_per_sec", t->bps);
				spdk_json_write_named_uint64(w, "elapsed_ms", now_ms() - t->start_ms);
				spdk_json_write_object_end(w);
			}
			spdk_json_write_object_end(w);
		}
		spdk_json_write_array_end(w);
	}
	spdk_json_write_array_end(w);
	spdk_json_write_named_object_begin(w, "stats");
	spdk_json_write_named_uint64(w, "reads", st.reads);
	spdk_json_write_named_uint64(w, "writes", st.writes);
	spdk_json_write_named_uint64(w, "flushes", st.flushes);
	spdk_json_write_named_uint64(w, "member_writes", st.member_writes);
	spdk_json_write_named_uint64(w, "ejections", st.ejections);
	spdk_json_write_named_uint64(w, "rejoins", st.rejoins);
	spdk_json_write_named_uint64(w, "rebuild_grains", st.rebuild_grains);
	spdk_json_write_named_uint64(w, "rebuild_zero_skips", st.rebuild_zero_skips);
	spdk_json_write_named_uint64(w, "rebuild_zero_checks", st.rebuild_zero_checks);
	spdk_json_write_named_uint64(w, "rebuild_bytes", st.rebuild_bytes);
	spdk_json_write_named_uint32(w, "rebuild_running", X.rb_running);
	spdk_json_write_named_uint64(w, "rebuild_failures", st.rebuild_failures);
	spdk_json_write_named_uint64(w, "read_failovers", st.read_failovers);
	spdk_json_write_named_uint64(w, "read_repairs", st.read_repairs);
	spdk_json_write_named_uint64(w, "read_repair_failures", st.read_repair_failures);
	spdk_json_write_named_uint64(w, "read_repair_bytes", st.read_repair_bytes);
	spdk_json_write_named_uint64(w, "intent_persists", st.intent_persists);
	spdk_json_write_named_uint64(w, "intent_clears", st.intent_clears);
	spdk_json_write_named_uint64(w, "meta_failures", st.meta_failures);
	spdk_json_write_named_uint64(w, "pr_acquires", st.pr_acquires);
	spdk_json_write_named_uint64(w, "pr_conflicts", st.pr_conflicts);
	spdk_json_write_object_end(w);
	{
		static const char *const op_names[RV_LAT_OPS] = {"read", "write", "flush"};

		spdk_json_write_named_object_begin(w, "latency");
		spdk_json_write_named_array_begin(w, "bounds_us");
		for (uint32_t b = 0; b < RV_LAT_BUCKETS - 1; b++) {
			spdk_json_write_uint64(w, rv_lat_bounds_us[b]);
		}
		spdk_json_write_array_end(w);
		for (int op = 0; op < RV_LAT_OPS; op++) {
			const struct rv_lat *l = &v->lat[op];

			spdk_json_write_named_object_begin(w, op_names[op]);
			spdk_json_write_named_array_begin(w, "counts");
			for (uint32_t b = 0; b < RV_LAT_BUCKETS; b++) {
				spdk_json_write_uint64(w, __atomic_load_n(&l->counts[b], __ATOMIC_RELAXED));
			}
			spdk_json_write_array_end(w);
			spdk_json_write_named_uint64(w, "sum_us", __atomic_load_n(&l->sum_us, __ATOMIC_RELAXED));
			spdk_json_write_named_uint64(w, "count", __atomic_load_n(&l->count, __ATOMIC_RELAXED));
			spdk_json_write_named_uint64(w, "bytes", __atomic_load_n(&l->bytes, __ATOMIC_RELAXED));
			spdk_json_write_named_uint64(w, "errors", __atomic_load_n(&l->errors, __ATOMIC_RELAXED));
			spdk_json_write_object_end(w);
		}
		spdk_json_write_object_end(w);
	}
	{
		struct nvx_qos_stats qs;

		nvx_qos_get_stats(&v->qos, &qs);
		spdk_json_write_named_object_begin(w, "qos");
		spdk_json_write_named_uint64(w, "max_iops", qs.max_iops);
		spdk_json_write_named_uint64(w, "max_bytes_per_sec", qs.max_bytes_per_sec);
		spdk_json_write_named_uint64(w, "burst_iops", qs.burst_iops);
		spdk_json_write_named_uint64(w, "ops", qs.ops);
		spdk_json_write_named_uint64(w, "bytes", qs.bytes);
		spdk_json_write_named_uint64(w, "throttled_ops", qs.throttled_ops);
		spdk_json_write_named_uint64(w, "throttled_bytes", qs.throttled_bytes);
		spdk_json_write_named_uint64(w, "wait_ns", qs.wait_ns);
		spdk_json_write_object_end(w);
	}
	spdk_json_write_named_object_begin(w, "recovery");
	spdk_json_write_named_uint64(w, "header_seq", v->rec.header_seq);
	spdk_json_write_named_uint64(w, "intent_grains", v->rec.intent_grains);
	spdk_json_write_named_uint64(w, "resync_grains", v->rec.resync_grains);
	spdk_json_write_named_uint64(w, "degraded_grains", v->rec.degraded_grains);
	spdk_json_write_named_uint64(w, "torn_blocks", v->rec.torn_blocks);
	spdk_json_write_named_uint32(w, "ejected", v->rec.ejected);
	spdk_json_write_object_end(w);
	spdk_json_write_object_end(w);
	spdk_jsonrpc_end_result(req, w);
}

static void
rpc_nvx_rvol_info(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	struct rpc_name n = {};
	struct rv_vol *v;
	struct rv_req *r;

	if (spdk_json_decode_object(params, rpc_name_dec, SPDK_COUNTOF(rpc_name_dec), &n)) {
		spdk_jsonrpc_send_error_response(req, SPDK_JSONRPC_ERROR_INVALID_PARAMS, "Invalid parameters");
		return;
	}
	v = rv_by_name(n.name);
	free(n.name);
	if (!v) {
		spdk_jsonrpc_send_error_response(req, -ENOENT, spdk_strerror(ENOENT));
		return;
	}
	if (!(r = calloc(1, sizeof(*r)))) {
		spdk_jsonrpc_send_error_response(req, -ENOMEM, spdk_strerror(ENOMEM));
		return;
	}
	rv_submit(r, rv_info_run, rv_create_free, v, req);
}
SPDK_RPC_REGISTER("nvx_rvol_info", rpc_nvx_rvol_info, SPDK_RPC_RUNTIME)

struct rpc_qos {
	char *name;
	uint64_t max_iops;
	uint64_t max_bytes_per_sec;
	uint64_t burst_iops;
};

static const struct spdk_json_object_decoder rpc_qos_dec[] = {
	{"name", offsetof(struct rpc_qos, name), spdk_json_decode_string, false},
	{"max_iops", offsetof(struct rpc_qos, max_iops), spdk_json_decode_uint64, true},
	{"max_bytes_per_sec", offsetof(struct rpc_qos, max_bytes_per_sec), spdk_json_decode_uint64, true},
	{"burst_iops", offsetof(struct rpc_qos, burst_iops), spdk_json_decode_uint64, true},
};

struct rv_qos_arg {
	struct spdk_jsonrpc_request *req;
	uint64_t max_iops;
	uint64_t max_bytes_per_sec;
	uint64_t burst_iops;
};

static void
rv_qos_run(struct rv_req *r)
{
	struct rv_vol *v = r->v;
	struct rv_qos_arg *a = r->arg;

	nvx_qos_configure(&v->qos, a->max_iops, a->max_bytes_per_sec, a->burst_iops, now_ns());
	spdk_jsonrpc_send_bool_response(a->req, true);
}

static void
rv_qos_free(struct rv_req *r)
{
	free(r->arg);
	free(r);
}

static void
rpc_nvx_rvol_qos(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	struct rpc_qos q = {};
	struct rv_vol *v;
	struct rv_req *r;

	if (spdk_json_decode_object(params, rpc_qos_dec, SPDK_COUNTOF(rpc_qos_dec), &q) || !q.name) {
		spdk_jsonrpc_send_error_response(req, SPDK_JSONRPC_ERROR_INVALID_PARAMS, "Invalid parameters");
		free(q.name);
		return;
	}
	if (q.burst_iops && !q.max_iops) {
		free(q.name);
		spdk_jsonrpc_send_error_response(req, -EINVAL, spdk_strerror(EINVAL));
		return;
	}
	v = rv_by_name(q.name);
	free(q.name);
	if (!v) {
		spdk_jsonrpc_send_error_response(req, -ENOENT, spdk_strerror(ENOENT));
		return;
	}
	if (!(r = calloc(1, sizeof(*r)))) {
		spdk_jsonrpc_send_error_response(req, -ENOMEM, spdk_strerror(ENOMEM));
		return;
	}
	{
		struct rv_qos_arg *a = calloc(1, sizeof(*a));

		if (!a) {
			free(r);
			spdk_jsonrpc_send_error_response(req, -ENOMEM, spdk_strerror(ENOMEM));
			return;
		}
		*a = (struct rv_qos_arg){ .req = req, .max_iops = q.max_iops,
					  .max_bytes_per_sec = q.max_bytes_per_sec,
					  .burst_iops = q.burst_iops };
		rv_submit(r, rv_qos_run, rv_qos_free, v, a);
	}
}
SPDK_RPC_REGISTER("nvx_rvol_qos", rpc_nvx_rvol_qos, SPDK_RPC_RUNTIME)

struct rv_grow_arg {
	struct spdk_jsonrpc_request *req;
	uint64_t size_mb;
	uint32_t pg_count;              /* 0 = derive from the size (uniform PGs only) */
};

struct rv_resize_msg {
	struct rv_vol *v;
	uint64_t blocks;
	int rc;
	bool done;
};

static void
rv_resize_msg_cb(void *arg)
{
	struct rv_resize_msg *m = arg;

	m->rc = spdk_bdev_notify_blockcnt_change(&m->v->bdev, m->blocks);
	__atomic_store_n(&m->done, true, __ATOMIC_RELEASE);
}

/* spdk_bdev_notify_blockcnt_change must run on an SPDK thread (it takes bdev locks
 * that assert the caller is one), while Nexus operations run on the Argobots thread. */
static int
rv_notify_resize(struct rv_vol *v, const struct spdk_thread *thread, uint64_t blocks)
{
	struct rv_resize_msg m = { .v = v, .blocks = blocks };

	spdk_thread_send_msg(thread, rv_resize_msg_cb, &m);
	while (!__atomic_load_n(&m.done, __ATOMIC_ACQUIRE)) {
		ABT_thread_yield();
	}
	return m.rc;
}

static void
rv_grow_run(struct rv_req *r)
{
	struct rv_vol *v = r->v;
	struct rv_grow_arg *a = r->arg;
	uint64_t blocks = a->size_mb * (1024 * 1024 / NVX_BLOCK_SIZE);
	int rc = 0;

	if (!blocks) {
		rc = -EINVAL;
	} else if (blocks < v->size_blocks || (a->pg_count && a->pg_count < v->pg_count)) {
		rc = -EINVAL;
	} else if (blocks > v->size_blocks) {
		rc = nvx_nexus_grow_pgs(v->nexus, blocks, a->pg_count);
		if (!rc) {
			v->size_blocks = blocks;
			v->pg_count = nvx_nexus_get_pg_count(v->nexus);
			for (uint32_t i = 0; i < v->nmem; i++) {
				if (v->mem[i].shard) {
					v->mem[i].shard_blocks = blocks + NVX_NEXUS_META_BLOCKS;
				}
			}
			rc = rv_notify_resize(v, r->thread, blocks);
			if (rc) {
				SPDK_ERRLOG("nvx_rvol %s: notify block count: %s\n", v->name,
					    spdk_strerror(-rc));
			}
		}
	}
	if (rc) {
		spdk_jsonrpc_send_error_response(a->req, rc, spdk_strerror(-rc));
	} else {
		SPDK_NOTICELOG("nvx_rvol %s: grew to %" PRIu64 " MiB\n", v->name, blocks * NVX_BLOCK_SIZE >> 20);
		spdk_jsonrpc_send_bool_response(a->req, true);
	}
	free(a);
}

static void
rpc_nvx_rvol_grow(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	static const struct spdk_json_object_decoder dec[] = {
		{"name", offsetof(struct rpc_create, name), spdk_json_decode_string, false},
		{"size_mb", offsetof(struct rpc_create, size_mb), spdk_json_decode_uint64, false},
		{"pg_count", offsetof(struct rpc_create, pg_count), spdk_json_decode_uint32, true},
	};
	struct rpc_create c = {};
	struct rv_vol *v;
	struct rv_req *r;
	struct rv_grow_arg *a;

	if (spdk_json_decode_object(params, dec, SPDK_COUNTOF(dec), &c) || !c.size_mb) {
		spdk_jsonrpc_send_error_response(req, SPDK_JSONRPC_ERROR_INVALID_PARAMS, "Invalid parameters");
		free(c.name);
		return;
	}
	v = rv_by_name(c.name);
	free(c.name);
	if (!v) {
		spdk_jsonrpc_send_error_response(req, -ENOENT, spdk_strerror(ENOENT));
		return;
	}
	a = calloc(1, sizeof(*a));
	r = calloc(1, sizeof(*r));
	if (!a || !r) {
		free(a);
		free(r);
		spdk_jsonrpc_send_error_response(req, -ENOMEM, spdk_strerror(ENOMEM));
		return;
	}
	a->req = req;
	a->size_mb = c.size_mb;
	a->pg_count = c.pg_count;
	rv_submit(r, rv_grow_run, rv_create_free, v, a);
}
SPDK_RPC_REGISTER("nvx_rvol_grow", rpc_nvx_rvol_grow, SPDK_RPC_RUNTIME)

struct rv_freeze_arg {
	struct spdk_jsonrpc_request *req;
	uint64_t timeout_ms;
};

static void
rv_freeze_run(struct rv_req *r)
{
	struct rv_vol *v = r->v;
	struct rv_freeze_arg *a = r->arg;

	v->frozen = true;
	while (__atomic_load_n(&v->writes_active, __ATOMIC_SEQ_CST) > 0) {
		ABT_thread_yield();
	}
	v->freeze_deadline = now_ms() + (a->timeout_ms ? a->timeout_ms : 60000);
	SPDK_NOTICELOG("nvx_rvol %s: write barrier active\n", v->name);
	spdk_jsonrpc_send_bool_response(a->req, true);
	free(a);
}

static void
rv_thaw_run(struct rv_req *r)
{
	struct rv_vol *v = r->v;
	struct spdk_jsonrpc_request *req = r->arg;

	v->frozen = false;
	v->freeze_deadline = 0;
	SPDK_NOTICELOG("nvx_rvol %s: write barrier lifted\n", v->name);
	spdk_jsonrpc_send_bool_response(req, true);
}

static void
rpc_nvx_rvol_freeze(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	static const struct spdk_json_object_decoder dec[] = {
		{"name", offsetof(struct rpc_create, name), spdk_json_decode_string, false},
		{"timeout_ms", offsetof(struct rpc_create, io_timeout_ms), spdk_json_decode_uint32, true},
	};
	struct rpc_create c = {};
	struct rv_vol *v;
	struct rv_req *r;
	struct rv_freeze_arg *a;

	if (spdk_json_decode_object(params, dec, SPDK_COUNTOF(dec), &c)) {
		spdk_jsonrpc_send_error_response(req, SPDK_JSONRPC_ERROR_INVALID_PARAMS, "Invalid parameters");
		free(c.name);
		return;
	}
	v = rv_by_name(c.name);
	free(c.name);
	if (!v) {
		spdk_jsonrpc_send_error_response(req, -ENOENT, spdk_strerror(ENOENT));
		return;
	}
	a = calloc(1, sizeof(*a));
	r = calloc(1, sizeof(*r));
	if (!a || !r) {
		free(a);
		free(r);
		spdk_jsonrpc_send_error_response(req, -ENOMEM, spdk_strerror(ENOMEM));
		return;
	}
	a->req = req;
	a->timeout_ms = c.io_timeout_ms ? c.io_timeout_ms : 60000;
	rv_submit(r, rv_freeze_run, rv_create_free, v, a);
}
SPDK_RPC_REGISTER("nvx_rvol_freeze", rpc_nvx_rvol_freeze, SPDK_RPC_RUNTIME)

static void
rpc_nvx_rvol_thaw(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	struct rpc_name n = {};
	struct rv_vol *v;
	struct rv_req *r;

	if (spdk_json_decode_object(params, rpc_name_dec, SPDK_COUNTOF(rpc_name_dec), &n)) {
		spdk_jsonrpc_send_error_response(req, SPDK_JSONRPC_ERROR_INVALID_PARAMS, "Invalid parameters");
		return;
	}
	v = rv_by_name(n.name);
	free(n.name);
	if (!v) {
		spdk_jsonrpc_send_error_response(req, -ENOENT, spdk_strerror(ENOENT));
		return;
	}
	if (!(r = calloc(1, sizeof(*r)))) {
		spdk_jsonrpc_send_error_response(req, -ENOMEM, spdk_strerror(ENOMEM));
		return;
	}
	rv_submit(r, rv_thaw_run, rv_create_free, v, req);
}
SPDK_RPC_REGISTER("nvx_rvol_thaw", rpc_nvx_rvol_thaw, SPDK_RPC_RUNTIME)


/* ---------------------------------------------------------------- live membership */
struct rv_madd {
	struct spdk_jsonrpc_request *req;
	uint32_t pg;
	struct rv_member m;
	bool moved;                    /* m now lives in v->mem */
};

static void
rv_member_release(struct rv_member *m)
{
	nvx_remote_destroy(m->remote);
	nvx_remote_destroy(m->pr_remote);
	if (m->claimed) {
		sv_shard_put(m->vol_id);
	}
	free(m->shard);
	free(m->trid);
	free(m->pr_trid);
	memset(m, 0, sizeof(*m));
}

static int
rv_member_claim(struct rv_member *m, struct rpc_member *cm)
{
	struct spdk_bdev *b;
	char u[SPDK_UUID_STRING_LEN];

	memset(m, 0, sizeof(*m));
	m->id = cm->id;
	if (!cm->shard == !cm->trid) {
		return -EINVAL;
	}
	if (cm->shard) {
		struct nvx_pr_slot *pr;

		m->shard = cm->shard;
		cm->shard = NULL;
		if ((m->pr_trid = cm->pr_trid)) {
			cm->pr_trid = NULL;
		}
		if (sv_shard_get(m->shard, &m->vol_id, &m->shard_blocks)) {
			free(m->shard);
			free(m->pr_trid);
			memset(m, 0, sizeof(*m));
			return -ENOENT;
		}
		m->claimed = true;
		b = spdk_bdev_get_by_name(m->shard);
		if (!b) {
			rv_member_release(m);
			return -ENOENT;
		}
		spdk_uuid_fmt_lower(u, sizeof(u), spdk_bdev_get_uuid(b));
		pr = nvx_pr_slot_get(u);
		if (!pr) {
			rv_member_release(m);
			return -ENOMEM;
		}
		m->pr = pr;
	} else {
		m->trid = cm->trid;
		cm->trid = NULL;
	}
	return 0;
}

static int
rv_member_connect(struct rv_vol *v, struct rv_member *m)
{
	const uint64_t need = NVX_NEXUS_META_BLOCKS + v->size_blocks;
	int rc;

	if (m->trid) {
		struct nvx_remote_opts ro = { .trid = m->trid, .io_timeout_ms = v->io_timeout_ms,
					      .no_digest = v->no_digest };

		rc = nvx_remote_create(&m->remote, &ro);
		if (rc || !m->remote) {
			return rc ? rc : -ENOMEM;
		}
		if (nvx_remote_blocks(m->remote) < need) {
			return -ENOSPC;
		}
		nvx_remote_target(m->remote, &m->t);
		return 0;
	}
	if (m->shard_blocks < need) {
		return -ENOSPC;
	}
	m->t = (struct nvx_nexus_target){
		.ctx = m, .read = l_read, .write = l_write, .flush = l_flush,
		.start_write = l_start_write, .start_flush = l_start_flush, .wait = l_wait,
	};
	m->pr_key = v->pr_key;
	if (v->pr_key && m->pr_trid) {
		struct nvx_remote_opts ro = { .trid = m->pr_trid, .io_timeout_ms = v->io_timeout_ms,
					      .no_digest = v->no_digest };

		rc = nvx_remote_create(&m->pr_remote, &ro);
		if (rc || !m->pr_remote) {
			return rc ? rc : -ENOMEM;
		}
		m->t.pr_acquire = l_pr_acquire;
	}
	return 0;
}

static void
rv_madd_done(struct rv_req *r)
{
	struct rv_madd *a = r->arg;

	if (!a->moved) {
		rv_member_release(&a->m); /* failed, or an existing connection was reused */
	}
	if (r->rc) {
		spdk_jsonrpc_send_error_response(a->req, r->rc, spdk_strerror(-r->rc));
	} else {
		spdk_jsonrpc_send_bool_response(a->req, true);
	}
	free(a);
	free(r);
}

/* Same member target: the same local shard, or the same remote address. */
static bool
rv_same_target(const struct rv_member *a, const struct rv_member *b)
{
	if (a->shard || b->shard) {
		return a->shard && b->shard && strcmp(a->shard, b->shard) == 0;
	}
	return a->trid && b->trid && strcmp(a->trid, b->trid) == 0;
}

/* Member id is in some PG of the Nexus (any state). Called with X.vlock held. */
static bool
rv_id_in_use(struct rv_vol *v, uint32_t id)
{
	struct nvx_nexus_member_info mi[NVX_NEXUS_MAX_MEMBERS];

	for (uint32_t pg = 0; pg < v->pg_count; pg++) {
		int c = nvx_nexus_get_members(v->nexus, pg, mi, NVX_NEXUS_MAX_MEMBERS);

		for (int k = 0; k < c; k++) {
			if (mi[k].id == id) {
				return true;
			}
		}
	}
	return false;
}

static void
rv_madd_run(struct rv_req *r)
{
	struct rv_madd *a = r->arg;
	struct rv_vol *v = r->v;
	struct rv_member *slot = NULL;
	bool append = false;
	uint32_t i;
	int rc;

	/*
	 * Already connected for another PG (striped volumes, or a node that replaces a member
	 * in several PGs): reuse that connection. Never connect a second time first: SPDK
	 * shares one controller per address within the process, so dropping the duplicate
	 * would detach the controller the existing member still uses.
	 */
	ABT_mutex_lock(X.vlock);
	for (i = 0; i < v->nmem; i++) {
		if (v->mem[i].id == a->m.id && rv_same_target(&v->mem[i], &a->m)) {
			slot = &v->mem[i];
			rc = a->pg >= v->pg_count ? -EINVAL :
			     nvx_nexus_add_member(v->nexus, a->pg,
						  &(struct nvx_nexus_member){ .id = slot->id,
									      .local = slot->shard != NULL,
									      .target = slot->t });
			ABT_mutex_unlock(X.vlock);
			r->rc = rc; /* done() releases the unconnected claim in a->m */
			return;
		}
	}
	ABT_mutex_unlock(X.vlock);

	rc = rv_member_connect(v, &a->m);
	if (rc) {
		r->rc = rc;
		return;
	}
	ABT_mutex_lock(X.vlock);
	if (a->pg >= v->pg_count) {
		rc = -EINVAL;
		goto unlock;
	}
	for (i = 0; i < v->nmem; i++) {
		if (v->mem[i].id != a->m.id) {
			continue;
		}
		if (rv_same_target(&v->mem[i], &a->m)) {
			/* Added concurrently while we connected: keep both rather than detach. */
			rc = -EEXIST;
			a->moved = true; /* leak the duplicate connection instead of breaking the shared one */
			goto unlock;
		}
		if (rv_id_in_use(v, a->m.id)) {
			rc = -EEXIST;
			goto unlock;
		}
		/*
		 * The id was retired (in no PG any more) and now names another node: replace the
		 * stale connection in place. Slots never move: a local shard's target points at
		 * its slot.
		 */
		rv_member_release(&v->mem[i]);
		slot = &v->mem[i];
		break;
	}
	if (!slot) {
		if (v->nmem >= RV_MAX_MEMBERS) {
			rc = -ENOSPC;
			goto unlock;
		}
		slot = &v->mem[v->nmem];
		append = true;
	}
	*slot = a->m;
	if (slot->shard) {
		slot->t.ctx = slot;
		if (slot->pr_remote) {
			slot->t.pr_acquire = l_pr_acquire;
		}
	}
	a->moved = !append; /* a replaced slot keeps the new connection even if the add fails */
	rc = nvx_nexus_add_member(v->nexus, a->pg,
				  &(struct nvx_nexus_member){ .id = slot->id,
							      .local = slot->shard != NULL,
							      .target = slot->t });
	if (rc) {
		if (append) {
			if (slot->shard) {
				slot->t.ctx = &a->m;
				if (slot->pr_remote) {
					slot->t.pr_acquire = NULL;
				}
			}
			memset(slot, 0, sizeof(*slot));
		}
		goto unlock;
	}
	if (append) {
		v->nmem++;
	}
	a->moved = true;
unlock:
	ABT_mutex_unlock(X.vlock);
	r->rc = rc;
}

struct rpc_add_member {
	char *name;
	uint32_t pg;
	struct rpc_member member;
};

static const struct spdk_json_object_decoder rpc_add_member_fields[] = {
	{"name", offsetof(struct rpc_add_member, name), spdk_json_decode_string, false},
	{"pg", offsetof(struct rpc_add_member, pg), spdk_json_decode_uint32, false},
	{"member", offsetof(struct rpc_add_member, member), decode_member, false},
};

static void
rpc_nvx_rvol_add_member(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	struct rpc_add_member p = {};
	struct rv_vol *v;
	struct rv_madd *a;
	struct rv_req *r;
	int rc;

	if (spdk_json_decode_object(params, rpc_add_member_fields, SPDK_COUNTOF(rpc_add_member_fields), &p)) {
		spdk_jsonrpc_send_error_response(req, SPDK_JSONRPC_ERROR_INVALID_PARAMS, "Invalid parameters");
		return;
	}
	v = rv_by_name(p.name);
	free(p.name);
	if (!v) {
		free(p.member.shard);
		free(p.member.trid);
		free(p.member.pr_trid);
		spdk_jsonrpc_send_error_response(req, -ENOENT, spdk_strerror(ENOENT));
		return;
	}
	a = calloc(1, sizeof(*a));
	r = calloc(1, sizeof(*r));
	if (!a || !r) {
		free(a);
		free(r);
		free(p.member.shard);
		free(p.member.trid);
		free(p.member.pr_trid);
		spdk_jsonrpc_send_error_response(req, -ENOMEM, spdk_strerror(ENOMEM));
		return;
	}
	rc = rv_member_claim(&a->m, &p.member);
	free(p.member.shard);
	free(p.member.trid);
	free(p.member.pr_trid);
	if (rc) {
		free(a);
		free(r);
		spdk_jsonrpc_send_error_response(req, rc, spdk_strerror(-rc));
		return;
	}
	a->req = req;
	a->pg = p.pg;
	rv_submit(r, rv_madd_run, rv_madd_done, v, a);
}
SPDK_RPC_REGISTER("nvx_rvol_add_member", rpc_nvx_rvol_add_member, SPDK_RPC_RUNTIME)

struct rpc_member_op {
	char *name;
	uint32_t pg;
	uint32_t id;
	uint32_t keep;
};

static const struct spdk_json_object_decoder rpc_member_op_dec[] = {
	{"name", offsetof(struct rpc_member_op, name), spdk_json_decode_string, false},
	{"pg", offsetof(struct rpc_member_op, pg), spdk_json_decode_uint32, false},
	{"id", offsetof(struct rpc_member_op, id), spdk_json_decode_uint32, false},
	{"keep", offsetof(struct rpc_member_op, keep), spdk_json_decode_uint32, true},
};

enum rv_mop_kind { RV_MOP_REMOVE, RV_MOP_EJECT, RV_MOP_RETIRE };

struct rv_mop {
	struct spdk_jsonrpc_request *req;
	uint32_t pg;
	uint32_t id;
	uint32_t keep;
	enum rv_mop_kind kind;
};

static void
rv_mop_done(struct rv_req *r)
{
	struct rv_mop *o = r->arg;

	if (r->rc) {
		spdk_jsonrpc_send_error_response(o->req, r->rc, spdk_strerror(-r->rc));
	} else {
		spdk_jsonrpc_send_bool_response(o->req, true);
	}
	free(o);
	free(r);
}

static void
rv_mop_run(struct rv_req *r)
{
	struct rv_mop *o = r->arg;
	struct rv_vol *v = r->v;
	int rc;

	ABT_mutex_lock(X.vlock);
	switch (o->kind) {
	case RV_MOP_EJECT:
		rc = nvx_nexus_eject_member(v->nexus, o->pg, o->id);
		break;
	case RV_MOP_RETIRE:
		/* Phase 3.3: eject (if in sync and enough others are) and remove in one step. */
		rc = nvx_nexus_retire_member(v->nexus, o->pg, o->id, o->keep);
		break;
	default:
		/* If it is still a member of another PG it stays connected in v->mem. */
		rc = nvx_nexus_remove_member(v->nexus, o->pg, o->id);
		break;
	}
	ABT_mutex_unlock(X.vlock);
	r->rc = rc;
}

static void
rpc_rvol_member_op(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params, enum rv_mop_kind kind)
{
	struct rpc_member_op p = {};
	struct rv_vol *v;
	struct rv_mop *o;
	struct rv_req *r;

	if (spdk_json_decode_object(params, rpc_member_op_dec, SPDK_COUNTOF(rpc_member_op_dec), &p)) {
		spdk_jsonrpc_send_error_response(req, SPDK_JSONRPC_ERROR_INVALID_PARAMS, "Invalid parameters");
		return;
	}
	v = rv_by_name(p.name);
	free(p.name);
	if (!v) {
		spdk_jsonrpc_send_error_response(req, -ENOENT, spdk_strerror(ENOENT));
		return;
	}
	o = calloc(1, sizeof(*o));
	r = calloc(1, sizeof(*r));
	if (!o || !r) {
		free(o);
		free(r);
		spdk_jsonrpc_send_error_response(req, -ENOMEM, spdk_strerror(ENOMEM));
		return;
	}
	o->req = req;
	o->pg = p.pg;
	o->id = p.id;
	o->kind = kind;
	o->keep = p.keep;
	rv_submit(r, rv_mop_run, rv_mop_done, v, o);
}

static void
rpc_nvx_rvol_remove_member(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	rpc_rvol_member_op(req, params, RV_MOP_REMOVE);
}
SPDK_RPC_REGISTER("nvx_rvol_remove_member", rpc_nvx_rvol_remove_member, SPDK_RPC_RUNTIME)

static void
rpc_nvx_rvol_eject_member(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	rpc_rvol_member_op(req, params, RV_MOP_EJECT);
}
SPDK_RPC_REGISTER("nvx_rvol_eject_member", rpc_nvx_rvol_eject_member, SPDK_RPC_RUNTIME)

/* nvx_rvol_retire_member {name, pg, id, keep}: Phase 3.3 make-before-break removal. */
static void
rpc_nvx_rvol_retire_member(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	rpc_rvol_member_op(req, params, RV_MOP_RETIRE);
}
SPDK_RPC_REGISTER("nvx_rvol_retire_member", rpc_nvx_rvol_retire_member, SPDK_RPC_RUNTIME)

/* ---------------------------------------------------------------- module */
static int
rv_init(void)
{
	spdk_io_device_register(&X, rv_ch_create, rv_ch_destroy, 0, "nvx_rvol");
	if (pthread_create(&X.thr, NULL, rv_thread, NULL) != 0) {
		spdk_io_device_unregister(&X, NULL);
		return -EAGAIN;
	}
	X.started = true;
	return 0;
}

static void
rv_fini(void)
{
	if (X.started) {
		pthread_mutex_lock(&X.mu);
		X.stop = true;
		pthread_cond_signal(&X.cv);
		pthread_mutex_unlock(&X.mu);
		pthread_join(X.thr, NULL);
		X.started = false;
	}
	spdk_io_device_unregister(&X, NULL);
}
