/*
 * bdev_crashsim: SPDK block device backed by the crash simulator (korslab/crashsim.h).
 * Reports a volatile write cache, so upper layers must FLUSH for durability.
 *
 * RPCs:
 *   bdev_crashsim_create {name, num_blocks}
 *   bdev_crashsim_delete {name}
 *   bdev_crashsim_crash  {name, seed, persist_pct?, tear_sectors?}
 */
#ifndef NVX_BDEV_CRASHSIM_H
#define NVX_BDEV_CRASHSIM_H

#include <stdint.h>

struct spdk_bdev;
struct nvx_crashsim_stats;

int bdev_crashsim_create(const char *name, uint64_t num_blocks, struct spdk_bdev **out);
typedef void (*bdev_crashsim_delete_cb)(void *arg, int rc);
void bdev_crashsim_delete(const char *name, bdev_crashsim_delete_cb cb, void *arg);

/* Power cut on the named device. 0, or -ENODEV. */
int bdev_crashsim_crash(const char *name, uint64_t seed, unsigned persist_pct, unsigned flags);
int bdev_crashsim_stats(const char *name, struct nvx_crashsim_stats *st);

#endif
