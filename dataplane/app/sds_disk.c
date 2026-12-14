/*
 * sds_disk: offline disk tool for on-disk format v1.
 *
 *   sds_disk format  <dev> [--size 10G] [--disk-id N] [--tier nvme|ssd|hdd] [--tier0]
 *                          [--reactors N] [--ring-mb N] [--meta-mb N] [--label TEXT] [--yes]
 *   sds_disk inspect <dev>
 *   sds_disk pool-create <dev>          initialise an empty pool (Tier 0 disk)
 *   sds_disk pool-info   <dev> [dev...] open the pool (all members, any order; runs recovery),
 *                                       list disks and volumes
 *   sds_disk pool-add-disk <pool devs...> --add <new-dev> --tier nvme|ssd|hdd [--label TEXT]
 *                          [--size 10G] [--yes]
 *                                       format <new-dev> as a data disk of the pool and add it
 *   sds_disk alloc   <dev> [count]      allocate slabs (testing)
 *   sds_disk free    <dev> <slab>
 *
 * <dev> is a block device or an image file (--size creates/extends a sparse file).
 * Never run against a disk that a running sds_dataplane has open.
 */
#include "sds/blkdev.h"
#include "sds/format.h"
#include "sds/pool.h"
#include "sds/slabmap.h"

#include <errno.h>
#include <getopt.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const char *tier_name[] = { "nvme", "ssd", "hdd" };

