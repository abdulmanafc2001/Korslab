#include "korslab/format.h"
#include "korslab/slabmap.h"

#include "spdk/crc32.h"

#include <errno.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <time.h>

static uint64_t
div_up(uint64_t a, uint64_t b)
{
	return (a + b - 1) / b;
}

uint64_t
nvx_default_meta_blocks(uint64_t disk_blocks)
{
	uint64_t one_gib = (1ull << 30) / NVX_BLOCK_SIZE;
	uint64_t pct = disk_blocks / 100;

	return pct > one_gib ? pct : one_gib;
}

int
nvx_layout_compute(uint64_t disk_blocks, const struct nvx_format_opts *o, struct nvx_layout *l)
{
	uint64_t off = 1, max_slabs, end;

	memset(l, 0, sizeof(*l));
	if (disk_blocks < 3) {
		return -ENOSPC;
	}
	if (o->geometry) {
		const struct nvx_layout *g = o->geometry;

		if (disk_blocks < g->disk_blocks ||
		    g->data_start + (uint64_t)g->nslabs * NVX_SLAB_BLOCKS > disk_blocks - 1) {
			return -ENOSPC;
		}
		*l = *g;
		l->disk_blocks = disk_blocks;
		return 0;
	}
	l->disk_blocks = disk_blocks;
	max_slabs = disk_blocks / NVX_SLAB_BLOCKS;

	/* BIR: 4 bytes per block, bounded by the whole disk (about 0.1% of capacity). */
	l->bir_start = off;
	l->bir_blocks = div_up(disk_blocks * 4, NVX_BLOCK_SIZE);
	off += l->bir_blocks;

	l->smap_blocks = 1 + div_up(max_slabs ? max_slabs : 1, NVX_BITS_PER_BLOCK);
	l->smap_a_start = off;
	off += l->smap_blocks;
	l->smap_b_start = off;
	off += l->smap_blocks;

	if (o->tier0) {
		l->reactors = o->reactors ? o->reactors : 1;
		l->journal_start = off;
		l->journal_blocks = (uint64_t)l->reactors * (o->ring_blocks ? o->ring_blocks : NVX_JOURNAL_RING_BLKS);
		off += l->journal_blocks;
		l->meta_start = off;
		l->meta_blocks = o->meta_blocks ? o->meta_blocks : nvx_default_meta_blocks(disk_blocks);
		off += l->meta_blocks;
	}

	l->data_start = div_up(off, NVX_SLAB_BLOCKS) * NVX_SLAB_BLOCKS;
	end = disk_blocks - 1; /* backup superblock */
	if (end <= l->data_start || (end - l->data_start) / NVX_SLAB_BLOCKS == 0) {
		return -ENOSPC;
	}
	l->nslabs = (uint32_t)((end - l->data_start) / NVX_SLAB_BLOCKS);
	return 0;
}

void
nvx_sb_seal(nvx_superblock_t *sb)
{
	sb->crc32c = 0;
	sb->crc32c = spdk_crc32c_update(sb, sizeof(*sb), ~0u) ^ ~0u;
}

int
nvx_sb_check(const nvx_superblock_t *sb)
{
	nvx_superblock_t tmp;
	uint64_t end;

	if (sb->magic != NVX_SB_MAGIC) {
		return -EUCLEAN;
	}
	memcpy(&tmp, sb, sizeof(tmp));
	tmp.crc32c = 0;
	if ((spdk_crc32c_update(&tmp, sizeof(tmp), ~0u) ^ ~0u) != sb->crc32c) {
		return -EUCLEAN;
	}
	if (sb->format_major != NVX_FORMAT_MAJOR) {
		return -EPROTONOSUPPORT;
	}
	/* Geometry sanity: regions in order and inside the disk. */
	end = sb->data_start + (uint64_t)sb->nslabs * NVX_SLAB_BLOCKS;
	if (sb->block_size != NVX_BLOCK_SIZE || sb->slab_blocks != NVX_SLAB_BLOCKS || sb->nslabs == 0 ||
	    sb->data_start % NVX_SLAB_BLOCKS || end > sb->disk_blocks - 1 || sb->bir_start != 1 ||
	    sb->smap_b_start != sb->smap_a_start + sb->smap_blocks ||
	    sb->smap_a_start < sb->bir_start + sb->bir_blocks || sb->smap_b_start + sb->smap_blocks > sb->data_start) {
		return -EUCLEAN;
	}
	return 0;
}

