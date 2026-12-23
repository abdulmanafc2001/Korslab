# Top-level developer entry points. SPDK is built once with make; our code uses meson.
ROOT      := $(abspath .)
SPDK_DIR  := $(ROOT)/third_party/spdk
BUILD_DIR := $(ROOT)/build
JOBS      ?= $(shell nproc)
ABT_DIR   := $(ROOT)/third_party/argobots
ABT_PREFIX := $(ROOT)/.tools/argobots
ENV       := PATH=$(ROOT)/.tools/bin:$$PATH \
             PKG_CONFIG_PATH=$(SPDK_DIR)/build/lib/pkgconfig:$(SPDK_DIR)/dpdk/build/lib/pkgconfig:$(ABT_PREFIX)/lib/pkgconfig

# Shared libraries keep link lines simple; tests off to cut build time.
# (Examples stay on: the SPDK fio plugin is built as an example.)
FIO_DIR   := $(ROOT)/third_party/fio
# SPDK_ARCH: x86-64-v3 (AVX2, Haswell 2013+) so one build runs on any current server;
# "native" would tie the binaries to the build machine's CPU (a laptop build died on
# dev-22's Xeon Gold 6252 for lack of VPCLMULQDQ).
SPDK_ARCH ?= x86-64-v3
SPDK_CONFIGURE := --with-shared --disable-tests --disable-unit-tests \
                  --with-fio=$(FIO_DIR) --without-crypto --target-arch=$(SPDK_ARCH)

.PHONY: all fio spdk spdk-patch argobots dataplane controlplane smoke test e2e e2e-repl e2e-cluster e2e-disks e2e-jepsen e2e-csi e2e-stripe e2e-rebuild e2e-rebalance e2e-snapshot e2e-metrics e2e-nfs e2e-tls footprint bench clean distclean FORCE
all: dataplane controlplane

# fio: built from source (pinned submodule); SPDK's fio plugin compiles against it
$(FIO_DIR)/fio:
	cd $(FIO_DIR) && ./configure --disable-native >/dev/null && $(MAKE) -j$(JOBS)

fio: $(FIO_DIR)/fio

# Re-run SPDK configure only when SPDK_CONFIGURE itself changes (not on every
# Makefile edit): the flags are kept in a stamp file that is rewritten only on change.
SPDK_STAMP := $(ROOT)/.tools/spdk-configure.flags
$(SPDK_STAMP): FORCE
	@mkdir -p $(dir $@)
	@echo '$(SPDK_CONFIGURE)' | cmp -s - $@ || echo '$(SPDK_CONFIGURE)' > $@

$(SPDK_DIR)/mk/config.mk: $(SPDK_DIR)/configure $(SPDK_STAMP) | $(FIO_DIR)/fio
	cd $(SPDK_DIR) && $(ENV) ./configure $(SPDK_CONFIGURE)

# Korslab's changes to SPDK (patches/spdk/README.md) go into the submodule's work tree.
# dataplane/ does not compile against an unpatched tree.
spdk-patch:
	scripts/apply-spdk-patches.sh

spdk: $(SPDK_DIR)/mk/config.mk spdk-patch
	$(ENV) $(MAKE) -C $(SPDK_DIR) -j$(JOBS)

# Argobots (user-level threads for the Nexus): static, position independent, built out of
# tree into .tools/argobots so the submodule stays clean apart from autogen output.
$(ABT_PREFIX)/lib/libabt.a:
	cd $(ABT_DIR) && ./autogen.sh >/dev/null
	mkdir -p $(ROOT)/.tools/argobots-build
	cd $(ROOT)/.tools/argobots-build && $(ABT_DIR)/configure --prefix=$(ABT_PREFIX) --enable-static \
	  --disable-shared --with-pic --enable-fast=O3 >/dev/null && $(MAKE) -j$(JOBS) install >/dev/null

argobots: $(ABT_PREFIX)/lib/libabt.a

