/*
 * Remote Nexus member over the SPDK NVMe/TCP initiator (see korslab/nexus_remote.h).
 */
#include "korslab/nexus_remote.h"

#include "spdk/env.h"
#include "spdk/keyring.h"
#include "spdk/log.h"
#include "spdk/nvme.h"
#include "spdk/string.h"
#include "spdk/util.h"
#include "spdk/uuid.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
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
	struct spdk_key *psk;        /* referenced by copts, or NULL */
	struct slot slot[NSLOT];
	uint32_t next;
	struct nvx_remote_stats st;
	TAILQ_ENTRY(nvx_remote) link;
};

/*
 * This node's NVMe host identifier (spec 10.1): reservations belong to it, so it must be the
 * same in every connection and survive restarts (PTPL). Set once, before the first connect.
 */
static pthread_mutex_t g_hostid_lock = PTHREAD_MUTEX_INITIALIZER;
static struct spdk_uuid g_hostid;      /* configured */
static bool g_hostid_set;
static struct spdk_uuid g_hostid_tmp;  /* until then: one for this process */
static bool g_hostid_tmp_made;

int
nvx_remote_set_host_id(const char *uuid)
{
	struct spdk_uuid u;
	int rc = 0;

	if (!uuid || spdk_uuid_parse(&u, uuid) != 0 || spdk_uuid_is_null(&u)) {
		return -EINVAL;
	}
	pthread_mutex_lock(&g_hostid_lock);
	if (g_hostid_set && spdk_uuid_compare(&u, &g_hostid) != 0) {
		rc = -EBUSY;
	} else {
		g_hostid = u;
		g_hostid_set = true;
	}
	pthread_mutex_unlock(&g_hostid_lock);
	return rc;
}

void
nvx_remote_get_host_id(char out[SPDK_UUID_STRING_LEN])
{
	pthread_mutex_lock(&g_hostid_lock);
	if (g_hostid_set) {
		spdk_uuid_fmt_lower(out, SPDK_UUID_STRING_LEN, &g_hostid);
	} else {
		/* Not configured (yet): one for this process; reservations do not survive a restart. */
		if (!g_hostid_tmp_made) {
			spdk_uuid_generate(&g_hostid_tmp);
			g_hostid_tmp_made = true;
		}
		spdk_uuid_fmt_lower(out, SPDK_UUID_STRING_LEN, &g_hostid_tmp);
	}
	pthread_mutex_unlock(&g_hostid_lock);
}

/* TLS (nvx_remote_set_tls), under g_hostid_lock. */
static char *g_tls_psk;
static char **g_tls_addr;
static size_t g_tls_naddr;

static void
free_strs(char **s, size_t n)
{
	for (size_t i = 0; s && i < n; i++) {
		free(s[i]);
	}
	free(s);
}

int
nvx_remote_set_tls(const char *psk, const char *const *addrs, size_t n)
{
	char *name = psk ? strdup(psk) : NULL, *oldname;
	char **copy = calloc(n ? n : 1, sizeof(*copy)), **old;
	size_t oldn;

	if (!copy || (psk && !name)) {
		free(copy);
		free(name);
		return -ENOMEM;
	}
	for (size_t i = 0; i < n; i++) {
		if (!(copy[i] = strdup(addrs[i]))) {
			free_strs(copy, n);
			free(name);
			return -ENOMEM;
		}
	}
	pthread_mutex_lock(&g_hostid_lock);
	old = g_tls_addr;
	oldn = g_tls_naddr;
	oldname = g_tls_psk;
	g_tls_addr = copy;
	g_tls_naddr = n;
	g_tls_psk = name;
	pthread_mutex_unlock(&g_hostid_lock);
	free_strs(old, oldn);
	free(oldname);
	return 0;
}

