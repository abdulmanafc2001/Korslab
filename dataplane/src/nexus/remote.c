/*
 * Remote Nexus member over the SPDK NVMe/TCP initiator (see korslab/nexus_remote.h).
 */
#include "korslab/nexus_remote.h"

#include "spdk/env.h"
#include "spdk/log.h"
#include "spdk/nvme.h"
#include "spdk/string.h"
#include "spdk/util.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/queue.h>
#include <time.h>

#define NSLOT            1024u  /* commands in flight per remote (a write batch) */
#define DEFAULT_TIMEOUT  5000u
#define ADMIN_POLL_MS    100u
#define CREATE_WAIT_MS   5000u  /* nvx_remote_create waits this long for the first connect */

struct slot {
	struct nvx_remote *r;
	uint32_t gen;
	bool used;
	bool done;
	bool then_flush;           /* FUA: flush once the write completed */
	int rc;
	uint64_t deadline_ms;
};

struct nvx_remote {
	char *trid_str;
	struct spdk_nvme_transport_id trid;
	uint32_t nsid;
	uint32_t timeout_ms;
	bool digest;
	struct spdk_nvme_ctrlr *ctrlr;
	struct spdk_nvme_ns *ns;
	struct spdk_nvme_qpair *qp;  /* NULL while disconnected */
	uint64_t blocks;
	uint64_t last_admin_ms;
	/* Connect in progress (never blocks the thread): probe context and its result. */
	struct spdk_nvme_ctrlr_opts copts;    /* the probe's cb_ctx: attach_cb finds r from it */
	struct spdk_nvme_probe_ctx *probe;
	struct spdk_nvme_ctrlr *attached;
	struct slot slot[NSLOT];
	uint32_t next;
	struct nvx_remote_stats st;
	TAILQ_ENTRY(nvx_remote) link;
};

/* Every remote of the owner thread (one Nexus thread per process). */
TAILQ_HEAD(remote_list, nvx_remote);
static __thread struct remote_list g_remotes;
static __thread bool g_remotes_init;
/* Controllers being detached in the background, polled by nvx_remote_poll_all(). */
static __thread struct spdk_nvme_detach_ctx *g_detach;
/* Optional cooperative yield while waiting (NULL: busy-poll). */
static __thread void (*g_yield)(void *ctx);
static __thread void *g_yield_ctx;

void
nvx_remote_set_yield(void (*yield)(void *ctx), void *ctx)
{
	g_yield = yield;
	g_yield_ctx = ctx;
}

static void
remote_yield(void)
{
	if (g_yield) {
		g_yield(g_yield_ctx);
	}
}

static struct remote_list *
remotes(void)
{
	if (!g_remotes_init) {
		TAILQ_INIT(&g_remotes);
		g_remotes_init = true;
	}
	return &g_remotes;
}

static uint64_t
now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/* ---------------------------------------------------------------- connection */
static void
fail_conn(struct nvx_remote *r, const char *why)
{
	if (!r->qp) {
		return;
	}
	SPDK_ERRLOG("korslab remote %s: connection failed (%s)\n", r->trid_str, why);
	/* Aborts every outstanding command; the transport touches no buffer afterwards. */
	spdk_nvme_ctrlr_free_io_qpair(r->qp);
	r->qp = NULL;
	r->ns = NULL;
	r->blocks = 0;
	r->st.disconnects++;
	for (uint32_t i = 0; i < NSLOT; i++) {
		if (r->slot[i].used && !r->slot[i].done) {
			r->slot[i].done = true;
			r->slot[i].rc = -EIO;
		}
	}
}

/*
 * Give the controller up without waiting for the peer: a graceful detach sends a shutdown
 * over the admin queue and waits for the answer, forever when the peer is frozen (alive
 * TCP, no replies). Failing it first makes the detach local; it then finishes in the
 * background.
 */
static void
release_ctrlr(struct spdk_nvme_ctrlr *c)
{
	spdk_nvme_ctrlr_fail(c);
	if (spdk_nvme_detach_async(c, &g_detach) != 0) {
		SPDK_ERRLOG("korslab remote: detach failed\n");
	}
}

static void
drop_ctrlr(struct nvx_remote *r)
{
	fail_conn(r, "closing");
	if (r->ctrlr) {
		release_ctrlr(r->ctrlr);
		r->ctrlr = NULL;
	}
}

