/*
 * Reservation state of exported volumes (spec 10.1: split-brain prevention).
 *
 * A replicated volume's Nexus holds an NVMe Exclusive Access reservation on every shard,
 * keyed by its etcd generation (korslab/nexus_remote.h, nvx_remote_pr_acquire). The SPDK
 * NVMe-oF target enforces it for commands that arrive over the fabric. Two things it
 * does not do on its own, done here through its custom reservation hooks:
 *
 *   - Persist through power loss: every change is written to <ptpl_dir>/<bdev uuid>.pr
 *     (write a temporary file, fsync, rename, fsync the directory) before the command
 *     completes, and read back when the namespace is added again after a restart.
 *   - The local path: a Nexus reaches the shard on its own node through the pool worker,
 *     not over the fabric. Each change is also published here (nvx_pr_slot), and the
 *     local member checks it on the pool worker before every read and write: once
 *     another host holds the shard, a stale Nexus on this node is refused too.
 *
 * The host identity is this node's (nvx_remote_set_host_id): the same in every
 * connection the node makes, and stable across restarts so persisted reservations stay
 * its own.
 *
 * JSON-RPC:
 *   nvx_pr_config {host_id?, ptpl_dir?}   set either (before volumes are exported);
 *                                         returns {host_id, ptpl_dir}
 *   nvx_pr_info   {}                      every namespace seen: bdev uuid, holder, key
 */
#include "bdev_nvxvol_internal.h"
#include "korslab/nexus_remote.h"

#include "spdk/bdev.h"
#include "spdk/json.h"
#include "spdk/jsonrpc.h"
#include "spdk/log.h"
#include "spdk/nvmf.h"
#include "spdk/rpc.h"
#include "spdk/string.h"
#include "spdk/util.h"
#include "spdk/uuid.h"

#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

#define PR_FILE_MAGIC "korslab-pr 1"

struct nvx_pr_slot {
	char uuid[SPDK_UUID_STRING_LEN];      /* bdev uuid of the namespace */
	/* 0: no reservation; the holder's key if this host holds it; UINT64_MAX: another host. */
	uint64_t owner;
	/* For nvx_pr_info (under g_lock). */
	uint8_t rtype;
	uint64_t crkey;
	char holder[SPDK_UUID_STRING_LEN];
	uint32_t registrants;
	struct nvx_pr_slot *next;
};

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct nvx_pr_slot *g_slots;
static char *g_dir;

/* ---------------------------------------------------------------- slots */
static struct nvx_pr_slot *
slot_find_locked(const char *uuid)
{
	struct nvx_pr_slot *s;

	for (s = g_slots; s; s = s->next) {
		if (strcmp(s->uuid, uuid) == 0) {
			return s;
		}
	}
	return NULL;
}

struct nvx_pr_slot *
nvx_pr_slot_get(const char *bdev_uuid)
{
	struct nvx_pr_slot *s;

	pthread_mutex_lock(&g_lock);
	s = slot_find_locked(bdev_uuid);
	if (!s && (s = calloc(1, sizeof(*s)))) {
		snprintf(s->uuid, sizeof(s->uuid), "%s", bdev_uuid);
		s->next = g_slots;
		g_slots = s;
	}
	pthread_mutex_unlock(&g_lock);
	return s;
}

bool
nvx_pr_slot_allows(const struct nvx_pr_slot *s, uint64_t key)
{
	uint64_t o;

	if (!s) {
		return true;
	}
	o = __atomic_load_n(&s->owner, __ATOMIC_ACQUIRE);
	return o == 0 || (key != 0 && o == key);
}

