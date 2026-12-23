# Korslab roadmap

Where the project stands, what each release will contain, and what is left.
The phases and their scope come from the design specification
(`docs/Low-Level Architecture_ Korslab Distributed Storage System v4.3.pdf`, section "Phases").
Phase 2 is planned step by step in [phase2-plan.md](phase2-plan.md).

Last updated: 2026-12-22 (Phase 1 complete; Phase 2 M1-M11 complete).

Legend: ✅ done · 🟡 in progress · ⬜ not started

## 1. Progress at a glance

| Phase | Scope | Spec estimate | State | Progress |
|---|---|---|---|---|
| 0 | Foundations: build, crash simulator, test harness, benchmarks | 1–1.5 months | ✅ | 100% |
| 1 | Single-node block storage | 6–8 months | ✅ | 100% |
| 2 | Replicated block storage and CSI | 6–8 months | ✅ | 100% |
| 3 | Distribution, RWX (NFS), RDMA, async replication | 7–10 months | ⬜ | 0% |
| 4 | Tiering, erasure coding, HDD GC, compression, native RWX | 13–18+ months | ⬜ | 0% |
| 5 | Direct client and ANA (can run in parallel with Phase 4) | 5–8 months | ⬜ | 0% |

Weighted by the spec's estimates (midpoints, about 46 months of work in total):

- **Whole project: about 33% done** (about 15 of 46 months of work).
- **First product release v1.0 (Phases 0–2): 100% done.**

These are estimates of work, not dates.

## 2. Releases

| Release | Contents | State |
|---|---|---|
| **v0.1** single node | Phases 0 and 1: pool, journal, thin and thick volumes, snapshots, clones, restore, online grow, multiple disks and tiers, NVMe/TCP export, TRIM, background flattening, degraded open | ✅ done |
| **v0.5** replication preview | v0.1 plus 3-way replication across nodes, persistent bitmaps, etcd control plane, disk lifecycle (add, drain, remove) | ✅ done |
| **v1.0** production replicated block | Phase 2 complete: fencing and Nexus failover, node-failure rebuild, CSI driver (RWO), quotas and QoS, encryption (AES-256-XTS), end-to-end CRC with read repair, 3-node correctness tests | ✅ done |
| **v2.0** distributed | Phase 3: striped volumes over many placement groups, parallel rebuild, rebalancer, distributed snapshots, HA NFS (RWX), NVMe-oF/RDMA, TLS, iSCSI, async replication, Prometheus metrics, automatic host reconnect (ANA standby Nexus) | ⬜ |
| **v2.5** direct client | Phase 5: libnexus, vhost-user-blk and ublk, live migration, OpenStack / Proxmox integration | ⬜ |
| **v3.0** efficiency | Phase 4: automatic tiering, log-backed extents and HDD GC, erasure coding (4+2, 8+3), compression, copysets, optional native clustered file system | ⬜ |

## 3. Phase by phase

### Phase 0: Foundations ✅

| Step | What | State |
|---|---|---|
| 0.1 | Repository, SPDK pinned, smoke test | ✅ |
| 0.2 | Crash simulator (drops unflushed writes at random points) and acknowledged-write checker | ✅ |
| 0.3 | Crash-simulator SPDK bdev, stress test, node daemon | ✅ |
| 0.4 | Go control-plane skeleton, placement, benchmark kit | ✅ |

### Phase 1: Single-node block storage ✅

| Step | What | State |
|---|---|---|
| 1.1 | On-disk format v1: superblocks, layout, slab allocator | ✅ |
| 1.2 | Intent journal with crash recovery, extent table (ETT), B+ tree volume map, thin volumes | ✅ |
| 1.3 | Thin volumes over NVMe/TCP, group commit, end-to-end crash test | ✅ |
| 1.4 | Multi-disk pool: NVMe / SSD / HDD members, tier placement | ✅ |
| 1.5 | Grain-level copy-on-write snapshots and clones; restore from a snapshot | ✅ |
| 1.6 | Per-volume Nexus in the I/O path; CLI commands for pool, volume and Nexus | ✅ |
| 1.7 | Thick provisioning, online volume grow | ✅ |
| 1.8 | Tier 0 metadata mirrored on a second disk | ✅ |
| 1.9 | Write path speed-ups: worker off the reactor cores, deferred first-write flush | ✅ |
| 1.10 | TRIM / UNMAP (spec 4.5): space freed by the host goes back to the pool, recorded in the journal | ✅ |
| 1.11 | Background flattener (spec 4.2): copy a clone's borrowed data in while idle, on the bdev worker thread | ✅ |
| 1.12 | Degraded open: a pool with a missing data disk still opens with `allow_missing` and serves volumes whose data is elsewhere; replacing a dead disk stays M4.5d | ✅ |

All twelve steps of Phase 1 are done; 1.10 to 1.12 were completed after the replicated
storage work and verified on dev-22.

### Phase 2: Replicated block storage and CSI ✅

