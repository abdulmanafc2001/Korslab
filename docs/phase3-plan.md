# Phase 3 plan: distribution, RWX (NFS), RDMA and async

Spec: sections 3.1 and 3.3 (segments, placement groups, Jump Hash + weighted HRW), 5.8
(parallel rebuild), 5.9 (make-before-break rebalancing), 5.10 (distributed snapshots),
5.11 (asynchronous replication), the RWX stage 1 gateway (HA NFS-Ganesha), NVMe-oF/RDMA,
TLS 1.3 PSK and telemetry.

Phase 2 already has the PG-shaped data model: a volume is cut into 256 MiB segments, Jump
Hash maps each segment to one of `pg_count` PGs, each PG has its own etcd record
(`/pgs/<uuid>/<n>`: members, in-sync set, pending replacements), and the Nexus keeps a
member set per PG (`nvx_rvol_create {pg_members}`). Each member node holds one thin shard
covering the whole logical address space, so a node that serves only some PGs simply never
writes the other PGs' segments. What Phase 2 does not do is give PGs *different* nodes:
every PG of a new volume gets the same R nodes. Phase 3 starts by changing that.

Each step ends with unit or end-to-end tests that fail when its rule is broken, is verified
on dev-22 with two full suite runs, and is committed on its own.

| # | Step | What it proves | Test |
|---|---|---|---|
| 3.1 ✅ | **Striped volumes**: every PG placed on its own R nodes by weighted HRW over a per-volume node set of at most 16 nodes; per-PG layout through create, expand, snapshot, restore and node replacement; optional `pg_count` per volume | a volume's data and load spread over many nodes; no layout change can route a read to a node without the data | Go placement/cluster tests; C Nexus grow tests; `scripts/test-stripe.sh` on 5 nodes |
| 3.2 ✅ | **Parallel rebuild**: per-node rebuild limits and QoS tuned for many concurrent PG rebuilds; rebuild progress per PG in etcd and `korsctl` | 5.8: a failed node's PGs rebuild onto many nodes at once | node-failure test with several PG targets rebuilding concurrently, throughput reported |
| 3.2a ✅ | **Node resource footprint**: measure the data plane's real hugepage and RAM use on dev-22 at idle and under load; make the largest pools named, sized settings with smaller defaults; a sizing table in the user guide; correct the spec's "at least 4 GB per node" | a storage node needs far less than the spec's 4 GB: measured about 155 MiB of hugepages at start, 180-250 MiB under load, and about 110-150 MiB of other RAM | `scripts/measure-footprint.sh` (`make footprint`) reports it per node and phase; all suites pass at the new defaults |
| 3.2b | **Real 3-node benchmark through CSI**: install Korslab with `deploy/kubernetes` on 3 real nodes with dedicated disks (NVMe, SSD or HDD) and real hugepages; provision PVCs from the StorageClass and run fio from application pods (raw block and ext4/xfs) over the kernel NVMe/TCP path; report IOPS, bandwidth and p50/p99 latency for 1 and 3 replicas, striped and not, plus rebuild speed after a node loss; same profiles on the bare disk and on Mayastor on the same hardware | spec 12.1 performance gate: real numbers a user would see, against a known baseline | `scripts/bench-k8s.sh` writes a JSON result and a table; results and hardware recorded in `docs/benchmarks.md` |
| 3.3 ✅ | **Make-before-break rebalancer**: on node add, drain and weight change, recompute HRW, add the new member as pending, rebuild, enter in-sync, then drop the displaced member; at most 5% of PGs moving cluster-wide; per-node inbound/outbound limits; `korsctl rebalance status` and `korsctl node weight` | 5.9: redundancy never drops below R while data moves | Go tests on move plans, throttles and move failures; C Nexus retire test; `scripts/test-rebalance.sh` adds, drains and reweights nodes under I/O |
| 3.3a | **PG split of grown striped volumes**: raise `pg_count` of a volume that grew by copying the segments Jump Hash moves to the new PGs first, then switching the layout | a grown volume spreads over more nodes without a window where a read reaches a node without the data | C Nexus layout-switch tests; e2e expand then split under I/O |
| 3.4 ✅ | **Distributed snapshot hardening**: per-PG snapshot layout taken from the frozen in-sync sets, partial failure gives a degraded snapshot plus cleanup on the failed nodes, owner loss is reaped, a snapshot taken while a PG is rebuilding skips the rebuilding member | 5.10: crash-consistent across all PGs | Go barrier/partial/reaper tests; `scripts/test-snapshot.sh`: writer across a PG boundary, snapshot during rebuild, a stalled member, a lost owner |
| 3.5 ✅ | **HA NFS-Ganesha gateway (RWX)**: active-passive NFSv4.1/4.2 over a replicated block volume, CSI RWX | shared file access with failover | `scripts/test-nfs.sh`: two clients, gateway failover under a locked writer |
| 3.6 | **NVMe-oF over RDMA** for Nexus front end and replica paths | low-latency transport | RDMA-capable nodes required (not dev-22 today) |
| 3.7 ✅ | **TLS 1.3 PSK on NVMe/TCP** | encrypted transport, per-host keys | `scripts/test-tls.sh`: capture, refused connections, failover, the Linux initiator through CSI |
| 3.8 | **iSCSI target** | hosts without NVMe/TCP | e2e with an iSCSI initiator |
| 3.9 | **Async WAL replication** to a second site | 5.11: DR with bounded lag | e2e two-site failover with lag checks |
| 3.10 ✅ | **Prometheus telemetry** for data plane, agents and Nexus counters; client I/O latency histograms in the Nexus; alert rules | observability | Go exposition and scrape tests; `scripts/test-metrics.sh` with a real Prometheus |
| 3.11 | **Automatic host reconnect after a failover** (was 5.6): every RWO volume is exported by its Nexus and by a standby on another node, as one NVMe subsystem with ANA states; the CSI node connects to both; failover makes the standby active | an application keeps running, with a pause and no I/O error, when the node serving its volume dies | e2e with the Linux initiator: kill the active node under a verified writer; no error, no lost write, pause measured; the same with TLS on |

