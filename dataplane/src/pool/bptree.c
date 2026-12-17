#include "korslab/bptree.h"
#include "korslab/journal.h" /* nvx_crc32c */

#include <errno.h>
#include <stdlib.h>
#include <string.h>

/* Internal nodes keep child pointers in v[] (cast through uintptr_t). */
struct nvx_bpt_node {
	uint16_t level;
	uint16_t nkeys;
	uint32_t keys[NVX_BPT_FANOUT];
	uint64_t v[NVX_BPT_FANOUT];
};

#define CHILD(n, i) ((struct nvx_bpt_node *)(uintptr_t)(n)->v[i])

static struct nvx_bpt_node *
node_new(struct nvx_bptree *t, uint16_t level)
{
	struct nvx_bpt_node *n = calloc(1, sizeof(*n));

	if (n) {
		n->level = level;
		t->nnodes++;
	}
	return n;
}

static void
node_free(struct nvx_bptree *t, struct nvx_bpt_node *n)
{
	if (n->level > 0) {
		for (uint16_t i = 0; i < n->nkeys; i++) {
			node_free(t, CHILD(n, i));
		}
	}
	free(n);
	t->nnodes--;
}

int
nvx_bpt_init(struct nvx_bptree *t)
{
	memset(t, 0, sizeof(*t));
	t->root = node_new(t, 0);
	t->height = 1;
	return t->root ? 0 : -ENOMEM;
}

void
nvx_bpt_destroy(struct nvx_bptree *t)
{
	if (t->root) {
		node_free(t, t->root);
	}
	memset(t, 0, sizeof(*t));
}

/* First index with keys[i] >= key. */
static uint16_t
lower(const struct nvx_bpt_node *n, uint32_t key)
{
	uint16_t lo = 0, hi = n->nkeys;

	while (lo < hi) {
		uint16_t mid = (uint16_t)((lo + hi) / 2);

		if (n->keys[mid] < key) {
			lo = (uint16_t)(mid + 1);
		} else {
			hi = mid;
		}
	}
	return lo;
}

/* Internal node: last child whose first_key <= key (0 if key is below all). */
static uint16_t
child_idx(const struct nvx_bpt_node *n, uint32_t key)
{
	uint16_t i = lower(n, key);

	if (i < n->nkeys && n->keys[i] == key) {
		return i;
	}
	return i ? (uint16_t)(i - 1) : 0;
}

int
nvx_bpt_lookup(const struct nvx_bptree *t, uint32_t key, uint64_t *val)
{
	const struct nvx_bpt_node *n = t->root;

	while (n && n->level > 0) {
		if (n->nkeys == 0 || key < n->keys[0]) {
			return -ENOENT;
		}
		n = CHILD(n, child_idx(n, key));
	}
	if (n) {
		uint16_t i = lower(n, key);

		if (i < n->nkeys && n->keys[i] == key) {
			*val = n->v[i];
			return 0;
		}
	}
	return -ENOENT;
}

/*
 * Insert (key, v) at position pos of n, splitting n first if it is full. Returns the
 * new right sibling (or NULL), or sets *err on allocation failure.
 */
static struct nvx_bpt_node *
insert_at(struct nvx_bptree *t, struct nvx_bpt_node *n, uint16_t pos, uint32_t key, uint64_t v, int *err)
{
	struct nvx_bpt_node *r = NULL, *dst = n;

	if (n->nkeys == NVX_BPT_FANOUT) {
		uint16_t mid = NVX_BPT_FANOUT / 2;

		r = node_new(t, n->level);
		if (!r) {
			*err = -ENOMEM;
			return NULL;
		}
		r->nkeys = (uint16_t)(NVX_BPT_FANOUT - mid);
		memcpy(r->keys, n->keys + mid, r->nkeys * sizeof(uint32_t));
		memcpy(r->v, n->v + mid, r->nkeys * sizeof(uint64_t));
		n->nkeys = mid;
		if (pos > mid) {
			dst = r;
			pos = (uint16_t)(pos - mid);
		}
	}
	memmove(dst->keys + pos + 1, dst->keys + pos, (dst->nkeys - pos) * sizeof(uint32_t));
	memmove(dst->v + pos + 1, dst->v + pos, (dst->nkeys - pos) * sizeof(uint64_t));
	dst->keys[pos] = key;
	dst->v[pos] = v;
	dst->nkeys++;
	return r;
}

