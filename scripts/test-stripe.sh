#!/usr/bin/env bash
# Phase 3.1 end-to-end: striped volumes. Each PG of one volume lives on its own nodes.
#
#   1. etcd; five nodes A..E (pool, data plane and agent each)
#   2. korsctl rvol create vol1 (2 GiB, 2 copies, 8 PGs): the PGs spread over at least
#      four nodes, etcd and the Nexus agree on every PG's member set
#   3. data written in every 256 MiB segment through the Nexus reads back
#   4. online expand to 4 GiB: the volume keeps its 8 PGs (a striped volume never moves
#      segments); the new range works and the old data is unchanged
#   5. kill a non-Nexus member node: after the grace period every PG it hosted gets its
#      own replacement (on other nodes), reaches in-sync, the failed member is retired,
#      and all data reads back
#   6. snapshot vol1 and restore it as vol2: vol2 keeps vol1's per-PG layout and reads
#      back the snapshot's data
#   7. delete the snapshot, then both volumes: no snapshot, shard or record left
#
# NVX_CORES="a b c d e host" (default "1 2 3 4 5 6").
#   scripts/test-stripe.sh [workdir]      default workdir: build/stripe-test
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SPDK="$ROOT/third_party/spdk"
BUILD="$ROOT/build"
WORK="${1:-$BUILD/stripe-test}"
read -r CA CB CC CD CE CH <<<"${NVX_CORES:-1 2 3 4 5 6}"
if [[ "${NVX_HUGE:-0}" == 1 ]]; then NOHUGE=(); else NOHUGE=(--no-huge); fi
export LD_LIBRARY_PATH="$SPDK/build/lib:$SPDK/dpdk/build/lib:$SPDK/isa-l/.libs:$SPDK/isa-l-crypto/.libs${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
ETCD_BIN="${NVX_ETCD_BIN:-$ROOT/.tools/bin/etcd}"
EP=127.0.0.1:23792
NQN=nqn.2026-12.io.korslab
NODES=(a b c d e)
VOL_MB=2048
BIG_MB=4096
SEG_MB=256
PGS=8
GRACE=15s
declare -A PORT=([a]=4430 [b]=4431 [c]=4432 [d]=4433 [e]=4434) \
  CORE=([a]=$CA [b]=$CB [c]=$CC [d]=$CD [e]=$CE) PID=() AGENT=()
STARTED=()
ETCD_PID=""

cleanup() {
  for n in "${NODES[@]}"; do
    [[ -n "${AGENT[$n]:-}" ]] && kill "${AGENT[$n]}" 2>/dev/null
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
  for n in "${NODES[@]}"; do echo "--- agent $n"; tail -10 "$WORK/agent-$n.log" 2>/dev/null; done
  for n in "${NODES[@]}"; do echo "--- data plane $n"; grep -E 'nvx_rvol|ERROR' "$WORK/$n.log" 2>/dev/null | tail -8; done
  exit 1
}
rpc() { local n=$1; shift; "$ROOT/scripts/rpc_call.py" -s "$WORK/$n.sock" "$@"; }
ctl() { "$BUILD/korsctl" --etcd "$EP" "$@"; }