controlplane:
	cd controlplane && go vet ./... && \
	go build -ldflags "-X main.version=$$(git describe --always --dirty)" -o $(BUILD_DIR)/ ./cmd/...

$(BUILD_DIR)/build.ninja: | $(ABT_PREFIX)/lib/libabt.a
	$(ENV) meson setup $(BUILD_DIR) dataplane

dataplane: $(BUILD_DIR)/build.ninja
	$(ENV) ninja -C $(BUILD_DIR)

smoke: dataplane
	$(BUILD_DIR)/korslab-smoke --no-huge -s 512 --json $(ROOT)/tests/smoke/malloc.json

test: dataplane controlplane
	$(ENV) meson test -C $(BUILD_DIR) --print-errorlogs
	cd controlplane && NVX_ETCD_BIN=$(ROOT)/.tools/bin/etcd go test -count=1 ./...

# End to end: thin volume over NVMe/TCP, ext4 image, kill -9, journal replay, verify.
e2e: dataplane controlplane spdk
	scripts/test-nvmf-volume.sh

# Replication: three data planes, one replicated volume; kill -9, SIGSTOP, Nexus restart, bdevperf.
e2e-repl: dataplane spdk
	scripts/test-repl.sh

# Control plane: etcd, three data planes and three agents; volumes built from etcd records.
e2e-cluster: dataplane controlplane spdk
	scripts/test-cluster.sh

e2e-disks: dataplane controlplane spdk
	scripts/test-disks.sh

# Jepsen-style: three complete nodes, concurrent history-checked workload under
# data-plane kills/freezes, etcd and agent stops, Nexus restart and failover.
e2e-jepsen: dataplane controlplane spdk
	scripts/test-jepsen.sh

# CSI controller through etcd and three data planes: host allow-list, snapshot,
# restore, online expansion, unpublish and delete.
e2e-csi: dataplane controlplane spdk
	scripts/test-csi.sh

# Phase 3.1 striping: five nodes, one volume's PGs on different nodes; expand keeps the
# PG count, a node failure replaces each PG's member, snapshot/restore keeps the layout.
e2e-stripe: dataplane controlplane spdk
	scripts/test-stripe.sh

# Phase 3.2 parallel rebuild: the same node failure with --rebuild-parallel 1 and 8; the
# PGs rebuild onto several nodes at once and the rates of both runs are reported.
e2e-rebuild: dataplane controlplane spdk
	scripts/test-rebuild.sh

# Phase 3.3 rebalancer: a node joins, the Nexus node is drained, a node is reweighted;
# PGs move make-before-break (never below R in-sync copies) and data stays intact.
e2e-rebalance: dataplane controlplane spdk
	scripts/test-rebalance.sh

# Phase 3.4 distributed snapshots: a striped volume snapshotted while a PG rebuilds and
# while writes run, partial member failure and cleanup across nodes.
e2e-snapshot: dataplane controlplane spdk
	scripts/test-snapshot.sh

# Phase 3.10 telemetry: every agent's /metrics parses strictly, a real Prometheus scrapes
# three agents, and the series follow I/O, a member failure, its rejoin and reporter failover.
e2e-metrics: dataplane controlplane spdk
	scripts/test-metrics.sh

# Phase 3.5: shared (RWX) volumes; needs root and may load the nbd and nfs modules.
e2e-nfs: dataplane controlplane spdk
	scripts/test-nfs.sh

# Phase 3.7: TLS on NVMe/TCP. With NVX_KERNEL=1 (root, nvme-tcp module, tlshd) also the
# Linux kernel's initiator through the CSI node plugin.
e2e-tls: dataplane controlplane spdk
	scripts/test-tls.sh

footprint: dataplane spdk
	scripts/measure-footprint.sh

bench: spdk
	scripts/bench.sh

clean:
	rm -rf $(BUILD_DIR)

distclean: clean
	$(MAKE) -C $(SPDK_DIR) clean