static struct nvx_bpt_node *
ins(struct nvx_bptree *t, struct nvx_bpt_node *n, uint32_t key, uint64_t val, int *err)
{
	struct nvx_bpt_node *split;
	uint16_t i;

	if (n->level == 0) {
		i = lower(n, key);
		if (i < n->nkeys && n->keys[i] == key) {
			n->v[i] = val;
			return NULL;
		}
		t->nentries++;
		return insert_at(t, n, i, key, val, err);
	}
	i = child_idx(n, key);
	if (key < n->keys[0]) {
		n->keys[0] = key; /* first_key stays a lower bound of child 0 */
	}
	split = ins(t, CHILD(n, i), key, val, err);
	if (!split) {
		return NULL;
	}
	return insert_at(t, n, (uint16_t)(i + 1), split->keys[0], (uint64_t)(uintptr_t)split, err);
}

int
nvx_bpt_insert(struct nvx_bptree *t, uint32_t key, uint64_t val)
{
	int err = 0;
	struct nvx_bpt_node *split = ins(t, t->root, key, val, &err), *root;

	if (err) {
		return err;
	}
	if (split) {
		root = node_new(t, (uint16_t)(t->root->level + 1));
		if (!root) {
			return -ENOMEM;
		}
		root->nkeys = 2;
		root->keys[0] = t->root->keys[0];
		root->v[0] = (uint64_t)(uintptr_t)t->root;
		root->keys[1] = split->keys[0];
		root->v[1] = (uint64_t)(uintptr_t)split;
		t->root = root;
		t->height++;
	}
	return 0;
}

static void
remove_at(struct nvx_bpt_node *n, uint16_t i)
{
	memmove(n->keys + i, n->keys + i + 1, (n->nkeys - i - 1) * sizeof(uint32_t));
	memmove(n->v + i, n->v + i + 1, (n->nkeys - i - 1) * sizeof(uint64_t));
	n->nkeys--;
}

static int
rem(struct nvx_bptree *t, struct nvx_bpt_node *n, uint32_t key, uint64_t *old)
{
	struct nvx_bpt_node *c;
	uint16_t i;
	int rc;

	if (n->level == 0) {
		i = lower(n, key);
		if (i >= n->nkeys || n->keys[i] != key) {
			return -ENOENT;
		}
		*old = n->v[i];
		remove_at(n, i);
		t->nentries--;
		return 0;
	}
	if (n->nkeys == 0 || key < n->keys[0]) {
		return -ENOENT;
	}
	i = child_idx(n, key);
	c = CHILD(n, i);
	rc = rem(t, c, key, old);
	if (rc == 0 && c->nkeys == 0) {
		free(c);
		t->nnodes--;
		remove_at(n, i);
	}
	return rc;
}

int
nvx_bpt_remove(struct nvx_bptree *t, uint32_t key, uint64_t *old)
{
	uint64_t dummy;
	int rc = rem(t, t->root, key, old ? old : &dummy);

	/* Collapse a root with a single child; an emptied internal root becomes a leaf. */
	while (t->root->level > 0 && t->root->nkeys <= 1) {
		struct nvx_bpt_node *r = t->root;

		if (r->nkeys == 1) {
			t->root = CHILD(r, 0);
		} else {
			r->level = 0;
			t->height = 1;
			break;
		}
		free(r);
		t->nnodes--;
		t->height--;
	}
	return rc;
}

