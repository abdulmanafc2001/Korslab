#include "korslab/blkdev.h"
#include "korslab/crashsim.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/falloc.h>
#include <linux/fs.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

/* 64 KB of zeroes for devices without write_zeroes. */
static const uint8_t zero_buf[16 * NVX_BLOCK_SIZE];

int
nvx_blkdev_write_zeroes(struct nvx_blkdev *dev, uint64_t lba, uint32_t n)
{
	if (dev->write_zeroes) {
		return dev->write_zeroes(dev->ctx, lba, n);
	}
	while (n) {
		uint32_t cnt = n < 16 ? n : 16;
		int rc = dev->write(dev->ctx, lba, cnt, zero_buf);

		if (rc) {
			return rc;
		}
		lba += cnt;
		n -= cnt;
	}
	return 0;
}

/* ---------------------------------------------------------------- crash simulator */
static int
cs_read(void *ctx, uint64_t lba, uint32_t n, void *buf)
{
	return nvx_crashsim_read(ctx, lba, n, buf);
}

static int
cs_write(void *ctx, uint64_t lba, uint32_t n, const void *buf)
{
	return nvx_crashsim_write(ctx, lba, n, buf, 0);
}

static int
cs_write_fua(void *ctx, uint64_t lba, uint32_t n, const void *buf)
{
	return nvx_crashsim_write(ctx, lba, n, buf, NVX_CS_WRITE_FUA);
}

static int
cs_flush(void *ctx)
{
	return nvx_crashsim_flush(ctx);
}

/* A volatile write of zero buffers: lost or torn by a crash like any other write. */
static int
cs_write_zeroes(void *ctx, uint64_t lba, uint32_t n)
{
	while (n) {
		uint32_t cnt = n < 16 ? n : 16;
		int rc = nvx_crashsim_write(ctx, lba, cnt, zero_buf, 0);

		if (rc) {
			return rc;
		}
		lba += cnt;
		n -= cnt;
	}
	return 0;
}

void
nvx_blkdev_from_crashsim(struct nvx_blkdev *dev, struct nvx_crashsim *cs)
{
	dev->ctx = cs;
	dev->num_blocks = nvx_crashsim_num_blocks(cs);
	dev->read = cs_read;
	dev->write = cs_write;
	dev->flush = cs_flush;
	dev->write_fua = cs_write_fua;
	dev->write_zeroes = cs_write_zeroes;
}

/* ---------------------------------------------------------------- file / block device */
struct file_dev {
	int fd;
	int zero_mode;   /* ZM_*: how write_zeroes is done */
};

enum { ZM_BUFFERS, ZM_FALLOCATE, ZM_BLKZEROOUT };

static int
f_io(int fd, uint64_t lba, uint32_t n, void *buf, int wr)
{
	size_t len = (size_t)n * NVX_BLOCK_SIZE, done = 0;
	off_t off = (off_t)(lba * NVX_BLOCK_SIZE);

	while (done < len) {
		ssize_t r = wr ? pwrite(fd, (const char *)buf + done, len - done, off + (off_t)done)
			       : pread(fd, (char *)buf + done, len - done, off + (off_t)done);
		if (r < 0) {
			if (errno == EINTR) {
				continue;
			}
			return -errno;
		}
		if (r == 0) {
			return -EIO; /* short file */
		}
		done += (size_t)r;
	}
	return 0;
}

static int
f_read(void *ctx, uint64_t lba, uint32_t n, void *buf)
{
	return f_io(((struct file_dev *)ctx)->fd, lba, n, buf, 0);
}

static int
f_write(void *ctx, uint64_t lba, uint32_t n, const void *buf)
{
	return f_io(((struct file_dev *)ctx)->fd, lba, n, (void *)buf, 1);
}