## 3.1 detail: striped volumes

### Placement

- **Per-volume node set.** The Nexus tracks at most 16 distinct members per volume
  (`NVX_NEXUS_MAX_TRACKED`, member ids 1..16), so a volume is striped over at most 16
  nodes. The control plane ranks the eligible nodes (up, admin `in`, weight > 0) by
  weighted HRW score on the volume key and keeps the top 16. On clusters of 16 nodes or
  fewer, this is every eligible node.
- **PG to nodes.** Each PG is placed independently with `placement.Place(PGKey(uuid, pg), R)`
  over the volume's node set: weighted HRW with the rack rule, exactly as spec 3.3 stage 2.
  A cluster of N nodes therefore spreads the volume's PGs over up to min(N, 16) nodes, and
  each node hosts about `pg_count × R / N` PGs.
- **Member ids.** Nodes get ids 1, 2, 3... in order of first appearance over PG 0, PG 1,...
  `Volume.Members` lists every node that hosts at least one PG; `PG.Members` and
  `PG.InSync` list that PG's ids. Every member node still creates one thin shard (the
  agent and the Nexus need no new shard model).
- **Nexus node.** The member that hosts the most PGs (ties: lowest id): it serves the most
  reads locally.
- **Replacement (M6).** Unchanged rule (next HRW node for the PG, excluding its members),
  with two fixes: a new member takes the lowest free id instead of `max + 1`, and when a
  volume already has 16 members the candidates are limited to its existing member nodes.
  Before, a volume that once reached id 16 could never replace a failed member again.

### PG count

- Default: the spec rule, one PG per 64 GiB of size, 1 to 256.
- **`pg_count` option** at create time (`korsctl rvol create --pg-count`: any value from
  the default up to 256; CSI StorageClass parameter `pg_count`: a minimum, raised to the
  default for large volumes). More PGs stripe a small volume over more nodes; it should be
  set for the volume's expected size, see expansion below.
- The data plane gets the count explicitly: `nvx_rvol_create {pg_count}` and
  `nvx_rvol_grow {pg_count}`, so a restart after a grow never derives a different count
  from the new size.

### Expansion

Raising `pg_count` makes Jump Hash move about 1/n of the existing segments into the new
PGs. Phase 2 grew safely only because every PG had the same nodes: `nvx_nexus_grow` gives
new PGs PG 0's member set. With per-PG members (striping, and already after an M6
replacement) a moved segment would be read from nodes that never stored it.

- **Rule:** an expansion adds PGs only when every PG has the same member set and no pending
  member. Otherwise the volume keeps its `pg_count` and only grows in size: the new
  segments spread over the existing PGs through Jump Hash, and no existing segment moves.
- The control plane decides (`ExpandVolume`, under the volume revision CAS that member
  replacement also bumps) and passes the count to `nvx_rvol_grow`. The Nexus enforces the
  same rule: adding PGs with differing member sets returns `-EINVAL`.
- Raising `pg_count` of a striped volume needs the moved segments copied first; that is a
  rebalancer job (3.3).

### Snapshots and restore

- A snapshot records the in-sync set of every PG at barrier time (`Snapshot.PGs`), besides
  the member table. A node's shard snapshot is only trusted for the PGs in which it was
  in sync.
- Restore creates the new volume with the snapshot's `pg_count` and per-PG sets: each PG's
  members and in-sync set are the snapshot's in-sync set for that PG, and each member node
  clones its local shard snapshot as before.
- The segment -> PG hash is keyed by a layout key, not the volume uuid: a new volume's
  layout key is its uuid, and a restored volume inherits its source's (`layout_uuid` in
  the volume and snapshot records and in `nvx_rvol_create`). Otherwise a segment of the
  restored volume could map to a PG whose members never held its data.
- Snapshots taken before 3.1 (no per-PG record) keep the old behavior: every member in
  every PG.

### Observability

- `korsctl rvol info` lists each PG's members and in-sync set, and for each member the
  number of PGs it hosts and is in sync for.

### Verification

- Go `placement` tests: with 8 nodes, R = 3 and 16 PGs, every PG has 3 distinct nodes,
  respects the rack rule, the volume uses more than 3 nodes, results are deterministic,
  and with 20 nodes the volume uses at most 16.
- Go `cluster` tests: create stores per-PG sets and picks the Nexus node; `pg_count`
  validation; expansion keeps `pg_count` for striped volumes and raises it for uniform
  ones; snapshot records per-PG in-sync sets; restore rebuilds per-PG sets (and old
  snapshots still restore); replacement reuses the lowest free id and respects the
  16-member cap.
