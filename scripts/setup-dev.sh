#!/usr/bin/env bash
# Developer environment setup. Needs no root: system packages are only checked.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"

need=(build-essential libnuma-dev uuid-dev libssl-dev libaio-dev libcunit1-dev nasm
      libncurses-dev libjson-c-dev pkgconf autoconf automake libtool python3-venv)
missing=()
for p in "${need[@]}"; do
  dpkg-query -W -f='${Status}' "$p" 2>/dev/null | grep -q 'install ok installed' || missing+=("$p")
done
if ((${#missing[@]})); then
  echo "Missing system packages. Run:"
  echo "  sudo apt-get install -y ${missing[*]}"
  exit 1
fi

if [[ ! -x "$ROOT/.tools/bin/meson" ]]; then
  python3 -m venv "$ROOT/.tools"
  "$ROOT/.tools/bin/pip" install -q meson ninja pyelftools
fi
# etcd (control-plane store), official release, checksum-verified
ETCD_V=v3.6.17
if [[ ! -x "$ROOT/.tools/bin/etcd" ]]; then
  tmp="$(mktemp -d)"
  base="https://github.com/etcd-io/etcd/releases/download/$ETCD_V"
  curl -fsSL -o "$tmp/etcd.tgz" "$base/etcd-$ETCD_V-linux-amd64.tar.gz"
  curl -fsSL -o "$tmp/SHA256SUMS" "$base/SHA256SUMS"
  (cd "$tmp" && grep "etcd-$ETCD_V-linux-amd64.tar.gz" SHA256SUMS | sed 's/ .*/  etcd.tgz/' | sha256sum -c -)
  tar -xzf "$tmp/etcd.tgz" -C "$ROOT/.tools"
  for b in etcd etcdctl etcdutl; do ln -sf "../etcd-$ETCD_V-linux-amd64/$b" "$ROOT/.tools/bin/$b"; done
  rm -rf "$tmp"
fi
command -v go >/dev/null || { echo "Go 1.26+ is required for the control plane"; exit 1; }

git -C "$ROOT" submodule update --init --recursive --depth 1
echo "OK. Run: source scripts/env.sh"
