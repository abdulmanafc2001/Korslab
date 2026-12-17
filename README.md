<p align="center">
  <img src="docs/assets/korslab-icon.png" alt="Korslab" width="220">
</p>

# Korslab

**Korslab is a distributed block storage system written in C and Go, built on SPDK.**
It pools the NVMe, SSD and HDD disks of many servers into one storage cluster and serves
virtual disks (volumes) to Kubernetes pods, virtual machines and bare-metal hosts over
NVMe/TCP. Every volume is kept in several copies on different servers, so a disk or a whole
server can fail without losing data or stopping I/O.

### What it does
- **Fast data path:** C11 + SPDK (user-space NVMe, polling, no kernel in the I/O path).
- **Volumes:** thin or thick, any size, grown online while hosts stay connected.
- **Snapshots, clones and restore:** grain-level copy-on-write (64 KiB grains).
- **Tiers:** NVMe, SSD and HDD disks in one pool; each volume picks its tier.
- **Crash safety:** a write-intent journal with CRC checks; every recovery path is tested
  by a crash simulator (10,000+ power-cut cycles, zero data errors).
- **Replication (Nexus):** each volume is split into 256 MiB segments spread over placement
  groups; every write goes to all copies in parallel. A failed or slow copy is dropped
  within seconds and later catches up by copying only the pieces it missed.
- **Control plane:** Go agent and `korsctl` CLI, cluster state in etcd, rack-aware placement
  (Jump Hash + weighted HRW).

### Status
| Phase | What | State |
|---|---|---|
| 0 | Foundations: tooling, crash simulator, test harness | done |
| 1 | Single-node pool: journal, volumes, multi-disk tiers, snapshots/clones, online grow, TRIM, background flattener, degraded open | done |
| 2 | Replicated block: Nexus engine, persistent bitmaps, remote copies, etcd control plane, disk add/drain/remove/dead-disk replace, fencing and Nexus failover (done); node rebuild, CSI, QoS, encryption (planned) | in progress (~70%) |
| 3 | Distribution: striping, rebalancing, RWX (NFS), RDMA, TLS, iSCSI, async replication | planned |
| 4 | Tiering, erasure coding, HDD GC | planned |
| 5 | Direct client (vhost/ublk), live migration, ANA standby | planned |

Releases, steps and progress: [docs/ROADMAP.md](docs/ROADMAP.md).