static int
f_write_zeroes(void *ctx, uint64_t lba, uint32_t n)
{
	struct file_dev *f = ctx;
	off_t off = (off_t)(lba * NVX_BLOCK_SIZE), len = (off_t)n * NVX_BLOCK_SIZE;

	if (f->zero_mode == ZM_FALLOCATE) {
		if (fallocate(f->fd, FALLOC_FL_ZERO_RANGE | FALLOC_FL_KEEP_SIZE, off, len) == 0) {
			return 0;
		}
		if (errno != EOPNOTSUPP && errno != ENOSYS && errno != EINVAL) {
			return -errno;
		}
		f->zero_mode = ZM_BUFFERS; /* this filesystem cannot: stop trying */
	} else if (f->zero_mode == ZM_BLKZEROOUT) {
		uint64_t range[2] = { (uint64_t)off, (uint64_t)len };

		return ioctl(f->fd, BLKZEROOUT, range) == 0 ? 0 : -errno;
	}
	while (n) {
		uint32_t cnt = n < 16 ? n : 16;
		int rc = f_io(f->fd, lba, cnt, (void *)zero_buf, 1);

		if (rc) {
			return rc;
		}
		lba += cnt;
		n -= cnt;
	}
	return 0;
}

/*
 * A block device zeroes in the device (BLKZEROOUT) only if it offloads Write Zeroes;
 * otherwise the kernel would write zero pages synchronously, slower than buffered writes.
 */
static int
blk_offloads_zeroes(dev_t rdev)
{
	static const char *const paths[] = { "/sys/dev/block/%u:%u/queue/write_zeroes_max_bytes",
					     "/sys/dev/block/%u:%u/../queue/write_zeroes_max_bytes" };
	char path[96];
	unsigned long long v = 0;

	for (int i = 0; i < 2; i++) {
		FILE *fp;

		snprintf(path, sizeof(path), paths[i], major(rdev), minor(rdev));
		fp = fopen(path, "re");
		if (fp) {
			int ok = fscanf(fp, "%llu", &v) == 1;

			fclose(fp);
			return ok && v > 0;
		}
	}
	return 0;
}

static int
f_flush(void *ctx)
{
	return fdatasync(((struct file_dev *)ctx)->fd) ? -errno : 0;
}

int
nvx_blkdev_open_file(struct nvx_blkdev *dev, const char *path, int create, uint64_t size_bytes)
{
	struct file_dev *f;
	struct stat st;
	uint64_t bytes;
	/*
	 * A block device is opened exclusively (O_EXCL without O_CREAT): the open fails with
	 * EBUSY while the disk is mounted or held (device-mapper, md, another exclusive
	 * opener such as ceph-osd), and nothing can mount or claim it while Korslab has it.
	 */
	int excl = !create && stat(path, &st) == 0 && S_ISBLK(st.st_mode) ? O_EXCL : 0;
	int fd = open(path, O_RDWR | O_CLOEXEC | excl | (create ? O_CREAT : 0), 0644);

	if (fd < 0) {
		return -errno;
	}
	if (fstat(fd, &st) < 0) {
		goto err;
	}
	if (S_ISBLK(st.st_mode)) {
		if (ioctl(fd, BLKGETSIZE64, &bytes) < 0) {
			goto err;
		}
	} else {
		if (create && size_bytes && (uint64_t)st.st_size < size_bytes && ftruncate(fd, (off_t)size_bytes) < 0) {
			goto err;
		}
		if (fstat(fd, &st) < 0) {
			goto err;
		}
		bytes = (uint64_t)st.st_size;
	}
	f = calloc(1, sizeof(*f));
	if (!f) {
		close(fd);
		return -ENOMEM;
	}
	f->fd = fd;
	f->zero_mode = S_ISBLK(st.st_mode) ? (blk_offloads_zeroes(st.st_rdev) ? ZM_BLKZEROOUT : ZM_BUFFERS)
					   : ZM_FALLOCATE;
	dev->ctx = f;
	dev->num_blocks = bytes / NVX_BLOCK_SIZE;
	dev->read = f_read;
	dev->write = f_write;
	dev->flush = f_flush;
	dev->write_fua = NULL; /* pwrite + fdatasync */
	dev->write_zeroes = f_write_zeroes;
	return 0;
err:
	{
		int e = -errno;

		close(fd);
		return e;
	}
}

void
nvx_blkdev_close_file(struct nvx_blkdev *dev)
{
	struct file_dev *f = dev->ctx;

	if (f) {
		close(f->fd);
		free(f);
		dev->ctx = NULL;
	}
}