void
nvx_sb_to_layout(const nvx_superblock_t *sb, struct nvx_layout *l)
{
	memset(l, 0, sizeof(*l));
	l->disk_blocks = sb->disk_blocks;
	l->bir_start = sb->bir_start;
	l->bir_blocks = sb->bir_blocks;
	l->smap_a_start = sb->smap_a_start;
	l->smap_b_start = sb->smap_b_start;
	l->smap_blocks = sb->smap_blocks;
	l->journal_start = sb->journal_start;
	l->journal_blocks = sb->journal_blocks;
	l->meta_start = sb->meta_start;
	l->meta_blocks = sb->meta_blocks;
	l->data_start = sb->data_start;
	l->nslabs = sb->nslabs;
	l->reactors = sb->reactors;
}

static int
write_sb(struct nvx_blkdev *dev, uint64_t lba, const nvx_superblock_t *sb)
{
	int rc = dev->write(dev->ctx, lba, 1, sb);

	return rc ? rc : dev->flush(dev->ctx);
}

int
nvx_sb_update(struct nvx_blkdev *dev, nvx_superblock_t *sb)
{
	int rc;

	sb->generation++;
	nvx_sb_seal(sb);
	rc = write_sb(dev, 0, sb);
	return rc ? rc : write_sb(dev, sb->disk_blocks - 1, sb);
}

static int
zero_range(struct nvx_blkdev *dev, uint64_t lba, uint64_t n)
{
	const uint32_t chunk = 256; /* 1 MB */
	void *z = calloc(chunk, NVX_BLOCK_SIZE);
	int rc = 0;

	if (!z) {
		return -ENOMEM;
	}
	while (n && !rc) {
		uint32_t c = n < chunk ? (uint32_t)n : chunk;

		rc = dev->write(dev->ctx, lba, c, z);
		lba += c;
		n -= c;
	}
	free(z);
	return rc;
}

