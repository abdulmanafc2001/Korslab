#include "korslab/bdev_nvxvol.h"
#include "korslab/ett.h"
#include "korslab/pool.h"

#include "spdk/json.h"
#include "spdk/jsonrpc.h"
#include "spdk/rpc.h"
#include "spdk/string.h"
#include "spdk/util.h"

static void
invalid(struct spdk_jsonrpc_request *req)
{
	spdk_jsonrpc_send_error_response(req, SPDK_JSONRPC_ERROR_INVALID_PARAMS, "Invalid parameters");
}

/* ---------------------------------------------------------------- nvx_pool_open */
struct rpc_paths {
	size_t num;
	char *paths[NVX_POOL_MAX_DISKS - 1];
};

static int
decode_paths(const struct spdk_json_val *val, void *out)
{
	struct rpc_paths *p = out;

	return spdk_json_decode_array(val, spdk_json_decode_string, p->paths, NVX_POOL_MAX_DISKS - 1, &p->num,
				      sizeof(char *));
}

struct rpc_open {
	char *path;
	struct rpc_paths data;
	bool create;
	uint32_t checkpoint_interval_ms;
	bool allow_missing;
};

static const struct spdk_json_object_decoder rpc_open_dec[] = {
	{"path", offsetof(struct rpc_open, path), spdk_json_decode_string, false},
	{"data_paths", offsetof(struct rpc_open, data), decode_paths, true},
	{"create", offsetof(struct rpc_open, create), spdk_json_decode_bool, true},
	{"checkpoint_interval_ms", offsetof(struct rpc_open, checkpoint_interval_ms), spdk_json_decode_uint32, true},
	{"allow_missing", offsetof(struct rpc_open, allow_missing), spdk_json_decode_bool, true},
};

static void
rpc_nvx_pool_open(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	struct rpc_open r = {};
	int rc;

	if (spdk_json_decode_object(params, rpc_open_dec, SPDK_COUNTOF(rpc_open_dec), &r)) {
		invalid(req);
	} else if ((rc = bdev_nvxvol_pool_open(r.path, r.data.paths, r.data.num, r.create, r.checkpoint_interval_ms,
						 r.allow_missing, req)) != 0) {
		spdk_jsonrpc_send_error_response(req, rc, spdk_strerror(-rc));
	}
	free(r.path);
	for (size_t i = 0; i < r.data.num; i++) {
		free(r.data.paths[i]);
	}
}
SPDK_RPC_REGISTER("nvx_pool_open", rpc_nvx_pool_open, SPDK_RPC_RUNTIME)

/* ---------------------------------------------------------------- nvx_pool_add_disk */
struct rpc_add {
	char *path;
	char *tier;
	char *label;
	bool metadata_mirror;
	bool require_empty;
};

static const struct spdk_json_object_decoder rpc_add_dec[] = {
	{"path", offsetof(struct rpc_add, path), spdk_json_decode_string, false},
	{"tier", offsetof(struct rpc_add, tier), spdk_json_decode_string, false},
	{"label", offsetof(struct rpc_add, label), spdk_json_decode_string, true},
	{"metadata_mirror", offsetof(struct rpc_add, metadata_mirror), spdk_json_decode_bool, true},
	{"require_empty", offsetof(struct rpc_add, require_empty), spdk_json_decode_bool, true},
};

static void
rpc_nvx_pool_add_disk(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	struct rpc_add r = {};
	int tier;

	if (spdk_json_decode_object(params, rpc_add_dec, SPDK_COUNTOF(rpc_add_dec), &r) ||
	    (tier = bdev_nvxvol_parse_tier(r.tier)) < 0 || tier == (int)NVX_TIER_ANY ||
	    (r.label && strlen(r.label) > 63)) {
		invalid(req);
	} else {
		bdev_nvxvol_pool_add_disk(r.path, (uint8_t)tier, r.label, r.metadata_mirror, r.require_empty, req);
	}
	free(r.path);
	free(r.tier);
	free(r.label);
}
SPDK_RPC_REGISTER("nvx_pool_add_disk", rpc_nvx_pool_add_disk, SPDK_RPC_RUNTIME)

/* ---------------------------------------------------------------- nvx_pool_drain_disk / remove_disk */
struct rpc_drain {
	uint32_t disk_id;
	bool any_tier;
	bool cancel;
	bool wipe;
};

static const struct spdk_json_object_decoder rpc_drain_dec[] = {
	{"disk_id", offsetof(struct rpc_drain, disk_id), spdk_json_decode_uint32, false},
	{"any_tier", offsetof(struct rpc_drain, any_tier), spdk_json_decode_bool, true},
	{"cancel", offsetof(struct rpc_drain, cancel), spdk_json_decode_bool, true},
};

static void
rpc_nvx_pool_drain_disk(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	struct rpc_drain r = {};

	if (spdk_json_decode_object(params, rpc_drain_dec, SPDK_COUNTOF(rpc_drain_dec), &r) || r.disk_id > UINT16_MAX) {
		invalid(req);
		return;
	}
	bdev_nvxvol_pool_drain_disk((uint16_t)r.disk_id, r.any_tier, r.cancel, req);
}
SPDK_RPC_REGISTER("nvx_pool_drain_disk", rpc_nvx_pool_drain_disk, SPDK_RPC_RUNTIME)

