# Phase 2 plan: replicated block

Spec: sections 5.5-5.8 (in-sync set, bitmaps, reads, rebuild), 6 (digests), 10.1 (PR fencing),
10.2 (end-to-end CRC), 10.4 (encryption), 12.1 (verification), 13.7 (security). Phase 2 keeps `pg_count` as the spec derives it but every
PG of a volume gets the same member set; striping across different nodes is Phase 3.

Each milestone ends with unit or crash tests that fail when its rule is broken, and is committed on its own.

| # | Milestone | What it proves | Test |
|---|---|---|---|
| M1 ✅ | **Replicated Nexus engine** (`nexus.c`): PG member sets, write fan-out to every in-sync member, ack only after all complete, eject a failed member through a membership commit (stand-in for the etcd CAS) *before* the ack, fence on a failed commit, reads only from in-sync members (local first), degraded bitmap per out member, rejoin + rebuild of degraded grains, full rebuild of a fresh member | the single-writer in-sync rules of 5.5/5.7 | randomized fault-injection model test: every acked write is on every in-sync member; no read is ever served by a member outside the in-sync set |
| M2 ✅ | **Persistent write-intent and degraded bitmaps** on the replicas (hidden 4.25 GiB thin range at the front of each member, so grow never moves it; `opts.persist`, `nvx_nexus_start`, `nvx_nexus_tick`) | 5.6: a Nexus crash or restart loses neither in-flight write divergence nor rebuild state | crash cycles with the Nexus killed between member writes; resync makes members identical |
| M3 ✅ | **Remote replica target**: NVMe/TCP initiator (`remote.c`, HDGST/DDGST on, FUA sent as write + flush), asynchronous fan-out (submit to all members, then poll; batched waves with one intent sync each), `io_timeout`, non-blocking connect and detach (a frozen peer never stalls the volume), reconnect every 5 s then rejoin + rebuild; replicated volume bdev (`nvx_rvol_create/delete/info`). The Nexus runs on its own thread, so two nodes waiting on each other cannot deadlock. Persist header v2 records which PGs each member belongs to (a crash during an add no longer leaves a PG trusting a member that holds no data) | writes reach other nodes in parallel | `scripts/test-repl.sh`: three data-plane processes; kill -9, unflushed loss, SIGSTOP, Nexus crash and restart |
| M3.5 ✅ | **Concurrent Nexus on Argobots**: the Nexus thread runs Argobots user-level threads (ULTs); every write batch, read, flush, tick and rebuild step is a ULT, and a ULT that waits for a member yields, so many waves are in flight on one core (the model of DAOS; Mayastor and Crimson get the same from Rust async and Seastar futures). nexus.c stays synchronous-looking and gets a yield hook. Rules for overlapping waves: (1) a block range is written by one wave at a time (range lock; rebuild copies take it too); (2) data goes out only after the intent update covering its bits completed (intent barrier); (3) metadata I/O and membership commits are serialized, and a bitmap block stays dirty if it changed while its write was in flight (per-block generation); (4) tick never clears intent bits of a block with writes in flight; (5) an ejection re-checks member state under the lock, so a member is dropped once and no write is acked before the commit that drops a member it failed on; (6) rejoin and add wait for writes in flight to drain | many waves in flight without breaking the M1/M2 rules | the randomized persist model with concurrent writer ULTs, members completing out of order, failures and crashes; dev-22 bdevperf |
| M4 ✅ | **Control plane**: volume and PG records in etcd (5.3), HRW placement with R=3 on create, in-sync CAS conditioned on the volume generation, agent pushes the PG table to the data plane. Done as: `korsctl rvol` writes the records; the agent on each node reconciles them (creates and exports shards, claims a new generation and starts the Nexus with etcd's in-sync sets); the Nexus asks its agent over a Unix socket for every in-sync change and fences when the agent refuses (stale generation, volume deleting) or does not answer within 15 s | the commit in M1 becomes a real etcd CAS | Go tests against a real etcd |
| M4.5 (a, b, c, d ✅) | **Disk lifecycle** (spec 3.2, 11; the model of Ceph cephadm/Rook drive groups and Nutanix Hades): (1) *discovery*: the agent watches udev for block devices added and removed and reports each node's disk inventory to etcd (`/nodes/<id>/disks`: path, by-id, model, serial, size, rotational/NVMe, state); (2) *claim policy*: a disk is added only if it matches the node's filter (tier, size range, model, by-id path allow-list) **and** is completely empty: no partitions, no filesystem, LVM, RAID or Ceph signature (blkid / wipefs probe), not mounted, not held by any other user (`O_EXCL` open). Anything else is reported as `ineligible` with the reason, never touched; claim is off by default (opt in per node or cluster); (3) *hot attach*: an eligible disk is formatted and added with `nvx_pool_add_disk` while volumes serve I/O; (4) *drain and remove* (`korsctl pool drain-disk / remove-disk`): stop allocating on the disk, move each extent through the ETT migration protocol (`ETT_MIGRATING`, spec 11.1) to the other disks of its tier, then drop it from the pool superblock; refused when the rest of the tier has too little space; (5) *dead disk*: I/O errors and SMART/health counters mark a disk `FAILED`; the extents whose ETT `disk_id` matches are degraded and re-replicated from in-sync peers onto healthy local disks (needs M6 rebuild; until then the PG member is ejected and rebuilt whole); (6) *replace*: a new disk in the slot of a failed one takes its place and receives the rebuild | disks come and go without a restart or data loss, and Korslab never claims a disk that holds anything | unit: claim policy on images with partition tables, filesystems, LVM and Ceph signatures (all refused); crashsim: kill -9 at every step of drain and remove, pool reopens consistent; dev-22: hot-add an image-backed disk under fio, drain it, remove it, verify data (never real disks of the cluster). Steps: **a ✅** discovery, claim policy, inventory in etcd, `korsctl disk list/probe` (`scripts/test-disks.sh`); **b ✅** hot attach by the agent (O_EXCL + re-probe + `require_empty`, opt in; `korsctl disk add`); **c ✅** drain and remove: an extent keeps its id and only its ETT location changes (HOSTED slots, `J_MOVE` journal record after the copy is flushed, recovery rescans the moved grains); removed members stay in the table without a device; `korsctl disk remove` through the agent, `korsctl pool drain-disk / remove-disk` direct; unit test + crash torture with drain / cancel / remove / re-add; **d ✅** dead disk and replace: I/O errors, `nvx_pool_mark_disk_failed` (durable, no I/O on the member, reads/writes to its extents return `-EIO`), degraded open without `allow_missing`, and `nvx_pool_replace_disk` puts a new empty disk in the failed/missing member's slot (same disk_id, tier and geometry, at least as large; new UUID, fresh BIR); the Nexus ejects a failed replica, `nvx_nexus_rejoin_full` rebuilds the whole member after a disk replacement, `rvol` detects the replacement epoch and rejoins local members; `korsctl pool mark-disk-failed / replace-disk` direct and `korsctl disk replace NODE FAILED NEW` through the agent; unit tests for failed/replaced pools and full rejoin |
| M5 ✅ | **Fencing and Nexus failover**: NVMe persistent reservations keyed by generation (PTPL), write-intent resync before serving I/O. Done as: a starting Nexus takes an Exclusive Access reservation (key = the etcd volume generation) on every member before any member I/O, preempting an older key and refusing to start under a newer one (`pr_acquire` target op; `remote.c` registers with a stable per-node host ID and acquires/preempts); the target answers a stale Nexus with a reservation conflict, which fences it (no ack, no ejection, no commit); the local member is checked by the same reservation on its own export; reservation state survives restarts (`pr.c`, custom SPDK reservation ops persisting to `--pr-dir`); a conflict from a member this Nexus never took (down at takeover) counts as unreachable, and its rejoin takes it over and rebuilds it whole. `cluster.MoveNexus` + `korsctl rvol move VOL --to NODE`; the old node's agent stops its stale Nexus. Limits: failover was started by hand until M6; M7 verifies that a stale partitioned Nexus refuses both writes and reads | 10.1: a stale Nexus can never write | unit: takeover, stale write refused with no replica write, older generation refused, member down at takeover rejoined whole; Go: `TestMoveNexus`; `scripts/test-cluster.sh` step 9: move with the old agent stopped, stale write fails in <10 s, reservation persists across a data-plane restart |
| M6 ✅ | **Node-failure rebuild**: failed node marked DOWN after its 15 s liveness lease is missing (`DownSince` is kept until it returns); `down_out_interval` grace (default 10 min) with no replacement; automatic Nexus failover from a DOWN node; a returned node cancels a pending replacement and rejoins incrementally; after grace each failed PG member is replaced by `placement.Next` (HRW, rack preference, spare nodes first) as a `pending` member; the Nexus node adds/ejects/removes live PG members via `nvx_rvol_add_member/eject_member/remove_member`, rebuilds the new member (zero-grain skipping, degraded-bitmap catch-up) and commits it into `in_sync`; cluster-wide per-node limits of 4 inbound/4 outbound PG rebuilds and a configurable `--rebuild-qos-mbps` cap (default 500 MB/s, 0 = unlimited); stale shards on retired nodes are dropped by their agent | 5.8: rebuild and catch up without dropping below R; failed node never blocks I/O | Go tests for grace, auto failover, pending cancel, finalize and member cleanup; `scripts/test-node-failure.sh`: four nodes, kill a member, verify no move in grace, spare replaces it, reaches in-sync, old shard dropped, data intact |
| M7 ✅ | **End-to-end and Jepsen-style tests** on 3 nodes: `scripts/test-jepsen.sh` starts etcd and three complete nodes with image-backed pools; `scripts/jepsen_workload.py` runs two concurrent 4 KiB slot workers whose blocks carry a sequence number, checking every read is neither older than the last acknowledged write nor corrupt, while the test kills and freezes followers, stops etcd, stops a follower agent, restarts the Nexus, and moves the Nexus to B while stale A is still running; final readback proves no acknowledged write was lost and stale A refuses both reads and writes | 12.1: no acked write lost, no stale read | `scripts/test-jepsen.sh` (`make e2e-jepsen`); local seeds 1-3 and dev-22 pass (dev-22 seed 1: 493 ops, 254 acked writes) |
| M8 ✅ | **CSI driver (RWO)**: CSI v1.9 controller and node plugin in `controlplane/cmd/korslab-csi`; etcd-backed create/delete RWO attach with host-NQN allow-list, crash-consistent snapshots with a Nexus write barrier, opt-in `fsfreeze` application-consistent snapshots through the node plugin, snapshot restore by shard clone, online expansion including cross-64 GiB PG growth, NVMe/TCP connect/format/mount/rescan via the node plugin, and Kubernetes controller/node/sidecar manifests in `deploy/kubernetes`. Includes multi-node integration script `scripts/test-csi.sh` driving real data planes | 5.5-5.8 and Kubernetes CSI volume lifecycle | Go tests for cluster attach/snapshot/restore/expand, agent reconciliation against etcd with a fake data-plane RPC server, application-consistent snapshot freeze/thaw hooks, CSI controller and node services; `scripts/test-csi.sh` (`make e2e-csi`) creates, publishes with host allow-list, snapshots under writes, restores, expands online, unpublishes and deletes |
| M9 ✅ | **Per-volume QoS and rate leases**: per-volume `max_iops`, `max_bytes_per_sec`, `burst_iops` stored in the volume record; an etcd-TTL QoS lease held by the active Nexus node (default 5 min TTL, renewed every 30 s) with generation fencing, takeover by a newer generation, and release/delete cleanup; the agent acquires the lease before starting a Nexus and applies limits via `nvx_rvol_qos`; token buckets in the Nexus thread (reads and batched writes, yielding ULTs while throttled), with counters in `nvx_rvol_info`; `korsctl rvol qos` / `rvol lease` and CSI `max_iops`, `max_burst_iops`, `max_bw_mbps` parameters. Volume `SizeBytes` remains the capacity hard limit; tenant-wide demand-weighted splitting (8.2) is deferred until Phase 3 tenants/placement groups | 8.1/8.2: rate limits cluster-wide per volume with expiring leases | C unit tests for token buckets; Go tests for lease acquire/renew/expiry/takeover/release, agent apply/update/clear, and CSI parameter validation/idempotency; `scripts/test-csi.sh` checks a bandwidth-limited read and lease cleanup through real data planes |
| M10 ✅ | **Encryption at rest**: per-lineage AES-256-XTS in the Nexus; encrypted volumes create/use a wrapped DEK, snapshots and clones inherit the lineage key, replicas store and replicate ciphertext, and the active Nexus node receives the key only at the current generation; key material is never stored in etcd or logs and is wiped on stop/fence, with a file-backed KEK provider (Vault/KMIP can implement the same provider boundary) | 10.4/13.7: data is encrypted before leaving the Nexus; keys follow volume ownership | C unit tests with NIST XTS vectors and encrypted Nexus fan-out/read/rebuild; Go tests for key wrap/unwrap, lineage inheritance, key GC, wrong-KEK refusal and missing-key fail-closed; `scripts/test-csi.sh` encrypted create/snapshot/restore, KEK mount and shard-image plaintext check |
| M11 ✅ | **End-to-end CRC with read repair**: per-4 KiB CRC32C over ciphertext stored in each shard's BIR and verified on every read; when a replica fails verification, the Nexus re-reads an in-sync peer under the range write lock and repairs the bad copy in place with FUA, keeping it in sync on success and falling back to ejection on failure | 5.7/10.2: corruption is detected and healed from a peer copy | C unit tests for BIR CRC mismatch and repair rewrite, Nexus read repair of local/remote members, encrypted ciphertext repair, stats and fallback ejection; randomized replication model |

## M8 detail: CSI driver (RWO)

The CSI driver is a second Go binary in `controlplane/cmd/korslab-csi`, implementing CSI
v1.9+ identity, controller and node services. It reuses the control-plane etcd records
instead of adding a second metadata store.

- **Controller plugin** (`--mode=controller`, needs etcd):
  - `CreateVolume`: idempotent by CSI name; creates a replicated volume record through
    `cluster.CreateVolume`, with `replicas` from StorageClass parameters (default 3).
    Restoring from a snapshot clones each member's local shard snapshot instead of a
    blank shard (`Volume.SourceSnapshot`).
  - `DeleteVolume`: refuses while attached, marks the volume deleting (agents tear down
    shards), idempotent.
  - `ControllerPublishVolume` / `ControllerUnpublishVolume`: RWO attach/detach stored on
    the volume record (`AttachedNode`, `AttachedHostNQN`). Publish returns the Nexus
    address and subsystem NQN in `publish_context`. The Nexus agent exports CSI-attached
    volumes with `allow_any_host=false` and only the attached host NQN in the allow-list;
    shard exports stay `allow_any_host=true` for internal replication. Legacy volumes not
    attached through CSI keep the old export behavior.
  - `ControllerExpandVolume`: raises the desired size in etcd; waits until the Nexus agent
    has grown every in-sync shard and the Nexus bdev (`AppliedSizeBytes`).
  - `CreateSnapshot` / `DeleteSnapshot`: snapshot records in etcd plus a coordinator on
    the source volume's Nexus agent. Crash-consistent snapshots are the default: the
    Nexus freezes new writes (`nvx_rvol_freeze`), drains in-flight writes, each in-sync
    shard agent takes a local O(1) snapshot (`nvx_vol_snapshot`), then the barrier lifts
    (`nvx_rvol_thaw`). Any failed shard snapshot cleans up all shard snapshots and fails
    the CSI snapshot.
  - **Application-consistent snapshots**: `CreateSnapshotRequest.Parameters["fsfreeze"]`
    (from VolumeSnapshotClass `parameters`) requires an attached source volume and starts
    the snapshot in `freezing` with `HostNode` set to the attached node. The node plugin
    runs `fsfreeze -f` on the staging mount, records the result in the snapshot freeze
    record, and only then does the owner agent take the Nexus write barrier and shard
    snapshots; it thaws with `fsfreeze -u` after the snapshot leaves `creating`. Freeze
    markers survive node-plugin restarts; unpublish/unstage refuse to remove a frozen
    volume. Raw-block or failed freezes fail the snapshot.
- **Node plugin** (`--mode=node`, DaemonSet, privileged):
  - `NodeGetInfo` returns the Kubernetes node name; the host NQN is derived
    deterministically from it so controller and node agree.
  - `NodeStageVolume`: NVMe/TCP connect to the Nexus (`nvme connect` with the allow-listed
    host NQN), find the namespace block device in sysfs, format ext4/xfs for filesystem
    volumes (never reformat a non-empty filesystem), mount at the staging path.
  - `NodePublishVolume` / `NodeUnpublishVolume`: bind mount filesystem or block device
    at the target path; unmount on unpublish. Unpublish/unstage fail while the volume has
    a freeze marker for an active snapshot.
  - `NodeUnstageVolume`: unmount staging path and `nvme disconnect`.
  - `NodeExpandVolume`: rescan the namespace, then `resize2fs` or `xfs_growfs` online.
  - **Snapshot hooks**: in node mode with `--etcd` non-empty (default
    `127.0.0.1:2379`; empty disables hooks), a background reconciler watches etcd snapshot
    records, freezes/thaws filesystems for application-consistent snapshots, reports
    `SnapshotFreezeNode` state, and keeps markers under `<state-dir>/freezes`.
- **Kubernetes deployment**: `deploy/kubernetes` provides a Dockerfile and kustomize
  manifests: controller Deployment with provisioner/attacher/resizer/snapshotter sidecars
  and RBAC, privileged node DaemonSet with node-driver-registrar and host mounts, plus
  `CSIDriver`, `StorageClass` (`replicas` parameter, expandable) and `VolumeSnapshotClass`
  (`fsfreeze` opt-in). See `deploy/kubernetes/README.md`.
- **Placement and layout**: snapshots store the source's in-sync member layout; restoring
  a snapshot creates a volume on those members so each node can clone its local shard
  snapshot. Volume expansion grows every shard, updates each `Shard.SizeBytes`, then
  grows the Nexus (`nvx_rvol_grow`) once all in-sync shards report the new size.
- **Data plane additions**: `nvx_rvol_grow`, `nvx_rvol_freeze` and `nvx_rvol_thaw` in
  `rvol.c`. Freeze queues new client writes and waits for in-flight writes to drain; an
  automatic timeout thaws a barrier whose agent died.
- **Verification**: Go tests for attach/detach, expansion, snapshots, restore, host
  allow-listing, agent reconciliation (against the real etcd with a fake data-plane RPC
  server), application-consistent snapshot freeze/thaw hooks and node refusal while
  frozen, CSI controller and node services (fake mount/exec/sysfs), plus a multi-node
  script that drives the CSI controller through an etcd cluster and data planes, takes a
  snapshot while writes run, restores it, expands, and checks the host NQN allow-list.

## M9 detail: per-volume QoS and rate leases

The spec's Sections 8.1 and 8.2 describe tenant-wide quota and rate leases. The Phase 2
data model has no tenant object and one active Nexus per volume, so M9 maps the limits to
the volume and its active Nexus node. A volume's capacity quota remains its `SizeBytes`
(hard cap at creation and expansion); M9 adds IOPS and bandwidth rate limits plus a
TTL-based lease that follows Nexus ownership. Demand-weighted splitting across nodes and
per-reactor buckets become meaningful once one tenant can span volumes/PGs in Phase 3.

- **Volume record**: `schema.Volume` stores `MaxIOPS`, `MaxBytesPerSec` and `BurstIOPS`
  (`max_iops`, `max_bytes_per_sec`, `burst_iops` JSON fields). Zero means unlimited.
  `burst_iops` is the token-bucket depth; if unset the depth is one second of `max_iops`.
  `korsctl rvol qos NAME|UUID --max-iops N --max-bw-mbps N --burst-iops N` updates the
  record (`--max-bw-mbps` is MB/s = 1,000,000 bytes/s); flags not given keep the current
  value and zero clears a limit.
- **QoS lease**: `/korslab/v1/qosleases/<uuid>` stores `schema.QoSLease`
  (`volume_uuid`, holder `node`, volume `generation`, limits, `epoch`, etcd `lease_id`,
  `granted`, `renewed`, `expires`). The key is bound to an etcd lease with TTL default
  5 minutes; the agent renews every 30 seconds (configurable `QoSLeaseTTL` and
  `QoSLeaseRenew`). `EnsureQoSLease` verifies the volume is not deleting, the caller is
  the current Nexus node at the current generation, and the lease limits match the
  volume record. A newer generation may replace an older lease (epoch increments); the
  same or a newer generation held by another node is refused. Expiry deletes the key
  automatically. `ReleaseQoSLease` deletes only the caller's matching record; volume
  deletion removes the record in `finishDelete` and revokes its etcd lease. `korsctl rvol
  lease NAME|UUID` shows the current lease.
- **Agent**: with non-zero limits the Nexus agent acquires/renews the lease before it
  starts or exports the Nexus, sends `nvx_rvol_qos` when the applied limits change, and
  releases the lease and clears the data-plane limits when limits are cleared. If etcd is
  unreachable while an already-running Nexus has a valid lease, the last local cap stays
  enforced (a rate limit never exceeds its ceiling); a new Nexus start waits for a lease.
- **Data plane**: `nvx_rvol_create` accepts optional `max_iops`, `max_bytes_per_sec`,
  `burst_iops`; `nvx_rvol_qos` changes them live. The pure C `nvx_qos` module provides
  lock-free token buckets (ops and bytes) used only on the Nexus thread: each read and
  batched write consumes tokens before I/O, and a throttled ULT yields (`ABT_thread_yield`
  / `rv_pause`) so other I/O continues instead of serializing through SPDK's built-in QoS.
  `nvx_rvol_info` reports the limits, ops/bytes counters, throttled counts and wait time.
- **CSI**: `CreateVolume` parameters `max_iops`, `max_burst_iops` and `max_bw_mbps`
  (MB/s) map to the volume limits, are validated as non-negative integers, and are
  compared on idempotent creates (a different QoS for the same name returns
  `AlreadyExists`).
- **Verification**: CUnit tests (`test_qos`) cover IOPS/bandwidth buckets, burst depth,
  oversized requests, unlimited mode and live reconfiguration; Go tests cover cluster
  lease lifecycle/expiry/takeover/delete cleanup, agent apply/update/clear through the
  fake data plane and CSI parameter validation/idempotency; `scripts/test-csi.sh` sets a
  bandwidth limit with `korsctl`, verifies the Nexus reports the lease/QoS, checks a read
  is throttled, clears the limit and checks the lease is gone.

## M10 detail: encryption at rest (Nexus AES-256-XTS)

Phase 2 has no tenant object. A **volume lineage** is a root volume plus every snapshot
taken from it and every volume restored from those snapshots; all copies of a lineage
share one data-encryption key (DEK), so clones can read shared extents without
re-encryption. Cross-tenant clone with a new lineage and a full re-encrypting copy is a
Phase 3 feature.

- **Records**: `schema.Volume` and `schema.Snapshot` gain `Encrypted` and `LineageID`
  (JSON `encrypted`, `lineage_id`). A new encrypted root volume gets a random 64-byte
  DEK (two 256-bit AES-XTS halves) and uses its own UUID as `LineageID`; snapshots and
  restores copy `Encrypted`/`LineageID` from their source. An unencrypted snapshot stays
  unencrypted; a request that disagrees with an inherited lineage is refused. The DEK is
  stored only wrapped: `/korslab/v1/keys/<lineage_id>` holds `schema.KeyRecord`
  (`lineage_id`, `kek_id`, `wrapped_dek`, `created`), wrapped with AES-256-GCM under a
  32-byte KEK, with the lineage ID as AAD. Plaintext DEKs never go to etcd, logs or
  `nvx_rvol_info`.
- **Key provider**: `controlplane/internal/keys` defines a `Provider` interface
  (`Wrap`/`Unwrap`) and a file-backed reference implementation selected by
  `--kek-file` (or `KORSLAB_KEK_FILE`), with `kek_id` = SHA-256 fingerprint of the KEK.
  The agent, CSI controller and `korsctl` receive the same KEK file; Vault Transit/KMIP
  can implement the same interface as a drop-in provider. A key record with an unknown
  `kek_id`, corrupt wrapped bytes or wrong AAD is an error, never a fallback to plaintext.
  KEK rotation re-wraps key records with a new KEK (`korsctl key rewrap` with active and
  old KEK files); DEK rotation is an explicit re-encrypting clone in a new lineage.
- **Cluster and agent**: `CreateVolumeOpts.Encrypted` makes creation generate and store
  the key record in the same transaction as the volume; `CreateSnapshot` and restore
  propagate the lineage IDs. `cluster` exposes key-record read/create/delete helpers and
  deletes a key record when the last volume and snapshot of its lineage are gone (a
  conservative transaction recheck is enough to avoid deleting a concurrent clone's key).
  The agent unwraps the DEK only when it is the current `NexusNode` at the volume's current
  generation, passes it to the data plane with `nvx_rvol_create`, and never logs it.
  Missing/corrupt keys fail reconciliation for a new Nexus rather than starting an
  unencrypted volume. Stop, move, delete, stale-generation cleanup and detected fencing
  stop the Nexus and wipe its key.
- **Data plane**: add `korslab/crypto.h` and a pure C XTS module built on the AES-NI
  ISA-L crypto already shipped with SPDK. `nvx_xts` takes the 64-byte key and encrypts
  or decrypts one 4 KiB block at a time with the 16-byte tweak equal to the logical block
  number (little-endian, remaining bytes zero), matching spec 10.4. `nvx_rvol_create`
  accepts optional `encrypted`/`dek` (hex) and `key_id`; `nvx_rvol_info` reports
  `encrypted` and `key_id` but never key bytes. The Nexus owns a locked key buffer and
  wipes it on destroy or fence. The top-level Nexus read/write hooks are a transform
  pipeline: encrypt client bytes into scratch ciphertext before fan-out (without
  modifying the caller's buffer); each replica computes and stores the ciphertext BIR CRC
  per block on arrival, verifies it on read, and read repair restores a bad copy from a
  peer before the Nexus decrypts. Rebuild, resync and
  member repair use the member-level raw paths and copy ciphertext unchanged; metadata
  bitmaps stay unencrypted. This keeps snapshots and raw replica repair key-free beyond
  the Nexus.
- **CLI/CSI/Kubernetes**: `korsctl rvol create --encrypted` and `korsctl rvol info`
  (shows encryption and lineage ID); `korsctl key rewrap`; CSI `CreateVolume` parameter
  `encrypted: "true"` (inherited for restores; conflicting values return
  `InvalidArgument`/`AlreadyExists` as appropriate). `korslab-agent`, `korslab-csi` and
  `korsctl` gain `--kek-file`; Kubernetes manifests mount the KEK from a Secret and the
  sample StorageClass documents the `encrypted` parameter.
- **Verification**: CUnit `test_crypto` uses NIST AES-256-XTS vectors and checks
  per-LBA 4 KiB tweaks, round-trip and wrong-key divergence. Nexus tests check that
  members hold ciphertext rather than plaintext, reads return plaintext, replication and
  rebuild copy ciphertext, and a restored snapshot decrypts with the inherited DEK. Go
  tests cover key wrap/unwrap with AAD and wrong-KEK rejection, lineage inheritance and
  mismatch errors, key cleanup, agent key handoff and wipe on stop, and CSI/CLI
  parameters. `scripts/test-csi.sh` runs the data planes/agents/CSI with a temporary KEK,
  creates an encrypted volume, writes and reads data, snapshots and restores it, and
  checks the local shard image does not contain the known plaintext pattern; a wrong KEK
  must fail to start the Nexus.

## M11 detail: end-to-end CRC and read repair from a peer

Phase 2 already stores a CRC32C per 4 KiB data block in each shard's BIR: the pool
computes it over the exact bytes a replica receives (ciphertext for encrypted volumes)
and verifies every read against it, returning `-EIO` on a mismatch. NVMe/TCP transport
digests cover the wire. M11 completes the end-to-end read path in the Nexus: a replica
that fails verification is repaired in place from another in-sync copy instead of being
ejected for every read error. A background scrubber for cold extents is left for Phase 3.

- **Integrity boundary**: the Nexus encrypts first, then fans out ciphertext. Each
  replica's pool computes the BIR CRC32C over the received ciphertext (the arrival check)
  and verifies it on every read. The Nexus never stores or reads plaintext from a shard.
  Metadata bitmaps keep their own CRCs.
- **Read path**: reads stay local-first and only use in-sync members. If a member reports
  a CRC or other member fault and another in-sync member serves the read, the Nexus takes
  the range write lock, re-reads one good ciphertext copy under that lock (so a concurrent
  write cannot race the repair), and writes it with `FUA` back to each failed in-sync
  member. A successful in-place repair keeps the member in `IN_SYNC` with no degraded
  grain. A repair write that fails falls back to the existing ejection commit and
  degraded-bitmap mark. If every in-sync member fails, the read fails and the in-sync set
  is left unchanged, as before.
- **Recovery and rebuild**: `nvx_nexus_start` intent resync, rebuild and similar
  exclusive operations keep the existing failover behavior (`repair=false`) because they
  run with writes drained and hold the control lock; they rebuild the bad member from a
  peer rather than repairing it in place.
- **Stats and observability**: `nvx_nexus_stats` gains `read_repairs` (successful in-place
  repairs), `read_repair_failures` (failed repair writes followed by ejection) and
  `read_repair_bytes`; `nvx_rvol_info` exposes them. `read_failovers` continues to count
  reads served by another in-sync member; `ejections` counts fallback ejections.
- **Verification**: CUnit `test_pool` already proves silent data corruption fails BIR CRC
  verification. `test_nexus` adds a simulated corrupt-block flag: a local and a remote
  corrupted member are repaired in place (bytes restored, member stays in sync, stats
  updated), an encrypted volume repairs ciphertext and still decrypts correctly, and a
  member whose repair write fails is ejected as before. The randomized replication model
  continues to enforce that every read is served by an in-sync member and every in-sync
  copy converges after repairs.
