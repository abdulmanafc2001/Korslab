/*
 * SPDK bdev module for the crash simulator. TEST INFRASTRUCTURE ONLY: it uses a mutex
 * and malloc on the I/O path, which production data-plane code must never do.
 */
#include "korslab/bdev_crashsim.h"
#include "korslab/crashsim.h"

#include "spdk/stdinc.h"
#include "spdk/bdev_module.h"
#include "spdk/json.h"
#include "spdk/log.h"
#include "spdk/string.h"
#include "spdk/thread.h"
#include "spdk/util.h"

#include <pthread.h>

struct crashsim_disk {
	struct spdk_bdev bdev;
	struct nvx_crashsim *cs;
	pthread_mutex_t lock;
	TAILQ_ENTRY(crashsim_disk) link;
};

static TAILQ_HEAD(, crashsim_disk) g_disks = TAILQ_HEAD_INITIALIZER(g_disks);

static int crashsim_init(void);
static int crashsim_ctx_size(void);

static struct spdk_bdev_module crashsim_if = {
	.name = "crashsim",
	.module_init = crashsim_init,
	.get_ctx_size = crashsim_ctx_size,
};

SPDK_BDEV_MODULE_REGISTER(crashsim, &crashsim_if)

static int
crashsim_init(void)
{
	return 0;
}

static int
crashsim_ctx_size(void)
{
	return 0;
}

static struct crashsim_disk *
find_disk(const char *name)
{
	struct crashsim_disk *d;

	TAILQ_FOREACH(d, &g_disks, link) {
		if (strcmp(d->bdev.name, name) == 0) {
			return d;
		}
	}
	return NULL;
}

static void
free_disk(struct crashsim_disk *d)
{
	nvx_crashsim_destroy(d->cs);
	pthread_mutex_destroy(&d->lock);
	free(d->bdev.name);
	free(d);
}

static void
io_device_unregistered(void *io_device)
{
	free_disk(io_device);
}

static int
crashsim_destruct(void *ctx)
{
	struct crashsim_disk *d = ctx;

	TAILQ_REMOVE(&g_disks, d, link);
	spdk_io_device_unregister(d, io_device_unregistered);
	return 0;
}

static void
do_rw(struct crashsim_disk *d, struct spdk_bdev_io *io)
{
	uint64_t lba = io->u.bdev.offset_blocks;
	uint32_t n = (uint32_t)io->u.bdev.num_blocks;
	size_t len = (size_t)n * NVX_CS_BLOCK_SIZE;
	void *tmp = malloc(len);
	int rc;

	if (!tmp) {
		spdk_bdev_io_complete(io, SPDK_BDEV_IO_STATUS_NOMEM);
		return;
	}
	pthread_mutex_lock(&d->lock);
	if (io->type == SPDK_BDEV_IO_TYPE_READ) {
		rc = nvx_crashsim_read(d->cs, lba, n, tmp);
		if (rc == 0) {
			spdk_copy_buf_to_iovs(io->u.bdev.iovs, io->u.bdev.iovcnt, tmp, len);
		}
	} else {
		spdk_copy_iovs_to_buf(tmp, len, io->u.bdev.iovs, io->u.bdev.iovcnt);
		rc = nvx_crashsim_write(d->cs, lba, n, tmp, 0);
	}
	pthread_mutex_unlock(&d->lock);
	free(tmp);
	spdk_bdev_io_complete(io, rc ? SPDK_BDEV_IO_STATUS_FAILED : SPDK_BDEV_IO_STATUS_SUCCESS);
}

static void
read_buf_ready(struct spdk_io_channel *ch, struct spdk_bdev_io *io, bool success)
{
	(void)ch;
	if (!success) {
		spdk_bdev_io_complete(io, SPDK_BDEV_IO_STATUS_FAILED);
		return;
	}
	do_rw(io->bdev->ctxt, io);
}

static void
crashsim_submit(struct spdk_io_channel *ch, struct spdk_bdev_io *io)
{
	struct crashsim_disk *d = io->bdev->ctxt;

	(void)ch;
	switch (io->type) {
	case SPDK_BDEV_IO_TYPE_READ:
		spdk_bdev_io_get_buf(io, read_buf_ready, io->u.bdev.num_blocks * io->bdev->blocklen);
		return;
	case SPDK_BDEV_IO_TYPE_WRITE:
		do_rw(d, io);
		return;
	case SPDK_BDEV_IO_TYPE_FLUSH:
		pthread_mutex_lock(&d->lock);
		nvx_crashsim_flush(d->cs);
		pthread_mutex_unlock(&d->lock);
		spdk_bdev_io_complete(io, SPDK_BDEV_IO_STATUS_SUCCESS);
		return;
	case SPDK_BDEV_IO_TYPE_RESET:
		spdk_bdev_io_complete(io, SPDK_BDEV_IO_STATUS_SUCCESS);
		return;
	default:
		spdk_bdev_io_complete(io, SPDK_BDEV_IO_STATUS_FAILED);
	}
}