static const struct spdk_json_object_decoder rpc_remove_dec[] = {
	{"disk_id", offsetof(struct rpc_drain, disk_id), spdk_json_decode_uint32, false},
	{"wipe", offsetof(struct rpc_drain, wipe), spdk_json_decode_bool, true},
};

static void
rpc_nvx_pool_remove_disk(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	struct rpc_drain r = { .wipe = true };

	if (spdk_json_decode_object(params, rpc_remove_dec, SPDK_COUNTOF(rpc_remove_dec), &r) || r.disk_id > UINT16_MAX) {
		invalid(req);
		return;
	}
	bdev_nvxvol_pool_remove_disk((uint16_t)r.disk_id, r.wipe, req);
}
SPDK_RPC_REGISTER("nvx_pool_remove_disk", rpc_nvx_pool_remove_disk, SPDK_RPC_RUNTIME)

/* ---------------------------------------------------------------- nvx_pool_mark_disk_failed / replace_disk */
static void
rpc_nvx_pool_mark_disk_failed(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	struct rpc_drain r = {};

	if (spdk_json_decode_object(params, rpc_remove_dec, SPDK_COUNTOF(rpc_remove_dec), &r) || r.disk_id > UINT16_MAX) {
		invalid(req);
		return;
	}
	bdev_nvxvol_pool_mark_disk_failed((uint16_t)r.disk_id, req);
}
SPDK_RPC_REGISTER("nvx_pool_mark_disk_failed", rpc_nvx_pool_mark_disk_failed, SPDK_RPC_RUNTIME)

struct rpc_replace {
	uint32_t disk_id;
	char *path;
	char *label;
	bool require_empty;
};

static const struct spdk_json_object_decoder rpc_replace_dec[] = {
	{"disk_id", offsetof(struct rpc_replace, disk_id), spdk_json_decode_uint32, false},
	{"path", offsetof(struct rpc_replace, path), spdk_json_decode_string, false},
	{"label", offsetof(struct rpc_replace, label), spdk_json_decode_string, true},
	{"require_empty", offsetof(struct rpc_replace, require_empty), spdk_json_decode_bool, true},
};

static void
rpc_nvx_pool_replace_disk(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	struct rpc_replace r = {};

	if (spdk_json_decode_object(params, rpc_replace_dec, SPDK_COUNTOF(rpc_replace_dec), &r) ||
	    r.disk_id > UINT16_MAX || (r.label && strlen(r.label) > 63)) {
		invalid(req);
	} else {
		bdev_nvxvol_pool_replace_disk((uint16_t)r.disk_id, r.path, r.label, r.require_empty, req);
	}
	free(r.path);
	free(r.label);
}
SPDK_RPC_REGISTER("nvx_pool_replace_disk", rpc_nvx_pool_replace_disk, SPDK_RPC_RUNTIME)

static void
rpc_nvx_pool_info(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	if (params) {
		invalid(req);
		return;
	}
	bdev_nvxvol_pool_info(req);
}
SPDK_RPC_REGISTER("nvx_pool_info", rpc_nvx_pool_info, SPDK_RPC_RUNTIME)

/* ---------------------------------------------------------------- nvx_vol_create */
struct rpc_vcreate {
	char *name;
	uint64_t size_mb;
	char *tier;
	bool thick;
};

static const struct spdk_json_object_decoder rpc_vcreate_dec[] = {
	{"name", offsetof(struct rpc_vcreate, name), spdk_json_decode_string, false},
	{"size_mb", offsetof(struct rpc_vcreate, size_mb), spdk_json_decode_uint64, false},
	{"tier", offsetof(struct rpc_vcreate, tier), spdk_json_decode_string, true},
	{"thick", offsetof(struct rpc_vcreate, thick), spdk_json_decode_bool, true},
};

/* ---------------------------------------------------------------- nvx_vol_grow */
struct rpc_vgrow {
	char *name;
	uint64_t size_mb;
};

static const struct spdk_json_object_decoder rpc_vgrow_dec[] = {
	{"name", offsetof(struct rpc_vgrow, name), spdk_json_decode_string, false},
	{"size_mb", offsetof(struct rpc_vgrow, size_mb), spdk_json_decode_uint64, false},
};

static void
rpc_nvx_vol_grow(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	struct rpc_vgrow r = {};

	if (spdk_json_decode_object(params, rpc_vgrow_dec, SPDK_COUNTOF(rpc_vgrow_dec), &r) ||
	    r.size_mb == 0 || r.size_mb > (1ull << 40)) {
		invalid(req);
	} else {
		bdev_nvxvol_vol_grow(r.name, r.size_mb << 20, req);
	}
	free(r.name);
}
SPDK_RPC_REGISTER("nvx_vol_grow", rpc_nvx_vol_grow, SPDK_RPC_RUNTIME)

