<p align="center">
  <img src="docs/assets/korslab-icon.png" alt="Korslab" width="200">
</p>

<h1 align="center">Korslab</h1>

<p align="center">
  <b>Distributed block storage for NVMe, SSD and HDD clusters, built on SPDK.</b>
</p>

<p align="center">
  <a href="docs/ROADMAP.md">Roadmap</a> ·
  <a href="docs/user-guide.md">User guide</a> ·
  <a href="docs/phase2-plan.md">Replication design</a> ·
  <a href="docs/Low-Level%20Architecture_%20Nuvex%20Distributed%20Storage%20System%20v4.3.pdf">Architecture specification</a>
</p>

---

## Introduction

Korslab pools the disks of many servers into one storage cluster and serves virtual disks
(volumes) to Kubernetes pods, virtual machines and bare-metal hosts over **NVMe/TCP**.

Every volume is kept in several copies on different servers, so a disk or a whole server can
fail without losing data or stopping I/O. The data path runs entirely in user space on
[SPDK](https://spdk.io): it polls NVMe devices directly, with no kernel, locks or system calls
in the I/O path. The control plane is written in Go and keeps the cluster state in
[etcd](https://etcd.io).

> **Status:** Korslab is under active development and not yet production ready.
> Single-node storage (Phase 1) and replicated block storage with CSI (Phase 2) are
> complete, so the v1.0 feature set is in place; it has not yet been proven on production
> hardware and workloads. Phase 3 (distribution and RWX) has started: striped volumes, parallel rebuild, the make-before-break rebalancer, distributed snapshots, shared (RWX) volumes over NFS and Prometheus telemetry are done.
> See the [roadmap](docs/ROADMAP.md).

## Key features

| Area | What Korslab provides |
|---|---|
| **Data path** | C11 + SPDK, user-space NVMe, polling; Nexus I/O on Argobots user-level threads |
| **Volumes** | Thin or thick provisioning, online grow while hosts stay connected, TRIM |
| **Snapshots** | Snapshots, writable clones and restore, with 64 KiB copy-on-write grains and a background flattener |
| **Tiers** | NVMe, SSD and HDD disks in one pool; each volume picks its tier |
| **Crash safety** | Write-intent journal with CRC32C on every on-disk structure; every recovery path is covered by a crash simulator (10,000+ power-cut cycles per run) |
| **Replication** | Writes go to every copy in parallel and are acknowledged only when all in-sync copies have them; a failed copy is dropped within seconds and later catches up by copying only what it missed (persistent bitmaps) |
| **Consistency** | In-sync sets committed to etcd with compare-and-swap; NVMe persistent reservations fence a stale owner at the disk, so it can never write after a failover |
| **Disk lifecycle** | Disk discovery with a safe claim policy (never touches a disk that holds data), hot add, online drain and remove, dead-disk replace |
| **Placement** | Rack-aware placement with Jump Hash and weighted rendezvous hashing (HRW) |
| **Operations** | `korsctl` CLI, node agent with a reconciler, JSON-RPC on every data-plane node |

## Architecture

```
            hosts: Kubernetes pods, VMs, bare metal  (NVMe/TCP initiators)
                                  │
                                  ▼
 ┌──────────────── storage node (one per server) ────────────────┐
 │  korslab-agent (Go)  ◄──── etcd: volumes, PGs, in-sync sets   │
 │      │ JSON-RPC                                               │
 │      ▼                                                        │
 │  korslab-dataplane (C, SPDK)                                  │
 │   ├─ NVMe-oF/TCP target        exports volumes and shards     │
 │   ├─ Nexus                     replicates each volume's PGs   │
 │   │     └─ to local shard + remote shards over NVMe/TCP       │
 │   └─ Pool                      journal, extent tables, B+ tree│
 │         └─ NVMe / SSD / HDD disks                             │
 └───────────────────────────────────────────────────────────────┘
```

- A **volume** is split into 256 MiB segments, spread over **placement groups (PGs)**.
- Each PG has an **in-sync set** of copies (shards) on different nodes, recorded in etcd.
- The **Nexus** of a volume runs on one node. It sends every write to all in-sync copies,
  and drops a failed copy through an etcd commit before it acknowledges.
- Every volume has a **generation**. A new owner takes over with a higher generation and
  reserves every copy with it, which locks out the old owner.

The full design, including on-disk formats, algorithms and failure handling, is in the
[architecture specification](docs/Low-Level%20Architecture_%20Nuvex%20Distributed%20Storage%20System%20v4.3.pdf).

## Getting started

### Requirements

- Linux x86-64 (Ubuntu 24.04 or WSL2 tested), a CPU with AVX2
- Go 1.26 or newer
- Hugepages for production use (tests also run without them)

### Build

```sh
git clone --recurse-submodules https://github.com/abdulmanafc2001/Korslab.git
cd Korslab
scripts/setup-dev.sh     # local tools (meson, ninja, etcd) in .tools/, checks system packages
make fio spdk            # build fio and SPDK once (about 10-15 minutes)
make                     # build the data plane (C) and the control plane (Go)
```

`make spdk` builds for x86-64-v3 (AVX2) by default; `SPDK_ARCH=native` builds for this CPU only.

### Run the tests

```sh
make smoke               # SPDK smoke test (no hugepages needed)
make test                # unit tests, crash-simulator tests, Go tests (with a real etcd)
make e2e                 # one node: volumes, snapshots, clones, grow, recovery over NVMe/TCP
make e2e-repl            # three data planes: a 3-copy volume under kill -9, freezes, restarts
make e2e-cluster         # etcd + three nodes: placement, ejection, fencing, failover
make e2e-disks           # disk discovery, hot add, drain and remove (image files only)
make e2e-jepsen          # etcd + three nodes: concurrent workload under kills, freezes and failover
make e2e-csi             # etcd + three data planes: CSI create, publish, snapshot, restore, expand, delete
make bench               # benchmark profiles, results in build/bench/*.json
```

Kubernetes manifests and a Dockerfile for the CSI controller and node plugin live in
`deploy/kubernetes` (see `deploy/kubernetes/README.md`); `VolumeSnapshotClass` supports
opt-in application-consistent snapshots via `parameters.fsfreeze: "true"`.

### Try the control plane

```sh
scripts/demo-cluster.sh start                       # local etcd + 6 agents in 3 racks
export NVX_ETCD=127.0.0.1:23790
build/korsctl node list                             # cluster membership and liveness
build/korsctl placement show --size 1TiB            # where the copies of a volume would go
scripts/demo-cluster.sh kill node-c                 # simulate a crash; node-c turns down
scripts/demo-cluster.sh stop
```

The demo runs agents only. For a full cluster with data planes, replicated volumes over
NVMe/TCP and failover (`korsctl rvol create`, `korsctl rvol move`), see `make e2e-cluster`
(`scripts/test-cluster.sh`), which starts three complete nodes on one machine.

Every command and RPC is described in the [user guide](docs/user-guide.md).

## Components

| Binary | Role |
|---|---|
| `korslab-dataplane` | Storage daemon on every node: pool, volumes, Nexus, NVMe-oF/TCP target, JSON-RPC |
| `korslab-agent` | Node agent: registers the node, discovers disks, reconciles volumes from etcd, commits in-sync changes |
| `korsctl` | Command-line tool for volumes, replicated volumes, pools, disks, nodes and placement |
| `korslab-disk` | Offline tool: format disks, create and inspect pools |

## Repository layout

| Path | Contents |
|---|---|
| [`dataplane/`](dataplane) | C11 + SPDK data plane: pool, journal, extent tables, B+ tree, Nexus, remote copies, reservations |
| [`controlplane/`](controlplane) | Go control plane: agent, `korsctl`, etcd schema, placement, disk discovery |
| [`tests/`](tests) | Unit tests, crash simulator, smoke test, benchmark profiles |
| [`scripts/`](scripts) | Developer setup, end-to-end tests, demo cluster, benchmarks |
| [`docs/`](docs) | Roadmap, user guide, design plans, architecture specification |
| [`ci/`](ci) | CI entry points |
| `third_party/` | SPDK v26.01 LTS and fio 3.43 (git submodules) |

## Roadmap

| Phase | Scope | State |
|---|---|---|
| 0 | Foundations: tooling, crash simulator, test harness | ✅ Done |
| 1 | Single-node block storage: journal, volumes, tiers, snapshots and clones, online grow, TRIM | ✅ Done |
| 2 | Replicated block storage and CSI: replication, etcd control plane, disk lifecycle, fencing, failover, CSI, QoS, encryption and end-to-end CRC with read repair | ✅ Done |
| 3 | Distribution: striping, rebalancing, RWX (NFS), RDMA, TLS, iSCSI, async replication, automatic host reconnect (ANA standby) | In progress |
| 4 | Tiering, erasure coding, HDD garbage collection, compression | Planned |
| 5 | Direct client (vhost/ublk), live migration | Planned |

Release contents and step-by-step progress: [docs/ROADMAP.md](docs/ROADMAP.md).

## Contributing

Contributions are welcome. Before you open a pull request:

- Run `make test`, plus the `make e2e*` target for the area you changed.
- Follow the I/O hot-path rules (specification, section 2):
  - no mutexes, blocking system calls or `malloc()` on the I/O path; use SPDK mempools and
    message passing;
  - every on-disk structure carries a magic number, a version and a CRC32C;
  - every recovery path has a crash-simulator test.
- Keep C code warning-free (`-Werror`) and Go code `gofmt`-clean.

Please report bugs and propose features through
[GitHub issues](https://github.com/abdulmanafc2001/Korslab/issues).
