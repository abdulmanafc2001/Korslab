/*
 * Minimal synchronous block-device interface for format, mount and offline tools.
 * Implementations: crash simulator (tests), file / block device (tools). The SPDK
 * data path uses asynchronous bdev I/O and does not go through this interface.
 */
#ifndef NVX_BLKDEV_H
#define NVX_BLKDEV_H

#include <stdint.h>

#define NVX_BLOCK_SIZE 4096u

struct nvx_blkdev {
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
int nvx_blkdev_write_zeroes(struct nvx_blkdev *dev, uint64_t lba, uint32_t nblocks);

static inline int
nvx_blkdev_write_fua(struct nvx_blkdev *dev, uint64_t lba, uint32_t nblocks, const void *buf)
{
	int rc;

	if (dev->write_fua) {
		return dev->write_fua(dev->ctx, lba, nblocks, buf);
	}
	rc = dev->write(dev->ctx, lba, nblocks, buf);
	return rc ? rc : dev->flush(dev->ctx);
}

/* Crash-simulator backed device (tests). */
struct nvx_crashsim;
void nvx_blkdev_from_crashsim(struct nvx_blkdev *dev, struct nvx_crashsim *cs);

/* File or block-device backed (tools). Returns 0 or -errno. */
int nvx_blkdev_open_file(struct nvx_blkdev *dev, const char *path, int create, uint64_t size_bytes);
void nvx_blkdev_close_file(struct nvx_blkdev *dev);

#endif