/* Does this address use TLS, and if so with which key? *key is NULL when it is missing. */
static bool
tls_for(const struct spdk_nvme_transport_id *trid, struct spdk_key **key)
{
	char addr[SPDK_NVMF_TRADDR_MAX_LEN + SPDK_NVMF_TRSVCID_MAX_LEN + 2];
	bool tls = false;

	*key = NULL;
	snprintf(addr, sizeof(addr), "%s:%s", trid->traddr, trid->trsvcid);
	pthread_mutex_lock(&g_hostid_lock);
	for (size_t i = 0; i < g_tls_naddr && !tls; i++) {
		tls = strcmp(g_tls_addr[i], addr) == 0;
	}
	if (tls && g_tls_psk) {
		*key = spdk_keyring_get_key(g_tls_psk);
	}
	pthread_mutex_unlock(&g_hostid_lock);
	return tls;
}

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
	SPDK_NOTICELOG("korslab remote %s: connected%s\n", r->trid_str, r->st.tls ? " (TLS)" : "");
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
	if (r->psk) {
		spdk_keyring_put_key(r->psk);
	}
	r->st.tls = tls_for(&r->trid, &r->psk);
	if (r->st.tls && !r->psk) {
		SPDK_ERRLOG("korslab remote %s: needs TLS, but this node has no key\n", r->trid_str);
		r->st.connect_failures++;
		return -ENOKEY;
	}
	r->copts.tls_psk = r->psk;
	r->copts.header_digest = r->digest && !r->st.tls;
	r->copts.data_digest = r->digest && !r->st.tls;
	r->copts.keep_alive_timeout_ms = 10000;
	{
		char id[SPDK_UUID_STRING_LEN];
		struct spdk_uuid u;

		nvx_remote_get_host_id(id);
		spdk_uuid_parse(&u, id);
		memcpy(r->copts.extended_host_id, &u, sizeof(r->copts.extended_host_id));
		snprintf(r->copts.hostnqn, sizeof(r->copts.hostnqn), "nqn.2014-08.org.nvmexpress:uuid:%s", id);
	}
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
	if (r->psk) {
		spdk_keyring_put_key(r->psk);
	}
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
		/* An online shard grow sends Namespace Attribute Changed; SPDK re-identifies
		 * the namespace on the AEN, so pick up the new size for range checks. */
		if (r->qp && r->ns) {
			r->blocks = spdk_nvme_ns_get_num_sectors(r->ns);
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
		/* Another host holds the namespace's reservation: we were fenced (spec 10.1). */
		if (cpl->status.sct == SPDK_NVME_SCT_GENERIC && cpl->status.sc == SPDK_NVME_SC_RESERVATION_CONFLICT) {
			r->st.conflicts++;
			s->rc = -ESTALE;
		} else {
			s->rc = -EIO;
		}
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
		/* Process a pending resize AEN now instead of failing the first I/O. */
		if (r->ctrlr) {
			(void)spdk_nvme_ctrlr_process_admin_completions(r->ctrlr);
		}
		if (r->ns) {
			r->blocks = spdk_nvme_ns_get_num_sectors(r->ns);
		}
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
		if (r->ctrlr) {
			(void)spdk_nvme_ctrlr_process_admin_completions(r->ctrlr);
		}
		if (r->ns) {
			r->blocks = spdk_nvme_ns_get_num_sectors(r->ns);
		}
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

/* ---------------------------------------------------------------- reservations (spec 10.1) */
enum pr_op { PR_REGISTER, PR_ACQUIRE, PR_PREEMPT, PR_REPORT };

struct pr_report {
	struct spdk_nvme_reservation_status_extended_data h;
	struct spdk_nvme_registered_ctrlr_extended_data c[16];
};

/* One reservation command, waited for. A conflict comes back as -ESTALE (cmd_done). */
static int
pr_cmd(struct nvx_remote *r, enum pr_op op, uint64_t a, uint64_t b, struct pr_report *rep, bool ptpl)
{
	struct spdk_nvme_reservation_register_data reg = { .crkey = 0, .nrkey = a };
	struct spdk_nvme_reservation_acquire_data acq = { .crkey = a, .prkey = b };
	struct slot *s;
	uint64_t tag;
	int rc;

	if (!r->qp) {
		return -EIO;
	}
	if ((rc = slot_wait(r, &tag, &s))) {
		return rc;
	}
	switch (op) {
	case PR_REGISTER:
		/* Register, or replace whatever key this host had (IEKEY); persist through power loss. */
		rc = spdk_nvme_ns_cmd_reservation_register(r->ns, r->qp, &reg, true, SPDK_NVME_RESERVE_REPLACE_KEY,
				ptpl ? SPDK_NVME_RESERVE_PTPL_PERSIST_POWER_LOSS : SPDK_NVME_RESERVE_PTPL_NO_CHANGES,
				cmd_done, s);
		break;
	case PR_ACQUIRE:
	case PR_PREEMPT:
		rc = spdk_nvme_ns_cmd_reservation_acquire(r->ns, r->qp, &acq, false,
				op == PR_ACQUIRE ? SPDK_NVME_RESERVE_ACQUIRE : SPDK_NVME_RESERVE_PREEMPT,
				SPDK_NVME_RESERVE_EXCLUSIVE_ACCESS, cmd_done, s);
		break;
	default:
		memset(rep, 0, sizeof(*rep));
		rc = spdk_nvme_ns_cmd_reservation_report(r->ns, r->qp, rep, sizeof(*rep), cmd_done, s);
	}
	if ((rc = submit_rc(r, s, rc))) {
		return rc;
	}
	return r_wait(r, tag);
}

/* Who holds the namespace: *rtype 0 = nobody; else *hkey and whether it is this host. */
static int
pr_state(struct nvx_remote *r, uint8_t *rtype, uint64_t *hkey, bool *mine, uint64_t *mykey)
{
	struct pr_report rep;
	struct spdk_uuid me;
	char id[SPDK_UUID_STRING_LEN];
	uint32_t n;
	int rc;

	if ((rc = pr_cmd(r, PR_REPORT, 0, 0, &rep, false))) {
		return rc;
	}
	nvx_remote_get_host_id(id);
	spdk_uuid_parse(&me, id);
	*rtype = rep.h.data.rtype;
	*hkey = 0;
	*mine = false;
	*mykey = 0;
	n = rep.h.data.regctl < 16 ? rep.h.data.regctl : 16;
	for (uint32_t i = 0; i < n; i++) {
		bool self = memcmp(rep.c[i].hostid, &me, sizeof(rep.c[i].hostid)) == 0;

		if (self) {
			*mykey = rep.c[i].rkey;
		}
		if (rep.c[i].rcsts.status) {
			*hkey = rep.c[i].rkey;
			*mine = self;
		}
	}
	return 0;
}

int
nvx_remote_pr_acquire(struct nvx_remote *r, uint64_t key)
{
	bool ptpl = true, changed = false;
	int rc = -EIO;

	if (!r || key == 0) {
		return -EINVAL;
	}
	r->st.pr_acquires++;
	if (!r->qp && (rc = connect_wait(r, CREATE_WAIT_MS))) {
		return rc;
	}
	for (int attempt = 0; attempt < 5; attempt++) {
		uint64_t hkey, mykey;
		uint8_t rtype;
		bool mine;

		if ((rc = pr_state(r, &rtype, &hkey, &mine, &mykey))) {
			break;
		}
		if (rtype && mine && hkey == key && rtype == SPDK_NVME_RESERVE_EXCLUSIVE_ACCESS) {
			return changed ? 1 : 0;
		}
		/* A larger key, held or only registered by us, belongs to a newer Nexus: never undo it. */
		if ((rtype && hkey > key) || (rtype && hkey == key && !mine) || mykey > key) {
			r->st.pr_stale++;
			return -ESTALE;
		}
		rc = pr_cmd(r, PR_REGISTER, key, 0, NULL, ptpl);
		if (rc == -EIO && ptpl) {
			/* The target cannot persist reservations: hold it anyway, but say so. */
			SPDK_ERRLOG("korslab remote %s: no persist-through-power-loss, reservation is not durable\n",
				    r->trid_str);
			ptpl = false;
			rc = pr_cmd(r, PR_REGISTER, key, 0, NULL, false);
		}
		if (rc) {
			break;
		}
		/* Acquire when free; otherwise preempt the older holder (its registration goes too). */
		changed = true;
		if (rtype && mine) {
			continue;       /* ours, under an older key of this host: the register replaced it */
		}
		rc = pr_cmd(r, rtype ? PR_PREEMPT : PR_ACQUIRE, key, hkey, NULL, false);
		if (rc && rc != -ESTALE) {
			break;
		}
		/* -ESTALE here: the holder changed meanwhile; look again. */
	}
	if (rc == 0 || rc == -ESTALE) {
		rc = -EAGAIN;   /* never settled */
	}
	SPDK_ERRLOG("korslab remote %s: reservation for key %" PRIu64 " failed (%s)\n", r->trid_str, key,
		    spdk_strerror(-rc));
	/* Treat the member as unreachable: it reconnects and tries again later. */
	fail_conn(r, "reservation");
	return rc;
}

static int
r_pr_acquire(void *ctx, uint64_t key)
{
	return nvx_remote_pr_acquire(ctx, key);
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
	t->pr_acquire = r_pr_acquire;
}