- C `test_nexus`: grow with an explicit `pg_count` keeps the count; growing the PG count
  with differing member sets is refused; striped per-PG member sets fan out writes only to
  their own members and read back correctly after a grow.
- `scripts/test-stripe.sh` (`make e2e-stripe`): etcd, five data planes and agents; a
  replicated volume with R = 2 and `pg_count` 8 spreads over all five nodes; data written
  through the Nexus reads back; online expansion keeps 8 PGs and the new range works;
  kill a member node: its PGs fail over, after the grace period each affected PG is
  rebuilt onto its own replacement node, and data stays intact; snapshot and restore of
  the striped volume read back the same data.

### Fixes found while building 3.1

- `rvol` sized its per-PG commit array by the creation-time PG count; a grow that added
  PGs wrote past it. It is now sized for the maximum PG count.
- `rvol add_member` refused an id that was already connected (EEXIST), so a member
  joining a second PG could not be added. The first fix connected a second NVMe controller
  to the same target and then detached it, which tore down the controller SPDK shares per
  target and ejected the member from its other PGs. It now reuses the existing connection
  before connecting anything.
- Adding PGs to a volume whose PGs have different member sets would route the new PGs'
  data to nodes that never held it. Grow now refuses to add PGs unless every PG has the
  same members, and the control plane keeps `pg_count` for striped volumes.
- A member already hosting other PGs can join a PG holding old data from an earlier
  membership. The fresh-member rebuild skipped zero grains, which would leave that old
  data visible; for such members it now reads the grain first and writes zeros where the
  member's copy is not zero (`rebuild_zero_checks`).
- Snapshots recorded one member table for all PGs, so a restore could trust a shard for a
  PG in which it was not in sync. Snapshots now record each PG's in-sync set.
- A replaced member's shard record stayed in etcd after the member was retired. Its node
  was down and never removed it, so deleting the volume waited forever (older than 3.1;
  no earlier test deleted a volume after a node failure). Retiring a member now deletes
  its shard record, and a volume delete drops records of nodes that are no longer members.
- A restored volume hashed segments with its own new uuid, so some segments landed in a
  PG whose members held none of their data and read back as zeros (run 3 of the 5-node
  test; run 2 passed only because that layout happened to line up). Restored volumes now
  keep the source's layout key.
- Node replacement could pick a new member id above 16, which the Nexus cannot track.
  It now reuses the lowest free id, or only existing members when all 16 are used.

## 3.2 detail: parallel rebuild

Spec 5.8: when a node fails, each of its PGs is rebuilt onto its own replacement node, so
the survivors share the work. Example: 20 nodes, a 20 TB node fails, each survivor takes
about 1.05 TB at a throttled 500 MB/s, which takes about 35 minutes.

### Where it stands after 3.1

- Placement already spreads replacements: each PG's replacement is its next HRW node,
  with cluster-wide limits of 4 inbound and 4 outbound PG rebuilds per node.
- The data plane does not run them in parallel. One rebuild worker per data plane walks
  every rebuilding (PG, member) in turn and copies 1 MiB at a time, one copy after the
  other. Each step takes the volume's exclusive lock, so client writes to the whole
  volume pause during every copy, and two rebuild steps never overlap.
- `--rebuild-qos-mbps` (default 500) caps the whole data plane process, not each
  receiving node, so N targets share one 500 MB/s budget.
- Progress is visible only as `rebuild_grains` in `korsctl rvol info` on the Nexus node.

### Data plane

- **Range-locked copy.** A rebuild step copies each grain under a write lock on that
  grain's range only (the M11 read-repair pattern): a client write to the same range runs
  wholly before or after the copy, so the copy can never overwrite newer data, and writes
  to the rest of the volume keep running. The step also counts as a write in flight, so a
  membership change (add, remove, grow) waits for it to finish. The volume's exclusive
  lock is kept only for the rare parts: expanding a whole-member rebuild's bitmap, and
  the completion (copy the metadata to the member, flush, commit it into `in_sync`).
- After the copied grains are flushed, their degraded bits are cleared only if the member
  is still rebuilding; if it failed meanwhile, the bits stay and nothing is lost.
- **Parallel workers.** Up to `rebuild_parallel` rebuild tasks run at once per data plane
  (default 8, agent flag `--rebuild-parallel`), one Argobots ULT per (volume, PG, member).
  While one task waits for the network, the others copy.