# vol NAME PYEXPR: evaluate PYEXPR on `korsctl --json rvol info NAME` (as v).
vol() {
  ctl --json rvol info "$1" 2>/dev/null |
    python3 -c "import json,sys; v=json.load(sys.stdin); print(eval(sys.argv[1]))" "$2"
}
# dpinfo NODE NAME PYEXPR: evaluate PYEXPR on that data plane's nvx_rvol_info (as r).
dpinfo() {
  rpc "$1" nvx_rvol_info "{\"name\":\"$2\"}" 2>/dev/null |
    python3 -c "import json,sys; r=json.load(sys.stdin); print(eval(sys.argv[1]))" "$3"
}
pg_sets() { vol "$1" '[sorted(p.get("members") or []) for p in v["PGs"]]'; }
all_sync() {
  [[ "$(vol "$1" 'all(sorted(p["in_sync"]) == sorted(p.get("members") or []) and not p.get("pending")
    and len(p["in_sync"]) == v["replicas"] for p in v["PGs"])')" == True ]]
}
state_ready() { ctl rvol list | awk -v n="$1" '$1==n && / ready /{ok=1} END{exit !ok}'; }
applied() { [[ "$(vol vol1 'v.get("applied_size_bytes", 0) >> 20')" == "$1" ]]; }
vol_gone() { ! ctl rvol info "$1" >/dev/null 2>&1; }
snap_ready() { [[ -n "$SNAP_OUT" ]]; }
wait_for() {  # wait_for seconds description command...
  local t=$1 what=$2; shift 2
  for _ in $(seq $((t * 4))); do
    "$@" >/dev/null 2>&1 && return 0
    sleep 0.25
  done
  fail "timed out after ${t}s waiting for: $what"
}
node_down() { ctl node list | awk -v n="$1" '$1==n && $3=="DOWN"{ok=1} END{exit !ok}'; }
victim_retired() {
  [[ "$(vol vol1 "any(m['node'] == '$VICTIM_NODE' for m in v['members'])")" == False ]]
}
shard_gone() { ! rpc "$1" nvx_vol_list | grep -q "s-$2"; }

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
    --down-out-interval "$GRACE" --rebuild-inbound 4 --rebuild-outbound 4 --rebuild-qos-mbps 200 \
    >>"$WORK/agent-$n.log" 2>&1 &
  AGENT[$n]=$!
}
stop_agent() { kill "${AGENT[$1]}"; wait "${AGENT[$1]}" 2>/dev/null || true; AGENT[$1]=""; }
kill_dp() { kill -9 "${PID[$1]}"; wait "${PID[$1]}" 2>/dev/null || true; PID[$1]=""; }

