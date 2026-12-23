#!/usr/bin/env bash
# Phase 3.4 end-to-end: distributed snapshot hardening (spec 5.10).
#
#   1. etcd; five nodes A..E (pool, data plane and agent each)
#   2. vol1 (2 GiB, 2 copies, 8 PGs) with data in every 256 MiB segment
#   3. crash consistency across PGs: a writer fills 1 MiB chunks in order across a
#      segment (PG) boundary, rate-limited, while the snapshot is taken; the restored
#      image holds a prefix of the chunks (at most one partly written), never a hole
#   4. snapshot while a PG rebuilds: a member is killed, misses writes, comes back and
#      rebuilds slowly; the snapshot leaves that member out of every PG it is rebuilding
#      (it is in sync with the Nexus's barrier view), and the restore reads back exactly
#      the data at the snapshot
#   5. partial failure: one member's data plane is frozen during the snapshot; the
#      snapshot still becomes ready (degraded, every PG keeps a copy), the frozen member
#      is listed for cleanup, deletes whatever it took once it runs again, and a restore
#      reads back correctly and is brought back to 2 copies by the rebalancer
#   6. owner loss: the Nexus node's agent stops right after a snapshot is requested; the
#      Nexus fails over, the snapshot is failed by another agent after
#      --snapshot-reap-after, every member cleans up and the name can be used again
#   7. delete everything: no snapshot, shard or record left on any node
#
# NVX_CORES="a b c d e host" (default "1 2 3 4 5 6").
#   scripts/test-snapshot.sh [workdir]      default workdir: build/snapshot-test
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SPDK="$ROOT/third_party/spdk"
BUILD="$ROOT/build"
WORK="${1:-$BUILD/snapshot-test}"
read -r CA CB CC CD CE CH <<<"${NVX_CORES:-1 2 3 4 5 6}"
if [[ "${NVX_HUGE:-0}" == 1 ]]; then NOHUGE=(); else NOHUGE=(--no-huge); fi
export LD_LIBRARY_PATH="$SPDK/build/lib:$SPDK/dpdk/build/lib:$SPDK/isa-l/.libs:$SPDK/isa-l-crypto/.libs${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
ETCD_BIN="${NVX_ETCD_BIN:-$ROOT/.tools/bin/etcd}"
EP=127.0.0.1:23794
NQN=nqn.2026-12.io.korslab
NODES=(a b c d e)
VOL_MB=2048
SEG_MB=256
PGS=8
REAP=60s
declare -A PORT=([a]=4450 [b]=4451 [c]=4452 [d]=4453 [e]=4454) \
  CORE=([a]=$CA [b]=$CB [c]=$CC [d]=$CD [e]=$CE) PID=() AGENT=()
STARTED=()
ETCD_PID=""
WRITER=""

