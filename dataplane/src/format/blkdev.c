#include "sds/blkdev.h"
#include "sds/crashsim.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

/* ---------------------------------------------------------------- crash simulator */
static int
cs_read(void *ctx, uint64_t lba, uint32_t n, void *buf)
{
	return sds_crashsim_read(ctx, lba, n, buf);
}

static int
cs_write(void *ctx, uint64_t lba, uint32_t n, const void *buf)
{
	return sds_crashsim_write(ctx, lba, n, buf, 0);
}

static int
cs_write_fua(void *ctx, uint64_t lba, uint32_t n, const void *buf)
{
	return sds_crashsim_write(ctx, lba, n, buf, SDS_CS_WRITE_FUA);
}

static int
cs_flush(void *ctx)
{
	return sds_crashsim_flush(ctx);
}

void
sds_blkdev_from_crashsim(struct sds_blkdev *dev, struct sds_crashsim *cs)
{
	dev->ctx = cs;
	dev->num_blocks = sds_crashsim_num_blocks(cs);
	dev->read = cs_read;
	dev->write = cs_write;
	dev->flush = cs_flush;
	dev->write_fua = cs_write_fua;
}

/* ---------------------------------------------------------------- file / block device */
struct file_dev {
	int fd;
};

static int
f_io(int fd, uint64_t lba, uint32_t n, void *buf, int wr)
{
	size_t len = (size_t)n * SDS_BLOCK_SIZE, done = 0;
	off_t off = (off_t)(lba * SDS_BLOCK_SIZE);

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
f_flush(void *ctx)
{
	return fdatasync(((struct file_dev *)ctx)->fd) ? -errno : 0;
}

int
sds_blkdev_open_file(struct sds_blkdev *dev, const char *path, int create, uint64_t size_bytes)
{
	struct file_dev *f;
	struct stat st;
	uint64_t bytes;
	int fd = open(path, O_RDWR | O_CLOEXEC | (create ? O_CREAT : 0), 0644);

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
	dev->ctx = f;
	dev->num_blocks = bytes / SDS_BLOCK_SIZE;
	dev->read = f_read;
	dev->write = f_write;
	dev->flush = f_flush;
	dev->write_fua = NULL; /* pwrite + fdatasync */
	return 0;
err:
	{
		int e = -errno;

		close(fd);
		return e;
	}
}

void
sds_blkdev_close_file(struct sds_blkdev *dev)
{
	struct file_dev *f = dev->ctx;

	if (f) {
		close(f->fd);
		free(f);
		dev->ctx = NULL;
	}
}