- **QoS cap per target node.** `rebuild_qos_mbps` becomes one token bucket per target
  node (keyed by the member's NVMe/TCP address, or local), shared by every task writing
  to that node from this data plane. Rebuilds into 5 different nodes get 5 x 500 MB/s.
- **Progress.** `nvx_rvol_info` reports, for each rebuilding member of each PG, the
  grains left, the grains at start, the bytes copied and the current rate.

### Control plane

- The Nexus node's agent publishes rebuild progress to etcd every few seconds:
  `/korslab/v1/rebuilds/<volume>/<pg>/<member>` with target node, bytes total and left,
  rate and start time, under the agent's liveness lease so a dead Nexus leaves no stale
  record. The record is removed when the member is in sync or the volume is deleted.
- `korsctl rvol info` shows rebuild progress per PG (percent, MB/s, time left).
- New `korsctl rebuild list`: every rebuild in the cluster with volume, PG, member,
  target node, progress, rate and time left, plus the total rate and the number of
  rebuilds per target node.
- The per-node limits (4 inbound, 4 outbound) stay as the spec's defaults.

### Known limit

- Rebuild data flows source member -> Nexus node -> target member, so one volume's
  rebuild is bounded by its Nexus node's network. Different volumes have different Nexus
  nodes, so a node failure still spreads. Direct member-to-member copy is future work.

### Verification

- C `test_nexus`: two PGs rebuild at once in separate ULTs and both progress before
  either finishes; a client write to a grain while that grain is being copied is never
  lost (the target ends with the new data); a member that fails mid-step keeps its
  degraded bits; client writes to other ranges complete while a rebuild copy is held up.
- Go tests: progress records are written and removed; `korsctl` formatting; limits hold
  with many PGs of striped volumes.
- `scripts/test-rebuild.sh` (`make e2e-rebuild`): six nodes; a striped volume with R = 2
  and 32 PGs, filled with data, at most 2 rebuilds into one node; kill a member node; after the grace period its PGs
  rebuild onto at least three different nodes, at least two at the same time (seen in
  the progress records); data reads back intact; the total rebuild rate is reported, and
  compared with `--rebuild-parallel 1` on the same layout.

### Fixes found while building 3.2

- The first dev-22 run was killed for running out of memory in the C unit tests: the new
  rebuild step allocated its grain list for `max_grains` entries, and callers pass
  `UINT32_MAX` for "all", which is 32 GiB. The copy now works in passes of at most 1,024
  grains (`rebuild_batch`).
- The two new C tests assumed Argobots was still running, but the concurrent crash model
  finalizes it when it ends; each test now starts and stops it itself.

- The first version of the checks was weaker than this plan: the e2e test used five
  nodes and accepted two target nodes, and no Go test drove the limits with many PGs.
  Closing that gap (`TestRebuildLimitsManyStripedPGs`: 8 nodes, 3 striped volumes of
  16 PGs, limits 1 in / 2 out; the e2e test on six nodes, ≥3 targets) found a bug older
  than 3.2: `rv_create_run` sized its member list for one PG's members (5) but filled
  it with every member of the volume (up to 16), so creating a striped volume over six
  or more nodes overwrote the stack and crashed the Nexus node. It is now sized
  `RV_MAX_MEMBERS` and checked.

Two full dev-22 runs passed after the first fixes, and two more after closing the gaps.
In the six-node `make e2e-rebuild` (last two runs) one rebuild at a time gave 5.0 and
4.9 MB/s; up to eight at once, onto five nodes, gave 13.4 and 16.2 MB/s (cap 8 MB/s per
target node): the gain is bounded by the Nexus node's path, as noted under Known limit.

## 3.2a detail: node resource footprint

The spec (12.2) budgets about 12 MB of hugepages per TB for the extent table plus "at
least 4 GB per node" of I/O buffer pools. That 4 GB is not measured: every test already
runs each data plane in 1 GiB (`-s 1024 --no-huge`), and SPDK's default buffer pools are a
few hundred MB. A 20 TB node needs about 240 MB for the extent table.

- Measure: hugepage and RSS use of `korslab-dataplane` on dev-22, idle and under fio
  load (many volumes, rebuild running), with real hugepages (`NVX_HUGE=1`).
- Settings: buffer pool sizes (SPDK iobuf, NVMe-oF transport shared buffers, journal and
  metadata buffers) as named data plane options with documented defaults; target
  about 2 GiB of hugepages per node, 1 GiB for small nodes.
- Kubernetes: CPU, memory and `hugepages-2Mi` requests and limits in
  `deploy/kubernetes/node.yaml` (today it sets none).
- Docs: replace the spec's 4 GB line and add a sizing table to the user guide
  (hugepages = base + about 12 MB per TB).
- Check: all suites pass with real hugepages at the new defaults; throughput with the
  smaller pools reported next to the old numbers.

### Results

`scripts/measure-footprint.sh` (`make footprint`): three data planes, NVOL replicated
volumes of 3 copies, memory read from DPDK's heap statistics and `/proc/<pid>/smaps` at
start, after creating the volumes, under 4 KiB random write, 128 KiB sequential write,
4 KiB random read, and during a rebuild under load. Peak per node on dev-22:

| Pools | Volumes | Hugepages (heap in use): Nexus node / copy nodes | RAM outside the heap | 4 KiB write / read IOPS |
|---|---|---|---|---|
| SPDK defaults | 8 | 411 / 398 MiB | 118 / 105 MiB | 7,243 / 22,923 |
| Korslab defaults | 8 | 179 / 166 MiB (runs in `-s 256`) | 111 / 96 MiB | 6,679 / 24,846 |
| SPDK defaults | 32 | 487 / 435 MiB | 146 / 117 MiB | 4,288 / 5,725 |
| Korslab defaults | 32 | 254 / 202 MiB | 145 / 117 MiB | 4,544 / 6,498 |

- Almost all hugepage memory is fixed pools made at start: SPDK's bdev I/O pool (100 MiB),
  iobuf data buffers (about 200 MiB) and the thread message pool (48 MiB). Korslab's own
  metadata (extent table, maps, Nexus state) is ordinary `malloc` memory, not hugepages.
  Each volume adds about 3 MiB of hugepages on its Nexus node and 1.5 MiB per shard.
- New defaults in `korslab-dataplane`, each an option: `--io-pool` 16383 (SPDK 65535),
  `--small-bufs` 4096 (8192), `--large-bufs` 512 (1024), `--msg-mempool-size` 65535
  (262143). The I/O pool only serves client I/O to the node's volumes (member I/O uses
  NVMe queue pairs directly), and an empty pool makes SPDK queue and retry the request.
