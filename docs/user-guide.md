# Korslab user guide

Commands, RPCs and test scripts of Korslab. Start with the [README](../README.md) for an
overview, building and a first run. Paths are relative to the repository root; `sock` is the
data plane's RPC socket (`korslab-dataplane -r sock`).

## Node sizing

Measured with `make footprint` (Phase 3 step 3.2a). The data plane's hugepage memory is
mostly fixed pools made at start; the per-volume part is small.

| Per storage node | Amount |
|---|---|
| Hugepages, base (Korslab default pools) | about 155 MiB |
| Hugepages, per volume whose Nexus runs on the node | about 3 MiB |
| Hugepages, per shard (copy) the node holds | about 1.5 MiB |
| RAM outside hugepages, base | about 110 MiB |
| RAM, extent table | about 15 MiB per TiB of pool disks (48-byte entry per 4 MiB extent plus 8 bytes of free lists; ordinary RAM, not hugepages) |
| CPU | 1 core for the data plane reactor (polls at 100%), plus about half a core for the agent and pool worker |

Recommended hugepages: **1 GiB per node** (`vm.nr_hugepages=512` with 2 MiB pages; room
for a few hundred volumes), 512 MiB on small nodes (up to about 100 volumes). Start the
data plane with `-s` equal to the hugepages it may use. A node with 20 TB of disks and
100 volumes needs about 1 GiB of hugepages and 0.5 GB of other RAM, plus the agent.

Pool sizes are `korslab-dataplane` options: `--io-pool` (bdev I/O descriptors, default
16383), `--small-bufs` (8 KiB buffers, 4096), `--large-bufs` (132 KiB buffers, 512) and
SPDK's `--msg-mempool-size` (65535). SPDK's own defaults (65535, 8192, 1024, 262143) use
about 390 MiB with no measured speed gain on dev-22; raise them only for many
connections with deep queues.

