/*
 * Crash simulator: an in-memory disk with a volatile write cache.
 *
 * Writes land in a "pending" log and are visible to reads immediately. They become
 * durable only on flush (or when written with SDS_CS_WRITE_FUA). crash() models a power
 * cut: every pending write survives or is lost independently per atomic unit, in any
 * combination, so the device may also apply later writes and lose earlier ones.
 *
 * Atomic unit: 4 KB by default (drive AWUPF >= 4 KB, spec Section 12.2). With
 * SDS_CS_CRASH_TEAR_SECTORS the unit is 512 bytes, modelling drives without a 4 KB
 * atomic write guarantee, so a 4 KB block can come back half old, half new.
 *
 * Not thread-safe; one owner (an SPDK reactor or a test).
 */
#ifndef SDS_CRASHSIM_H
#define SDS_CRASHSIM_H

#include <stddef.h>
#include <stdint.h>

#define SDS_CS_BLOCK_SIZE  4096u
#define SDS_CS_SECTOR_SIZE 512u

enum {
	SDS_CS_WRITE_FUA = 1u << 0,       /* durable on completion */
};

enum {
	SDS_CS_CRASH_TEAR_SECTORS = 1u << 0, /* 512 B atomic unit instead of 4 KB */
};

struct sds_crashsim_stats {
	uint64_t writes, reads, flushes, crashes;
	uint64_t units_persisted, units_lost;  /* across all crashes */
	uint64_t pending_writes;               /* currently in the volatile cache */
};

struct sds_crashsim;

struct sds_crashsim *sds_crashsim_create(uint64_t num_blocks);
void sds_crashsim_destroy(struct sds_crashsim *cs);

uint64_t sds_crashsim_num_blocks(const struct sds_crashsim *cs);

/* Returns 0, -EINVAL (out of range) or -ENOMEM. */
int sds_crashsim_write(struct sds_crashsim *cs, uint64_t lba, uint32_t nblocks, const void *buf,
		       unsigned flags);
int sds_crashsim_read(struct sds_crashsim *cs, uint64_t lba, uint32_t nblocks, void *buf);
int sds_crashsim_flush(struct sds_crashsim *cs);

/*
 * Power cut. Each pending unit survives with probability persist_pct/100 (0..100),
 * chosen by a PRNG seeded with `seed`, so a failing run can be replayed exactly.
 * Afterwards the cache is empty and reads return what survived.
 */
void sds_crashsim_crash(struct sds_crashsim *cs, uint64_t seed, unsigned persist_pct, unsigned flags);

void sds_crashsim_get_stats(const struct sds_crashsim *cs, struct sds_crashsim_stats *st);

#endif