static void
attach_cb(void *cb_ctx, const struct spdk_nvme_transport_id *trid, struct spdk_nvme_ctrlr *ctrlr,
	  const struct spdk_nvme_ctrlr_opts *opts)
{
	struct nvx_remote *r = SPDK_CONTAINEROF(cb_ctx, struct nvx_remote, copts);

	(void)trid;
	(void)opts;
	r->attached = ctrlr;
}

/* The controller is attached: check the namespace and open the I/O queue pair. */
static int
connect_finish(struct nvx_remote *r)
{
	struct spdk_nvme_ns *ns;

	r->ctrlr = r->attached;
	r->attached = NULL;
	ns = spdk_nvme_ctrlr_get_ns(r->ctrlr, r->nsid);
	if (!ns || !spdk_nvme_ns_is_active(ns) || spdk_nvme_ns_get_sector_size(ns) != NVX_BLOCK_SIZE) {
		SPDK_ERRLOG("korslab remote %s: namespace %u missing or not 4 KiB blocks\n", r->trid_str, r->nsid);
		drop_ctrlr(r);
		r->st.connect_failures++;
		return -ENODEV;
	}
	{
		struct spdk_nvme_io_qpair_opts qo;

		/* Requests beyond the queue depth wait in the driver: room for a whole batch. */
		spdk_nvme_ctrlr_get_default_io_qpair_opts(r->ctrlr, &qo, sizeof(qo));
		qo.io_queue_requests = qo.io_queue_requests > 2 * NSLOT ? qo.io_queue_requests : 2 * NSLOT;
		r->qp = spdk_nvme_ctrlr_alloc_io_qpair(r->ctrlr, &qo, sizeof(qo));
	}
	if (!r->qp) {
		drop_ctrlr(r);
		r->st.connect_failures++;
		return -ENOMEM;
	}
	r->ns = ns;
	r->blocks = spdk_nvme_ns_get_num_sectors(ns);
	r->last_admin_ms = now_ms();
	r->st.connects++;
	SPDK_NOTICELOG("korslab remote %s: connected\n", r->trid_str);
	return 0;
}

/* Advance a connect in progress: 0 connected, -EINPROGRESS still going, or the failure. */
static int
connect_poll(struct nvx_remote *r)
{
	if (spdk_nvme_probe_poll_async(r->probe) == -EAGAIN) {
		return -EINPROGRESS;
	}
	r->probe = NULL;
	if (!r->attached) {
		r->st.connect_failures++;
		return -ECONNREFUSED;
	}
	return connect_finish(r);
}

int
nvx_remote_connect(struct nvx_remote *r)
{
	if (!r) {
		return -EINVAL;
	}
	if (r->qp) {
		return 0;
	}
	if (r->probe) {
		return connect_poll(r);
	}
	drop_ctrlr(r);
	spdk_nvme_ctrlr_get_default_ctrlr_opts(&r->copts, sizeof(r->copts));
	r->copts.header_digest = r->digest;
	r->copts.data_digest = r->digest;
	r->copts.keep_alive_timeout_ms = 10000;
	r->attached = NULL;
	r->probe = spdk_nvme_connect_async(&r->trid, &r->copts, attach_cb);
	if (!r->probe) {
		r->st.connect_failures++;
		return -ECONNREFUSED;
	}
	return connect_poll(r);
}

/* Connect and wait for the outcome, up to ms; other remotes keep being polled. */
static int
connect_wait(struct nvx_remote *r, uint32_t ms)
{
	uint64_t end = now_ms() + ms;
	int rc = nvx_remote_connect(r);

	while (rc == -EINPROGRESS && now_ms() < end) {
		nvx_remote_poll_all();
		rc = r->qp ? 0 : r->probe ? -EINPROGRESS : -ECONNREFUSED;
		if (rc == -EINPROGRESS && now_ms() < end) {
			remote_yield();
		}
	}
	return rc == -EINPROGRESS ? -ETIMEDOUT : rc;
}

bool
nvx_remote_connected(const struct nvx_remote *r)
{
	return r && r->qp;
}

uint64_t
nvx_remote_blocks(const struct nvx_remote *r)
{
	return r && r->qp ? r->blocks : 0;
}

