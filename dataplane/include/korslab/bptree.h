/*
 * Volume map: B+ tree from logical extent index (uint32) to extent_id (uint64),
 * one tree per volume (spec Sections 3.2 and 3.4).
 *
 * Nodes are 4 KB pages in the spec's on-disk format. In memory the same layout is
 * kept, except that internal nodes hold child pointers; at checkpoint the tree is
 * written in post-order (children before parents) and child pointers become page
 * numbers inside the checkpoint image.
 *
 * Spec fix: a 32-byte header plus 340 entries of 12 bytes is 4,112 bytes, more than a
 * 4 KB page. The fan-out is therefore 338 (32 + 338 * 12 = 4,088 bytes).
 *
 * Deletion removes empty nodes but does not merge under-full ones; volume maps
 * mostly grow, and height stays bounded by insert-time splits.
 */
#ifndef NVX_BPTREE_H
#define NVX_BPTREE_H

#include "korslab/blkdev.h"

#include <stdint.h>

#define NVX_BPT_MAGIC  0x4E545042u /* "BPTN" */
#define NVX_BPT_FANOUT 338u

typedef struct __attribute__((packed)) {
	uint32_t magic;
	uint16_t level;            /* 0 = leaf */
	uint16_t nkeys;
	uint64_t volume_id;
	uint64_t generation;
	uint32_t crc32c;           /* over the whole page with this field = 0 */
	uint32_t reserved;
} nvx_bpt_page_hdr_t;

typedef struct __attribute__((packed)) {
	uint32_t key;              /* leaf: logical_extent_idx; internal: first_key */
	uint64_t val;              /* leaf: extent_id;          internal: child_page */
} nvx_bpt_page_ent_t;

_Static_assert(sizeof(nvx_bpt_page_hdr_t) == 32, "node header is 32 bytes");
_Static_assert(sizeof(nvx_bpt_page_hdr_t) + NVX_BPT_FANOUT * sizeof(nvx_bpt_page_ent_t) <= NVX_BLOCK_SIZE,
	       "node fits in 4 KB");

struct nvx_bpt_node;

struct nvx_bptree {
	struct nvx_bpt_node *root;
	uint64_t nentries;
	uint32_t nnodes;
	uint32_t height;           /* 1 = root is a leaf */
};

int nvx_bpt_init(struct nvx_bptree *t);
void nvx_bpt_destroy(struct nvx_bptree *t);

int nvx_bpt_lookup(const struct nvx_bptree *t, uint32_t key, uint64_t *val);   /* 0 or -ENOENT */
int nvx_bpt_insert(struct nvx_bptree *t, uint32_t key, uint64_t val);         /* insert or replace */
int nvx_bpt_remove(struct nvx_bptree *t, uint32_t key, uint64_t *old);        /* 0 or -ENOENT */

/* In key order; a non-zero return from fn stops the walk and is returned. */
typedef int (*nvx_bpt_visit_fn)(void *ctx, uint32_t key, uint64_t val);
int nvx_bpt_walk(const struct nvx_bptree *t, nvx_bpt_visit_fn fn, void *ctx);

/* Number of 4 KB pages nvx_bpt_save writes. */
uint32_t nvx_bpt_pages(const struct nvx_bptree *t);

/*
 * Serialise. Pages are numbered first_page, first_page + 1, ... in post-order, so the
 * root is the last one (*root_page). put(ctx, page_no, page) receives each page.
 */
typedef int (*nvx_bpt_put_fn)(void *ctx, uint64_t page_no, const void *page);
int nvx_bpt_save(const struct nvx_bptree *t, uint64_t volume_id, uint64_t generation, uint64_t first_page,
		 nvx_bpt_put_fn put, void *ctx, uint64_t *root_page);

/*
 * Rebuild from pages [first_page, first_page + npages). Every page is checked
 * (magic, CRC, volume id, level, key order, child range). -EUCLEAN on any mismatch.
 */
typedef int (*nvx_bpt_get_fn)(void *ctx, uint64_t page_no, void *page);
int nvx_bpt_load(struct nvx_bptree *t, uint64_t volume_id, uint64_t first_page, uint32_t npages,
		 uint64_t root_page, nvx_bpt_get_fn get, void *ctx);

/* Structural self-check for tests: sorted keys, correct first_keys, uniform depth. */
int nvx_bpt_check(const struct nvx_bptree *t);

#endif