- The spec's "at least 4 GB per node" was about 20 times too high. Recommended now:
  1 GiB of hugepages per node, 512 MiB on small nodes; sizing table in the user guide.
  The spec PDF (v4.3) is left as issued; the correction goes into its next revision.
- Measured with `--no-huge` (the standing rule for the shared dev-22 pod): DPDK uses the
  same heap allocator either way, so the heap figures are what hugepages must hold. A
  run with real hugepages is part of 3.2b.
- Kubernetes: the manifests install only the CSI driver; there is no storage-node pod
  (data plane plus agent) to carry CPU, memory and `hugepages-2Mi` requests yet. That pod
  and its image move to 3.2b, which must install Korslab as a user would, with requests
  from the sizing table.
- The measuring script first overloaded the single-core test nodes with 32 volumes at
  QD128 each (4,096 I/Os in flight): a member timed out and was rebuilt, with either pool
  size. The host queue depth is now 1024 / NVOL per volume, the same total load.

## 3.2b detail: real 3-node benchmark through CSI

All numbers so far come from RAM disks inside one test pod (`--no-huge`, all nodes on
one machine). They prove correctness, not speed. Spec 12.1 asks for fio 4 KB random
read/write QD1 latency and QD128 IOPS against a Mayastor baseline on identical hardware.

- First: a storage-node DaemonSet and image (data plane plus agent, hugepages mounted,
  CPU/memory/`hugepages-2Mi` requests from the 3.2a sizing table); today the manifests
  install only the CSI driver.
- Hardware: 3 real nodes, each with at least one dedicated disk that Korslab may wipe
  (NVMe, SATA/SAS SSD or HDD: every tier works; the disk type is recorded with the
  results), 2 GiB of hugepages and a 10/25 GbE link between them. Not dev-22's existing
  disks: those are never touched, so the nodes and disks must be set aside first.
- Known limit to measure first: pool disks are still opened as kernel block devices
  and read/written with blocking `pread`/`pwrite` (no `O_DIRECT`) on one worker thread
  per pool (`dataplane/src/format/blkdev.c`, `bdev_nvxvol.c` header). Expect QD128 IOPS
  to be capped by that thread and reads to be helped by the page cache; the benchmark
  reports this baseline, and moving to asynchronous direct I/O (io_uring or SPDK
  `bdev_nvme`) becomes its own step.
- Install: `deploy/kubernetes` as a user would (controller, node DaemonSet, CSI driver,
  StorageClass), with the 3.2a resource requests.
- Workload: fio in pods on PVCs from `korslab-replicated`, through the CSI node plugin
  and the kernel NVMe/TCP initiator. Raw block and a filesystem (ext4, xfs).
- Profiles: the six from `scripts/bench.sh` (4k random read/write at QD1 and QD128,
  128k sequential read/write at QD32), 60 s each after a ramp, 3 runs, median reported.
- Variants: replicas 1 and 3; one PG and `pg_count` 8; 1, 4 and 16 volumes at once;
  application pod on a storage node and on a non-storage node.
- Rebuild: fill a 3-replica volume, take one node down, time the rebuild with fio
  running, and report the I/O dip.
- Baselines: the bare NVMe disk (fio on the device) and Mayastor on the same 3 nodes
  and disks with the same profiles.
- Output: `scripts/bench-k8s.sh` writes JSON next to `scripts/bench.sh` results;
  `docs/benchmarks.md` records hardware, versions and the result table.
- Check: the script runs end to end twice with results within 10%; findings
  that need code changes become their own steps.

## 3.3 detail: make-before-break rebalancer

### How a move works

- Every agent runs the rebalancer after the failure reconciler, with CAS on the volume
  and PG records, so any agent may start a move and two agents never start the same one
  (`--no-rebalance` turns it off on a node).
- Target layout: `PlaceVolume` over the nodes that are up, admin `in` and have weight
  above zero, keyed by the volume's segment layout, so a restored volume keeps the
  layout of the snapshot it was cloned from.
- Per PG (`planPG`): members on drained or zero-weight nodes go first; a PG with fewer
  than R members is repaired; a member HRW no longer wants is moved to the node it now
  wants; extra members beyond R are trimmed.
- A move adds the target node as a pending member with `move: true` and `replaces` set
  to the displaced member. The Nexus adds it as a rebuilding member; once the target is
  in sync, the failure reconciler's finalize step drops the displaced member, and the
  Nexus retires it with `nvx_rvol_retire_member`, which refuses to drop an in-sync
  member when that would leave fewer than R in sync (`-EBUSY`, retried next pass).
- A move is cancelled when its target goes down, is drained or loses its weight. When
  the displaced member's node fails instead, the move simply continues as the
  replacement.

### Throttles and waits

- At most 5% of all PGs moving cluster-wide (`--rebalance-max-moving`, at least one),
  per-node inbound and outbound limits, one move per volume per pass, drain and repair
  before weight moves.