/* Publish a namespace's reservation state for the local path. */
static void
publish(const struct spdk_nvmf_reservation_info *info)
{
	char me[SPDK_UUID_STRING_LEN];
	struct nvx_pr_slot *s = nvx_pr_slot_get(info->bdev_uuid);
	uint64_t owner = 0;

	if (!s) {
		return;
	}
	nvx_remote_get_host_id(me);
	if (info->rtype) {
		owner = strcmp(info->holder_uuid, me) == 0 ? info->crkey : UINT64_MAX;
	}
	pthread_mutex_lock(&g_lock);
	s->rtype = info->rtype;
	s->crkey = info->rtype ? info->crkey : 0;
	snprintf(s->holder, sizeof(s->holder), "%s", info->rtype ? info->holder_uuid : "");
	s->registrants = info->num_regs;
	__atomic_store_n(&s->owner, owner, __ATOMIC_RELEASE);
	pthread_mutex_unlock(&g_lock);
}

/* ---------------------------------------------------------------- persistence */
static int
pr_path(const char *uuid, const char *suffix, char *out, size_t cap)
{
	int n;

	if (!g_dir) {
		return -ENOENT;
	}
	n = snprintf(out, cap, "%s/%s.pr%s", g_dir, uuid, suffix);
	return n < 0 || (size_t)n >= cap ? -ENAMETOOLONG : 0;
}

static int
fsync_dir(const char *dir)
{
	int fd = open(dir, O_RDONLY | O_DIRECTORY);
	int rc = 0;

	if (fd < 0) {
		return -errno;
	}
	if (fsync(fd) != 0) {
		rc = -errno;
	}
	close(fd);
	return rc;
}

static int
save(const struct spdk_nvmf_reservation_info *info)
{
	char path[PATH_MAX], tmp[PATH_MAX];
	FILE *f;
	int rc;

	if ((rc = pr_path(info->bdev_uuid, "", path, sizeof(path))) ||
	    (rc = pr_path(info->bdev_uuid, ".tmp", tmp, sizeof(tmp)))) {
		return rc == -ENOENT ? 0 : rc;  /* no directory configured: not durable */
	}
	if (!(f = fopen(tmp, "w"))) {
		return -errno;
	}
	fprintf(f, PR_FILE_MAGIC "\nbdev %s\nptpl %u\nrtype %u\ncrkey %" PRIu64 "\nholder %s\n",
		info->bdev_uuid, info->ptpl_activated, info->rtype, info->crkey,
		info->holder_uuid[0] ? info->holder_uuid : "-");
	for (uint32_t i = 0; i < info->num_regs && i < SPDK_NVMF_MAX_NUM_REGISTRANTS; i++) {
		fprintf(f, "reg %" PRIu64 " %s\n", info->registrants[i].rkey, info->registrants[i].host_uuid);
	}
	rc = fflush(f) == 0 && fsync(fileno(f)) == 0 ? 0 : -errno;
	if (fclose(f) != 0 && rc == 0) {
		rc = -errno;
	}
	if (rc == 0 && rename(tmp, path) != 0) {
		rc = -errno;
	}
	if (rc == 0) {
		rc = fsync_dir(g_dir);
	}
	if (rc) {
		SPDK_ERRLOG("korslab pr: saving %s failed: %s\n", path, spdk_strerror(-rc));
		unlink(tmp);
	}
	return rc;
}