static int
walk(const struct nvx_bpt_node *n, nvx_bpt_visit_fn fn, void *ctx)
{
	int rc = 0;

	for (uint16_t i = 0; i < n->nkeys && rc == 0; i++) {
		rc = n->level ? walk(CHILD(n, i), fn, ctx) : fn(ctx, n->keys[i], n->v[i]);
	}
	return rc;
}

int
nvx_bpt_walk(const struct nvx_bptree *t, nvx_bpt_visit_fn fn, void *ctx)
{
	return walk(t->root, fn, ctx);
}

uint32_t
nvx_bpt_pages(const struct nvx_bptree *t)
{
	return t->nnodes;
}

/* ---------------------------------------------------------------- on-disk pages */
static uint32_t
page_crc(uint8_t *page)
{
	nvx_bpt_page_hdr_t *h = (nvx_bpt_page_hdr_t *)page;
	uint32_t saved = h->crc32c, crc;

	h->crc32c = 0;
	crc = nvx_crc32c(page, NVX_BLOCK_SIZE);
	h->crc32c = saved;
	return crc;
}

struct save_ctx {
	uint64_t volume_id, generation, next;
	nvx_bpt_put_fn put;
	void *ctx;
};

static int
save_node(struct save_ctx *s, const struct nvx_bpt_node *n, uint64_t *my_page)
{
	uint8_t *page = aligned_alloc(NVX_BLOCK_SIZE, NVX_BLOCK_SIZE);
	nvx_bpt_page_hdr_t *h = (nvx_bpt_page_hdr_t *)page;
	nvx_bpt_page_ent_t *ent = (nvx_bpt_page_ent_t *)(page + sizeof(*h));
	int rc = 0;

	if (!page) {
		return -ENOMEM;
	}
	memset(page, 0, NVX_BLOCK_SIZE);
	for (uint16_t i = 0; i < n->nkeys; i++) {
		ent[i].key = n->keys[i];
		if (n->level) {
			uint64_t child_page;

			rc = save_node(s, CHILD(n, i), &child_page);
			if (rc) {
				goto out;
			}
			ent[i].val = child_page;
		} else {
			ent[i].val = n->v[i];
		}
	}
	h->magic = NVX_BPT_MAGIC;
	h->level = n->level;
	h->nkeys = n->nkeys;
	h->volume_id = s->volume_id;
	h->generation = s->generation;
	h->crc32c = page_crc(page);
	*my_page = s->next;
	rc = s->put(s->ctx, s->next++, page);
out:
	free(page);
	return rc;
}

int
nvx_bpt_save(const struct nvx_bptree *t, uint64_t volume_id, uint64_t generation, uint64_t first_page,
	     nvx_bpt_put_fn put, void *ctx, uint64_t *root_page)
{
	struct save_ctx s = { .volume_id = volume_id, .generation = generation, .next = first_page,
			      .put = put, .ctx = ctx };

	return save_node(&s, t->root, root_page);
}

struct load_ctx {
	struct nvx_bptree *t;
	uint64_t volume_id, first_page, end_page;
	uint32_t budget;
	nvx_bpt_get_fn get;
	void *ctx;
};

static int
load_node(struct load_ctx *l, uint64_t page_no, int expect_level, uint64_t parent_page,
	  struct nvx_bpt_node **out)
{
	uint8_t *page;
	nvx_bpt_page_hdr_t *h;
	nvx_bpt_page_ent_t *ent;
	struct nvx_bpt_node *n = NULL;
	int rc;