static bool
crashsim_io_type_supported(void *ctx, enum spdk_bdev_io_type t)
{
	(void)ctx;
	return t == SPDK_BDEV_IO_TYPE_READ || t == SPDK_BDEV_IO_TYPE_WRITE || t == SPDK_BDEV_IO_TYPE_FLUSH ||
	       t == SPDK_BDEV_IO_TYPE_RESET;
}

static struct spdk_io_channel *
crashsim_get_io_channel(void *ctx)
{
	return spdk_get_io_channel(ctx);
}

static int
channel_create(void *io_device, void *ctx)
{
	(void)io_device;
	(void)ctx;
	return 0;
}

static void
channel_destroy(void *io_device, void *ctx)
{
	(void)io_device;
	(void)ctx;
}

static void
crashsim_write_config(struct spdk_bdev *bdev, struct spdk_json_write_ctx *w)
{
	spdk_json_write_object_begin(w);
	spdk_json_write_named_string(w, "method", "bdev_crashsim_create");
	spdk_json_write_named_object_begin(w, "params");
	spdk_json_write_named_string(w, "name", bdev->name);
	spdk_json_write_named_uint64(w, "num_blocks", bdev->blockcnt);
	spdk_json_write_object_end(w);
	spdk_json_write_object_end(w);
}

static int
crashsim_dump_info(void *ctx, struct spdk_json_write_ctx *w)
{
	struct crashsim_disk *d = ctx;
	struct nvx_crashsim_stats st;

	pthread_mutex_lock(&d->lock);
	nvx_crashsim_get_stats(d->cs, &st);
	pthread_mutex_unlock(&d->lock);
	spdk_json_write_named_object_begin(w, "crashsim");
	spdk_json_write_named_uint64(w, "pending_writes", st.pending_writes);
	spdk_json_write_named_uint64(w, "crashes", st.crashes);
	spdk_json_write_named_uint64(w, "units_persisted", st.units_persisted);
	spdk_json_write_named_uint64(w, "units_lost", st.units_lost);
	spdk_json_write_object_end(w);
	return 0;
}

static const struct spdk_bdev_fn_table crashsim_fn_table = {
	.destruct = crashsim_destruct,
	.submit_request = crashsim_submit,
	.io_type_supported = crashsim_io_type_supported,
	.get_io_channel = crashsim_get_io_channel,
	.dump_info_json = crashsim_dump_info,
	.write_config_json = crashsim_write_config,
};

int
bdev_crashsim_create(const char *name, uint64_t num_blocks, struct spdk_bdev **out)
{
	struct crashsim_disk *d;
	int rc;

	if (!name || num_blocks == 0) {
		return -EINVAL;
	}
	if (find_disk(name)) {
		return -EEXIST;
	}
	d = calloc(1, sizeof(*d));
	if (!d) {
		return -ENOMEM;
	}
	d->cs = nvx_crashsim_create(num_blocks);
	d->bdev.name = strdup(name);
	if (!d->cs || !d->bdev.name) {
		nvx_crashsim_destroy(d->cs);
		free(d->bdev.name);
		free(d);
		return -ENOMEM;
	}
	pthread_mutex_init(&d->lock, NULL);
	d->bdev.product_name = "Crash Simulator Disk";
	d->bdev.module = &crashsim_if;
	d->bdev.blocklen = NVX_CS_BLOCK_SIZE;
	d->bdev.blockcnt = num_blocks;
	d->bdev.write_cache = 1;
	d->bdev.ctxt = d;
	d->bdev.fn_table = &crashsim_fn_table;

	spdk_io_device_register(d, channel_create, channel_destroy, 0, name);
	rc = spdk_bdev_register(&d->bdev);
	if (rc) {
		spdk_io_device_unregister(d, io_device_unregistered);
		return rc;
	}
	TAILQ_INSERT_TAIL(&g_disks, d, link);
	if (out) {
		*out = &d->bdev;
	}
	return 0;
}

void
bdev_crashsim_delete(const char *name, bdev_crashsim_delete_cb cb, void *arg)
{
	int rc = spdk_bdev_unregister_by_name(name, &crashsim_if, cb, arg);

	if (rc) {
		cb(arg, rc);
	}
}

int
bdev_crashsim_crash(const char *name, uint64_t seed, unsigned persist_pct, unsigned flags)
{
	struct crashsim_disk *d = find_disk(name);

	if (!d) {
		return -ENODEV;
	}
	pthread_mutex_lock(&d->lock);
	nvx_crashsim_crash(d->cs, seed, persist_pct, flags);
	pthread_mutex_unlock(&d->lock);
	SPDK_NOTICELOG("crashsim %s: power cut (seed %" PRIu64 ", keep %u%%%s)\n", name, seed, persist_pct,
		       (flags & NVX_CS_CRASH_TEAR_SECTORS) ? ", 512 B tearing" : "");
	return 0;
}

int
bdev_crashsim_stats(const char *name, struct nvx_crashsim_stats *st)
{
	struct crashsim_disk *d = find_disk(name);

	if (!d) {
		return -ENODEV;
	}
	pthread_mutex_lock(&d->lock);
	nvx_crashsim_get_stats(d->cs, st);
	pthread_mutex_unlock(&d->lock);
	return 0;
}
