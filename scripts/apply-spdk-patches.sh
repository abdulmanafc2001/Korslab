#!/usr/bin/env bash
# Apply patches/spdk/*.patch to the SPDK submodule; patches already applied are skipped.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

for p in "$ROOT"/patches/spdk/*.patch; do
  if git -C "$ROOT/third_party/spdk" apply --reverse --check "$p" 2>/dev/null; then
    continue
  fi
  echo "SPDK: applying $(basename "$p")"
  git -C "$ROOT/third_party/spdk" apply "$p"
done