	/* Post-order: a child's page number is always below its parent's (no cycles). */
	if (page_no < l->first_page || page_no >= l->end_page || page_no >= parent_page || l->budget == 0) {
		return -EUCLEAN;
	}
	l->budget--;
	page = aligned_alloc(NVX_BLOCK_SIZE, NVX_BLOCK_SIZE);
	if (!page) {
		return -ENOMEM;
	}
	h = (nvx_bpt_page_hdr_t *)page;
	ent = (nvx_bpt_page_ent_t *)(page + sizeof(*h));
	rc = l->get(l->ctx, page_no, page);
	if (rc) {
		goto out;
	}
	rc = -EUCLEAN;
	if (h->magic != NVX_BPT_MAGIC || page_crc(page) != h->crc32c || h->volume_id != l->volume_id ||
	    h->nkeys > NVX_BPT_FANOUT || (expect_level >= 0 && h->level != expect_level) ||
	    (h->level > 0 && h->nkeys == 0)) {
		goto out;
	}
	for (uint16_t i = 1; i < h->nkeys; i++) {
		if (ent[i].key <= ent[i - 1].key) {
			goto out;
		}
	}
	n = node_new(l->t, h->level);
	if (!n) {
		rc = -ENOMEM;
		goto out;
	}
	for (uint16_t i = 0; i < h->nkeys; i++) {
		n->keys[i] = ent[i].key;
		n->nkeys++;
		if (h->level) {
			struct nvx_bpt_node *c = NULL;

			n->v[i] = 0;
			rc = load_node(l, ent[i].val, h->level - 1, page_no, &c);
			if (rc) {
				n->nkeys--;
				goto out;
			}
			n->v[i] = (uint64_t)(uintptr_t)c;
		} else {
			n->v[i] = ent[i].val;
			l->t->nentries++;
		}
	}
	rc = 0;
out:
	if (rc && n) {
		node_free(l->t, n);
		n = NULL;
	}
	*out = n;
	free(page);
	return rc;
}

int
nvx_bpt_load(struct nvx_bptree *t, uint64_t volume_id, uint64_t first_page, uint32_t npages,
	     uint64_t root_page, nvx_bpt_get_fn get, void *ctx)
{
	struct load_ctx l = { .t = t, .volume_id = volume_id, .first_page = first_page,
			      .end_page = first_page + npages, .budget = npages, .get = get, .ctx = ctx };
	struct nvx_bpt_node *root = NULL;
	int rc;

	memset(t, 0, sizeof(*t));
	rc = load_node(&l, root_page, -1, root_page + 1, &root);
	if (rc) {
		memset(t, 0, sizeof(*t));
		return rc;
	}
	t->root = root;
	t->height = (uint32_t)root->level + 1;
	if (nvx_bpt_check(t)) {
		nvx_bpt_destroy(t);
		return -EUCLEAN;
	}
	return 0;
}

/* ---------------------------------------------------------------- self-check */
static int
check(const struct nvx_bpt_node *n, int64_t lo, int64_t hi, uint64_t *count)
{
	for (uint16_t i = 0; i < n->nkeys; i++) {
		if ((int64_t)n->keys[i] < lo || (int64_t)n->keys[i] >= hi || (i && n->keys[i] <= n->keys[i - 1])) {
			return -EUCLEAN;
		}
	}
	if (n->level == 0) {
		*count += n->nkeys;
		return 0;
	}
	if (n->nkeys == 0) {
		return -EUCLEAN;
	}
	for (uint16_t i = 0; i < n->nkeys; i++) {
		const struct nvx_bpt_node *c = CHILD(n, i);
		int64_t clo = n->keys[i], chi = i + 1 < n->nkeys ? (int64_t)n->keys[i + 1] : hi;

		if (c->level + 1 != n->level || c->nkeys == 0 || check(c, clo, chi, count)) {
			return -EUCLEAN;
		}
	}
	return 0;
}

int
nvx_bpt_check(const struct nvx_bptree *t)
{
	uint64_t count = 0;

	if (!t->root || t->height != (uint32_t)t->root->level + 1) {
		return -EUCLEAN;
	}
	if (check(t->root, 0, (int64_t)1 << 33, &count) || count != t->nentries) {
		return -EUCLEAN;
	}
	return 0;
}