static int
load_file(const char *uuid, struct spdk_nvmf_reservation_info *info)
{
	char path[PATH_MAX], line[256], holder[SPDK_UUID_STRING_LEN];
	unsigned u;
	FILE *f;
	int rc = 0;

	if (pr_path(uuid, "", path, sizeof(path))) {
		return 0;
	}
	if (!(f = fopen(path, "r"))) {
		return errno == ENOENT ? 0 : -errno;
	}
	if (!fgets(line, sizeof(line), f) || strncmp(line, PR_FILE_MAGIC, strlen(PR_FILE_MAGIC)) != 0) {
		rc = -EINVAL;
		goto out;
	}
	while (fgets(line, sizeof(line), f)) {
		uint64_t k;
		char id[SPDK_UUID_STRING_LEN];

		if (sscanf(line, "ptpl %u", &u) == 1) {
			info->ptpl_activated = (uint8_t)u;
		} else if (sscanf(line, "rtype %u", &u) == 1) {
			info->rtype = (uint8_t)u;
		} else if (sscanf(line, "crkey %" SCNu64, &k) == 1) {
			info->crkey = k;
		} else if (sscanf(line, "holder %36s", holder) == 1) {
			snprintf(info->holder_uuid, sizeof(info->holder_uuid), "%s", strcmp(holder, "-") ? holder : "");
		} else if (sscanf(line, "reg %" SCNu64 " %36s", &k, id) == 2) {
			if (info->num_regs >= SPDK_NVMF_MAX_NUM_REGISTRANTS) {
				rc = -EINVAL;
				goto out;
			}
			info->registrants[info->num_regs].rkey = k;
			snprintf(info->registrants[info->num_regs].host_uuid,
				 sizeof(info->registrants[info->num_regs].host_uuid), "%s", id);
			info->num_regs++;
		}
	}
out:
	fclose(f);
	if (rc) {
		SPDK_ERRLOG("korslab pr: %s is damaged\n", path);
	}
	return rc;
}

void
nvx_pr_forget(const char *bdev_uuid)
{
	char path[PATH_MAX];
	struct nvx_pr_slot *s;

	pthread_mutex_lock(&g_lock);
	if ((s = slot_find_locked(bdev_uuid))) {
		s->rtype = 0;
		s->crkey = 0;
		s->holder[0] = '\0';
		s->registrants = 0;
		__atomic_store_n(&s->owner, 0, __ATOMIC_RELEASE);
	}
	pthread_mutex_unlock(&g_lock);
	if (pr_path(bdev_uuid, "", path, sizeof(path)) == 0 && unlink(path) == 0) {
		(void)fsync_dir(g_dir);
	}
}

/* ---------------------------------------------------------------- SPDK hooks */
static bool
pr_is_ptpl_capable(const struct spdk_nvmf_ns *ns)
{
	(void)ns;
	/* Always: the local path needs every change, and SPDK only reports them with PTPL on. */
	return true;
}

static int
pr_update(const struct spdk_nvmf_ns *ns, const struct spdk_nvmf_reservation_info *info)
{
	int rc;

	(void)ns;
	/* Durable first: a reservation the client was told it holds must survive a crash. */
	if ((rc = save(info))) {
		return rc;
	}
	publish(info);
	return 0;
}

static int
pr_load(const struct spdk_nvmf_ns *ns, struct spdk_nvmf_reservation_info *info)
{
	struct spdk_bdev *bdev = spdk_nvmf_ns_get_bdev((struct spdk_nvmf_ns *)ns);
	int rc;

	memset(info, 0, sizeof(*info));
	if (!bdev) {
		return 0;
	}
	spdk_uuid_fmt_lower(info->bdev_uuid, sizeof(info->bdev_uuid), spdk_bdev_get_uuid(bdev));
	if ((rc = load_file(info->bdev_uuid, info))) {
		return rc;
	}
	publish(info);
	return 0;
}

static const struct spdk_nvmf_ns_reservation_ops g_ops = {
	.is_ptpl_capable = pr_is_ptpl_capable,
	.update = pr_update,
	.load = pr_load,
};

/* Before any namespace exists: SPDK copies the table. */
__attribute__((constructor)) static void
pr_register_hooks(void)
{
	spdk_nvmf_set_custom_ns_reservation_ops(&g_ops);
}

/* ---------------------------------------------------------------- RPC */
struct rpc_pr_config {
	char *host_id;
	char *ptpl_dir;
};

static const struct spdk_json_object_decoder rpc_pr_config_dec[] = {
	{"host_id", offsetof(struct rpc_pr_config, host_id), spdk_json_decode_string, true},
	{"ptpl_dir", offsetof(struct rpc_pr_config, ptpl_dir), spdk_json_decode_string, true},
};

