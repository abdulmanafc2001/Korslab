#include "sds/bdev_sdsvol.h"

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

/* ---------------------------------------------------------------- sds_pool_open */
struct rpc_open {
	char *path;
	bool create;
	uint32_t checkpoint_interval_ms;
};

static const struct spdk_json_object_decoder rpc_open_dec[] = {
	{"path", offsetof(struct rpc_open, path), spdk_json_decode_string, false},
	{"create", offsetof(struct rpc_open, create), spdk_json_decode_bool, true},
	{"checkpoint_interval_ms", offsetof(struct rpc_open, checkpoint_interval_ms), spdk_json_decode_uint32, true},
};

static void
rpc_sds_pool_open(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	struct rpc_open r = {};
	int rc;

	if (spdk_json_decode_object(params, rpc_open_dec, SPDK_COUNTOF(rpc_open_dec), &r)) {
		invalid(req);
	} else if ((rc = bdev_sdsvol_pool_open(r.path, r.create, r.checkpoint_interval_ms, req)) != 0) {
		spdk_jsonrpc_send_error_response(req, rc, spdk_strerror(-rc));
	}
	free(r.path);
}
SPDK_RPC_REGISTER("sds_pool_open", rpc_sds_pool_open, SPDK_RPC_RUNTIME)

static void
rpc_sds_pool_info(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	if (params) {
		invalid(req);
		return;
	}
	bdev_sdsvol_pool_info(req);
}
SPDK_RPC_REGISTER("sds_pool_info", rpc_sds_pool_info, SPDK_RPC_RUNTIME)

/* ---------------------------------------------------------------- sds_vol_create */
struct rpc_vcreate {
	char *name;
	uint64_t size_mb;
};

static const struct spdk_json_object_decoder rpc_vcreate_dec[] = {
	{"name", offsetof(struct rpc_vcreate, name), spdk_json_decode_string, false},
	{"size_mb", offsetof(struct rpc_vcreate, size_mb), spdk_json_decode_uint64, false},
};

static void
rpc_sds_vol_create(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	struct rpc_vcreate r = {};

	if (spdk_json_decode_object(params, rpc_vcreate_dec, SPDK_COUNTOF(rpc_vcreate_dec), &r) ||
	    r.size_mb == 0 || r.size_mb > (1ull << 40)) {
		invalid(req);
	} else {
		bdev_sdsvol_vol_create(r.name, r.size_mb << 20, req);
	}
	free(r.name);
}
SPDK_RPC_REGISTER("sds_vol_create", rpc_sds_vol_create, SPDK_RPC_RUNTIME)

/* ---------------------------------------------------------------- sds_vol_delete */
struct rpc_vname {
	char *name;
};

static const struct spdk_json_object_decoder rpc_vname_dec[] = {
	{"name", offsetof(struct rpc_vname, name), spdk_json_decode_string, false},
};

static void
rpc_sds_vol_delete(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	struct rpc_vname r = {};

	if (spdk_json_decode_object(params, rpc_vname_dec, SPDK_COUNTOF(rpc_vname_dec), &r)) {
		invalid(req);
	} else {
		bdev_sdsvol_vol_delete(r.name, req);
	}
	free(r.name);
}
SPDK_RPC_REGISTER("sds_vol_delete", rpc_sds_vol_delete, SPDK_RPC_RUNTIME)

static void
rpc_sds_vol_list(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	if (params) {
		invalid(req);
		return;
	}
	bdev_sdsvol_vol_list(req);
}
SPDK_RPC_REGISTER("sds_vol_list", rpc_sds_vol_list, SPDK_RPC_RUNTIME)