Specification: `docs/Low-Level Architecture_ Korslab Distributed Storage System v4.3.pdf`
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
| `build/korslab-dataplane -r sock` | storage node daemon: pool volumes (`nvx_pool_open {path, data_paths}`, `nvx_pool_add_disk {path, tier, metadata_mirror?}`, `nvx_vol_create {name, size_mb, tier?, thick?}`, `nvx_vol_snapshot {volume, name}`, `nvx_vol_clone {snapshot, name}`, `nvx_vol_restore {volume, snapshot}`, `nvx_vol_grow {name, size_mb}`, `nvx_vol_delete\|list`, `nvx_pool_info`), NVMe-oF/TCP target (`nvmf_*`), crash-sim bdev |
| `scripts/rpc_call.py -s sock METHOD '{json}'` | call any data-plane RPC |
| `scripts/rpc_call.py -s sock nvx_nexus_info '{"name":"vol1"}'` | show a volume's Nexus: UUID, 256 MiB segments, PG count and the target of each PG (`nvx_nexus_list` for all volumes) |
| `scripts/rpc_call.py -s sock nvx_rvol_create '{json}'` | replicated volume: `{name, size_mb, members:[{id, shard} or {id, trid}], in_sync?, io_timeout_ms?}`; `shard` is a local volume, `trid` a remote copy over NVMe/TCP. Writes go to every in-sync copy in parallel; a failed copy is dropped, reconnected every 5 s and rebuilt. `nvx_rvol_info {name}` shows the members and in-sync sets, `nvx_rvol_delete {name}` removes it |
| `build/korsctl --rpc sock volume ...` | data-plane volume CLI: `create --name vol1 --size 100GiB [--tier nvme\|ssd\|hdd] [--thick]`, `list`, `info vol1`, `snapshot vol1 snap1`, `clone snap1 clone1`, `restore vol1 snap1`, `grow vol1 200GiB`, `delete vol1` (`--json` for raw results) |
| `build/korsctl --rpc sock nexus list\|info` | Nexus UUID, 256 MiB segment size, PG count and per-PG targets from the CLI |
| `build/korsctl --rpc sock pool info\|add-disk\|open\|drain-disk\|remove-disk` | inspect pool/disks, add a data disk (`--mirror`: it also keeps the second copy of the journal and checkpoints), or open/recover a pool (format a new Tier 0 with `korslab-disk format` + `korslab-disk pool-create` first) |
| `build/korslab-disk format\|inspect\|alloc\|free <dev>` | on-disk format v1: format a disk or image, inspect layout, test slab allocation |
| `build/korslab-disk pool-create <dev>` | create an empty pool on a `--tier0` disk |
| `build/korslab-disk pool-info <dev> [dev...]` | open a pool from all its disks, any order (runs recovery); list disks and volumes |
| `build/korslab-disk pool-add-disk <pool devs...> --add <dev> --tier nvme\|ssd\|hdd` | format a disk as a data disk of the pool (NVMe, SSD or HDD) and add it |
| `make e2e-repl` (`scripts/test-repl.sh`) | three data planes on one machine, one 3-copy replicated volume over NVMe/TCP: data on every copy, kill -9 of a copy (writes go on, the copy rejoins and is rebuilt), loss of unflushed writes, a frozen copy (SIGSTOP: dropped after `io_timeout`, writes keep flowing while it is reconnected), kill -9 of the Nexus and restart, bdevperf for replicated vs plain volumes |
| `make e2e` (`scripts/test-nvmf-volume.sh`) | thin volume on an NVMe + HDD + NVMe-mirror pool over NVMe/TCP: the Go CLI creates/lists/snapshots/clones/restores/deletes a volume, every volume reports its Nexus (UUID, 256 MiB segments, PG count), a 100 GiB thin volume derives two PGs, an I/O across the 256 MiB segment boundary is split and verified, ext4 image written, snapshot taken and the volume overwritten, target killed, the primary's checkpoint headers and whole journal ring destroyed, checkpoint and journal recovered from the metadata mirror, volume + snapshot verified file by file, clone written, snapshot writes refused, volume restored from the snapshot, volume grown online from 1 GiB to 1.5 GiB while a host stays connected (it sees the new size via the NVMe AEN; data past the old end verified; shrink refused), clone and snapshot deleted. `NVX_HUGE=1` uses real hugepages (servers, k8s pods) |
| `build/nvx_crashsim_stress` | crash-cycle stress through the SPDK bdev stack |
| `build/korslab-agent [--rpc sock --addr host:port]` | node agent: registers the node in etcd, keeps a liveness lease; with `--rpc` it also runs the volume reconciler (creates and exports this node's shards, starts the Nexus of volumes it owns with a fresh etcd generation) and answers the Nexus's in-sync commits on `--commit-socket` with an etcd CAS |
| `build/korsctl rvol create\|list\|info\|delete` | replicated volumes in etcd: `create --name vol1 --size 10GiB [--replicas 3] [--nexus node-a]` (HRW placement, rack-aware), `list`, `info vol1` (members, shards, per-PG in-sync sets and epochs, generation), `delete vol1` |
| `build/korslab-agent --disks [--disk-tiers nvme,ssd] [--disk-min-size 100GiB] [--disk-model RE] [--disk-by-id 'nvme-eui.*']` | disk discovery: lists the node's disks in etcd as eligible (completely empty and matching the filter), ineligible (with the reason: partitions, filesystem/LVM/RAID/Ceph signature, mounted, held, data in the first or last MiB, filtered) or member (Korslab superblock); rescans on kernel uevents and every `--disk-rescan`. Read-only: never opens a disk exclusively, never writes |
| `build/korsctl disk list [--node N]`, `korsctl disk probe PATH` | the inventory from etcd; a read-only emptiness check of one device or image |
| `build/korslab-agent --disks --rpc sock --disk-claim off\|manual\|auto` | hot attach (default off): `manual` adds a disk when asked with `korsctl disk add`, `auto` adds every eligible disk. The agent probes the disk again, then the data plane opens it with `O_EXCL`, checks that its first and last MiB are still zero (`require_empty`) and formats it into the running pool; a refused claim is recorded with the reason and not retried |
| `build/korsctl disk add NODE DISK-ID [--wait 2m]` | ask a node's agent to add an eligible disk to its pool; waits until it is a member or prints why it was refused |
| `build/korsctl disk remove NODE DISK-ID [--any-tier] [--wait 30m]` | drain one of the node's pool disks while volumes run (each extent's data moves to another disk of its tier, `--any-tier`: any tier; ids, snapshots and clones untouched), then remove it from the pool and wipe its superblocks; the agent reports progress. Low level: `korsctl --rpc sock pool drain-disk ID [--any-tier] [--cancel] [--wait]` and `pool remove-disk ID [--no-wipe]` |
| `make e2e-disks` (`scripts/test-disks.sh`) | etcd + agent on a fake host (sysfs tree + image files): states and reasons for an empty disk, real ext4, partitions, device-mapper holder, mount, a real Korslab pool disk; hot add, written disk turns ineligible, hot remove, tier filter, `korsctl disk probe`; with a data plane: `disk add` while a host writes the volume, a disk written after the request is refused (agent and data plane), auto mode with a hot-plugged disk, kill -9 and reopen with every disk; drain and remove under host writes, refusals (another pool's disk, no room in the tier, Tier 0), kill -9 in the middle of a drain, re-adding a removed disk |
| `make e2e-cluster` (`scripts/test-cluster.sh`) | etcd + three nodes (data plane + agent each): `korsctl rvol create`, data over NVMe/TCP, kill -9 of a copy (ejection and rejoin committed to etcd), agent down (the Nexus fences instead of acknowledging an uncommitted ejection), generation bumped behind the Nexus, kill -9 of the Nexus node (restart from etcd's in-sync sets), agent restart (no new generation), delete |
| `build/korsctl node list` | cluster membership and liveness |
| `build/korsctl placement show --size 1TiB` | dry run of Jump Hash + HRW placement |
| `scripts/demo-cluster.sh start` | local etcd + 6 agents in 3 racks |
| `scripts/bench.sh` | benchmarks: bdevperf (dev) or fio (`NVX_BENCH_TOOL=fio`, needs hugepages) |

## Rules for the I/O hot path (spec Section 2)
- No mutexes, blocking syscalls or `malloc()` on the I/O path; use SPDK mempools and message passing.
- Every on-disk structure carries a magic number, a version and a CRC32C.
- Every recovery path has a crash-simulator test.