- A volume waits while it is not ready, being expanded, being snapshotted, or its
  Nexus node is down. A PG waits while it has a pending member, its in-sync set differs
  from its members, a member node is down, or it already has 5 members.

### Drain, weight and status

- `korsctl node drain` moves every PG off the node. When the node holds no PG of a
  volume any more and the volume is not attached, the Nexus moves to the busiest member;
  an attached volume is listed under "Nexus on drained nodes" for a manual
  `korsctl rvol move`.
- `korsctl node weight <id> <TB|reset>` overrides the disk-derived weight; 0 empties the
  node. The override survives agent restarts and re-registration.
- `korsctl rebalance status` shows moving PGs, the cap, and planned moves with reasons
  (drain, weight, repair, trim, move) and why a move is blocked.

### Known limits

- A displaced member's thin shard keeps the stale data of the PGs that moved away until
  the node leaves the volume entirely (the Nexus can unmap only for single-member PGs).
  It is never read: the PG no longer lists that member.
- PG split of grown striped volumes moved to 3.3a.

### Verification

- Go: node add (4 to 6 nodes, 3 volumes of 32 PGs, R=2, new nodes get their share),
  drain with Nexus move, weight up, weight 0 and reset, move failures on both sides,
  waits during snapshot and out-of-sync PGs, `planPG` table, cap math; every simulated
  pass checks that no PG has fewer than R members in sync.
- C: `test_repl_move_member` adds a member, rebuilds it and retires the old one, and
  retire refuses to go below `keep`.
- `scripts/test-rebalance.sh`: four nodes, a 16-PG volume with R=2; a fifth node joins,
  a drain of the Nexus node, a weight change and its reset, all while a monitor checks
  that every PG keeps 2 in-sync copies and no more than the cap moves; data written
  during the moves is read back; snapshot and restore afterwards.
- `scripts/test-node-failure.sh` step 6 now expects the rebalancer to move the PGs back
  to the returning node.

### Fixes found while building 3.3

- Stale data under zeros (data safety): a node that left a volume and later rejoined
  it under a new member id kept its old shard, and the rebuild skips zero grains, so
  regions that are zero in the volume could read back the old data. The agent now drops
  a local shard whose etcd shard record is missing or carries another member id, and
  creates a fresh one.
- Restored volumes: a new member of a restored volume was cloned from the snapshot
  again; it now clones only before the volume is initialized and is rebuilt after.
- A node that is down for good no longer blocks every move (placement uses only up
  nodes).
- Cluster-wide limit raced (found by `test-rebalance.sh`: 4 PGs moving with a limit of
  2): every agent counted the moving PGs, saw none, and started a move, each under a CAS
  on only its own volume and PG. A move now also compares and rewrites one cluster-wide
  token (`/rebalance/token`) read before the count, and the volume must still be at the
  revision the pass planned from; a racing agent's move fails and is retried next pass
  (`TestRebalanceConcurrentAgents`).
- Rebuild inbound limit (a 3.2 bug, seen as a flaky `TestRebuildLimitsManyStripedPGs`): a
  replacement onto a node that was not yet a member of the volume got a new member id
  that the reconciler's copy of the volume did not know, so its inbound slot was not
  counted and the next PG of the same pass could pick that node again beyond the limit.
  The slot is now counted against the target node (`TestRebuildLimitNewMemberNode`).

## 3.4 detail: distributed snapshot hardening

- Layout from the barrier: after freezing the volume, the owner reads the Nexus's
  in-sync set of every PG and stores that as the snapshot's layout
  (`BeginSnapshotPhase`), instead of the PG records, which can lag. A member still
  rebuilding is therefore never part of a snapshot.
- Partial failure: the owner waits for every member until done, failed, its node down,
  or the 45 s timeout. If every PG still has at least one copy, the snapshot is ready
  and marked degraded; the members that failed go to a cleanup list and delete their
  local piece when they can. If some PG has no copy, the snapshot fails.
- Restore keeps the snapshot's replica count, so a degraded snapshot restores with R
  copies again (the missing ones are rebuilt by the repair path of 3.3).
- Owner loss: any agent fails a snapshot still creating after `--snapshot-reap-after`
  (2 min) and cleans up its pieces; the name can be reused. Removed nodes count as
  cleaned up.
- `korsctl rvol snapshots` shows degraded snapshots and their pending cleanup nodes.
- Fix found by `test-snapshot.sh`: `korsctl rvol snapshot --wait` ran under the CLI's
  10 s deadline, so a snapshot that waits out a stalled member (up to 45 s) made the
  command fail although the snapshot finished; the wait now has its own deadline.

### Verification

- Go: barrier layout validation, a degraded result with cleanup, restore with 2 copies,
  the all-copies-failed case, the reaper and removed nodes.
- `scripts/test-snapshot.sh` on five nodes: an ordered writer crossing a PG boundary,
  snapshot, then the restored data must be a prefix of the writes (crash consistency
  across PGs); a snapshot while one member is rebuilding excludes it; a stalled member
  data plane gives a degraded snapshot, cleanup and a fully repaired restore; a stalled
  owner agent leads to a reaped snapshot and a reused name.

## 3.5 detail: shared (RWX) volumes over NFS

A shared volume is an ordinary replicated volume whose Nexus node also serves it:

```
shards <- Nexus -> /dev/nbdN -> ext4 or xfs -> NFS-Ganesha -> Service -> clients (NFSv4.1)
```

- **The gateway follows the Nexus.** There is no second election: the agent of the Nexus
  node starts the block device (SPDK NBD, no network hop), makes the file system once,
  mounts it and runs one NFS-Ganesha per volume on a port reserved for the volume in the
  whole cluster (20490-29999). Failover, planned moves and fencing are those of the Nexus:
  an old gateway that lives on cannot write, its reservations are gone.
- **Never formatted twice.** The volume record remembers that the file system exists. Before
  the only `mkfs`, `blkid -p` must find nothing at all on the device; any other signature
  stops the gateway with an error.
- **Client state moves with the data.** Ganesha's recovery records are on the volume, so
  the next gateway knows the clients and lets them reclaim opens and locks in its grace
  period (`--nfs-grace`, 30 s).
- **A fixed address in Kubernetes.** Each shared volume has a Service without a selector;
  the CSI controller keeps its EndpointSlice on the gateway published in etcd (written in a
  transaction that checks the Nexus node and generation, so a stale gateway cannot publish).
  Clients use hard mounts: they wait during a failover and go on.
- **Planned moves wait for the old gateway.** The new Nexus node starts only after the old
  node's agent has stopped NFS-Ganesha, unmounted and removed its record (at most 40 s, and
  not at all when the old node is down). Starting earlier would fence a gateway that still
  answers clients, and they would see I/O errors.
- **The data plane dies alone:** the agent holds a connection to it and kills NFS-Ganesha
  the moment it ends, so that clients wait instead of getting errors from a dead disk.

### Known limits

- One gateway serves a volume (active-passive); throughput is that of one node.
- The size of a shared volume is fixed; `nfs` volumes refuse expansion.
- An I/O error can still reach an application if the data plane dies while NFS-Ganesha is
  in the middle of a write; data it was told is safe is safe.
- Without Kubernetes clients mount the gateway address itself (`korsctl nfs list`) and must
  mount the new one after a failover, unless a virtual IP or proxy is put in front.
- If a volume's record disappears while an agent is down, that node's stale mount has to be
  removed by hand.
- The Service and EndpointSlice handling is tested against a fake API server, not yet a
  real cluster; that is part of 3.2b.

### Verification

- Go: port reservation under racing creates, stale gateway records, format-once and foreign
  signatures, teardown order, remount after a data plane restart, Services, endpoints and
  their clean-up, and the CSI node's mounts.
- `scripts/test-nfs.sh` (`make e2e-nfs`; needs root and the `nbd` module): two CSI node
  plugins as NFS clients through a proxy that acts like kube-proxy, ext4 and xfs: shared
  files and locks, node failure, planned move, NFS-Ganesha crash and data plane crash under
  a locked writer that fsyncs every record, snapshot and restore, clean delete.

## 3.7 detail: TLS 1.3 PSK on NVMe/TCP

Status: implemented. How to use it: [user guide](user-guide.md#tls-on-the-storage-network).

### Paths

| Path | Initiator | Target |
|---|---|---|
| Nexus to a remote shard | SPDK initiator (`nexus/remote.c`) | shard subsystem on the member node |
| Nexus to its own shard for reservations | SPDK initiator | shard subsystem on the same node |
| Application host to a volume | Linux kernel (`nvme connect --tls`) through the CSI node plugin | volume subsystem on the Nexus node |

The NFS leg of a shared volume (3.5) and etcd traffic are not NVMe/TCP and are outside this step.

### Design

- **One key per host.** The storage nodes share a cluster TLS secret (a file, like the KEK).
  A host's key is `HKDF(secret, host NQN)`, 32 bytes in the NVMe interchange format
  (SHA-256, so the cipher is TLS_AES_128_GCM_SHA256, the one the specification requires).
  SHA-384 keys were tried first: `tlshd` of ktls-utils 0.9 (Ubuntu 24.04) cannot use them.
  SPDK and the kernel mix the subsystem NQN into each session's key.
- **Application hosts do not get the cluster secret.** The CSI node plugin reads only its
  own host's key, which `korsctl` derives for the administrator. Keys never travel in the
  CSI publish context: Kubernetes stores that in clear in the VolumeAttachment.
- **Keys stay in memory in the data plane**: a small SPDK keyring module filled over the
  local RPC socket, as volume keys are today. SPDK's file keyring would put them on disk.
- **No open exports under TLS.** SPDK refuses a TLS listener on an allow-any-host
  subsystem. Shard exports list the storage nodes; an unattached volume allows no host.
- **All or nothing per address.** SPDK gives a listening address one socket type, so a node
  serves all its subsystems with TLS or none. Each node publishes its mode in etcd and
  initiators follow the target node's mode, so a cluster can be switched node by node.
- **The TLS identity must match the Connect command.** In SPDK 26.01 the target picks the
  key by the TLS identity, but then checks only that the subsystem allows the host NQN
  named in the Connect command; it did not compare the two. A host with a valid key for
  one volume could name another host and reach that host's volume. SPDK patch 0001 refuses
  a mismatch.
- **The Linux initiator needs SPDK patch 0002**: OpenSSL picks the cipher before it looks at
  the key and drops a key of another hash, so the target offers only the cipher of our keys;
  and it sends no session tickets, which the kernel does not accept after the handshake.

### Verification

- Go: key derivation against the values of SPDK's own functions (`nvme gen-tls-key` of
  nvme-cli 2.8 gives other values, so its `--insert` does not work with an SPDK target);
  per-node mode, host lists, keys never in the publish context, device lookup.
