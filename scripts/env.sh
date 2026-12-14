# source this file: puts project tools and SPDK pkg-config files on the path
_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
export PATH="$_root/.tools/bin:$PATH"
export PKG_CONFIG_PATH="$_root/third_party/spdk/build/lib/pkgconfig:$_root/third_party/spdk/dpdk/build/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
unset _root