int
nvx_remote_create(struct nvx_remote **out, const struct nvx_remote_opts *opts)
{
	struct nvx_remote *r;

	if (!out || !opts || !opts->trid) {
		return -EINVAL;
	}
	*out = NULL;
	r = calloc(1, sizeof(*r));
	if (!r || !(r->trid_str = strdup(opts->trid))) {
		free(r);
		return -ENOMEM;
	}
	if (spdk_nvme_transport_id_parse(&r->trid, opts->trid) != 0 || !r->trid.subnqn[0]) {
		free(r->trid_str);
		free(r);
		return -EINVAL;
	}
	r->nsid = opts->nsid ? opts->nsid : 1;
	r->timeout_ms = opts->io_timeout_ms ? opts->io_timeout_ms : DEFAULT_TIMEOUT;
	r->digest = !opts->no_digest;
	TAILQ_INSERT_TAIL(remotes(), r, link);
	*out = r;
	return connect_wait(r, CREATE_WAIT_MS);
}

void
nvx_remote_destroy(struct nvx_remote *r)
{
	if (!r) {
		return;
	}
	TAILQ_REMOVE(remotes(), r, link);
	/* A probe cannot be cancelled: let it end (its own timeouts bound it), then drop it. */
	while (r->probe && spdk_nvme_probe_poll_async(r->probe) == -EAGAIN) {
		remote_yield();
	}
	if (r->attached) {
		release_ctrlr(r->attached);
	}
	drop_ctrlr(r);
	free(r->trid_str);
	free(r);
}

const char *
nvx_remote_trid(const struct nvx_remote *r)
{
	return r ? r->trid_str : "";
}

void
nvx_remote_get_stats(const struct nvx_remote *r, struct nvx_remote_stats *st)
{
	if (r && st) {
		*st = r->st;
	}
}

/* ---------------------------------------------------------------- polling */
static void
poll_one(struct nvx_remote *r, uint64_t now)
{
	if (r->probe) {
		(void)connect_poll(r);
		return;
	}
	if (r->qp && spdk_nvme_qpair_process_completions(r->qp, 0) < 0) {
		fail_conn(r, "queue pair failed");
	}
	if (r->ctrlr && now - r->last_admin_ms >= ADMIN_POLL_MS) {
		r->last_admin_ms = now;
		if (spdk_nvme_ctrlr_process_admin_completions(r->ctrlr) < 0 || spdk_nvme_ctrlr_is_failed(r->ctrlr)) {
			fail_conn(r, "controller failed");
		}
	}
}

void
nvx_remote_poll_all(void)
{
	uint64_t now = now_ms();
	struct nvx_remote *r;

	TAILQ_FOREACH(r, remotes(), link) {
		poll_one(r, now);
	}
	if (g_detach && spdk_nvme_detach_poll_async(g_detach) != -EAGAIN) {
		g_detach = NULL;
	}
}

/* ---------------------------------------------------------------- commands */
static void
cmd_done(void *arg, const struct spdk_nvme_cpl *cpl)
{
	struct slot *s = arg;
	struct nvx_remote *r = s->r;

	if (spdk_nvme_cpl_is_error(cpl)) {
		r->st.errors++;
		s->rc = -EIO;
	} else if (s->then_flush && r->qp) {
		int rc;

		s->then_flush = false;
		r->st.flushes++;
		rc = spdk_nvme_ns_cmd_flush(r->ns, r->qp, cmd_done, s);
		if (rc == 0) {
			return;
		}
		s->rc = rc;
	}
	s->done = true;
}

static struct slot *
slot_get(struct nvx_remote *r, uint64_t *tag)
{
	for (uint32_t k = 0; k < NSLOT; k++) {
		uint32_t i = (r->next + k) % NSLOT;
		struct slot *s = &r->slot[i];

		if (!s->used) {
			r->next = (i + 1) % NSLOT;
			s->r = r;
			s->used = true;
			s->done = false;
			s->then_flush = false;
			s->rc = 0;
			s->gen++;
			s->deadline_ms = now_ms() + r->timeout_ms;
			*tag = (uint64_t)s->gen << 32 | i;
			return s;
		}
	}
	return NULL;
}

