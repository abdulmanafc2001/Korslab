/*
 * TLS 1.3 with pre-shared keys on NVMe/TCP (Phase 3 step 3.7): the keys.
 *
 *   nvx_tls_set_key {name, psk}      add a key (NVMe PSK interchange format) to SPDK's
 *                                    keyring; nvmf_subsystem_add_host {psk: name} uses it
 *   nvx_tls_config {psk?, addrs}     this node as a host: the name of its own key and the
 *                                    addresses ("host:port") to connect to with TLS
 *
 * Keys live in memory only. SPDK's own file keyring needs every key in a file. The agent
 * derives the keys and names each one after its content, so a name never changes its key.
 */
#include "korslab/nexus_remote.h"

#include "spdk/json.h"
#include "spdk/jsonrpc.h"
#include "spdk/keyring.h"
#include "spdk/keyring_module.h"
#include "spdk/nvmf_transport.h"
#include "spdk/rpc.h"
#include "spdk/string.h"
#include "spdk/util.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

/* Without patches/spdk/0001 a host could connect under another host's name. */
_Static_assert(offsetof(struct spdk_nvmf_transport_ops, qpair_host_allowed) > 0,
	       "SPDK is not patched: run make spdk");

#define PSK_MAX 128u /* the longest interchange key (48 bytes + CRC) is 86 characters */

struct tls_key {
	char psk[PSK_MAX];
};

static void
wipe(char *s)
{
	if (s) {
		spdk_memset_s(s, strlen(s), 0, strlen(s));
	}
}

static int
tls_add_key(struct spdk_key *key, void *ctx)
{
	struct tls_key *k = spdk_key_get_ctx(key);

	snprintf(k->psk, sizeof(k->psk), "%s", (const char *)ctx);
	return 0;
}

static void
tls_remove_key(struct spdk_key *key)
{
	struct tls_key *k = spdk_key_get_ctx(key);

	spdk_memset_s(k->psk, sizeof(k->psk), 0, sizeof(k->psk));
}

static int
tls_get_key(struct spdk_key *key, void *buf, int len)
{
	const struct tls_key *k = spdk_key_get_ctx(key);
	size_t n = strlen(k->psk);

	if (len < 0 || n > (size_t)len) {
		return -ENOBUFS;
	}
	memcpy(buf, k->psk, n);
	return (int)n;
}

static size_t
tls_ctx_size(void)
{
	return sizeof(struct tls_key);
}

static struct spdk_keyring_module g_tls_keyring = {
	.name = "korslab",
	.add_key = tls_add_key,
	.remove_key = tls_remove_key,
	.get_key = tls_get_key,
	.get_ctx_size = tls_ctx_size,
};
SPDK_KEYRING_REGISTER_MODULE(korslab, &g_tls_keyring)

/* ---------------------------------------------------------------- RPC */
struct rpc_set_key {
	char *name;
	char *psk;
};

static const struct spdk_json_object_decoder rpc_set_key_dec[] = {
	{"name", offsetof(struct rpc_set_key, name), spdk_json_decode_string, false},
	{"psk", offsetof(struct rpc_set_key, psk), spdk_json_decode_string, false},
};

/* Is the key of this name already this one? */
static bool
same_key(const char *name, const char *psk)
{
	struct spdk_key *key = spdk_keyring_get_key(name);
	char have[PSK_MAX + 1] = {};
	bool same;

	if (!key) {
		return false;
	}
	same = spdk_key_get_key(key, have, PSK_MAX) > 0 && strcmp(have, psk) == 0;
	spdk_memset_s(have, sizeof(have), 0, sizeof(have));
	spdk_keyring_put_key(key);
	return same;
}

static void
rpc_nvx_tls_set_key(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	struct rpc_set_key c = {};
	struct spdk_key_opts o = { .size = sizeof(o), .module = &g_tls_keyring };
	int rc;

	if (spdk_json_decode_object(params, rpc_set_key_dec, SPDK_COUNTOF(rpc_set_key_dec), &c) ||
	    !c.name[0] || strncmp(c.psk, "NVMeTLSkey-1:", 13) != 0 || strlen(c.psk) >= PSK_MAX) {
		spdk_jsonrpc_send_error_response(req, SPDK_JSONRPC_ERROR_INVALID_PARAMS, "Invalid parameters");
		goto out;
	}
	o.name = c.name;
	o.ctx = c.psk;
	/* The agent sets its keys on every pass; adding one again would log an error. */
	rc = same_key(c.name, c.psk) ? 0 : spdk_keyring_add_key(&o);
	if (rc) {
		spdk_jsonrpc_send_error_response(req, rc, spdk_strerror(-rc));
	} else {
		spdk_jsonrpc_send_bool_response(req, true);
	}
out:
	wipe(c.psk);
	free(c.psk);
	free(c.name);
}
SPDK_RPC_REGISTER("nvx_tls_set_key", rpc_nvx_tls_set_key, SPDK_RPC_RUNTIME)

struct rpc_tls_config {
	char *psk;
	size_t naddrs;
	char *addrs[NVX_REMOTE_TLS_ADDRS];
};

static int
decode_addrs(const struct spdk_json_val *val, void *out)
{
	struct rpc_tls_config *c = SPDK_CONTAINEROF(out, struct rpc_tls_config, addrs);

	return spdk_json_decode_array(val, spdk_json_decode_string, c->addrs, SPDK_COUNTOF(c->addrs),
				      &c->naddrs, sizeof(char *));
}

static const struct spdk_json_object_decoder rpc_tls_config_dec[] = {
	{"psk", offsetof(struct rpc_tls_config, psk), spdk_json_decode_string, true},
	{"addrs", offsetof(struct rpc_tls_config, addrs), decode_addrs, false},
};

static void
rpc_nvx_tls_config(struct spdk_jsonrpc_request *req, const struct spdk_json_val *params)
{
	struct rpc_tls_config *c = calloc(1, sizeof(*c));
	int rc;

	if (!c) {
		spdk_jsonrpc_send_error_response(req, -ENOMEM, spdk_strerror(ENOMEM));
		return;
	}
	if (spdk_json_decode_object(params, rpc_tls_config_dec, SPDK_COUNTOF(rpc_tls_config_dec), c)) {
		spdk_jsonrpc_send_error_response(req, SPDK_JSONRPC_ERROR_INVALID_PARAMS, "Invalid parameters");
		goto out;
	}
	rc = nvx_remote_set_tls(c->psk, (const char *const *)c->addrs, c->naddrs);
	if (rc) {
		spdk_jsonrpc_send_error_response(req, rc, spdk_strerror(-rc));
	} else {
		spdk_jsonrpc_send_bool_response(req, true);
	}
out:
	for (size_t i = 0; i < SPDK_COUNTOF(c->addrs); i++) {
		free(c->addrs[i]);
	}
	free(c->psk);
	free(c);
}
SPDK_RPC_REGISTER("nvx_tls_config", rpc_nvx_tls_config, SPDK_RPC_RUNTIME)
