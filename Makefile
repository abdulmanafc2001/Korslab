# Top-level developer entry points. SPDK is built once with make; our code uses meson.
ROOT      := $(abspath .)
SPDK_DIR  := $(ROOT)/third_party/spdk
BUILD_DIR := $(ROOT)/build
JOBS      ?= $(shell nproc)
ENV       := PATH=$(ROOT)/.tools/bin:$$PATH \
             PKG_CONFIG_PATH=$(SPDK_DIR)/build/lib/pkgconfig:$(SPDK_DIR)/dpdk/build/lib/pkgconfig

# Shared libraries keep link lines simple; tests/examples off to cut build time.
SPDK_CONFIGURE := --with-shared --disable-tests --disable-unit-tests --disable-examples \
                  --without-fio --without-crypto

.PHONY: all spdk dataplane smoke test clean distclean
all: dataplane

$(SPDK_DIR)/mk/config.mk: $(SPDK_DIR)/configure
	cd $(SPDK_DIR) && $(ENV) ./configure $(SPDK_CONFIGURE)

spdk: $(SPDK_DIR)/mk/config.mk
	$(ENV) $(MAKE) -C $(SPDK_DIR) -j$(JOBS)

$(BUILD_DIR)/build.ninja:
	$(ENV) meson setup $(BUILD_DIR) dataplane

dataplane: $(BUILD_DIR)/build.ninja
	$(ENV) ninja -C $(BUILD_DIR)

smoke: dataplane
	$(BUILD_DIR)/sds_smoke --no-huge -s 512 --json $(ROOT)/tests/smoke/malloc.json

test: dataplane
	$(ENV) meson test -C $(BUILD_DIR) --print-errorlogs

clean:
	rm -rf $(BUILD_DIR)

distclean: clean
	$(MAKE) -C $(SPDK_DIR) clean
