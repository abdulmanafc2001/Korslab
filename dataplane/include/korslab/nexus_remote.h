/*
 * Remote Nexus member (spec 5.4, Phase 2 M3): a volume shard on another node, reached with
 * the SPDK NVMe/TCP initiator. It implements struct nvx_nexus_target, including the
 * asynchronous start_write / start_flush / wait forms, so a Nexus fan-out sends a write to
 * every remote member before any of them completes.
 *
 * Threading: like the Nexus, single-owner. Every call, including the completion polling
 * inside wait(), runs on the one thread that owns the Nexus (never a reactor: wait()
 * blocks up to io_timeout_ms). The thread need not be an SPDK thread. Connects and
 * disconnects never wait for the peer: a frozen node (TCP alive, no replies) must not
 * stall the other members.
 *
 *   - Header and data digests (CRC32C) are on unless opts.no_digest or TLS is used.
 *   - A command that is not complete after io_timeout_ms fails the connection: the I/O
 *     queue pair is freed (aborting every outstanding command, so no buffer is touched
 *     afterwards) and every command fails with -EIO until nvx_remote_connect() succeeds.
 *     The Nexus ejects the member on that error.
 *   - FUA writes are a write followed by a flush: the NVMe-oF target does not pass FUA to
 *     the shard's bdev.
 *
 * Known limit: a write that already reached the remote target when the connection failed
 * may still be applied there later. Persistent-reservation fencing (M5) closes that gap.
 */
#ifndef NVX_NEXUS_REMOTE_H
#define NVX_NEXUS_REMOTE_H

#include "korslab/nexus.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct nvx_remote;

struct nvx_remote_opts {
	const char *trid;          /* "trtype:TCP adrfam:IPv4 traddr:... trsvcid:... subnqn:..." */
	uint32_t nsid;             /* 0: namespace 1 */
	uint32_t io_timeout_ms;    /* 0: 5000 */
	bool no_digest;            /* turn header and data digests off */
};

struct nvx_remote_stats {
	uint64_t reads, writes, flushes;
	uint64_t errors;           /* commands completed with an NVMe error */
	uint64_t timeouts;         /* connections failed by io_timeout */
	uint64_t connects, connect_failures, disconnects;
	uint64_t conflicts;        /* commands refused: another host holds the reservation */
	uint64_t pr_acquires;      /* nvx_remote_pr_acquire calls */
	uint64_t pr_stale;         /* ... that found a newer key holding the namespace */
	bool tls;                  /* the last connect used TLS */
};

/*
 * Allocate a remote member and connect it, waiting up to 5 s. The member exists even when
 * the first connect fails (*out is set, the error returned): it is then disconnected and
 * every I/O fails with -EIO until nvx_remote_connect() succeeds. -EINVAL: unparsable trid.
 */
int nvx_remote_create(struct nvx_remote **out, const struct nvx_remote_opts *opts);
void nvx_remote_destroy(struct nvx_remote *r);
/*
 * (Re)connect without blocking: starts a connect, or reports the one in progress
 * (nvx_remote_poll_all advances it). 0: connected; -EINPROGRESS: not yet; else failed.
 */
int nvx_remote_connect(struct nvx_remote *r);
bool nvx_remote_connected(const struct nvx_remote *r);
/* Namespace size in 4 KiB blocks (0 while disconnected). */
uint64_t nvx_remote_blocks(const struct nvx_remote *r);
/* The target callbacks, ctx = r. */
void nvx_remote_target(struct nvx_remote *r, struct nvx_nexus_target *t);
/*
 * Poll completions of every remote of this thread, and their admin queues (keep alive)
 * at most every 100 ms. Call it in loops that wait for something else (e.g. a local
 * member), so remote transfers keep moving.
 */
void nvx_remote_poll_all(void);
/*
 * While a wait polls, call yield(ctx) instead of spinning (e.g. an Argobots ULT
 * ABT_thread_yield). NULL restores busy-polling.
 */
void nvx_remote_set_yield(void (*yield)(void *ctx), void *ctx);
/*
 * Fencing (spec 10.1). Every connection carries this node's NVMe host identifier, which
 * owns its reservations: nvx_remote_set_host_id sets it (a UUID string, stable across
 * restarts so persisted reservations stay ours) before the first connect; -EBUSY if a
 * different one is already in use. Unset, a random one is made for the process.
 */
int nvx_remote_set_host_id(const char *uuid);
void nvx_remote_get_host_id(char out[37]);
/*
 * TLS 1.3 (Phase 3 step 3.7). Remotes at one of these addresses ("host:port") connect with
 * TLS and the keyring key named psk; all others connect in clear. Read at every connect, so
 * a node that switches is reached on the next reconnect. Digests are off under TLS, whose
 * AES-GCM already authenticates every byte. psk NULL: connects to these addresses fail.
 */
#define NVX_REMOTE_TLS_ADDRS 4096u
int nvx_remote_set_tls(const char *psk, const char *const *addrs, size_t n);
/*
 * Make this host, with key `key` (> 0), the Exclusive Access holder of the namespace:
 * register the key (replacing an older one of ours, persist through power loss), then
 * acquire the reservation, or preempt a holder with a smaller key. 0: it was already
 * held with this key; 1: taken now (free before, or held by a smaller key). -ESTALE: a
 * larger key holds it (or is ours): a newer Nexus owns the volume, nothing was changed.
 * Other errors drop the connection (the member is unreachable until it reconnects).
 * Commands refused for a reservation held elsewhere complete with -ESTALE.
 */
int nvx_remote_pr_acquire(struct nvx_remote *r, uint64_t key);
const char *nvx_remote_trid(const struct nvx_remote *r);
void nvx_remote_get_stats(const struct nvx_remote *r, struct nvx_remote_stats *st);

#endif