## Command reference
| Command | What |
|---|---|
| `build/korslab-dataplane -r sock` | storage node daemon: pool volumes (`nvx_pool_open {path, data_paths}`, `nvx_pool_add_disk {path, tier, metadata_mirror?}`, `nvx_vol_create {name, size_mb, tier?, thick?}`, `nvx_vol_snapshot {volume, name}`, `nvx_vol_clone {snapshot, name}`, `nvx_vol_restore {volume, snapshot}`, `nvx_vol_grow {name, size_mb}`, `nvx_vol_delete\|list`, `nvx_pool_info`), NVMe-oF/TCP target (`nvmf_*`), crash-sim bdev |
| `scripts/rpc_call.py -s sock METHOD '{json}'` | call any data-plane RPC |
| `scripts/rpc_call.py -s sock nvx_nexus_info '{"name":"vol1"}'` | show a volume's Nexus: UUID, 256 MiB segments, PG count and the target of each PG (`nvx_nexus_list` for all volumes) |
| `scripts/rpc_call.py -s sock nvx_rvol_create '{json}'` | replicated volume: `{name, size_mb, members:[{id, shard} or {id, trid}], in_sync?, io_timeout_ms?}`; `shard` is a local volume, `trid` a remote copy over NVMe/TCP. Writes go to every in-sync copy in parallel; a failed copy is dropped, reconnected every 5 s and rebuilt. `nvx_rvol_info {name}` shows the members and in-sync sets (plus counters such as `read_failovers`, and `read_repairs` / `read_repair_failures` / `read_repair_bytes` for copies that failed their CRC check and were rewritten from a good peer), `nvx_rvol_delete {name}` removes it |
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
| `build/korsctl rvol create\|list\|info\|delete` | replicated volumes in etcd: `create --name vol1 --size 10GiB [--replicas 3] [--nexus node-a] [--pg-count N] [--snapshot SNAP]` (striped: each PG placed on its own nodes by HRW, rack-aware, over up to 16 nodes; `--pg-count` sets more PGs than the default 1 per 64 GiB, up to 256; `--snapshot` restores a snapshot with its per-PG layout), `list`, `info vol1` (members with the PGs each hosts, shards, per-PG members, in-sync sets and epochs, generation), `delete vol1` |
| `build/korsctl rvol expand vol1 20GiB` | grow online; the Nexus agent grows every shard, then the Nexus. A striped volume keeps its PG count (new space spreads over the existing PGs); a volume whose PGs all share the same nodes gains PGs as before |
| `build/korsctl rvol snapshot --volume vol1 --name snap1 [--wait 2m]` | crash-consistent snapshot of every PG (Nexus write barrier, one local snapshot per member); records each PG's in-sync set as the Nexus sees it under the barrier (a rebuilding copy is left out); if a member fails but every PG still has a copy the snapshot is ready and marked degraded, and the failed nodes delete their piece later; waits until ready. `rvol snapshot-delete snap1` deletes it (the agents remove it on every node) |
| `build/korsctl rvol move vol1 --to node-b` | move a volume's Nexus to another node (manual failover): bumps the generation in etcd; the new Nexus takes the NVMe reservation of every copy, so the old one is refused by the copies themselves; the old node's agent stops its stale Nexus |
| `build/korslab-agent --pr-dir DIR` | where the data plane keeps reservation state across restarts (default `/var/lib/korslab/pr`) |
| `build/korslab-agent --down-out-interval 10m --rebuild-inbound 4 --rebuild-outbound 4 --rebuild-qos-mbps 500 --rebuild-parallel 8` | node-failure rebuild: grace before a DOWN node's PG members are replaced; per-node limits on PG rebuilds into and out of a node; rebuild bandwidth cap per target node (each node being rebuilt onto gets its own 500 MB/s budget, 0 = unlimited); PG rebuilds a Nexus copies at once. Copies run beside client I/O: each 64 KiB grain is locked only while it is copied |
| `build/korslab-agent --disks [--disk-tiers nvme,ssd] [--disk-min-size 100GiB] [--disk-model RE] [--disk-by-id 'nvme-eui.*']` | disk discovery: lists the node's disks in etcd as eligible (completely empty and matching the filter), ineligible (with the reason: partitions, filesystem/LVM/RAID/Ceph signature, mounted, held, data in the first or last MiB, filtered) or member (Korslab superblock); rescans on kernel uevents and every `--disk-rescan`. Read-only: never opens a disk exclusively, never writes |
| `build/korsctl disk list [--node N]`, `korsctl disk probe PATH` | the inventory from etcd; a read-only emptiness check of one device or image |
| `build/korslab-agent --disks --rpc sock --disk-claim off\|manual\|auto` | hot attach (default off): `manual` adds a disk when asked with `korsctl disk add`, `auto` adds every eligible disk. The agent probes the disk again, then the data plane opens it with `O_EXCL`, checks that its first and last MiB are still zero (`require_empty`) and formats it into the running pool; a refused claim is recorded with the reason and not retried |
| `build/korsctl disk add NODE DISK-ID [--wait 2m]` | ask a node's agent to add an eligible disk to its pool; waits until it is a member or prints why it was refused |
| `build/korsctl disk remove NODE DISK-ID [--any-tier] [--wait 30m]` | drain one of the node's pool disks while volumes run (each extent's data moves to another disk of its tier, `--any-tier`: any tier; ids, snapshots and clones untouched), then remove it from the pool and wipe its superblocks; the agent reports progress. Low level: `korsctl --rpc sock pool drain-disk ID [--any-tier] [--cancel] [--wait]` and `pool remove-disk ID [--no-wipe]` |
| `make e2e-disks` (`scripts/test-disks.sh`) | etcd + agent on a fake host (sysfs tree + image files): states and reasons for an empty disk, real ext4, partitions, device-mapper holder, mount, a real Korslab pool disk; hot add, written disk turns ineligible, hot remove, tier filter, `korsctl disk probe`; with a data plane: `disk add` while a host writes the volume, a disk written after the request is refused (agent and data plane), auto mode with a hot-plugged disk, kill -9 and reopen with every disk; drain and remove under host writes, refusals (another pool's disk, no room in the tier, Tier 0), kill -9 in the middle of a drain, re-adding a removed disk |
| `make e2e-cluster` (`scripts/test-cluster.sh`) | etcd + three nodes (data plane + agent each): `korsctl rvol create`, data over NVMe/TCP, kill -9 of a copy (ejection and rejoin committed to etcd), agent down (the Nexus fences instead of acknowledging an uncommitted ejection), generation bumped behind the Nexus, kill -9 of the Nexus node (restart from etcd's in-sync sets), agent restart (no new generation), failover with `korsctl rvol move` (the old Nexus is fenced by the copies' reservations, which survive a restart), delete |
| `build/korsctl node list` | cluster membership and liveness | (the weight column shows an override as "(set; agent X)")
| `build/korsctl node drain\|undrain NODE` | drain: the rebalancer moves every PG member off the node, make-before-break (a new copy is built and in sync before the old one is dropped); the Nexus of an unattached volume moves with it, an attached volume is listed for a manual `rvol move` |
| `build/korsctl node weight NODE <TB\|reset>` | override the node's placement weight (default: its disk capacity in TB); 0 empties the node, `reset` goes back to the disk weight; survives agent restarts |
| `build/korsctl rebalance status [--max-moving 0.05]` | PGs moving now and the cluster cap, planned moves with their reason (drain, weight, repair, trim, move) and why a move waits; "balanced" when nothing is left to move; give `--max-moving` the same value as the agents' `--rebalance-max-moving` |
| `build/korslab-agent --rebalance-max-moving 0.05 [--no-rebalance]` | the share of all PGs that may move at once (at least one); per-node limits come from `--rebuild-inbound/--rebuild-outbound`. Moves wait while a volume is expanding, being snapshotted or has a PG out of sync |
| `build/korslab-agent --snapshot-reap-after 2m` | a snapshot still creating after this long (its owner died) is failed and its pieces cleaned up; the name can be reused |
| `make e2e-rebalance` (`scripts/test-rebalance.sh`) | five nodes: node add, drain of the Nexus node, weight change and reset under writes, while a monitor checks every PG keeps 2 in-sync copies and the moving cap holds |
| `make e2e-snapshot` (`scripts/test-snapshot.sh`) | five nodes: crash consistency across a PG boundary, snapshot during a rebuild, a stalled member (degraded snapshot, cleanup, restore repaired to 2 copies), a stalled owner (reaped) |
| `build/korslab-agent --metrics-addr :9470` | Prometheus metrics at `http://NODE:9470/metrics` (off when empty); see "Monitoring" below |
| `make e2e-metrics` (`scripts/test-metrics.sh`) | three nodes and a real Prometheus (downloaded once into `.tools/`, or `PROM_BIN`): every agent's exposition parses strictly, I/O shows in byte counters and latency histograms (p99 through `histogram_quantile`), a killed member data plane shows as down with degraded PGs and then rejoins, the cluster reporter fails over, the alert rules pass `promtool` and evaluate |
| `build/korsctl placement show --size 1TiB [--replicas 3] [--pg-count N]` | dry run of Jump Hash + HRW placement: each PG's nodes and the replicas per node |
| `build/korsctl rebuild list` | every PG rebuild in the cluster (published by each Nexus node's agent every few seconds): volume, PG, member, target node, copying or queued, percent done, MiB copied, rate and time left; then the total rate and the rebuilds per target node. `rvol info` shows the same for one volume |
| `make e2e-stripe` (`scripts/test-stripe.sh`) | etcd + five nodes: a 2-copy volume with 8 PGs spreads over at least four nodes (etcd and Nexus agree on each PG's members), data in every segment reads back, online expand keeps 8 PGs, a killed member node is replaced PG by PG, snapshot and restore keep the per-PG layout, delete |
| `make e2e-rebuild` (`scripts/test-rebuild.sh`) | etcd + six nodes, run twice (`--rebuild-parallel 1`, then 8) with a cap of 8 MB/s per target node and at most 2 rebuilds into one node: a 2-copy volume with 32 PGs and data in every segment, kill the member hosting the most PGs; its PGs rebuild onto at least three nodes, `korsctl rebuild list` shows them (with 8: at least two copying at once), data reads back, records are removed; the parallel run must be at least 1.5x faster and both rates are printed |
| `scripts/demo-cluster.sh start` | local etcd + 6 agents in 3 racks |
| `make e2e-tls` (`scripts/test-tls.sh`) | TLS on every NVMe/TCP path: switched on node by node, nothing readable in a packet capture, connections with no key, a wrong key or another host's name refused, failover and rebuild; `NVX_KERNEL=1` adds the Linux initiator through the CSI node plugin (needs root) |
| `make footprint` (`scripts/measure-footprint.sh`) | node resource footprint: three nodes, 8 replicated volumes (`NVOL`), prints each node's hugepage (DPDK heap) use, resident RAM and RAM outside the heap at start, under 4 KiB random write, 128 KiB sequential write, 4 KiB random read and during a rebuild; `DP_MEM` sets `-s`, `DP_EXTRA_ARGS` passes pool sizes; JSON in `build/footprint/footprint.json` |
| `scripts/bench.sh` | benchmarks: bdevperf (dev) or fio (`NVX_BENCH_TOOL=fio`, needs hugepages) |

## Shared volumes (RWX)

A shared volume is a file system that many hosts mount at once over NFSv4.1. The storage
node that runs the volume also runs its NFS server; if that node fails, another one takes
over and the clients continue.

Storage nodes need the `nbd` kernel module (`modprobe nbd nbds_max=256`), the packages
`nfs-ganesha`, `nfs-ganesha-vfs`, `e2fsprogs` and `xfsprogs`, `korslab-agent` running as
root, and TCP ports 20490-29999 reachable from the clients.

In Kubernetes, use a `ReadWriteMany` claim
([example](../deploy/kubernetes/README.md#shared-volumes-readwritemany)). Without it:

```sh
korsctl rvol create --name team --size 100GiB --nfs            # --fs xfs for xfs
korsctl nfs list                                               # gateway address and state
mount -t nfs4 -o vers=4.1,hard,port=20490 10.0.0.11:/share /mnt/team
```

- After a failover the address in `korsctl nfs list` is another node's: mount that one, or
  put a virtual IP or TCP proxy in front. In Kubernetes this is automatic.
- `korsctl rvol move NAME --to NODE` moves the server for maintenance.
- Agent flags: `--nfs-dir` (mounts, configs and logs, `/var/lib/korslab/nfs`), `--nfs-bind`,
  `--nfs-grace` (how long clients may reclaim locks after a failover; new opens wait for
  it), `--nfs-ganesha`.
- The size is fixed; an xfs share needs at least 300 MiB. Snapshots and restores work as
  for other volumes.

## TLS on the storage network

With TLS 1.3, volume data is encrypted between storage nodes and between hosts and storage
nodes, and every host proves who it is with its own key. It is off by default. Encryption at
rest is separate and can be used with or without it.

**Needs:** the same secret file on every storage node. Linux hosts need kernel 6.7 or newer
with the `nvme-tcp` and `tls` modules, `tlshd` (package `ktls-utils`) running, and an
`nvme-cli` whose `nvme connect` has `--tls`.

### Turn it on in a running cluster

1. Make the secret once and copy it to every storage node, readable by root only:

   ```sh
   (umask 077; head -c 32 /dev/urandom > /etc/korslab/tls-secret)
   ```

2. Restart every agent with `--tls-secret-file /etc/korslab/tls-secret --tls-connect-only`.
   The nodes can now reach TLS nodes but still serve in clear.
3. Give each application host its own key (never the secret), named after its CSI node id
   (the Kubernetes node name), and start `korslab-csi --mode node` with `--tls-key-file`:

   ```sh
   korsctl --tls-secret-file /etc/korslab/tls-secret tls host-key worker-1 > worker-1.key
   ```

4. One node at a time: move its volumes away (`korsctl rvol move`), restart its agent
   without `--tls-connect-only`, and wait until its copies are in sync again
   (`korsctl rvol info`; a lost copy shows after up to 5 seconds). `korsctl node list`
   shows `yes` under TLS.

A host that is connected without TLS loses the volume when the volume's node switches, or
when the volume moves to a node that has switched. Detach the volume first and attach it
again afterwards (in Kubernetes: stop the pod, then start it).

To turn TLS off, go back through the steps in the opposite order. A new cluster can start
its agents with `--tls-secret-file` alone.

### Hosts without the CSI driver

Under TLS a volume accepts only the host it is attached to:

```sh
korsctl rvol attach vol1 app-1                       # or: --nqn NQN for the host's own NQN
korsctl --tls-secret-file FILE tls host-key app-1    # the key for that host; also takes --nqn
korsctl rvol detach vol1 app-1
```

### Limits

- A node serves all its volumes over TLS or none.
- The secret cannot be changed online: stop the hosts' I/O, then restart all agents with the
  new secret and give every host its new key.
- Not covered: NFS traffic of shared volumes and etcd traffic. Protect those on the network.
- Host and volume names are visible in the TLS handshake; data and commands are not.

## Monitoring

Start every agent with `--metrics-addr :9470`; Prometheus scrapes `/metrics` (`/healthz`
answers "ok"). `deploy/monitoring/prometheus-example.yml` is a minimal configuration and
`deploy/monitoring/korslab-alerts.yml` a set of alert rules (agent or data plane down,
node down, PGs unavailable or degraded, pool nearly full, failed disk, CRC errors, high
p99 write latency, a stuck reconcile loop).

| Series | What it tells you |
|---|---|
| `korslab_agent_info`, `korslab_agent_etcd_up`, `korslab_dataplane_up` | agent version; whether this scrape could read etcd and the data plane |
| `korslab_agent_reconcile_{passes,errors}_total`, `..._duration_seconds`, `..._last_success_timestamp_seconds` | per agent loop (`volumes`, `failures`, `rebalance`, `snapshot_reaper`) |
| `korslab_pool_{capacity,used}_bytes`, `korslab_pool_{reads,writes,crc_errors,...}_total`, `korslab_pool_journal_used_ratio` | the node's pool |
| `korslab_disk_{capacity,used}_bytes`, `korslab_disk_{read,write}_ios_total`, `korslab_disk_state{state}` | each pool disk |
| `korslab_local_volume_{size,allocated}_bytes{kind}` | shards, snapshots and plain volumes on the node |
| `korslab_volume_io_latency_seconds{op}` (histogram), `korslab_volume_io_bytes_total`, `korslab_volume_io_errors_total` | client I/O of each volume whose Nexus runs on the node, as the host sees it (QoS waits included); buckets from 50 us to 5 s |
| `korslab_volume_member_{writes,ejections,rejoins}_total`, `korslab_volume_rebuild_bytes_total`, `korslab_volume_read_{failovers,repairs}_total`, `korslab_volume_pg_members{state}` | replication health of each Nexus |
| `korslab_volume_qos_{throttled_ops,wait_seconds}_total`, `korslab_volume_qos_max_*` | QoS limits and how much they delay I/O |
| `korslab_rebuild_{remaining,total}_bytes`, `korslab_rebuild_bytes_per_second` | each running PG rebuild (volume, PG, member, target) |
| `korslab_cluster_*` | nodes up and drained, volumes by state, PGs total/degraded/unavailable/rebuilding/moving and the moving limit, snapshots by state; exported by one agent only (the up node with the lowest id, `korslab_cluster_reporter` = 1), so wrap them in `max()` |

Useful queries:

- p99 write latency per volume: `histogram_quantile(0.99, sum by (volume, le) (rate(korslab_volume_io_latency_seconds_bucket{op="write"}[5m])))`
- write bandwidth per volume: `sum by (volume) (rate(korslab_volume_io_bytes_total{op="write"}[1m]))`
- rebuild time left: `sum(korslab_rebuild_remaining_bytes) / sum(korslab_rebuild_bytes_per_second)`
