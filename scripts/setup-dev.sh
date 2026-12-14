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
git -C "$ROOT" submodule update --init --recursive --depth 1
echo "OK. Run: source scripts/env.sh"