| Step | What | State |
|---|---|---|
| M1 | Replication engine: in-sync sets, write to every copy before acknowledging, eject a failed copy | ✅ |
| M2 | Persistent write-intent and degraded bitmaps (survive crashes) | ✅ |
| M3 | Remote copies over NVMe/TCP, parallel fan-out, replicated volumes | ✅ |
| M3.5 | Concurrent Nexus on Argobots user-level threads | ✅ |
| M4 | Control plane on etcd: volume, PG and shard records, agent reconciler, `korsctl rvol` | ✅ |
| M4.5a | Disk discovery and claim policy, inventory in etcd | ✅ |
| M4.5b | Hot attach of eligible disks | ✅ |
| M4.5c | Drain and remove a disk while volumes stay online | ✅ |
| M4.5d | Dead disk: mark it failed, re-replicate its data; replace it with a new disk | ✅ |
| M5 | Fencing and Nexus failover: NVMe persistent reservations keyed by generation; `korsctl rvol move` (failover is started by hand until M6) | ✅ |
| M6 | Node-failure rebuild: mark a node down, automatic Nexus failover, HRW replacement, copy and catch up, per-node rebuild limits and QoS cap | ✅ |
| M7 | 3-node end-to-end and Jepsen-style tests: no acknowledged write lost, no stale read | ✅ |
| M8 | CSI driver (RWO): create, delete, attach, snapshot, expand from Kubernetes | ✅ |
| M9 | Quotas and QoS leases (IOPS and bandwidth limits per volume) | ✅ |
| M10 | Encryption at rest: AES-256-XTS in the Nexus | ✅ |
| M11 | End-to-end CRC with read repair from a peer copy | ✅ |

All Phase 2 milestones (M1–M11) are complete; see [phase2-plan.md](phase2-plan.md).

### Phase 3: Distribution, RWX (NFS), RDMA and async ⬜

Detailed in [phase3-plan.md](phase3-plan.md); 3.1, 3.2, 3.2a, 3.3, 3.4, 3.5, 3.7 and 3.10 are done.

| Step | What | Status |
|---|---|---|
| 3.1 | Striped volumes over many placement groups (Jump Hash) | ✅ |
| 3.2 | Parallel rebuild across nodes | ✅ |
| 3.2a | Node resource footprint: measured; about 250 MiB of hugepages per node under load, 1 GiB recommended | ✅ |
| 3.2b | Real 3-node benchmark through CSI on NVMe, SSD or HDD (fio on PVCs, vs bare disk and Mayastor) | ⬜ |
| 3.3 | Make-before-break rebalancer (node add, drain, weight; redundancy never below R) | ✅ |
| 3.3a | PG split of grown striped volumes | ⬜ |
| 3.4 | Distributed (crash-consistent) snapshots across placement groups; degraded snapshots and cleanup | ✅ |
| 3.5 | HA NFS-Ganesha gateway over block (RWX) | ✅ |
| 3.6 | NVMe-oF over RDMA | ⬜ |
| 3.7 | TLS 1.3 PSK on NVMe/TCP | ✅ |
| 3.8 | iSCSI target | ⬜ |
| 3.9 | Async WAL replication to a second site | ⬜ |
| 3.10 | Prometheus telemetry | ✅ |
| 3.11 | Automatic host reconnect after a failover: standby Nexus with ANA multipath (moved from 5.6) | ⬜ |

### Phase 4: Tiering, erasure coding, HDD GC, compression, native RWX ⬜

| Step | What |
|---|---|
| 4.1 | Extent migration protocol and tiering poller (hot data up, cold data down) |
| 4.2 | Log-backed extents and garbage collection for HDD |
| 4.3 | WDRR I/O scheduling profiles |
| 4.4 | Erasure coding (4+2, 8+3) |
| 4.5 | Optional copysets (fewer copy combinations, lower loss chance) |
| 4.6 | Optional native clustered file system (MDS and DLM) |
| 4.7 | Compression, chosen per volume (needs 4.2) |

**4.7 Compression, outline** (not designed in detail yet):

- **Where:** in the Nexus, before encryption (encrypted data does not shrink). The copies then
  receive and store less, and replica traffic falls too.
- **Needs 4.2 first:** space is allocated in fixed 64 KiB grains today, so a grain that shrinks
  to 30 KiB would free nothing. Log-backed extents can pack pieces of different sizes.
- **How:** 64 KiB grains, LZ4 by default (zstd as an option for cold data). A grain that does
  not shrink enough is stored as it is.
- **Main open question:** a small overwrite of a compressed grain costs a read and a rewrite
  of the whole grain. The storage nodes cannot recompress later, because they hold only
  encrypted data; so either small overwrites are stored uncompressed until the Nexus rewrites
  the grain in the background, or grains are smaller. To be settled by measurement.
- **Control:** off by default; a StorageClass parameter and `korsctl` option. Turning it on
  affects new writes only.
- **Must keep working:** CRC and read repair, snapshots and clones, rebuild, TRIM, online grow,
  and quotas (counted on the logical size).
- **Report:** compression ratio and space saved per volume in `korsctl` and Prometheus.
- **Done when:** the crash simulator and the consistency tests pass with compression on; the
  saving, CPU cost and latency are measured on compressible and incompressible data; volumes
  without compression are not slower.

**Deduplication is not planned:** its fingerprint index needs roughly 8 GB of RAM per TB at
4 KiB blocks, against about 250 MiB of hugepages per node today. Clones already share
unchanged data between volumes made from one template.

### Phase 5: Direct client and ANA ⬜

| Step | What |
|---|---|
| 5.1 | libnexus: the Nexus as a library inside the client host |
| 5.2 | vhost-user-blk and ublk front-ends |
| 5.3 | Volume lease and generation fencing for direct clients |
| 5.4 | Live-migration hand-off |
| 5.5 | OpenStack, Proxmox and CSI integration |
| 5.6 | ANA standby Nexus: moved to Phase 3 as step 3.11 |

## 4. Open items outside the phases

| Item | State |
|---|---|
| As-built low-level design document (what is implemented, how, with a comparison to Mayastor and Ceph) | ⬜ requested, not started |
| Plain (unreplicated) random-read rate of about 13,500 IOPS on dev-22: investigate | ⬜ paused |
| README status table kept in step with this file | ✅ |
