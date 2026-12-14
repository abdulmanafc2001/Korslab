# Custom C / SPDK Distributed Storage Engine

Specification: `docs/Low-Level Architecture_ Custom C_SPDK Distributed Storage System v4.3.pdf`
(generated from `docs/src/build_spec_v4.3.py`).

## Layout
| Path | What |
|---|---|
| `dataplane/` | C11 + SPDK data plane (pool, journal, ETT, B+ tree, Nexus) |
| `controlplane/` | Go control plane (agent, etcd schema, placement, CSI) |
| `tests/` | unit tests, crash simulator, fio profiles |
| `third_party/spdk` | SPDK, pinned to the v26.01 LTS release (git submodule) |
| `scripts/` | developer setup and helper scripts |
| `ci/` | CI entry points |

## Quick start (Ubuntu 24.04 / WSL2)
```sh
scripts/setup-dev.sh     # local tools (meson, ninja) in .tools/, checks system packages
make spdk                # build SPDK once (~10-15 min)
make                     # build the data plane
make smoke               # run the smoke test (no hugepages needed)
```

## Rules for the I/O hot path (spec Section 2)
- No mutexes, blocking syscalls or `malloc()` on the I/O path; use SPDK mempools and message passing.
- Every on-disk structure carries a magic number, a version and a CRC32C.
- Every recovery path has a crash-simulator test.