static void
rpc_nvx_vol_create(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	struct rpc_vcreate r = {};
	int tier = -1;

	if (spdk_json_decode_object(params, rpc_vcreate_dec, SPDK_COUNTOF(rpc_vcreate_dec), &r) ||
	    r.size_mb == 0 || r.size_mb > (1ull << 40) || (tier = bdev_nvxvol_parse_tier(r.tier)) < 0) {
		invalid(req);
	} else {
		bdev_nvxvol_vol_create(r.name, r.size_mb << 20, (uint8_t)tier, r.thick, req);
	}
	free(r.name);
	free(r.tier);
}
SPDK_RPC_REGISTER("nvx_vol_create", rpc_nvx_vol_create, SPDK_RPC_RUNTIME)

/* ---------------------------------------------------------------- nvx_vol_delete */
struct rpc_vname {
	char *name;
};

static const struct spdk_json_object_decoder rpc_vname_dec[] = {
	{"name", offsetof(struct rpc_vname, name), spdk_json_decode_string, false},
};

static void
rpc_nvx_vol_delete(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	struct rpc_vname r = {};

	if (spdk_json_decode_object(params, rpc_vname_dec, SPDK_COUNTOF(rpc_vname_dec), &r)) {
		invalid(req);
	} else {
		bdev_nvxvol_vol_delete(r.name, req);
	}
	free(r.name);
}
SPDK_RPC_REGISTER("nvx_vol_delete", rpc_nvx_vol_delete, SPDK_RPC_RUNTIME)

/* ---------------------------------------------------------------- nvx_vol_snapshot / clone */
struct rpc_snap {
	char *src;
	char *name;
};

static const struct spdk_json_object_decoder rpc_snap_dec[] = {
	{"volume", offsetof(struct rpc_snap, src), spdk_json_decode_string, false},
	{"name", offsetof(struct rpc_snap, name), spdk_json_decode_string, false},
};

static const struct spdk_json_object_decoder rpc_clone_dec[] = {
	{"snapshot", offsetof(struct rpc_snap, src), spdk_json_decode_string, false},
	{"name", offsetof(struct rpc_snap, name), spdk_json_decode_string, false},
};

static void
rpc_nvx_vol_snapshot(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	struct rpc_snap r = {};

	if (spdk_json_decode_object(params, rpc_snap_dec, SPDK_COUNTOF(rpc_snap_dec), &r)) {
		invalid(req);
	} else {
		bdev_nvxvol_vol_snapshot(r.src, r.name, req);
	}
	free(r.src);
	free(r.name);
}
SPDK_RPC_REGISTER("nvx_vol_snapshot", rpc_nvx_vol_snapshot, SPDK_RPC_RUNTIME)

static void
rpc_nvx_vol_clone(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	struct rpc_snap r = {};

	if (spdk_json_decode_object(params, rpc_clone_dec, SPDK_COUNTOF(rpc_clone_dec), &r)) {
		invalid(req);
	} else {
		bdev_nvxvol_vol_clone(r.src, r.name, req);
	}
	free(r.src);
	free(r.name);
}
SPDK_RPC_REGISTER("nvx_vol_clone", rpc_nvx_vol_clone, SPDK_RPC_RUNTIME)

static const struct spdk_json_object_decoder rpc_restore_dec[] = {
	{"volume", offsetof(struct rpc_snap, name), spdk_json_decode_string, false},
	{"snapshot", offsetof(struct rpc_snap, src), spdk_json_decode_string, false},
};

static void
rpc_nvx_vol_restore(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	struct rpc_snap r = {};

	if (spdk_json_decode_object(params, rpc_restore_dec, SPDK_COUNTOF(rpc_restore_dec), &r)) {
		invalid(req);
	} else {
		bdev_nvxvol_vol_restore(r.name, r.src, req);
	}
	free(r.src);
	free(r.name);
}
SPDK_RPC_REGISTER("nvx_vol_restore", rpc_nvx_vol_restore, SPDK_RPC_RUNTIME)

static void
rpc_nvx_vol_list(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	if (params) {
		invalid(req);
		return;
	}
	bdev_nvxvol_vol_list(req);
}
SPDK_RPC_REGISTER("nvx_vol_list", rpc_nvx_vol_list, SPDK_RPC_RUNTIME)

/* ---------------------------------------------------------------- nvx_nexus_info / list */
static void
rpc_nvx_nexus_info(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	struct rpc_vname r = {};

	if (spdk_json_decode_object(params, rpc_vname_dec, SPDK_COUNTOF(rpc_vname_dec), &r)) {
		invalid(req);
	} else {
		bdev_nvxvol_nexus_info(r.name, req);
	}
	free(r.name);
}
SPDK_RPC_REGISTER("nvx_nexus_info", rpc_nvx_nexus_info, SPDK_RPC_RUNTIME)

static void
rpc_nvx_nexus_list(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	if (params) {
		invalid(req);
		return;
	}
	bdev_nvxvol_nexus_list(req);
}
SPDK_RPC_REGISTER("nvx_nexus_list", rpc_nvx_nexus_list, SPDK_RPC_RUNTIME)