int
nvx_format(struct nvx_blkdev *dev, const struct nvx_format_opts *o, nvx_superblock_t *out)
{
	static const uint8_t zero_uuid[16];
	struct nvx_layout l;
	nvx_superblock_t *sb;
	int rc = nvx_layout_compute(dev->num_blocks, o, &l);

	if (rc) {
		return rc;
	}
	sb = calloc(1, sizeof(*sb));
	if (!sb) {
		return -ENOMEM;
	}
	/* Invalidate old superblocks first, so a crash mid-format never mounts stale state. */
	rc = zero_range(dev, 0, 1);
	if (!rc) {
		rc = zero_range(dev, dev->num_blocks - 1, 1);
	}
	if (!rc) {
		rc = dev->flush(dev->ctx);
	}
	/* Fresh BIR (all zero = "no CRC recorded yet") and empty slab maps. */
	if (!rc) {
		rc = zero_range(dev, l.bir_start, l.bir_blocks);
	}
	if (!rc) {
		rc = nvx_slabmap_init_on_disk(dev, &l);
	}
	if (rc) {
		goto out;
	}

	sb->magic = NVX_SB_MAGIC;
	sb->format_major = NVX_FORMAT_MAJOR;
	sb->format_minor = NVX_FORMAT_MINOR;
	sb->block_size = NVX_BLOCK_SIZE;
	if (memcmp(o->pool_uuid, zero_uuid, 16) == 0) {
		if (getrandom(sb->pool_uuid, 16, 0) != 16) {
			rc = -EIO;
			goto out;
		}
		sb->pool_uuid[6] = (sb->pool_uuid[6] & 0x0f) | 0x40; /* RFC 4122 v4 */
		sb->pool_uuid[8] = (sb->pool_uuid[8] & 0x3f) | 0x80;
	} else {
		memcpy(sb->pool_uuid, o->pool_uuid, 16);
	}
	if (getrandom(sb->disk_uuid, 16, 0) != 16) {
		rc = -EIO;
		goto out;
	}
	sb->disk_uuid[6] = (sb->disk_uuid[6] & 0x0f) | 0x40;
	sb->disk_uuid[8] = (sb->disk_uuid[8] & 0x3f) | 0x80;
	sb->disk_id = o->disk_id;
	sb->media_tier = o->media_tier;
	sb->flags = o->tier0 ? NVX_SB_TIER0 : 0;
	sb->slab_blocks = NVX_SLAB_BLOCKS;
	sb->generation = 0; /* nvx_sb_update makes it 1 */
	sb->created_unix = (uint64_t)time(NULL);
	sb->disk_blocks = l.disk_blocks;
	sb->bir_start = l.bir_start;
	sb->bir_blocks = l.bir_blocks;
	sb->smap_a_start = l.smap_a_start;
	sb->smap_b_start = l.smap_b_start;
	sb->smap_blocks = l.smap_blocks;
	sb->journal_start = l.journal_start;
	sb->journal_blocks = l.journal_blocks;
	sb->meta_start = l.meta_start;
	sb->meta_blocks = l.meta_blocks;
	sb->data_start = l.data_start;
	sb->nslabs = l.nslabs;
	sb->reactors = l.reactors;
	if (o->label) {
		strncpy(sb->label, o->label, sizeof(sb->label) - 1);
	}
	/* Superblocks last: the disk only counts as formatted once they are durable. */
	rc = nvx_sb_update(dev, sb);
	if (!rc && out) {
		memcpy(out, sb, sizeof(*sb));
	}
out:
	free(sb);
	return rc;
}

int
nvx_mount(struct nvx_blkdev *dev, nvx_superblock_t *sb, struct nvx_mount_info *info)
{
	nvx_superblock_t *p = malloc(2 * sizeof(*p)), *b, *win;
	struct nvx_mount_info mi = {0};
	int rp, rb, rc = 0;

	if (!p) {
		return -ENOMEM;
	}
	b = p + 1;
	rp = dev->read(dev->ctx, 0, 1, p);
	rp = rp ? rp : nvx_sb_check(p);
	/* The backup is at the recorded end of the disk; fall back to the device end. */
	rb = dev->read(dev->ctx, (rp == 0 ? p->disk_blocks : dev->num_blocks) - 1, 1, b);
	rb = rb ? rb : nvx_sb_check(b);
	mi.primary_valid = rp == 0;
	mi.backup_valid = rb == 0;

	if (rp == -EPROTONOSUPPORT || rb == -EPROTONOSUPPORT) {
		if (!(rp == 0 || rb == 0)) {
			rc = -EPROTONOSUPPORT;
			goto out;
		}
	}
	if (rp && rb) {
		rc = -EUCLEAN;
		goto out;
	}
	if (rp == 0 && rb == 0) {
		win = b->generation > p->generation ? b : p;
	} else {
		win = rp == 0 ? p : b;
	}
	if (win->disk_blocks > dev->num_blocks) {
		rc = -ERANGE;
		goto out;
	}
	/* Repair the stale or torn copy so both are current. */
	if (rp || rb || p->generation != b->generation) {
		uint64_t lba = (win == p) ? win->disk_blocks - 1 : 0;

		rc = dev->write(dev->ctx, lba, 1, win);
		rc = rc ? rc : dev->flush(dev->ctx);
		if (rc) {
			goto out;
		}
		mi.repaired = 1;
	}
	memcpy(sb, win, sizeof(*sb));
out:
	if (info) {
		*info = mi;
	}
	free(p);
	return rc;
}
