/*
 * Slab allocator: one bit per 64 MB slab. The in-memory bitmap is owned by one
 * thread (the pool's metadata reactor); reactors receive slabs from it by message.
 *
 * Persistence: two copies (A, B). Each save writes the copy that is NOT current
 * with generation + 1, then flushes, so a crash mid-save leaves the previous copy
 * intact. Load takes the highest valid generation. From Week 7 the journal makes
 * every allocation durable between saves; until then a save is the commit point.
 */
#ifndef SDS_SLABMAP_H
#define SDS_SLABMAP_H

#include "sds/blkdev.h"
#include "sds/format.h"

#include <stdint.h>

#define SDS_SMAP_MAGIC 0x31504D4253534453ull /* "SDSSBMP1" */

struct sds_slabmap;

struct sds_slabmap *sds_slabmap_create(uint32_t nslabs);
void sds_slabmap_destroy(struct sds_slabmap *m);

/* Lowest-numbered free slab at or after an internal rotating hint. -ENOSPC if full. */
int sds_slabmap_alloc(struct sds_slabmap *m, uint32_t *slab);
int sds_slabmap_free(struct sds_slabmap *m, uint32_t slab);    /* -EINVAL if not allocated */
int sds_slabmap_is_used(const struct sds_slabmap *m, uint32_t slab);
uint32_t sds_slabmap_nslabs(const struct sds_slabmap *m);
uint32_t sds_slabmap_used(const struct sds_slabmap *m);
uint64_t sds_slabmap_generation(const struct sds_slabmap *m);

int sds_slabmap_save(struct sds_slabmap *m, struct sds_blkdev *dev, const struct sds_layout *l);
/* -EUCLEAN if neither copy is valid. */
int sds_slabmap_load(struct sds_blkdev *dev, const struct sds_layout *l, struct sds_slabmap **out);

/* Write both copies empty at generation 1 (used by format). */
int sds_slabmap_init_on_disk(struct sds_blkdev *dev, const struct sds_layout *l);

#endif