cleanup() {
  [[ -n "$WRITER" ]] && kill "$WRITER" 2>/dev/null
  for n in "${NODES[@]}"; do
    [[ -n "${AGENT[$n]:-}" ]] && kill -CONT "${AGENT[$n]}" 2>/dev/null && kill "${AGENT[$n]}" 2>/dev/null
    [[ -n "${PID[$n]:-}" ]] && kill -CONT "${PID[$n]}" 2>/dev/null && kill -9 "${PID[$n]}" 2>/dev/null
  done
  [[ -n "$ETCD_PID" ]] && kill "$ETCD_PID" 2>/dev/null
  wait 2>/dev/null
  for p in "${STARTED[@]}"; do rm -f -- /dev/shm/*_trace.pid"$p"; done
  true
}
trap cleanup EXIT
step() { printf '\n== %s\n' "$*"; }
fail() {
  echo "FAILED: $*"
  ctl rvol info vol1 2>/dev/null | sed 's/^/  /'
  for n in "${NODES[@]}"; do echo "--- agent $n"; tail -12 "$WORK/agent-$n.log" 2>/dev/null; done
  for n in "${NODES[@]}"; do echo "--- data plane $n"; grep -E 'nvx_rvol|ERROR' "$WORK/$n.log" 2>/dev/null | tail -8; done
  exit 1
}
rpc() { local n=$1; shift; "$ROOT/scripts/rpc_call.py" -s "$WORK/$n.sock" "$@"; }
ctl() { "$BUILD/korsctl" --etcd "$EP" "$@"; }
vol() {
  ctl --json rvol info "$1" 2>/dev/null |
    python3 -c "import json,sys; v=json.load(sys.stdin); print(eval(sys.argv[1]))" "$2"
}
# snap NAME PYEXPR: evaluate PYEXPR on the snapshot record (as s), read from etcd.
snap() {
  ETCDCTL_API=3 "${ETCD_BIN%/etcd}/etcdctl" --endpoints "$EP" get --print-value-only \
    "/korslab/v1/snapshots/$(snap_uuid "$1")" 2>/dev/null |
    python3 -c "import json,sys; s=json.load(sys.stdin); print(eval(sys.argv[1]))" "$2"
}
snap_uuid() {
  ETCDCTL_API=3 "${ETCD_BIN%/etcd}/etcdctl" --endpoints "$EP" get --print-value-only "/korslab/v1/snapshotnames/$1"
}
snap_gone() { [[ -z "$(snap_uuid "$1" 2>/dev/null)" ]]; }
snap_state() { [[ "$(snap "$1" 's["state"]')" == "$2" ]]; }
dpinfo() {
  rpc "$1" nvx_rvol_info "{\"name\":\"$2\"}" 2>/dev/null |
    python3 -c "import json,sys; r=json.load(sys.stdin); print(eval(sys.argv[1]))" "$3"
}
all_sync() {
  [[ "$(vol "$1" 'all(sorted(p["in_sync"]) == sorted(p.get("members") or []) and not p.get("pending")
    and len(p["in_sync"]) == v["replicas"] for p in v["PGs"])')" == True ]]
}
state_ready() { ctl rvol list | awk -v n="$1" '$1==n && / ready /{ok=1} END{exit !ok}'; }
vol_gone() { ! ctl rvol info "$1" >/dev/null 2>&1; }
node_down() { ctl node list | awk -v n="$1" '$1==n && $3=="DOWN"{ok=1} END{exit !ok}'; }
node_up() { ctl node list | awk -v n="$1" '$1==n && $3=="up"{ok=1} END{exit !ok}'; }
wait_for() {
  local t=$1 what=$2; shift 2
  for _ in $(seq $((t * 4))); do
    "$@" >/dev/null 2>&1 && return 0
    sleep 0.25
  done
  fail "timed out after ${t}s waiting for: $what"
}
local_snap_gone() { ! rpc "$1" nvx_vol_list | grep -q "snap-$2"; }

start_dp() {
  local n=$1
  rm -f -- "$WORK/$n.sock"
  "$BUILD/korslab-dataplane" "${NOHUGE[@]}" -s 1024 -r "$WORK/$n.sock" -m "$(printf '0x%x' $((1 << ${CORE[$n]})))" \
    >>"$WORK/$n.log" 2>&1 &
  PID[$n]=$!; STARTED+=("$!")
  for _ in $(seq 100); do
    [[ -S "$WORK/$n.sock" ]] && rpc "$n" spdk_get_version >/dev/null 2>&1 && break
    kill -0 "${PID[$n]}" 2>/dev/null || { tail -20 "$WORK/$n.log"; fail "node $n died"; }
    sleep 0.1
  done
  rpc "$n" nvx_pool_open "{\"path\":\"$WORK/$n.img\"}" >/dev/null
}
start_agent() {
  local n=$1
  "$BUILD/korslab-agent" --etcd "$EP" --id "node-$n" --rack "rack-$n" --addr "127.0.0.1:${PORT[$n]}" \
    --rpc "$WORK/$n.sock" --commit-socket "$WORK/$n.agent.sock" --pr-dir "$WORK/$n.pr" --ttl 3s \
    --down-out-interval 10m --rebuild-qos-mbps 2 --snapshot-reap-after "$REAP" \
    >>"$WORK/agent-$n.log" 2>&1 &
  AGENT[$n]=$!
}
stop_agent() { kill "${AGENT[$1]}"; wait "${AGENT[$1]}" 2>/dev/null || true; AGENT[$1]=""; }
kill_dp() { kill -9 "${PID[$1]}"; wait "${PID[$1]}" 2>/dev/null || true; PID[$1]=""; }

mkdir -p "$WORK"
cd "$WORK"
rm -f -- ./*.img ./*.log ./*.bin ./*.json ./*.sock
rm -f -r -- etcd-data ./*.pr

client_json() {
  cat >"init-$1.json" <<JSON
{"subsystems":[{"subsystem":"bdev","config":[{"method":"bdev_nvme_set_options","params":{"enable_flush":true}},
 {"method":"bdev_nvme_attach_controller",
 "params":{"name":"Nvme0","trtype":"tcp","adrfam":"ipv4","traddr":"127.0.0.1","trsvcid":"${PORT[$2]}","subnqn":"$NQN:vol-$1"}}]}]}
JSON
}
hostcore() { printf '0x%x' $((1 << CH)); }
dd_to() {  # dd_to VOLUME FILE SEEK_MB [QD]
  "$SPDK/build/bin/spdk_dd" "${NOHUGE[@]}" -s 512 -m "$(hostcore)" --json "init-$1.json" --if "$2" --ob Nvme0n1 \
    --bs 1048576 --seek "$3" --qd "${4:-2}" >"dd-$1.log" 2>&1 && ! grep -q 'print_completion.*qid:[1-9]' "dd-$1.log"
}
dd_from() {
  "$SPDK/build/bin/spdk_dd" "${NOHUGE[@]}" -s 512 -m "$(hostcore)" --json "init-$1.json" --ib Nvme0n1 --of "$2" \
    --bs 1048576 --skip "$3" --count "$4" >"dd-$1.log" 2>&1 || { tail -20 "dd-$1.log"; fail "read $1 over NVMe/TCP"; }
}
put() {  # put NAME MB SEEK_MB
  head -c "$(($2 << 20))" /dev/urandom >"$1.bin"
  dd_to vol1 "$1.bin" "$3" || { tail -20 dd-vol1.log; fail "write $1 over NVMe/TCP"; }
  dd if="$1.bin" of=expected.bin bs=1M seek="$3" conv=notrunc status=none
}
expect() {  # expect VOLUME MB REFERENCE
  dd_from "$1" rb.bin 0 "$2"
  cmp -n "$(($2 << 20))" rb.bin "$3" || fail "$1 read-back differs from $3"
  echo "  $1 [0, $2 MiB) reads back correctly"
}
use_nexus() { local nx; nx=$(vol vol1 'v["nexus_node"]'); VIA=${nx#node-}; client_json vol1 "$VIA"; }
# restore SNAP VOLUME REFERENCE: restore, wait until ready, compare, then delete it.
restore_check() {
  ctl rvol create --name "$2" --size "${VOL_MB}MiB" --snapshot "$1" | sed 's/^/  /'
  wait_for 90 "$2 ready" state_ready "$2"
  local nx; nx=$(vol "$2" 'v["nexus_node"]')
  client_json "$2" "${nx#node-}"
  expect "$2" "$VOL_MB" "$3"
}

step "1. etcd and five nodes A..E"
"$ETCD_BIN" --data-dir etcd-data --name t --listen-client-urls "http://$EP" --advertise-client-urls "http://$EP" \
  --listen-peer-urls http://127.0.0.1:23804 --initial-advertise-peer-urls http://127.0.0.1:23804 \
  --initial-cluster t=http://127.0.0.1:23804 --log-level error >etcd.log 2>&1 &
ETCD_PID=$!
wait_for 20 "etcd" ctl node list
for n in "${NODES[@]}"; do
  "$BUILD/korslab-disk" format "$n.img" --size 12G --tier0 --ring-mb 64 --meta-mb 256 --label "node-$n" --yes >/dev/null
  "$BUILD/korslab-disk" pool-create "$n.img" >/dev/null
  start_dp "$n"
  start_agent "$n"
done
nodes_up() { [[ "$(ctl node list | awk '$3=="up"{n++} END{print n+0}')" == 5 ]]; }
wait_for 20 "five nodes up" nodes_up

step "2. vol1: 2 copies, $PGS PGs, data in every segment"
ctl rvol create --name vol1 --size "${VOL_MB}MiB" --replicas 2 --pg-count "$PGS" | sed 's/^/  /'
wait_for 90 "vol1 ready" state_ready vol1
wait_for 90 "every PG in sync" all_sync vol1
use_nexus
truncate -s "${VOL_MB}M" expected.bin
for s in $(seq 0 $((VOL_MB / SEG_MB - 1))); do put "seg$s" 16 $((s * SEG_MB + 64)); done
expect vol1 "$VOL_MB" expected.bin

step "3. crash consistency: in-order writes across a PG boundary while the snapshot is taken"
# The first segment boundary whose two segments map to different PGs (the Nexus's Jump
# Hash over FNV-1a/splitmix64 of the layout key, as placement.SegmentToPG).
BOUNDARY=$(python3 - "$(vol vol1 'v.get("layout_uuid") or v["uuid"]')" "$PGS" "$((VOL_MB / SEG_MB))" <<'EOF2'
import sys
M = (1 << 64) - 1
def fnv(b):
    h = 0xcbf29ce484222325
    for c in b:
        h = ((h ^ c) * 0x100000001b3) & M
    return h
def mix(z):
    z = ((z ^ (z >> 30)) * 0xbf58476d1ce4e5b9) & M
    z = ((z ^ (z >> 27)) * 0x94d049bb133111eb) & M
    return z ^ (z >> 31)
def jump(key, n):
    b, j = -1, 0
    while j < n:
        b = j
        key = (key * 2862933555777941757 + 1) & M
        j = int((b + 1) * (float(1 << 31) / float((key >> 33) + 1)))
    return b
uuid, pgs, segs = sys.argv[1].encode(), int(sys.argv[2]), int(sys.argv[3])
pg = [jump(mix((fnv(uuid) + s * 0x9e3779b97f4a7c15) & M), pgs) for s in range(segs)]
print(next(s + 1 for s in range(segs - 1) if pg[s] != pg[s + 1]))
EOF2
)
CHUNKS=48
START=$((BOUNDARY * SEG_MB - CHUNKS / 2)) # chunks 0..23 before the boundary, 24..47 after
echo "  segments $((BOUNDARY - 1)) and $BOUNDARY are in different PGs; writing [$START, $((START + CHUNKS))) MiB"
python3 -c "
import sys
with open('ordered.bin', 'wb') as f:
    for i in range($CHUNKS):
        f.write(bytes([i + 1]) * (1 << 20))"
ctl rvol qos vol1 --max-bw-mbps 4 | sed 's/^/  /'
( dd_to vol1 ordered.bin "$START" 1 ) & WRITER=$!
sleep 4
SNAP_OUT=$(ctl rvol snapshot --volume vol1 --name cc) || fail "snapshot cc: $SNAP_OUT"
echo "  $SNAP_OUT"
wait "$WRITER" || fail "ordered writer failed"; WRITER=""
ctl rvol qos vol1 --max-bw-mbps 0 | sed 's/^/  /'
dd if=ordered.bin of=expected.bin bs=1M seek="$START" conv=notrunc status=none
ctl rvol create --name cc-r --size "${VOL_MB}MiB" --snapshot cc | sed 's/^/  /'
wait_for 90 "cc-r ready" state_ready cc-r
NX=$(vol cc-r 'v["nexus_node"]'); client_json cc-r "${NX#node-}"
dd_from cc-r cc.bin "$START" "$CHUNKS"
python3 - "$CHUNKS" <<'EOF' || fail "the restored image is not a prefix of the in-order writes"
import sys
n = int(sys.argv[1])
data = open("cc.bin", "rb").read()
kinds = []
for i in range(n):
    c = data[i << 20:(i + 1) << 20]
    kinds.append("N" if c == bytes([i + 1]) * len(c) else "Z" if c == bytes(len(c)) else "P")
s = "".join(kinds)
k = s.find("Z") if "Z" in s else n
ok = all(x == "N" for x in s[:max(0, k - 1)]) and all(x == "Z" for x in s[k:]) and s.count("P") <= 1
print(f"  restored chunks: {s} (snapshot after chunk {k} of {n}; PG boundary at chunk 24)")
sys.exit(0 if ok else 1)
EOF
ctl rvol delete cc-r | sed 's/^/  /'
ctl rvol snapshot-delete cc | sed 's/^/  /'
wait_for 30 "cc-r gone" vol_gone cc-r
wait_for 30 "snapshot cc gone" snap_gone cc
expect vol1 "$VOL_MB" expected.bin

step "4. snapshot while a PG rebuilds: the rebuilding member is left out of that PG"
NEXUS_NODE=$(vol vol1 'v["nexus_node"]')
VICTIM_NODE=$(vol vol1 "next(m['node'] for m in v['members'] if m['node'] != '$NEXUS_NODE')")
VICTIM=${VICTIM_NODE#node-}
VICTIM_ID=$(vol vol1 "next(m['id'] for m in v['members'] if m['node'] == '$VICTIM_NODE')")
stop_agent "$VICTIM"
kill_dp "$VICTIM"
wait_for 15 "node $VICTIM_NODE DOWN" node_down "$VICTIM_NODE"
for s in $(seq 0 $((VOL_MB / SEG_MB - 1))); do put "miss$s" 16 $((s * SEG_MB + 128)); done
start_dp "$VICTIM"
start_agent "$VICTIM"
wait_for 30 "node $VICTIM_NODE back" node_up "$VICTIM_NODE"
rebuilding() {
  [[ "$(dpinfo "$VIA" vol1 "sum(1 for pg in r['pgs'] for m in pg if m['id'] == $VICTIM_ID and m['state'] == 'rebuilding')")" -ge 1 ]]
}
wait_for 60 "member $VICTIM_ID rebuilding" rebuilding
REBUILDING_PGS=$(dpinfo "$VIA" vol1 "[i for i, pg in enumerate(r['pgs']) for m in pg if m['id'] == $VICTIM_ID and m['state'] != 'in_sync']")
echo "  member $VICTIM_ID ($VICTIM_NODE) not in sync in PGs $REBUILDING_PGS"
cp expected.bin rb-snap.bin
SNAP_OUT=$(ctl rvol snapshot --volume vol1 --name rb) || fail "snapshot rb: $SNAP_OUT"
echo "  $SNAP_OUT"
put after-rb 16 300
for pg in $(tr -d '[],' <<<"$REBUILDING_PGS"); do
  [[ "$(snap rb "$VICTIM_ID in s['pg_in_sync'][$pg]")" == False ]] || fail "rebuilding member $VICTIM_ID trusted for PG $pg"
done
echo "  snapshot layout: $(snap rb 's["pg_in_sync"]')"
restore_check rb rb-r rb-snap.bin
ctl rvol delete rb-r | sed 's/^/  /'
wait_for 60 "rb-r gone" vol_gone rb-r
wait_for 240 "vol1 back in sync" all_sync vol1
expect vol1 "$VOL_MB" expected.bin

step "5. partial failure: a frozen member is left out, cleaned up, and copies are restored"
FROZEN_NODE=$(vol vol1 "next(m['node'] for m in v['members'] if m['node'] != '$NEXUS_NODE' and m['node'] != '$VICTIM_NODE')")
FROZEN=${FROZEN_NODE#node-}
cp expected.bin pf-snap.bin
kill -STOP "${PID[$FROZEN]}"
SNAP_OUT=$(ctl rvol snapshot --volume vol1 --name pf --wait 3m) || { kill -CONT "${PID[$FROZEN]}"; fail "snapshot pf: $SNAP_OUT"; }
kill -CONT "${PID[$FROZEN]}"
echo "$SNAP_OUT" | sed 's/^/  /'
[[ "$(snap pf 's.get("degraded", False)')" == True ]] || fail "snapshot pf is not degraded"
[[ "$(snap pf "any(m['node'] == '$FROZEN_NODE' for m in s['members'])")" == False ]] || fail "frozen member is part of the image"
UUID_PF=$(snap_uuid pf)
cleanup_done() { [[ "$(snap pf 'len(s.get("cleanup") or [])')" == 0 ]]; }
wait_for 120 "cleanup of $FROZEN_NODE finished" cleanup_done
wait_for 30 "no local snapshot of pf on $FROZEN_NODE" local_snap_gone "$FROZEN" "$UUID_PF"
wait_for 120 "vol1 back in sync" all_sync vol1
restore_check pf pf-r pf-snap.bin
wait_for 300 "pf-r repaired to 2 copies in every PG" all_sync pf-r
expect pf-r "$VOL_MB" pf-snap.bin
echo "  pf-r: every PG has 2 in-sync copies again"

step "6. owner loss: the Nexus agent stops during the snapshot; another agent fails it"
OWNER_NODE=$(vol vol1 'v["nexus_node"]')
OWNER=${OWNER_NODE#node-}
kill -STOP "${AGENT[$OWNER]}"
ctl rvol snapshot --volume vol1 --name ol --wait 0 | sed 's/^/  /'
wait_for 20 "owner $OWNER_NODE DOWN" node_down "$OWNER_NODE"
nexus_not() { [[ "$(vol vol1 'v["nexus_node"]')" != "$1" ]]; }
wait_for 60 "Nexus failed over" nexus_not "$OWNER_NODE"
wait_for 150 "snapshot ol failed by the reaper" snap_state ol failed
echo "  ol: $(snap ol 's["error"]')"
kill -CONT "${AGENT[$OWNER]}"
wait_for 30 "owner node back" node_up "$OWNER_NODE"
wait_for 60 "failed snapshot ol cleaned up everywhere" snap_gone ol
SNAP_OUT=$(ctl rvol snapshot --volume vol1 --name ol) || fail "snapshot ol again: $SNAP_OUT"
echo "  name reused: $SNAP_OUT"
use_nexus
exported() { rpc "$1" nvmf_get_subsystems | grep -q "vol-$2"; }
wait_for 60 "vol1 exported on node-$VIA" exported "$VIA" vol1
expect vol1 "$VOL_MB" expected.bin

step "7. delete everything"
UUIDS=$(for v in vol1 pf-r; do vol "$v" 'v["uuid"]'; done | paste -sd'|')
for s in rb pf ol; do ctl rvol snapshot-delete "$s" | sed 's/^/  /'; done
for v in pf-r vol1; do ctl rvol delete "$v" | sed 's/^/  /'; done
for v in pf-r vol1; do wait_for 60 "$v gone" vol_gone "$v"; done
for s in rb pf ol; do wait_for 60 "snapshot $s gone" snap_gone "$s"; done
for n in "${NODES[@]}"; do
  wait_for 60 "node $n: no shard or snapshot left" bash -c "! \"$ROOT/scripts/rpc_call.py\" -s \"$WORK/$n.sock\" nvx_vol_list | grep -qE 's-($UUIDS)|snap-'"
done
echo "  no snapshot, shard or record left"

echo
echo "SNAPSHOT TEST PASSED"
