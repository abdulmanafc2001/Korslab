#include "korslab/slabmap.h"

#include "spdk/crc32.h"

#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

typedef struct __attribute__((packed)) {
	uint64_t magic;
	uint64_t generation;
	uint32_t nslabs;
	uint32_t bitmap_blocks;
	uint32_t used;
	uint32_t bitmap_crc;   /* over all bitmap blocks */
	uint8_t  reserved[NVX_BLOCK_SIZE - 36];
	uint32_t hdr_crc;      /* over this block with hdr_crc = 0 */
} smap_hdr_t;

_Static_assert(sizeof(smap_hdr_t) == NVX_BLOCK_SIZE, "slab map header must be 4 KB");

struct nvx_slabmap {
	uint32_t nslabs, used, hint;
	uint64_t generation;   /* generation of the copy last saved or loaded */
	int current_b;         /* which copy holds that generation */
	uint64_t *bits;        /* bitmap, padded to whole 4 KB blocks */
	uint32_t bitmap_blocks;
};

static uint32_t
crc(const void *p, size_t n)
{
	return spdk_crc32c_update(p, n, ~0u) ^ ~0u;
}

static uint32_t
bitmap_blocks_for(uint32_t nslabs)
{
	return (nslabs + NVX_BITS_PER_BLOCK - 1) / NVX_BITS_PER_BLOCK;
}

struct nvx_slabmap *
nvx_slabmap_create(uint32_t nslabs)
{
	struct nvx_slabmap *m = calloc(1, sizeof(*m));

	if (!m || nslabs == 0) {
		free(m);
		return NULL;
	}
	m->nslabs = nslabs;
	m->bitmap_blocks = bitmap_blocks_for(nslabs);
	m->bits = calloc(m->bitmap_blocks, NVX_BLOCK_SIZE);
	if (!m->bits) {
		free(m);
		return NULL;
	}
	m->current_b = 1; /* so the first save goes to copy A */
	return m;
}

void
nvx_slabmap_destroy(struct nvx_slabmap *m)
{
	if (m) {
		free(m->bits);
		free(m);
	}
}

static bool
test_bit(const struct nvx_slabmap *m, uint32_t i)
{
	return (m->bits[i / 64] >> (i % 64)) & 1;
}

int
nvx_slabmap_alloc(struct nvx_slabmap *m, uint32_t *slab)
{
	uint32_t words = (m->nslabs + 63) / 64;

	if (m->used == m->nslabs) {
		return -ENOSPC;
	}
	/* Scan 64 slabs per step from the hint, wrapping once. */
	for (uint32_t n = 0; n <= words; n++) {
		uint32_t w = (m->hint / 64 + n) % words;
		uint64_t free_bits = ~m->bits[w];

		if (n == 0) {
			free_bits &= ~0ull << (m->hint % 64); /* skip below the hint in its word */
		}
		while (free_bits) {
			uint32_t i = w * 64 + (uint32_t)__builtin_ctzll(free_bits);

			if (i >= m->nslabs) {
				break;
			}
			m->bits[w] |= 1ull << (i % 64);
			m->used++;
			m->hint = (i + 1) % m->nslabs;
			*slab = i;
			return 0;
		}
	}
	return -ENOSPC; /* unreachable when used < nslabs */
}

int
nvx_slabmap_free(struct nvx_slabmap *m, uint32_t slab)
{
	if (slab >= m->nslabs || !test_bit(m, slab)) {
		return -EINVAL;
	}
	m->bits[slab / 64] &= ~(1ull << (slab % 64));
	m->used--;
	return 0;
}

int
nvx_slabmap_is_used(const struct nvx_slabmap *m, uint32_t slab)
{
	return slab < m->nslabs && test_bit(m, slab);
}

uint32_t
nvx_slabmap_nslabs(const struct nvx_slabmap *m)
{
	return m->nslabs;
}

uint32_t
nvx_slabmap_used(const struct nvx_slabmap *m)
{
	return m->used;
}

uint64_t
nvx_slabmap_generation(const struct nvx_slabmap *m)
{
	return m->generation;
}

