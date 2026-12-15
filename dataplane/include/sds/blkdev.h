/*
 * Minimal synchronous block-device interface for format, mount and offline tools.
 * Implementations: crash simulator (tests), file / block device (tools). The SPDK
 * data path uses asynchronous bdev I/O and does not go through this interface.
 */
#ifndef SDS_BLKDEV_H
#define SDS_BLKDEV_H

#include <stdint.h>

#define SDS_BLOCK_SIZE 4096u

struct sds_blkdev {
	void *ctx;
	uint64_t num_blocks;   /* 4 KB blocks */
	int (*read)(void *ctx, uint64_t lba, uint32_t nblocks, void *buf);
	int (*write)(void *ctx, uint64_t lba, uint32_t nblocks, const void *buf);
	int (*flush)(void *ctx);
	/* Optional: write that is durable on completion (NVMe FUA). NULL: write + flush. */
	int (*write_fua)(void *ctx, uint64_t lba, uint32_t nblocks, const void *buf);
	/*
	 * Optional: blocks read as zeroes afterwards, with the durability of a plain write
	 * (flush). Cheaper than writing zero buffers when the device can do it in metadata
	 * (fallocate ZERO_RANGE, NVMe Write Zeroes). NULL: write zero buffers.
	 */
	int (*write_zeroes)(void *ctx, uint64_t lba, uint32_t nblocks);
};

/* Zero blocks [lba, lba + nblocks): write_zeroes if offered, else zero buffers. */
int sds_blkdev_write_zeroes(struct sds_blkdev *dev, uint64_t lba, uint32_t nblocks);

static inline int
sds_blkdev_write_fua(struct sds_blkdev *dev, uint64_t lba, uint32_t nblocks, const void *buf)
{
	int rc;

	if (dev->write_fua) {
		return dev->write_fua(dev->ctx, lba, nblocks, buf);
	}
	rc = dev->write(dev->ctx, lba, nblocks, buf);
	return rc ? rc : dev->flush(dev->ctx);
}

/* Crash-simulator backed device (tests). */
struct sds_crashsim;
void sds_blkdev_from_crashsim(struct sds_blkdev *dev, struct sds_crashsim *cs);

/* File or block-device backed (tools). Returns 0 or -errno. */
int sds_blkdev_open_file(struct sds_blkdev *dev, const char *path, int create, uint64_t size_bytes);
void sds_blkdev_close_file(struct sds_blkdev *dev);

#endif
