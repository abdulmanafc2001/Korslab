#include "korslab/qos.h"

#include <limits.h>
#include <string.h>

static double
ops_cap(const struct nvx_qos *q)
{
	uint64_t cap;

	if (!q->max_iops) {
		return 0;
	}
	cap = q->burst_iops ? q->burst_iops : q->max_iops;
	return cap ? (double)cap : 1.0;
}

static double
bytes_cap(const struct nvx_qos *q)
{
	return q->max_bytes_per_sec ? (double)q->max_bytes_per_sec : 0;
}

static void
qos_refill(struct nvx_qos *q, uint64_t now_ns)
{
	uint64_t elapsed = now_ns > q->last_ns ? now_ns - q->last_ns : 0;
	double cap;

	if (q->max_iops) {
		q->ops_tokens += (double)elapsed * (double)q->max_iops / 1e9;
		cap = ops_cap(q);
		if (q->ops_tokens > cap) {
			q->ops_tokens = cap;
		}
	}
	if (q->max_bytes_per_sec) {
		q->byte_tokens += (double)elapsed * (double)q->max_bytes_per_sec / 1e9;
		cap = bytes_cap(q);
		if (q->byte_tokens > cap) {
			q->byte_tokens = cap;
		}
	}
	q->last_ns = now_ns;
}

void
nvx_qos_init(struct nvx_qos *q, uint64_t max_iops, uint64_t max_bytes_per_sec,
	     uint64_t burst_iops, uint64_t now_ns)
{
	memset(q, 0, sizeof(*q));
	q->max_iops = max_iops;
	q->max_bytes_per_sec = max_bytes_per_sec;
	q->burst_iops = burst_iops;
	q->last_ns = now_ns;
	q->ops_tokens = ops_cap(q);
	q->byte_tokens = bytes_cap(q);
}

void
nvx_qos_configure(struct nvx_qos *q, uint64_t max_iops, uint64_t max_bytes_per_sec,
		  uint64_t burst_iops, uint64_t now_ns)
{
	uint64_t old_iops = q->max_iops, old_bps = q->max_bytes_per_sec;
	double cap;

	qos_refill(q, now_ns);
	if (q->max_iops == max_iops && q->max_bytes_per_sec == max_bytes_per_sec &&
	    q->burst_iops == burst_iops) {
		return;
	}
	q->max_iops = max_iops;
	q->max_bytes_per_sec = max_bytes_per_sec;
	q->burst_iops = burst_iops;
	if (!max_iops) {
		q->ops_tokens = 0;
	} else if (!old_iops) {
		q->ops_tokens = ops_cap(q);
	} else {
		cap = ops_cap(q);
		if (q->ops_tokens > cap) {
			q->ops_tokens = cap;
		}
	}
	if (!max_bytes_per_sec) {
		q->byte_tokens = 0;
	} else if (!old_bps) {
		q->byte_tokens = bytes_cap(q);
	} else {
		cap = bytes_cap(q);
		if (q->byte_tokens > cap) {
			q->byte_tokens = cap;
		}
	}
}

bool
nvx_qos_acquire(struct nvx_qos *q, uint64_t ops, uint64_t bytes, uint64_t now_ns,
		uint64_t *wait_ns)
{
	double wait_ops = 0, wait_bytes = 0, w;
	uint64_t ns;

	if (wait_ns) {
		*wait_ns = 0;
	}
	qos_refill(q, now_ns);
	if (q->max_iops) {
		double cap = ops_cap(q);
		double need = (double)ops < cap ? (double)ops : cap;

		if (q->ops_tokens < need) {
			wait_ops = (need - q->ops_tokens) * 1e9 / (double)q->max_iops;
		}
	}
	if (q->max_bytes_per_sec) {
		double cap = bytes_cap(q);
		double need = (double)bytes < cap ? (double)bytes : cap;

		if (q->byte_tokens < need) {
			wait_bytes = (need - q->byte_tokens) * 1e9 / (double)q->max_bytes_per_sec;
		}
	}
	if (wait_ops > 0 || wait_bytes > 0) {
		w = wait_ops > wait_bytes ? wait_ops : wait_bytes;
		if (w > (double)(UINT64_MAX / 2)) {
			w = (double)(UINT64_MAX / 2);
		}
		ns = (uint64_t)w;
		if ((double)ns < w) {
			ns++;
		}
		if (ns == 0) {
			ns = 1;
		}
		if (wait_ns) {
			*wait_ns = ns;
		}
		return false;
	}
	if (q->max_iops) {
		q->ops_tokens -= (double)ops;
	}
	if (q->max_bytes_per_sec) {
		q->byte_tokens -= (double)bytes;
	}
	q->ops += ops;
	q->bytes += bytes;
	return true;
}

void
nvx_qos_note_throttle(struct nvx_qos *q, uint64_t ops, uint64_t bytes, uint64_t waited_ns)
{
	q->throttled_ops += ops;
	q->throttled_bytes += bytes;
	q->wait_ns += waited_ns;
}

void
nvx_qos_get_stats(const struct nvx_qos *q, struct nvx_qos_stats *out)
{
	out->max_iops = q->max_iops;
	out->max_bytes_per_sec = q->max_bytes_per_sec;
	out->burst_iops = q->burst_iops;
	out->ops = q->ops;
	out->bytes = q->bytes;
	out->throttled_ops = q->throttled_ops;
	out->throttled_bytes = q->throttled_bytes;
	out->wait_ns = q->wait_ns;
}