static int
submit_rc(struct nvx_remote *r, struct slot *s, int rc)
{
	if (rc) {
		s->used = false;
		if (rc == -ENXIO) {
			fail_conn(r, "submit");
		}
		return rc == -EINVAL ? -EINVAL : -EIO;
	}
	return 0;
}

static int
r_wait(void *ctx, uint64_t tag)
{
	struct nvx_remote *r = ctx;
	uint32_t i = (uint32_t)tag;
	struct slot *s;
	int rc;

	if (i >= NSLOT || !r->slot[i].used || r->slot[i].gen != (uint32_t)(tag >> 32)) {
		return -EINVAL;
	}
	s = &r->slot[i];
	while (!s->done) {
		uint64_t now = now_ms();

		/* Every remote: their transfers (R2T, data) only move while we poll them. */
		nvx_remote_poll_all();
		if (!s->done && now >= s->deadline_ms) {
			r->st.timeouts++;
			fail_conn(r, "I/O timeout");
		}
		if (!s->done) {
			remote_yield();
		}
	}
	rc = s->rc;
	s->used = false;
	return rc;
}

/*
 * A free command slot. With a yield set (concurrent ULTs) wait for one: -EBUSY would
 * read as a member failure and eject a healthy remote. The connection may fail meanwhile.
 */
static int
slot_wait(struct nvx_remote *r, uint64_t *tag, struct slot **out)
{
	for (;;) {
		if (!r->qp) {
			return -EIO;
		}
		if ((*out = slot_get(r, tag)) != NULL) {
			return 0;
		}
		if (!g_yield) {
			return -EBUSY;
		}
		nvx_remote_poll_all();
		remote_yield();
	}
}

static int
r_start_write(void *ctx, uint64_t lba, uint32_t nblocks, const void *buf, unsigned flags, uint64_t *tag)
{
	struct nvx_remote *r = ctx;
	struct slot *s;
	int rc;

	if (!r->qp) {
		return -EIO;
	}
	if (lba + nblocks > r->blocks) {
		return -EINVAL;
	}
	if ((rc = slot_wait(r, tag, &s))) {
		return rc;
	}
	s->then_flush = (flags & NVX_NEXUS_FUA) != 0;
	r->st.writes++;
	return submit_rc(r, s, spdk_nvme_ns_cmd_write(r->ns, r->qp, (void *)buf, lba, nblocks, cmd_done, s, 0));
}

static int
r_start_flush(void *ctx, uint64_t *tag)
{
	struct nvx_remote *r = ctx;
	struct slot *s;
	int rc;

	if (!r->qp) {
		return -EIO;
	}
	if ((rc = slot_wait(r, tag, &s))) {
		return rc;
	}
	r->st.flushes++;
	return submit_rc(r, s, spdk_nvme_ns_cmd_flush(r->ns, r->qp, cmd_done, s));
}

static int
r_read(void *ctx, uint64_t lba, uint32_t nblocks, void *buf)
{
	struct nvx_remote *r = ctx;
	struct slot *s;
	uint64_t tag;
	int rc;

	if (!r->qp) {
		return -EIO;
	}
	if (lba + nblocks > r->blocks) {
		return -EINVAL;
	}
	if ((rc = slot_wait(r, &tag, &s))) {
		return rc;
	}
	r->st.reads++;
	if ((rc = submit_rc(r, s, spdk_nvme_ns_cmd_read(r->ns, r->qp, buf, lba, nblocks, cmd_done, s, 0)))) {
		return rc;
	}
	return r_wait(r, tag);
}

static int
r_write(void *ctx, uint64_t lba, uint32_t nblocks, const void *buf, unsigned flags)
{
	uint64_t tag;
	int rc = r_start_write(ctx, lba, nblocks, buf, flags, &tag);

	return rc ? rc : r_wait(ctx, tag);
}

static int
r_flush(void *ctx)
{
	uint64_t tag;
	int rc = r_start_flush(ctx, &tag);

	return rc ? rc : r_wait(ctx, tag);
}

void
nvx_remote_target(struct nvx_remote *r, struct nvx_nexus_target *t)
{
	memset(t, 0, sizeof(*t));
	t->ctx = r;
	t->read = r_read;
	t->write = r_write;
	t->flush = r_flush;
	t->start_write = r_start_write;
	t->start_flush = r_start_flush;
	t->wait = r_wait;
}
