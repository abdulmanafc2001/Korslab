/*
 * An NVMe/TCP host that lies about its name (Phase 3 step 3.7).
 *
 *   tls_connect_as ADDR PORT KEYFILE TLS_HOSTNQN TLS_SUBNQN CONNECT_HOSTNQN CONNECT_SUBNQN
 *
 * Opens a TLS 1.3 connection with the key and identity of TLS_HOSTNQN for TLS_SUBNQN, then
 * sends a Fabrics Connect as CONNECT_HOSTNQN to CONNECT_SUBNQN. Prints and exits with:
 *   0 accepted, 3 Connect refused, 4 TLS handshake refused, 1 anything else.
 */
#include "spdk/stdinc.h"
#include "spdk/nvmf_spec.h"
#include "spdk/base64.h"
#include "spdk/crc32.h"
#include "spdk/endian.h"
#include "spdk/nvme.h"
#include "spdk/nvmf.h"
#include "spdk/log.h"
#include "spdk/sock.h"
#include "spdk/string.h"
#include "spdk/util.h"
#include "spdk_internal/nvme_tcp.h"

#include <openssl/ssl.h>

static uint8_t g_psk[SPDK_TLS_PSK_MAX_LEN];
static int g_psk_len;
static char g_identity[NVMF_PSK_IDENTITY_LEN];

static void __attribute__((noreturn))
die(const char *what)
{
	fprintf(stderr, "%s\n", what);
	exit(1);
}

static int
use_psk(SSL *ssl, const EVP_MD *md, const unsigned char **id, size_t *idlen, SSL_SESSION **sess)
{
	SSL_SESSION *s = SSL_SESSION_new();
	const unsigned char suite[2] = { 0x13, 0x01 }; /* TLS_AES_128_GCM_SHA256 */

	(void)md;
	if (!s || !SSL_SESSION_set_cipher(s, SSL_CIPHER_find(ssl, suite)) ||
	    !SSL_SESSION_set_protocol_version(s, TLS1_3_VERSION) ||
	    !SSL_SESSION_set1_master_key(s, g_psk, (size_t)g_psk_len)) {
		die("PSK session");
	}
	*id = (unsigned char *)g_identity;
	*idlen = strlen(g_identity);
	*sess = s;
	return 1;
}

static void
load_key(const char *path, const char *host, const char *sub)
{
	char text[SPDK_TLS_PSK_MAX_LEN + 1] = {};
	uint8_t conf[SPDK_TLS_PSK_MAX_LEN] = {}, kept[SPDK_TLS_PSK_MAX_LEN] = {}, hash;
	uint64_t n;
	int rc;
	FILE *f = fopen(path, "r");

	if (!f || !fgets(text, sizeof(text), f)) {
		die("cannot read the key file");
	}
	fclose(f);
	text[strcspn(text, "\n")] = 0;
	if (nvme_tcp_parse_interchange_psk(text, conf, sizeof(conf), &n, &hash) ||
	    (rc = nvme_tcp_derive_retained_psk(conf, n, host, kept, sizeof(kept), hash)) < 0 ||
	    nvme_tcp_generate_psk_identity(g_identity, sizeof(g_identity), host, sub,
					   NVME_TCP_CIPHER_AES_128_GCM_SHA256) ||
	    (g_psk_len = nvme_tcp_derive_tls_psk(kept, (uint64_t)rc, g_identity, g_psk, sizeof(g_psk),
			 NVME_TCP_CIPHER_AES_128_GCM_SHA256)) < 0) {
		die("bad key");
	}
}

static void
read_all(SSL *ssl, void *buf, int len)
{
	for (int n = 0; n < len;) {
		int rc = SSL_read(ssl, (char *)buf + n, len - n);

		if (rc <= 0) {
			die("connection closed");
		}
		n += rc;
	}
}

int
main(int argc, char **argv)
{
	struct sockaddr_in a = { .sin_family = AF_INET };
	struct timeval tv = { .tv_sec = 10 };
	struct spdk_nvme_tcp_ic_req ic = {};
	struct spdk_nvme_tcp_ic_resp icr;
	struct spdk_nvme_tcp_rsp rsp;
	struct {
		struct spdk_nvme_tcp_cmd h;
		struct spdk_nvmf_fabric_connect_data d;
	} __attribute__((packed)) c;
	struct spdk_nvmf_fabric_connect_cmd *cmd = (void *)&c.h.ccsqe;
	SSL_CTX *ctx;
	SSL *ssl;
	int fd;

	if (argc != 8) {
		die("usage: tls_connect_as ADDR PORT KEYFILE TLS_HOSTNQN TLS_SUBNQN CONNECT_HOSTNQN CONNECT_SUBNQN");
	}
	load_key(argv[3], argv[4], argv[5]);
	a.sin_port = htons((uint16_t)atoi(argv[2]));
	fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0 || inet_pton(AF_INET, argv[1], &a.sin_addr) != 1 || connect(fd, (void *)&a, sizeof(a))) {
		die("connect");
	}
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	ctx = SSL_CTX_new(TLS_client_method());
	SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION);
	SSL_CTX_set_ciphersuites(ctx, "TLS_AES_128_GCM_SHA256");
	SSL_CTX_set_psk_use_session_callback(ctx, use_psk);
	ssl = SSL_new(ctx);
	SSL_set_fd(ssl, fd);
	if (SSL_connect(ssl) != 1) {
		printf("TLS handshake refused\n");
		return 4;
	}
	ic.common.pdu_type = SPDK_NVME_TCP_PDU_TYPE_IC_REQ;
	ic.common.hlen = sizeof(ic);
	ic.common.plen = sizeof(ic);
	if (SSL_write(ssl, &ic, sizeof(ic)) != sizeof(ic)) {
		printf("TLS handshake refused\n");
		return 4;
	}
	read_all(ssl, &icr, sizeof(icr));
	if (icr.common.pdu_type != SPDK_NVME_TCP_PDU_TYPE_IC_RESP) {
		die("no ICResp");
	}

	memset(&c, 0, sizeof(c));
	c.h.common.pdu_type = SPDK_NVME_TCP_PDU_TYPE_CAPSULE_CMD;
	c.h.common.hlen = sizeof(c.h);
	c.h.common.pdo = sizeof(c.h);
	c.h.common.plen = sizeof(c);
	cmd->opcode = SPDK_NVME_OPC_FABRIC;
	cmd->fctype = SPDK_NVMF_FABRIC_COMMAND_CONNECT;
	cmd->cid = 1;
	cmd->sqsize = 31;
	cmd->sgl1.unkeyed.type = SPDK_NVME_SGL_TYPE_DATA_BLOCK;
	cmd->sgl1.unkeyed.subtype = SPDK_NVME_SGL_SUBTYPE_OFFSET;
	cmd->sgl1.unkeyed.length = sizeof(c.d);
	memset(c.d.hostid, 0x5a, sizeof(c.d.hostid));
	c.d.cntlid = 0xffff;
	snprintf((char *)c.d.hostnqn, sizeof(c.d.hostnqn), "%s", argv[6]);
	snprintf((char *)c.d.subnqn, sizeof(c.d.subnqn), "%s", argv[7]);
	if (SSL_write(ssl, &c, sizeof(c)) != sizeof(c)) {
		die("send Connect");
	}
	read_all(ssl, &rsp, sizeof(rsp));
	if (rsp.rccqe.status.sct || rsp.rccqe.status.sc) {
		printf("Connect refused: sct %u sc 0x%x\n", rsp.rccqe.status.sct, rsp.rccqe.status.sc);
		return 3;
	}
	printf("Connect accepted\n");
	return 0;
}
