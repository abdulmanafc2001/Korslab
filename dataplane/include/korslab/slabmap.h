/*
 * Slab allocator: one bit per 64 MB slab. The in-memory bitmap is owned by one
 * thread (the pool's metadata reactor); reactors receive slabs from it by message.
 *
 * Persistence: two copies (A, B). Each save writes the copy that is NOT current
 * with generation + 1, then flushes, so a crash mid-save leaves the previous copy
 * intact. Load takes the highest valid generation. From Week 7 the journal makes
 * every allocation durable between saves; until then a save is the commit point.
 */
#ifndef NVX_SLABMAP_H
#define NVX_SLABMAP_H

#include "korslab/blkdev.h"
#include "korslab/format.h"

#include <stdint.h>

#define NVX_SMAP_MAGIC 0x31504D4253534453ull /* "SDSSBMP1" */

struct nvx_slabmap;

struct nvx_slabmap *nvx_slabmap_create(uint32_t nslabs);
void nvx_slabmap_destroy(struct nvx_slabmap *m);

/* Lowest-numbered free slab at or after an internal rotating hint. -ENOSPC if full. */
int nvx_slabmap_alloc(struct nvx_slabmap *m, uint32_t *slab);
int nvx_slabmap_free(struct nvx_slabmap *m, uint32_t slab);    /* -EINVAL if not allocated */
int nvx_slabmap_is_used(const struct nvx_slabmap *m, uint32_t slab);
uint32_t nvx_slabmap_nslabs(const struct nvx_slabmap *m);
uint32_t nvx_slabmap_used(const struct nvx_slabmap *m);
uint64_t nvx_slabmap_generation(const struct nvx_slabmap *m);

int nvx_slabmap_save(struct nvx_slabmap *m, struct nvx_blkdev *dev, const struct nvx_layout *l);
/* -EUCLEAN if neither copy is valid. */
int nvx_slabmap_load(struct nvx_blkdev *dev, const struct nvx_layout *l, struct nvx_slabmap **out);

/* Write both copies empty at generation 1 (used by format). */
int nvx_slabmap_init_on_disk(struct nvx_blkdev *dev, const struct nvx_layout *l);

#endif