- `scripts/test-tls.sh`: TLS switched on node by node under a replicated volume; a packet
  capture finds the data in clear mode and nothing under TLS; refused: no TLS, a wrong key,
  another host's key, an unattached host, a valid key with another host's name; failover and
  rebuild; with `NVX_KERNEL=1` the Linux initiator through the CSI node plugin (format,
  mount, write, read, detach, node restart, attach again).

Speed on dev-22 (one machine, three nodes on one core each, file-backed disks, loopback with
a 9000-byte MTU; useful only to compare the two columns). TLS is software only, on the core
that also does the I/O:

| Workload | Clear | TLS |
|---|---|---|
| 128 KiB read, QD 16 | 2464 MiB/s | 557 MiB/s |
| 128 KiB write, QD 16 | 54 MiB/s (disk limit) | 50 MiB/s |
| 4 KiB random read, QD 32 | 123,300 IOPS | 18,800 IOPS |
| 4 KiB random write, QD 32 | 21,600 IOPS | 7,600 IOPS |

### Known limits

- Not tested: the kernel's own reconnect over TLS after its node restarts. The kernel
  reconnects from the host's network namespace, so the test must run there
  (`NVX_KERNEL_RECONNECT=1`), not in a pod with its own network.
- Changing the cluster secret is not possible online.
- Hosts connected in clear lose the volume when its node switches.
- The NFS leg of a shared volume and etcd are not covered.

### Fixes found while building 3.7

- A volume without writes never noticed a lost connection to a copy: the copy stayed "in
  sync" and was not reconnected. It is now taken out, reconnected and caught up
  (`rv_eject_lost`; `scripts/test-repl.sh` step 6b). Not specific to TLS.
- The CSI node plugin took the hidden per-path device (`nvme0c0n1`) when the kernel uses
  native NVMe multipath, so staging failed. Not specific to TLS.

## 3.10 detail: Prometheus telemetry

- **Agent endpoint.** `korslab-agent --metrics-addr :9470` serves `/metrics` (text format
  0.0.4) and `/healthz`. No client library: `internal/metrics` builds each scrape from
  fresh reads, so nothing has to be kept in step with the data plane. Concurrent scrapes
  within a second share one collection.
- **Sources.** The agent's own loop counters; `nvx_pool_info` (pool and disks);
  `nvx_vol_list` (local shards and snapshots, named after their volume); `nvx_rvol_info`
  for every volume whose Nexus runs on the node (Nexus counters, QoS, member states,
  rebuild progress); etcd for the cluster view.
- **Latency.** The Nexus bdev now times every client I/O from submit to completion and
  keeps a fixed 16-bucket histogram per volume and operation (50 us to 5 s, plus above),
  with byte and error counters, updated with relaxed atomics because several SPDK threads
  complete I/O. `nvx_rvol_info` reports them under `latency`.
- **One cluster reporter.** The `korslab_cluster_*` series are exported only by the up
  agent with the lowest node id, so they are not multiplied by the number of agents;
  the others report `korslab_cluster_reporter 0`. When that node goes down the next one
  takes over within the liveness TTL.
- **Failure-safe.** A source that cannot be read sets its `*_up` gauge to 0 and its
  series are left out; a metrics port that cannot be bound is logged and storage keeps
  running.
- **Alert rules** in `deploy/monitoring/korslab-alerts.yml`, checked by `promtool` and
  evaluated by a real Prometheus in the e2e test.

### Verification

- Go: the writer and a strict parser (families together, no duplicates, `_total`
  counters, cumulative buckets equal to `_count`) and their misuse cases; an agent with a
  fake data plane served over HTTP: pool, disk, shard, Nexus, latency (cumulative, in
  seconds) and cluster series, reporter hand-over, no data plane.
- `scripts/test-metrics.sh` (`make e2e-metrics`): three nodes, a real Prometheus,
  I/O, a killed member data plane, rejoin, reporter failover and volume delete.

## 3.11 detail: automatic host reconnect after a failover

Status: planned, starts after 3.7. Not designed in detail yet.

Today a failover moves an RWO volume's Nexus to a healthy node, but the host stays connected
to the old address: the volume has to be detached and attached again. Shared (RWX) volumes
already go on by themselves through their Kubernetes Service.

- Both nodes present the same subsystem NQN and namespace identity with separate controller
  ID ranges. The active Nexus reports ANA *optimized*, the standby *inaccessible*. Only one
  node ever serves I/O; the generation and the NVMe reservations fence the old one as today.
- The CSI node connects to both addresses with native multipath and a controller-loss timeout
  longer than a failover, and learns the address of a replaced standby.
- The pause includes the 15 s liveness lease. The spec's target (13.8) is 3-10 s, so failure
  detection has to become faster without false failovers.
- Test needs a real Linux initiator, so a privileged pod.
- To fix with it: the CSI node plugin formats a device whenever `blkid` finds no filesystem,
  even if `blkid` failed for another reason. It must format only after a successful read of
  the device that shows no signature.