static void
uuid_str(const uint8_t u[16], char out[37])
{
	snprintf(out, 37, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", u[0], u[1], u[2],
		 u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
}

static double
gib(uint64_t blocks)
{
	return (double)blocks * SDS_BLOCK_SIZE / (1 << 30);
}

static int
parse_size(const char *s, uint64_t *out)
{
	char *end;
	double v = strtod(s, &end);
	uint64_t mul = 1;

	switch (*end) {
	case 'T': case 't': mul = 1ull << 40; break;
	case 'G': case 'g': mul = 1ull << 30; break;
	case 'M': case 'm': mul = 1ull << 20; break;
	case '\0': break;
	default: return -EINVAL;
	}
	if (v <= 0) {
		return -EINVAL;
	}
	*out = (uint64_t)(v * (double)mul);
	return 0;
}

static void
print_sb(const sds_superblock_t *sb, const struct sds_mount_info *mi, const struct sds_slabmap *m)
{
	char pu[37], du[37];
	time_t t = (time_t)sb->created_unix;
	char ts[32];

	uuid_str(sb->pool_uuid, pu);
	uuid_str(sb->disk_uuid, du);
	strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", localtime(&t));
	printf("format       v%u.%u   label \"%s\"   created %s\n", sb->format_major, sb->format_minor, sb->label, ts);
	printf("pool         %s\n", pu);
	printf("disk         %s   id %u   tier %s%s\n", du, sb->disk_id,
	       sb->media_tier < 3 ? tier_name[sb->media_tier] : "?", (sb->flags & SDS_SB_TIER0) ? "   [Tier 0]" : "");
	printf("generation   %" PRIu64 "   superblocks: primary %s, backup %s%s\n", sb->generation,
	       mi->primary_valid ? "ok" : "BAD", mi->backup_valid ? "ok" : "BAD", mi->repaired ? " (repaired)" : "");
	printf("\n%-14s %14s %12s %10s\n", "region", "start block", "blocks", "GiB");
	printf("%-14s %14d %12d %10.3f\n", "superblock", 0, 1, gib(1));
	printf("%-14s %14" PRIu64 " %12" PRIu64 " %10.3f\n", "bir", sb->bir_start, sb->bir_blocks, gib(sb->bir_blocks));
	printf("%-14s %14" PRIu64 " %12" PRIu64 " %10.3f\n", "slab map A", sb->smap_a_start, sb->smap_blocks,
	       gib(sb->smap_blocks));
	printf("%-14s %14" PRIu64 " %12" PRIu64 " %10.3f\n", "slab map B", sb->smap_b_start, sb->smap_blocks,
	       gib(sb->smap_blocks));
	if (sb->flags & SDS_SB_TIER0) {
		printf("%-14s %14" PRIu64 " %12" PRIu64 " %10.3f   (%u reactor rings)\n", "journal", sb->journal_start,
		       sb->journal_blocks, gib(sb->journal_blocks), sb->reactors);
		printf("%-14s %14" PRIu64 " %12" PRIu64 " %10.3f\n", "metadata", sb->meta_start, sb->meta_blocks,
		       gib(sb->meta_blocks));
	}
	printf("%-14s %14" PRIu64 " %12" PRIu64 " %10.3f   (%u x 64 MB slabs)\n", "data", sb->data_start,
	       (uint64_t)sb->nslabs * SDS_SLAB_BLOCKS, gib((uint64_t)sb->nslabs * SDS_SLAB_BLOCKS), sb->nslabs);
	printf("%-14s %14" PRIu64 " %12d %10.3f\n", "backup sb", sb->disk_blocks - 1, 1, gib(1));
	printf("\ndisk %.2f GiB, data %.2f GiB (%.1f%% usable)\n", gib(sb->disk_blocks),
	       gib((uint64_t)sb->nslabs * SDS_SLAB_BLOCKS),
	       100.0 * (double)sb->nslabs * SDS_SLAB_BLOCKS / (double)sb->disk_blocks);
	if (m) {
		printf("slabs        %u used / %u total   (slab map generation %" PRIu64 ")\n", sds_slabmap_used(m),
		       sds_slabmap_nslabs(m), sds_slabmap_generation(m));
	}
}

static int
open_mounted(const char *path, struct sds_blkdev *dev, sds_superblock_t *sb, struct sds_mount_info *mi,
	     struct sds_layout *l, struct sds_slabmap **m)
{
	int rc = sds_blkdev_open_file(dev, path, 0, 0);

	if (rc) {
		fprintf(stderr, "open %s: %s\n", path, strerror(-rc));
		return rc;
	}
	rc = sds_mount(dev, sb, mi);
	if (rc) {
		fprintf(stderr, "mount %s: %s\n", path,
			rc == -EUCLEAN ? "no valid superblock (not formatted, or both copies damaged)" : strerror(-rc));
		sds_blkdev_close_file(dev);
		return rc;
	}
	sds_sb_to_layout(sb, l);
	rc = sds_slabmap_load(dev, l, m);
	if (rc) {
		fprintf(stderr, "slab map: %s\n", rc == -EUCLEAN ? "both copies damaged" : strerror(-rc));
		sds_blkdev_close_file(dev);
	}
	return rc;
}

static int
cmd_format(int argc, char **argv)
{
	static const struct option lo[] = {
		{"size", required_argument, NULL, 's'}, {"disk-id", required_argument, NULL, 'd'},
		{"tier", required_argument, NULL, 't'}, {"tier0", no_argument, NULL, '0'},
		{"reactors", required_argument, NULL, 'r'}, {"label", required_argument, NULL, 'l'},
		{"ring-mb", required_argument, NULL, 'j'}, {"meta-mb", required_argument, NULL, 'm'},
		{"yes", no_argument, NULL, 'y'}, {NULL, 0, NULL, 0},
	};
	struct sds_format_opts o = { .media_tier = SDS_TIER_NVME };
	struct sds_blkdev dev;
	struct sds_mount_info mi = { 1, 1, 0 };
	sds_superblock_t sb;
	uint64_t size = 0;
	int yes = 0, c, rc;

	while ((c = getopt_long(argc, argv, "", lo, NULL)) != -1) {
		switch (c) {
		case 's': if (parse_size(optarg, &size)) { fprintf(stderr, "bad --size\n"); return 2; } break;
		case 'd': o.disk_id = (uint16_t)atoi(optarg); break;
		case 't':
			o.media_tier = !strcmp(optarg, "ssd") ? SDS_TIER_SSD : !strcmp(optarg, "hdd") ? SDS_TIER_HDD : SDS_TIER_NVME;
			break;
		case '0': o.tier0 = 1; break;
		case 'r': o.reactors = (uint32_t)atoi(optarg); break;
		case 'l': o.label = optarg; break;
		case 'j': o.ring_blocks = strtoull(optarg, NULL, 0) * (1u << 20) / SDS_BLOCK_SIZE; break;
		case 'm': o.meta_blocks = strtoull(optarg, NULL, 0) * (1u << 20) / SDS_BLOCK_SIZE; break;
		case 'y': yes = 1; break;
		default: return 2;
		}
	}
	if (optind != argc - 1) {
		fprintf(stderr, "usage: sds_disk format <dev> [options]\n");
		return 2;
	}
	rc = sds_blkdev_open_file(&dev, argv[optind], size != 0, size);
	if (rc) {
		fprintf(stderr, "open %s: %s\n", argv[optind], strerror(-rc));
		return 1;
	}
	if (!yes && sds_mount(&dev, &sb, NULL) == 0) {
		fprintf(stderr, "%s already holds pool data (label \"%s\"); add --yes to destroy it\n", argv[optind],
			sb.label);
		sds_blkdev_close_file(&dev);
		return 1;
	}
	rc = sds_format(&dev, &o, &sb);
	if (rc) {
		fprintf(stderr, "format: %s\n", rc == -ENOSPC ? "disk too small for this layout" : strerror(-rc));
	} else {
		print_sb(&sb, &mi, NULL);
	}
	sds_blkdev_close_file(&dev);
	return rc ? 1 : 0;
}

static void
close_all(struct sds_blkdev *devs, int n)
{
	for (int i = 0; i < n; i++) {
		sds_blkdev_close_file(&devs[i]);
	}
}

static int
open_all(char **paths, int n, struct sds_blkdev *devs, struct sds_blkdev **pdevs)
{
	for (int i = 0; i < n; i++) {
		int rc = sds_blkdev_open_file(&devs[i], paths[i], 0, 0);

		if (rc) {
			fprintf(stderr, "open %s: %s\n", paths[i], strerror(-rc));
			close_all(devs, i);
			return rc;
		}
		pdevs[i] = &devs[i];
	}
	return 0;
}

static const char *
open_err(int rc)
{
	switch (rc) {
	case -ENOENT: return "no pool on the Tier 0 disk (run pool-create)";
	case -ENODEV: return "a pool member is missing: pass every disk of the pool";
	case -EINVAL: return "disks from different pools (or two Tier 0 disks with checkpoints)";
	case -EMEDIUMTYPE: return "no Tier 0 disk among the devices";
	default: return strerror(-rc);
	}
}

static void
print_pool(struct sds_pool *p, const struct sds_recovery_stats *rs)
{
	struct sds_disk_info di[SDS_POOL_MAX_DISKS];
	struct sds_pool_stats st;
	struct sds_vol_info vi[64];
	int n, nd;

	sds_pool_get_stats(p, &st);
	printf("pool generation %" PRIu64 "   %u disk%s   slabs %u/%u used   extents %u/%u used   journal ring %" PRIu64
	       " blocks\n", st.generation, st.disks, st.disks == 1 ? "" : "s", st.slabs_used, st.slabs_total,
	       st.extents_used, st.extents_total, st.journal_ring_blocks);
	if (rs) {
		printf("recovery: checkpoint %" PRIu64 ", replayed %" PRIu64 " records in %" PRIu64 " blocks, rescanned %" PRIu64
		       " grains, %" PRIu64 " ms%s\n", rs->checkpoint_generation, rs->journal_records, rs->journal_blocks,
		       rs->grains_rescanned, rs->ms, rs->disks_ignored ? "   (some devices are not members: ignored)" : "");
	}
	nd = sds_pool_list_disks(p, di, SDS_POOL_MAX_DISKS);
	for (int i = 0; i < nd; i++) {
		char du[37];

		uuid_str(di[i].disk_uuid, du);
		printf("  disk %-3u %-4s %-8s %s  extents %6u/%-6u used  %s\n", di[i].disk_id,
		       di[i].media_tier < 3 ? tier_name[di[i].media_tier] : "?", di[i].tier0 ? "[Tier 0]" : "", du,
		       di[i].extents_used, di[i].extents_total, di[i].label);
	}
	n = sds_vol_list(p, vi, 64);
	printf("%d volume%s\n", n, n == 1 ? "" : "s");
	for (int i = 0; i < n && i < 64; i++) {
		printf("  %-20s id %-4" PRIu64 " size %8" PRIu64 " MiB   allocated %8" PRIu64 " MiB   tier %s\n", vi[i].name,
		       vi[i].id, vi[i].size_blocks * SDS_BLOCK_SIZE >> 20, vi[i].mapped_extents * 4,
		       vi[i].tier < 3 ? tier_name[vi[i].tier] : "any");
	}
}

/* pool-create <tier0-dev> | pool-info <dev> [dev...] */
static int
cmd_pool(const char *cmd, char **paths, int npaths)
{
	struct sds_blkdev devs[SDS_POOL_MAX_DISKS], *pdevs[SDS_POOL_MAX_DISKS];
	struct sds_recovery_stats rs;
	struct sds_pool *p;
	int rc;

	if (npaths < 1 || npaths > (int)SDS_POOL_MAX_DISKS || (!strcmp(cmd, "pool-create") && npaths != 1)) {
		fprintf(stderr, "usage: sds_disk pool-create <tier0-dev> | pool-info <dev> [dev...]\n");
		return 2;
	}
	if (open_all(paths, npaths, devs, pdevs)) {
		return 1;
	}
	if (!strcmp(cmd, "pool-create")) {
		rc = sds_pool_create(&devs[0]);
		if (rc) {
			fprintf(stderr, "pool-create: %s\n", rc == -EMEDIUMTYPE ? "disk was not formatted with --tier0"
					: strerror(-rc));
			close_all(devs, npaths);
			return 1;
		}
	}
	rc = sds_pool_open(pdevs, (uint32_t)npaths, NULL, &p, &rs);
	if (rc) {
		fprintf(stderr, "pool open: %s\n", open_err(rc));
		if (rc == -ENODEV) {
			fprintf(stderr, "missing: disk id %u\n", rs.missing_disk_id);
		}
		close_all(devs, npaths);
		return 1;
	}
	print_pool(p, &rs);
	rc = sds_pool_close(p);
	close_all(devs, npaths);
	return rc ? 1 : 0;
}

/* pool-add-disk <member devs...> --add <new-dev> --tier nvme|ssd|hdd [--label TEXT] [--size 10G] [--yes] */
static int
cmd_pool_add(int argc, char **argv)
{
	static const struct option lo[] = {
		{"add", required_argument, NULL, 'a'}, {"tier", required_argument, NULL, 't'},
		{"label", required_argument, NULL, 'l'}, {"size", required_argument, NULL, 's'},
		{"yes", no_argument, NULL, 'y'}, {NULL, 0, NULL, 0},
	};
	struct sds_blkdev devs[SDS_POOL_MAX_DISKS], *pdevs[SDS_POOL_MAX_DISKS], nd;
	const char *add = NULL, *label = NULL;
	struct sds_recovery_stats rs;
	sds_superblock_t sb;
	struct sds_pool *p;
	uint64_t size = 0;
	int tier = -1, yes = 0, c, n, rc;
	uint16_t id;

	optind = 1;
	while ((c = getopt_long(argc, argv, "", lo, NULL)) != -1) {
		switch (c) {
		case 'a': add = optarg; break;
		case 't':
			tier = !strcmp(optarg, "nvme") ? SDS_TIER_NVME : !strcmp(optarg, "ssd") ? SDS_TIER_SSD
			       : !strcmp(optarg, "hdd") ? SDS_TIER_HDD : -1;
			break;
		case 'l': label = optarg; break;
		case 's': if (parse_size(optarg, &size)) { fprintf(stderr, "bad --size\n"); return 2; } break;
		case 'y': yes = 1; break;
		default: return 2;
		}
	}
	n = argc - optind;
	if (!add || tier < 0 || n < 1 || n >= (int)SDS_POOL_MAX_DISKS) {
		fprintf(stderr, "usage: sds_disk pool-add-disk <pool devs...> --add <new-dev> --tier nvme|ssd|hdd "
			"[--label TEXT] [--size 10G] [--yes]\n");
		return 2;
	}
	rc = sds_blkdev_open_file(&nd, add, size != 0, size);
	if (rc) {
		fprintf(stderr, "open %s: %s\n", add, strerror(-rc));
		return 1;
	}
	if (!yes && sds_mount(&nd, &sb, NULL) == 0) {
		fprintf(stderr, "%s already holds pool data (label \"%s\"); add --yes to destroy it\n", add, sb.label);
		sds_blkdev_close_file(&nd);
		return 1;
	}
	if (open_all(argv + optind, n, devs, pdevs)) {
		sds_blkdev_close_file(&nd);
		return 1;
	}
	rc = sds_pool_open(pdevs, (uint32_t)n, NULL, &p, &rs);
	if (rc) {
		fprintf(stderr, "pool open: %s\n", open_err(rc));
		goto out;
	}
	rc = sds_pool_add_disk(p, &nd, (uint8_t)tier, label ? label : add, &id);
	if (rc) {
		fprintf(stderr, "add %s: %s\n", add, rc == -EBUSY ? "already a member of this pool"
				: rc == -ENOSPC ? "disk too small, or the Tier 0 metadata area cannot index more extents"
				: strerror(-rc));
		sds_pool_abandon(p);
		goto out;
	}
	printf("added %s as disk %u\n", add, id);
	print_pool(p, NULL);
	rc = sds_pool_close(p);
out:
	close_all(devs, n);
	sds_blkdev_close_file(&nd);
	return rc ? 1 : 0;
}

int
main(int argc, char **argv)
{
	struct sds_blkdev dev;
	struct sds_mount_info mi;
	struct sds_layout l;
	struct sds_slabmap *m;
	sds_superblock_t sb;
	int rc;

	if (argc < 3) {
		fprintf(stderr, "usage: sds_disk format|inspect|alloc|free|pool-create|pool-info|pool-add-disk <dev> ...\n");
		return 2;
	}
	if (!strcmp(argv[1], "format")) {
		return cmd_format(argc - 1, argv + 1);
	}
	if (!strcmp(argv[1], "pool-create") || !strcmp(argv[1], "pool-info")) {
		return cmd_pool(argv[1], argv + 2, argc - 2);
	}
	if (!strcmp(argv[1], "pool-add-disk")) {
		return cmd_pool_add(argc - 1, argv + 1);
	}
	if (open_mounted(argv[2], &dev, &sb, &mi, &l, &m)) {
		return 1;
	}
	if (!strcmp(argv[1], "inspect")) {
		print_sb(&sb, &mi, m);
		rc = 0;
	} else if (!strcmp(argv[1], "alloc") || !strcmp(argv[1], "free")) {
		int alloc = argv[1][0] == 'a';
		long n = argc > 3 ? strtol(argv[3], NULL, 0) : 1;

		rc = 0;
		if (alloc) {
			for (long i = 0; i < n && !rc; i++) {
				uint32_t s;

				rc = sds_slabmap_alloc(m, &s);
				if (!rc) {
					printf("allocated slab %u (blocks %" PRIu64 "..%" PRIu64 ")\n", s,
					       sb.data_start + (uint64_t)s * SDS_SLAB_BLOCKS,
					       sb.data_start + (uint64_t)(s + 1) * SDS_SLAB_BLOCKS - 1);
				}
			}
		} else if (argc < 4) {
			rc = -EINVAL;
		} else {
			rc = sds_slabmap_free(m, (uint32_t)n);
			if (!rc) {
				printf("freed slab %ld\n", n);
			}
		}
		if (rc) {
			fprintf(stderr, "%s: %s\n", argv[1], rc == -ENOSPC ? "no free slabs" : strerror(-rc));
		} else {
			rc = sds_slabmap_save(m, &dev, &l);
			if (!rc) {
				printf("saved (slab map generation %" PRIu64 ", %u/%u used)\n", sds_slabmap_generation(m),
				       sds_slabmap_used(m), sds_slabmap_nslabs(m));
			}
		}
	} else {
		fprintf(stderr, "unknown command %s\n", argv[1]);
		rc = -EINVAL;
	}
	sds_slabmap_destroy(m);
	sds_blkdev_close_file(&dev);
	return rc ? 1 : 0;
}
