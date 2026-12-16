/*
 * Remote Nexus member (spec 5.4, Phase 2 M3): a volume shard on another node, reached with
 * the SPDK NVMe/TCP initiator. It implements struct sds_nexus_target, including the
 * asynchronous start_write / start_flush / wait forms, so a Nexus fan-out sends a write to
 * every remote member before any of them completes.
 *
 * Threading: like the Nexus, single-owner. Every call, including the completion polling
 * inside wait(), runs on the one thread that owns the Nexus (never a reactor: wait()
 * blocks up to io_timeout_ms). The thread need not be an SPDK thread. Connects and
 * disconnects never wait for the peer: a frozen node (TCP alive, no replies) must not
 * stall the other members.
 *
 *   - Header and data digests (CRC32C) are on unless opts.no_digest.
 *   - A command that is not complete after io_timeout_ms fails the connection: the I/O
 *     queue pair is freed (aborting every outstanding command, so no buffer is touched
 *     afterwards) and every command fails with -EIO until sds_remote_connect() succeeds.
 *     The Nexus ejects the member on that error.
 *   - FUA writes are a write followed by a flush: the NVMe-oF target does not pass FUA to
 *     the shard's bdev.
 *
 * Known limit: a write that already reached the remote target when the connection failed
 * may still be applied there later. Persistent-reservation fencing (M5) closes that gap.
 */
#ifndef SDS_NEXUS_REMOTE_H
#define SDS_NEXUS_REMOTE_H

#include "sds/nexus.h"

#include <stdbool.h>
#include <stdint.h>

struct sds_remote;

struct sds_remote_opts {
	const char *trid;          /* "trtype:TCP adrfam:IPv4 traddr:... trsvcid:... subnqn:..." */
	uint32_t nsid;             /* 0: namespace 1 */
	uint32_t io_timeout_ms;    /* 0: 5000 */
	bool no_digest;            /* turn header and data digests off */
};

struct sds_remote_stats {
	uint64_t reads, writes, flushes;
	uint64_t errors;           /* commands completed with an NVMe error */
	uint64_t timeouts;         /* connections failed by io_timeout */
	uint64_t connects, connect_failures, disconnects;
};

/*
 * Allocate a remote member and connect it, waiting up to 5 s. The member exists even when
 * the first connect fails (*out is set, the error returned): it is then disconnected and
 * every I/O fails with -EIO until sds_remote_connect() succeeds. -EINVAL: unparsable trid.
 */
int sds_remote_create(struct sds_remote **out, const struct sds_remote_opts *opts);
void sds_remote_destroy(struct sds_remote *r);
/*
 * (Re)connect without blocking: starts a connect, or reports the one in progress
 * (sds_remote_poll_all advances it). 0: connected; -EINPROGRESS: not yet; else failed.
 */
int sds_remote_connect(struct sds_remote *r);
bool sds_remote_connected(const struct sds_remote *r);
/* Namespace size in 4 KiB blocks (0 while disconnected). */
uint64_t sds_remote_blocks(const struct sds_remote *r);
/* The target callbacks, ctx = r. */
void sds_remote_target(struct sds_remote *r, struct sds_nexus_target *t);
/*
 * Poll completions of every remote of this thread, and their admin queues (keep alive)
 * at most every 100 ms. Call it in loops that wait for something else (e.g. a local
 * member), so remote transfers keep moving.
 */
void sds_remote_poll_all(void);
const char *sds_remote_trid(const struct sds_remote *r);
void sds_remote_get_stats(const struct sds_remote *r, struct sds_remote_stats *st);

#endif
