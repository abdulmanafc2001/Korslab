#!/usr/bin/env bash
# CI entry point: run the same steps on any CI system (GitHub Actions, GitLab, Jenkins).
# Usage: ci/run.sh            -> build everything and run the smoke test
set -euo pipefail
cd "$(dirname "$0")/.."

echo "== setup";     scripts/setup-dev.sh
echo "== spdk";      make spdk  > build-spdk.log 2>&1 || { tail -50 build-spdk.log; exit 1; }
echo "== dataplane"; make dataplane
echo "== controlplane"; make controlplane
echo "== smoke";     make smoke
echo "== unit";      make test
echo "== e2e";       make e2e > build-e2e.log 2>&1 || { tail -40 build-e2e.log; exit 1; }
grep -E "image:|files:|recovery replayed|IOPS" build-e2e.log
echo "CI PASSED"