static void
rpc_nvx_pr_config(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	struct rpc_pr_config c = {};
	struct spdk_json_write_ctx *w;
	char id[SPDK_UUID_STRING_LEN];
	int rc = 0;

	if (params && spdk_json_decode_object(params, rpc_pr_config_dec, SPDK_COUNTOF(rpc_pr_config_dec), &c)) {
		spdk_jsonrpc_send_error_response(req, SPDK_JSONRPC_ERROR_INVALID_PARAMS, "Invalid parameters");
		goto out;
	}
	if (c.host_id && (rc = nvx_remote_set_host_id(c.host_id))) {
		spdk_jsonrpc_send_error_response(req, rc, rc == -EBUSY ?
						 "another host id is already in use" : spdk_strerror(-rc));
		goto out;
	}
	if (c.ptpl_dir) {
		struct stat st;

		if (c.ptpl_dir[0] != '/' || (mkdir(c.ptpl_dir, 0700) != 0 && errno != EEXIST) ||
		    stat(c.ptpl_dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
			rc = c.ptpl_dir[0] != '/' ? -EINVAL : -errno;
			spdk_jsonrpc_send_error_response(req, rc ? rc : -ENOTDIR, "ptpl_dir: not a usable directory");
			goto out;
		}
		pthread_mutex_lock(&g_lock);
		if (!g_dir || strcmp(g_dir, c.ptpl_dir) != 0) {
			free(g_dir);
			g_dir = strdup(c.ptpl_dir);
		}
		pthread_mutex_unlock(&g_lock);
	}
	nvx_remote_get_host_id(id);
	w = spdk_jsonrpc_begin_result(req);
	spdk_json_write_object_begin(w);
	spdk_json_write_named_string(w, "host_id", id);
	spdk_json_write_named_string(w, "ptpl_dir", g_dir ? g_dir : "");
	spdk_json_write_object_end(w);
	spdk_jsonrpc_end_result(req, w);
out:
	free(c.host_id);
	free(c.ptpl_dir);
}
SPDK_RPC_REGISTER("nvx_pr_config", rpc_nvx_pr_config, SPDK_RPC_RUNTIME)

static void
rpc_nvx_pr_info(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	struct spdk_json_write_ctx *w;
	char me[SPDK_UUID_STRING_LEN];

	(void)params;
	nvx_remote_get_host_id(me);
	w = spdk_jsonrpc_begin_result(req);
	spdk_json_write_object_begin(w);
	spdk_json_write_named_string(w, "host_id", me);
	spdk_json_write_named_array_begin(w, "namespaces");
	pthread_mutex_lock(&g_lock);
	for (struct nvx_pr_slot *s = g_slots; s; s = s->next) {
		struct spdk_uuid u;
		struct spdk_bdev *b = NULL;

		if (spdk_uuid_parse(&u, s->uuid) == 0) {
			for (b = spdk_bdev_first(); b && spdk_uuid_compare(spdk_bdev_get_uuid(b), &u); b = spdk_bdev_next(b)) {
			}
		}
		spdk_json_write_object_begin(w);
		spdk_json_write_named_string(w, "bdev_uuid", s->uuid);
		spdk_json_write_named_string(w, "bdev", b ? spdk_bdev_get_name(b) : "");
		spdk_json_write_named_uint32(w, "rtype", s->rtype);
		spdk_json_write_named_uint64(w, "key", s->crkey);
		spdk_json_write_named_string(w, "holder", s->holder);
		spdk_json_write_named_bool(w, "held_here", s->rtype && strcmp(s->holder, me) == 0);
		spdk_json_write_named_uint32(w, "registrants", s->registrants);
		spdk_json_write_object_end(w);
	}
	pthread_mutex_unlock(&g_lock);
	spdk_json_write_array_end(w);
	spdk_json_write_object_end(w);
	spdk_jsonrpc_end_result(req, w);
}
SPDK_RPC_REGISTER("nvx_pr_info", rpc_nvx_pr_info, SPDK_RPC_RUNTIME)
