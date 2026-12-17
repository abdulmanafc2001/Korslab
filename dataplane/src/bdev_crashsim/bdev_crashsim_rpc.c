#include "korslab/bdev_crashsim.h"
#include "korslab/crashsim.h"

#include "spdk/stdinc.h"
#include "spdk/bdev.h"
#include "spdk/json.h"
#include "spdk/jsonrpc.h"
#include "spdk/rpc.h"
#include "spdk/string.h"
#include "spdk/util.h"

/* ---------------------------------------------------------------- create */
struct rpc_create {
	char *name;
	uint64_t num_blocks;
};

static const struct spdk_json_object_decoder rpc_create_dec[] = {
	{"name", offsetof(struct rpc_create, name), spdk_json_decode_string, false},
	{"num_blocks", offsetof(struct rpc_create, num_blocks), spdk_json_decode_uint64, false},
};

static void
rpc_bdev_crashsim_create(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	struct rpc_create r = {};
	struct spdk_bdev *bdev;
	struct spdk_json_write_ctx *w;
	int rc;

	if (spdk_json_decode_object(params, rpc_create_dec, SPDK_COUNTOF(rpc_create_dec), &r)) {
		spdk_jsonrpc_send_error_response(req, SPDK_JSONRPC_ERROR_INVALID_PARAMS, "Invalid parameters");
		goto out;
	}
	rc = bdev_crashsim_create(r.name, r.num_blocks, &bdev);
	if (rc) {
		spdk_jsonrpc_send_error_response(req, rc, spdk_strerror(-rc));
		goto out;
	}
	w = spdk_jsonrpc_begin_result(req);
	spdk_json_write_string(w, spdk_bdev_get_name(bdev));
	spdk_jsonrpc_end_result(req, w);
out:
	free(r.name);
}
SPDK_RPC_REGISTER("bdev_crashsim_create", rpc_bdev_crashsim_create, SPDK_RPC_RUNTIME)

/* ---------------------------------------------------------------- delete */
struct rpc_name {
	char *name;
};

static const struct spdk_json_object_decoder rpc_name_dec[] = {
	{"name", offsetof(struct rpc_name, name), spdk_json_decode_string, false},
};

static void
delete_done(void *arg, int rc)
{
	struct spdk_jsonrpc_request *req = arg;

	if (rc) {
		spdk_jsonrpc_send_error_response(req, rc, spdk_strerror(-rc));
	} else {
		spdk_jsonrpc_send_bool_response(req, true);
	}
}

static void
rpc_bdev_crashsim_delete(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	struct rpc_name r = {};

	if (spdk_json_decode_object(params, rpc_name_dec, SPDK_COUNTOF(rpc_name_dec), &r)) {
		spdk_jsonrpc_send_error_response(req, SPDK_JSONRPC_ERROR_INVALID_PARAMS, "Invalid parameters");
	} else {
		bdev_crashsim_delete(r.name, delete_done, req);
	}
	free(r.name);
}
SPDK_RPC_REGISTER("bdev_crashsim_delete", rpc_bdev_crashsim_delete, SPDK_RPC_RUNTIME)

/* ---------------------------------------------------------------- crash */
struct rpc_crash {
	char *name;
	uint64_t seed;
	uint32_t persist_pct;
	bool tear_sectors;
};

static const struct spdk_json_object_decoder rpc_crash_dec[] = {
	{"name", offsetof(struct rpc_crash, name), spdk_json_decode_string, false},
	{"seed", offsetof(struct rpc_crash, seed), spdk_json_decode_uint64, false},
	{"persist_pct", offsetof(struct rpc_crash, persist_pct), spdk_json_decode_uint32, true},
	{"tear_sectors", offsetof(struct rpc_crash, tear_sectors), spdk_json_decode_bool, true},
};

static void
rpc_bdev_crashsim_crash(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	struct rpc_crash r = { .persist_pct = 50 };
	struct nvx_crashsim_stats st;
	struct spdk_json_write_ctx *w;
	int rc;

	if (spdk_json_decode_object(params, rpc_crash_dec, SPDK_COUNTOF(rpc_crash_dec), &r) || r.persist_pct > 100) {
		spdk_jsonrpc_send_error_response(req, SPDK_JSONRPC_ERROR_INVALID_PARAMS, "Invalid parameters");
		goto out;
	}
	rc = bdev_crashsim_crash(r.name, r.seed, r.persist_pct, r.tear_sectors ? NVX_CS_CRASH_TEAR_SECTORS : 0);
	if (rc) {
		spdk_jsonrpc_send_error_response(req, rc, spdk_strerror(-rc));
		goto out;
	}
	bdev_crashsim_stats(r.name, &st);
	w = spdk_jsonrpc_begin_result(req);
	spdk_json_write_object_begin(w);
	spdk_json_write_named_uint64(w, "crashes", st.crashes);
	spdk_json_write_named_uint64(w, "units_persisted", st.units_persisted);
	spdk_json_write_named_uint64(w, "units_lost", st.units_lost);
	spdk_json_write_object_end(w);
	spdk_jsonrpc_end_result(req, w);
out:
	free(r.name);
}
SPDK_RPC_REGISTER("bdev_crashsim_crash", rpc_bdev_crashsim_crash, SPDK_RPC_RUNTIME)
