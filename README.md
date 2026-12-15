# Custom C / SPDK Distributed Storage Engine

Specification: `docs/Low-Level Architecture_ Custom C_SPDK Distributed Storage System v4.3.pdf`
(generated from `docs/src/build_spec_v4.3.py`).

## Layout
| Path | What |
|---|---|
| `dataplane/` | C11 + SPDK data plane (pool, journal, ETT, B+ tree, Nexus routing) |
| `controlplane/` | Go control plane (agent, etcd schema, placement, CSI) |
| `tests/` | unit tests, crash simulator, fio profiles |
| `third_party/spdk` | SPDK, pinned to the v26.01 LTS release (git submodule) |
| `third_party/fio` | fio 3.43 (git submodule), for the SPDK fio plugin |
| `scripts/` | developer setup and helper scripts |
| `ci/` | CI entry points |

## Quick start (Ubuntu 24.04 / WSL2)
```sh
scripts/setup-dev.sh     # local tools (meson, ninja, etcd) in .tools/, checks system packages
make fio spdk            # build fio + SPDK once (~10-15 min); portable x86-64-v3 (AVX2) by default, SPDK_ARCH=native for this CPU only
make                     # build data plane (C) and control plane (Go)
make smoke               # SPDK smoke test (no hugepages needed)
make test                # unit tests, 10,000-cycle crash tests, Go tests (incl. real etcd)
make e2e                 # thin volume + snapshot + clone + restore + online grow on a 3-disk pool with a metadata mirror over NVMe/TCP survive kill -9 (ext4 image, every file checked)
make bench               # standard benchmark profiles -> build/bench/*.json
```
Requires Go 1.26+ for the control plane.

## Tools
| Command | What |
|---|---|
| `build/sds_dataplane -r sock` | storage node daemon: pool volumes (`sds_pool_open {path, data_paths}`, `sds_pool_add_disk {path, tier, metadata_mirror?}`, `sds_vol_create {name, size_mb, tier?, thick?}`, `sds_vol_snapshot {volume, name}`, `sds_vol_clone {snapshot, name}`, `sds_vol_restore {volume, snapshot}`, `sds_vol_grow {name, size_mb}`, `sds_vol_delete\|list`, `sds_pool_info`), NVMe-oF/TCP target (`nvmf_*`), crash-sim bdev |
| `scripts/rpc_call.py -s sock METHOD '{json}'` | call any data-plane RPC |
| `scripts/rpc_call.py -s sock sds_nexus_info '{"name":"vol1"}'` | show a volume's Nexus: UUID, 256 MiB segments, PG count and the target of each PG (`sds_nexus_list` for all volumes) |
| `build/sds-ctl --rpc sock volume ...` | data-plane volume CLI: `create --name vol1 --size 100GiB [--tier nvme\|ssd\|hdd] [--thick]`, `list`, `info vol1`, `snapshot vol1 snap1`, `clone snap1 clone1`, `restore vol1 snap1`, `grow vol1 200GiB`, `delete vol1` (`--json` for raw results) |
| `build/sds-ctl --rpc sock nexus list\|info` | Nexus UUID, 256 MiB segment size, PG count and per-PG targets from the CLI |
| `build/sds-ctl --rpc sock pool info\|add-disk\|open` | inspect pool/disks, add a data disk (`--mirror`: it also keeps the second copy of the journal and checkpoints), or open/recover a pool (format a new Tier 0 with `sds_disk format` + `sds_disk pool-create` first) |
| `build/sds_disk format\|inspect\|alloc\|free <dev>` | on-disk format v1: format a disk or image, inspect layout, test slab allocation |
| `build/sds_disk pool-create <dev>` | create an empty pool on a `--tier0` disk |
| `build/sds_disk pool-info <dev> [dev...]` | open a pool from all its disks, any order (runs recovery); list disks and volumes |
| `build/sds_disk pool-add-disk <pool devs...> --add <dev> --tier nvme\|ssd\|hdd` | format a disk as a data disk of the pool (NVMe, SSD or HDD) and add it |
| `make e2e` (`scripts/test-nvmf-volume.sh`) | thin volume on an NVMe + HDD + NVMe-mirror pool over NVMe/TCP: the Go CLI creates/lists/snapshots/clones/restores/deletes a volume, every volume reports its Nexus (UUID, 256 MiB segments, PG count), a 100 GiB thin volume derives two PGs, an I/O across the 256 MiB segment boundary is split and verified, ext4 image written, snapshot taken and the volume overwritten, target killed, the primary's checkpoint headers and whole journal ring destroyed, checkpoint and journal recovered from the metadata mirror, volume + snapshot verified file by file, clone written, snapshot writes refused, volume restored from the snapshot, volume grown online from 1 GiB to 1.5 GiB while a host stays connected (it sees the new size via the NVMe AEN; data past the old end verified; shrink refused), clone and snapshot deleted. `SDS_HUGE=1` uses real hugepages (servers, k8s pods) |
| `build/sds_crashsim_stress` | crash-cycle stress through the SPDK bdev stack |
| `build/sds-agent` | node agent: registers the node in etcd, keeps a liveness lease |
| `build/sds-ctl node list` | cluster membership and liveness |
| `build/sds-ctl placement show --size 1TiB` | dry run of Jump Hash + HRW placement |
| `scripts/demo-cluster.sh start` | local etcd + 6 agents in 3 racks |
| `scripts/bench.sh` | benchmarks: bdevperf (dev) or fio (`SDS_BENCH_TOOL=fio`, needs hugepages) |

## Rules for the I/O hot path (spec Section 2)
- No mutexes, blocking syscalls or `malloc()` on the I/O path; use SPDK mempools and message passing.
- Every on-disk structure carries a magic number, a version and a CRC32C.
- Every recovery path has a crash-simulator test.