static int
write_copy(struct nvx_blkdev *dev, uint64_t start, const struct nvx_slabmap *m, uint64_t gen)
{
	size_t len = (size_t)(1 + m->bitmap_blocks) * NVX_BLOCK_SIZE;
	uint8_t *buf = calloc(1, len);
	smap_hdr_t *h = (smap_hdr_t *)buf;
	int rc;

	if (!buf) {
		return -ENOMEM;
	}
	memcpy(buf + NVX_BLOCK_SIZE, m->bits, (size_t)m->bitmap_blocks * NVX_BLOCK_SIZE);
	h->magic = NVX_SMAP_MAGIC;
	h->generation = gen;
	h->nslabs = m->nslabs;
	h->bitmap_blocks = m->bitmap_blocks;
	h->used = m->used;
	h->bitmap_crc = crc(buf + NVX_BLOCK_SIZE, (size_t)m->bitmap_blocks * NVX_BLOCK_SIZE);
	h->hdr_crc = crc(h, sizeof(*h));
	/* Header and bitmap in one write; CRCs catch a torn or partial copy. */
	rc = dev->write(dev->ctx, start, 1 + m->bitmap_blocks, buf);
	rc = rc ? rc : dev->flush(dev->ctx);
	free(buf);
	return rc;
}

int
nvx_slabmap_save(struct nvx_slabmap *m, struct nvx_blkdev *dev, const struct nvx_layout *l)
{
	int to_b = !m->current_b;
	int rc;

	if (l->nslabs != m->nslabs || l->smap_blocks < 1 + m->bitmap_blocks) {
		return -EINVAL;
	}
	rc = write_copy(dev, to_b ? l->smap_b_start : l->smap_a_start, m, m->generation + 1);
	if (rc == 0) {
		m->generation++;
		m->current_b = to_b;
	}
	return rc;
}

int
nvx_slabmap_init_on_disk(struct nvx_blkdev *dev, const struct nvx_layout *l)
{
	struct nvx_slabmap *m = nvx_slabmap_create(l->nslabs);
	int rc;

	if (!m) {
		return -ENOMEM;
	}
	/* Both copies valid and empty: A at generation 1, B at generation 0. */
	rc = write_copy(dev, l->smap_b_start, m, 0);
	rc = rc ? rc : write_copy(dev, l->smap_a_start, m, 1);
	nvx_slabmap_destroy(m);
	return rc;
}

/* Returns 0 and fills *gen and bits if the copy is valid. */
static int
read_copy(struct nvx_blkdev *dev, uint64_t start, const struct nvx_layout *l, uint8_t *buf, uint64_t *gen)
{
	smap_hdr_t *h = (smap_hdr_t *)buf;
	uint32_t hc, bb = bitmap_blocks_for(l->nslabs);
	int rc = dev->read(dev->ctx, start, 1 + bb, buf);

	if (rc) {
		return rc;
	}
	hc = h->hdr_crc;
	h->hdr_crc = 0;
	if (h->magic != NVX_SMAP_MAGIC || crc(h, sizeof(*h)) != hc || h->nslabs != l->nslabs ||
	    h->bitmap_blocks != bb || crc(buf + NVX_BLOCK_SIZE, (size_t)bb * NVX_BLOCK_SIZE) != h->bitmap_crc) {
		return -EUCLEAN;
	}
	*gen = h->generation;
	return 0;
}

int
nvx_slabmap_load(struct nvx_blkdev *dev, const struct nvx_layout *l, struct nvx_slabmap **out)
{
	uint32_t bb = bitmap_blocks_for(l->nslabs);
	size_t len = (size_t)(1 + bb) * NVX_BLOCK_SIZE;
	uint8_t *a = malloc(len), *b = malloc(len), *win;
	uint64_t ga = 0, gb = 0;
	struct nvx_slabmap *m = NULL;
	int ra, rb, rc = 0;

	if (!a || !b) {
		rc = -ENOMEM;
		goto out;
	}
	ra = read_copy(dev, l->smap_a_start, l, a, &ga);
	rb = read_copy(dev, l->smap_b_start, l, b, &gb);
	if (ra && rb) {
		rc = -EUCLEAN;
		goto out;
	}
	win = (ra == 0 && (rb != 0 || ga >= gb)) ? a : b;
	m = nvx_slabmap_create(l->nslabs);
	if (!m) {
		rc = -ENOMEM;
		goto out;
	}
	memcpy(m->bits, win + NVX_BLOCK_SIZE, (size_t)bb * NVX_BLOCK_SIZE);
	m->generation = (win == a) ? ga : gb;
	m->current_b = win == b;
	for (uint32_t w = 0; w < (l->nslabs + 63) / 64; w++) {
		m->used += (uint32_t)__builtin_popcountll(m->bits[w]);
	}
	*out = m;
	m = NULL;
out:
	nvx_slabmap_destroy(m);
	free(a);
	free(b);
	return rc;
}