mkdir -p "$WORK"
cd "$WORK"
rm -f -- ./*.img ./*.log ./*.bin ./*.json ./*.sock
rm -f -r -- etcd-data ./*.pr

# client_json VOLUME NODE: SPDK initiator config for VOLUME's Nexus on NODE.
client_json() {
  cat >"init-$1.json" <<JSON
{"subsystems":[{"subsystem":"bdev","config":[{"method":"bdev_nvme_set_options","params":{"enable_flush":true}},
 {"method":"bdev_nvme_attach_controller",
 "params":{"name":"Nvme0","trtype":"tcp","adrfam":"ipv4","traddr":"127.0.0.1","trsvcid":"${PORT[$2]}","subnqn":"$NQN:vol-$1"}}]}]}
JSON
}
hostcore() { printf '0x%x' $((1 << CH)); }
dd_to() {  # dd_to VOLUME FILE SEEK_MB
  "$SPDK/build/bin/spdk_dd" "${NOHUGE[@]}" -s 512 -m "$(hostcore)" --json "init-$1.json" --if "$2" --ob Nvme0n1 \
    --bs 1048576 --seek "$3" >dd.log 2>&1 && ! grep -q 'print_completion.*qid:[1-9]' dd.log
}
dd_from() {  # dd_from VOLUME FILE SKIP_MB COUNT_MB
  "$SPDK/build/bin/spdk_dd" "${NOHUGE[@]}" -s 512 -m "$(hostcore)" --json "init-$1.json" --ib Nvme0n1 --of "$2" \
    --bs 1048576 --skip "$3" --count "$4" >dd.log 2>&1 || { tail -20 dd.log; fail "read $1 over NVMe/TCP"; }
}
put() {  # put NAME MB SEEK_MB: random data into vol1, mirrored in expected.bin
  head -c "$(($2 << 20))" /dev/urandom >"$1.bin"
  dd_to vol1 "$1.bin" "$3" || { tail -20 dd.log; fail "write $1 over NVMe/TCP"; }
  dd if="$1.bin" of=expected.bin bs=1M seek="$3" conv=notrunc status=none
}
expect() {  # expect VOLUME MB [REFERENCE]
  dd_from "$1" rb.bin 0 "$2"
  cmp -n "$(($2 << 20))" rb.bin "${3:-expected.bin}" || fail "$1 read-back differs"
  echo "  $1 [0, $2 MiB) reads back correctly"
}

step "1. etcd and five nodes (pool, data plane, agent each)"
"$ETCD_BIN" --data-dir etcd-data --name t --listen-client-urls "http://$EP" --advertise-client-urls "http://$EP" \
  --listen-peer-urls http://127.0.0.1:23802 --initial-advertise-peer-urls http://127.0.0.1:23802 \
  --initial-cluster t=http://127.0.0.1:23802 --log-level error >etcd.log 2>&1 &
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
ctl node list | sed 's/^/  /'

step "2. korsctl rvol create vol1: 2 copies, $PGS PGs striped over the nodes"
ctl placement show --size "${VOL_MB}MiB" --replicas 2 --pg-count "$PGS" | sed 's/^/  /'
ctl rvol create --name vol1 --size "${VOL_MB}MiB" --replicas 2 --pg-count "$PGS" | sed 's/^/  /'
wait_for 90 "vol1 ready" state_ready vol1
wait_for 90 "every PG in sync" all_sync vol1
ctl rvol info vol1 | sed 's/^/  /'
[[ "$(vol vol1 'v["pg_count"]')" == "$PGS" ]] || fail "pg_count is not $PGS"
SPREAD=$(vol vol1 'len({i for p in v["PGs"] for i in p["members"]})')
(( SPREAD >= 4 )) || fail "vol1 uses only $SPREAD nodes, want at least 4 of 5"
[[ "$(vol vol1 'len({tuple(sorted(p["members"])) for p in v["PGs"]})')" -gt 1 ]] || fail "every PG has the same members"
NEXUS_NODE=$(vol vol1 'v["nexus_node"]')
VIA=${NEXUS_NODE#node-}
[[ " ${NODES[*]} " == *" $VIA "* ]] || fail "unexpected Nexus node: $NEXUS_NODE"
[[ "$(dpinfo "$VIA" vol1 'r["pg_count"]')" == "$PGS" ]] || fail "Nexus pg_count differs"
DP_SETS=$(dpinfo "$VIA" vol1 '[sorted(m["id"] for m in pg) for pg in r["pgs"]]')
[[ "$DP_SETS" == "$(pg_sets vol1)" ]] || fail "Nexus PG members $DP_SETS differ from etcd $(pg_sets vol1)"
echo "  striped over $SPREAD nodes; Nexus on $NEXUS_NODE; PG members $DP_SETS"
client_json vol1 "$VIA"

step "3. data in every ${SEG_MB} MiB segment through vol1"
truncate -s "${BIG_MB}M" expected.bin
for s in $(seq 0 $((VOL_MB / SEG_MB - 1))); do
  put "seg$s" 32 $((s * SEG_MB + 100))
done
expect vol1 "$VOL_MB"

step "4. online expand to ${BIG_MB} MiB: the PG count stays $PGS"
ctl rvol expand vol1 "${BIG_MB}MiB" | sed 's/^/  /'
wait_for 60 "Nexus grown to ${BIG_MB} MiB" applied "$BIG_MB"
[[ "$(vol vol1 'v["pg_count"]')" == "$PGS" ]] || fail "etcd pg_count changed on expand"
[[ "$(dpinfo "$VIA" vol1 'r["pg_count"]')" == "$PGS" ]] || fail "Nexus pg_count changed on expand"
[[ "$(dpinfo "$VIA" vol1 'r["size_mb"]')" == "$BIG_MB" ]] || fail "Nexus size is not $BIG_MB MiB"
put grown 64 $((BIG_MB - 512))
expect vol1 "$BIG_MB"

step "5. kill a member node: each PG it hosted gets its own replacement"
VICTIM_NODE=$(vol vol1 "next(m['node'] for m in v['members'] if m['node'] != '$NEXUS_NODE')")
VICTIM_ID=$(vol vol1 "next(m['id'] for m in v['members'] if m['node'] == '$VICTIM_NODE')")
VICTIM=${VICTIM_NODE#node-}
AFFECTED=$(vol vol1 "[pg for pg, p in enumerate(v['PGs']) if $VICTIM_ID in p['members']]")
echo "  victim $VICTIM_NODE (member $VICTIM_ID) hosts PGs $AFFECTED"
[[ "$AFFECTED" != "[]" ]] || fail "victim hosts no PG"
stop_agent "$VICTIM"
kill_dp "$VICTIM"
wait_for 15 "node $VICTIM_NODE DOWN" node_down "$VICTIM_NODE"
put during 32 1000
expect vol1 "$BIG_MB"
wait_for 150 "every PG back to 2 in-sync members" all_sync vol1
wait_for 30 "failed member retired" victim_retired
TARGETS=$(vol vol1 "sorted({next(m['node'] for m in v['members'] if m['id'] == i) for pg in $AFFECTED
  for i in v['PGs'][pg]['members']} - {'$NEXUS_NODE'})")
echo "  replacements done; affected PGs now on $TARGETS (besides the Nexus node)"
ctl rvol info vol1 | sed 's/^/  /'
DP_SETS=$(dpinfo "$VIA" vol1 '[sorted(m["id"] for m in pg) for pg in r["pgs"]]')
[[ "$DP_SETS" == "$(pg_sets vol1)" ]] || fail "Nexus PG members $DP_SETS differ from etcd $(pg_sets vol1)"
expect vol1 "$BIG_MB"

step "6. snapshot vol1, restore it as vol2 with the same per-PG layout"
SNAP_OUT=$(ctl rvol snapshot --volume vol1 --name snap1) || fail "snapshot: $SNAP_OUT"
echo "  $SNAP_OUT"
cp expected.bin snap.bin
put after 32 200
ctl rvol create --name vol2 --size "${BIG_MB}MiB" --snapshot snap1 | sed 's/^/  /'
wait_for 90 "vol2 ready" state_ready vol2
wait_for 90 "vol2 PGs in sync" all_sync vol2
[[ "$(vol vol2 'v["pg_count"]')" == "$PGS" ]] || fail "vol2 pg_count differs"
V2_NEXUS=$(vol vol2 'v["nexus_node"]')
client_json vol2 "${V2_NEXUS#node-}"
expect vol2 "$BIG_MB" snap.bin
expect vol1 "$BIG_MB"

step "7. delete the snapshot and both volumes: every shard, snapshot and record gone"
UUID1=$(vol vol1 'v["uuid"]')
UUID2=$(vol vol2 'v["uuid"]')
SNAP_UUID=$(sed -nE 's/^snapshot snap1 \(([0-9a-f-]{36})\).*/\1/p' <<<"$SNAP_OUT")
[[ -n "$SNAP_UUID" ]] || fail "no snapshot uuid in '$SNAP_OUT'"
ctl rvol snapshot-delete snap1 | sed 's/^/  /'
for n in "${NODES[@]}"; do
  [[ "$n" == "$VICTIM" ]] && continue
  wait_for 30 "node $n snapshot volumes deleted" bash -c "! \"$ROOT/scripts/rpc_call.py\" -s \"$WORK/$n.sock\" nvx_vol_list | grep -q 'snap-$SNAP_UUID'"
done
ctl rvol delete vol2 | sed 's/^/  /'
wait_for 30 "vol2 records gone" vol_gone vol2
ctl rvol delete vol1 | sed 's/^/  /'
wait_for 30 "vol1 records gone" vol_gone vol1
for n in "${NODES[@]}"; do
  [[ "$n" == "$VICTIM" ]] && continue
  wait_for 30 "node $n shards deleted" bash -c "! \"$ROOT/scripts/rpc_call.py\" -s \"$WORK/$n.sock\" nvx_vol_list | grep -qE 's-($UUID1|$UUID2)'"
done
echo "  no shard or record left"

echo
echo "STRIPE TEST PASSED"
