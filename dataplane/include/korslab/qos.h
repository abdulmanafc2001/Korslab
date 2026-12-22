#ifndef KORSLAB_QOS_H
#define KORSLAB_QOS_H

#include <stdbool.h>
#include <stdint.h>

/*
 * Lock-free token buckets for per-volume QoS (Phase 2 M9). A caller owns one nvx_qos
 * and calls it from a single thread (the Nexus thread): max_iops caps IOPS, its bucket
 * depth is burst_iops (0 = one second of max_iops); max_bytes_per_sec caps bandwidth
 * with a one-second bucket. Zero rate disables that limit.
 */
struct nvx_qos {
	uint64_t max_iops;
	uint64_t max_bytes_per_sec;
	uint64_t burst_iops;
	double ops_tokens;
	double byte_tokens;
	uint64_t last_ns;
	uint64_t ops;
	uint64_t bytes;
	uint64_t throttled_ops;
	uint64_t throttled_bytes;
	uint64_t wait_ns;
};

struct nvx_qos_stats {
	uint64_t max_iops;
	uint64_t max_bytes_per_sec;
	uint64_t burst_iops;
	uint64_t ops;
	uint64_t bytes;
	uint64_t throttled_ops;
	uint64_t throttled_bytes;
	uint64_t wait_ns;
};

void nvx_qos_init(struct nvx_qos *q, uint64_t max_iops, uint64_t max_bytes_per_sec,
		  uint64_t burst_iops, uint64_t now_ns);
void nvx_qos_configure(struct nvx_qos *q, uint64_t max_iops, uint64_t max_bytes_per_sec,
		       uint64_t burst_iops, uint64_t now_ns);

/* Returns true when the request was charged. If false, *wait_ns is how long to wait
 * before trying again; stats are not charged. */
bool nvx_qos_acquire(struct nvx_qos *q, uint64_t ops, uint64_t bytes, uint64_t now_ns,
		     uint64_t *wait_ns);
void nvx_qos_note_throttle(struct nvx_qos *q, uint64_t ops, uint64_t bytes, uint64_t waited_ns);
void nvx_qos_get_stats(const struct nvx_qos *q, struct nvx_qos_stats *out);

#endif
