# Phase 2 plan: replicated block

Spec: sections 5.5-5.8 (in-sync set, bitmaps, reads, rebuild), 6 (digests), 10.1 (PR fencing),
10.2 (end-to-end CRC), 12.1 (verification). Phase 2 keeps `pg_count` as the spec derives it but every
PG of a volume gets the same member set; striping across different nodes is Phase 3.

Each milestone ends with unit or crash tests that fail when its rule is broken, and is committed on its own.

| # | Milestone | What it proves | Test |
|---|---|---|---|
| M1 ✅ | **Replicated Nexus engine** (`nexus.c`): PG member sets, write fan-out to every in-sync member, ack only after all complete, eject a failed member through a membership commit (stand-in for the etcd CAS) *before* the ack, fence on a failed commit, reads only from in-sync members (local first), degraded bitmap per out member, rejoin + rebuild of degraded grains, full rebuild of a fresh member | the single-writer in-sync rules of 5.5/5.7 | randomized fault-injection model test: every acked write is on every in-sync member; no read is ever served by a member outside the in-sync set |
| M2 ✅ | **Persistent write-intent and degraded bitmaps** on the replicas (hidden 4.25 GiB thin range at the front of each member, so grow never moves it; `opts.persist`, `sds_nexus_start`, `sds_nexus_tick`) | 5.6: a Nexus crash or restart loses neither in-flight write divergence nor rebuild state | crash cycles with the Nexus killed between member writes; resync makes members identical |
| M3 | **Remote replica target**: NVMe/TCP initiator on the pool worker (`spdk_nvme`, HDGST/DDGST on), asynchronous fan-out (submit to all members, then poll), `io_timeout` | writes reach other nodes in parallel | two and three data-plane processes on one machine; then dev-22 |
| M4 | **Control plane**: volume and PG records in etcd (5.3), HRW placement with R=3 on create, in-sync CAS conditioned on the volume generation, agent pushes the PG table to the data plane | the commit in M1 becomes a real etcd CAS | Go tests against a real etcd |
| M5 | **Fencing and Nexus failover**: NVMe persistent reservations keyed by generation (PTPL), write-intent resync before serving I/O | 10.1: a stale Nexus can never write | partition tests |
| M6 | **Node-failure rebuild**: DOWN after 15 s, `down_out_interval`, replacement member via HRW, copy of allocated extents + catch-up, per-node rebuild limits and QoS cap | 5.8 | kill a node under load, verify rebuild and data |
| M7 | **End-to-end and Jepsen-style tests** on 3 nodes | 12.1: no acked write lost, no stale read | `make e2e-repl` |

Later Phase 2 items, after M7: end-to-end CRC (10.2) with read repair from a peer, quota and QoS leases,
Nexus-side AES-256-XTS, CSI (RWO).
