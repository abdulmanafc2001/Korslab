#!/usr/bin/env bash
# Phase 2 M6 end-to-end: node failure, grace, HRW replacement and stale-shard cleanup.
#
#   1. etcd; four nodes A..D (pool, data plane and agent each); all four up
#   2. korsctl rvol create vol1 (1 GiB, 3 copies): three members, one spare node
#   3. write/read 128 MiB through the volume
#   4. kill a non-Nexus member node (agent and data plane): node goes DOWN, its PG
#      member is ejected from etcd's in-sync set, but no replacement during grace;
#      I/O through the surviving members keeps working
#   5. after down_out_interval the spare node replaces the failed member; the new
#      member copies the data, reaches in-sync, and the failed member is retired
#   6. restart the old node: its stale shard is dropped, never reused; the rebalancer
#      (Phase 3.3) moves the PG back onto it make-before-break; all data reads back
#
# NVX_CORES="a b c d host" (default "1 2 3 4 5").
#   scripts/test-node-failure.sh [workdir]      default workdir: build/node-failure-test
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SPDK="$ROOT/third_party/spdk"
BUILD="$ROOT/build"
WORK="${1:-$BUILD/node-failure-test}"
read -r CA CB CC CD CH <<<"${NVX_CORES:-1 2 3 4 5}"
if [[ "${NVX_HUGE:-0}" == 1 ]]; then NOHUGE=(); else NOHUGE=(--no-huge); fi
export LD_LIBRARY_PATH="$SPDK/build/lib:$SPDK/dpdk/build/lib:$SPDK/isa-l/.libs:$SPDK/isa-l-crypto/.libs${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
ETCD_BIN="${NVX_ETCD_BIN:-$ROOT/.tools/bin/etcd}"
EP=127.0.0.1:23791
NQN=nqn.2026-12.io.korslab
VOL_MB=1024
GRACE=15s
declare -A PORT=([a]=4420 [b]=4421 [c]=4422 [d]=4423) CORE=([a]=$CA [b]=$CB [c]=$CC [d]=$CD) PID=() AGENT=()
STARTED=()
ETCD_PID=""

cleanup() {
  for n in a b c d; do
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
  for n in a b c d; do echo "--- agent $n"; tail -10 "$WORK/agent-$n.log" 2>/dev/null; done
  for n in a b c d; do echo "--- data plane $n"; grep -E 'nvx_rvol|ERROR' "$WORK/$n.log" 2>/dev/null | tail -6; done
  exit 1
}
rpc() { local n=$1; shift; "$ROOT/scripts/rpc_call.py" -s "$WORK/$n.sock" "$@"; }
ctl() { "$BUILD/korsctl" --etcd "$EP" "$@"; }

# vol PYEXPR: evaluate PYEXPR on `korsctl --json rvol info vol1` (as v).
vol() {
  ctl --json rvol info vol1 2>/dev/null | python3 -c "import json,sys; v=json.load(sys.stdin); print(eval(sys.argv[1]))" "$1"
}
vol_node() { vol "next(m['node'] for m in v['members'] if m['id'] == $1)"; }
vol_member_nodes() { vol "sorted(m['node'] for m in v['members'])"; }
in_sync() { vol 'sorted(v["PGs"][0]["in_sync"])'; }
pending() { vol 'v["PGs"][0].get("pending") or []'; }
vol_gone() { ! ctl rvol info vol1 >/dev/null 2>&1; }
wait_for() {  # wait_for seconds description command...
  local t=$1 what=$2; shift 2
  for _ in $(seq $((t * 4))); do
    "$@" >/dev/null 2>&1 && return 0
    sleep 0.25
  done
  fail "timed out after ${t}s waiting for: $what"
}
node_down() { ctl node list | awk -v n="$1" '$1==n && $3=="DOWN"{ok=1} END{exit !ok}'; }
node_up() { ctl node list | awk -v n="$1" '$1==n && $3=="up"{ok=1} END{exit !ok}'; }
no_pending() { [[ "$(pending)" == "[]" ]]; }
has_pending() { [[ "$(pending)" != "[]" ]]; }
victim_out() { [[ "$(in_sync)" != *"$VICTIM_ID"* ]]; }
spare_in_sync() { [[ "$(in_sync)" == *"$SPARE_ID"* ]]; }
victim_retired() { [[ "$(vol_member_nodes)" != *"$VICTIM_NODE"* && "$(vol_member_nodes)" == *"$SPARE_NODE"* ]]; }
shard_gone() { ! rpc "$1" nvx_vol_list | grep -q "s-$2"; }
state_ready() { ctl rvol list | grep -q ' ready '; }
three_sync() { [[ "$(vol 'len(v["PGs"][0]["in_sync"])')" == 3 ]]; }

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
client_json() {
  cat >"init-$1.json" <<JSON
{"subsystems":[{"subsystem":"bdev","config":[{"method":"bdev_nvme_set_options","params":{"enable_flush":true}},
 {"method":"bdev_nvme_attach_controller",
 "params":{"name":"Nvme0","trtype":"tcp","adrfam":"ipv4","traddr":"127.0.0.1","trsvcid":"${PORT[$1]}","subnqn":"$NQN:vol-vol1"}}]}]}
JSON
}
for n in a b c d; do client_json "$n"; done
VIA=a
truncate -s "${VOL_MB}M" expected.bin
hostcore() { printf '0x%x' $((1 << CH)); }
dd_to() {
  "$SPDK/build/bin/spdk_dd" "${NOHUGE[@]}" -s 512 -m "$(hostcore)" --json "init-$VIA.json" --if "$1" --ob Nvme0n1 \
    --bs 1048576 --seek "$2" >dd.log 2>&1 && ! grep -q 'print_completion.*qid:[1-9]' dd.log
}
dd_from() {
  "$SPDK/build/bin/spdk_dd" "${NOHUGE[@]}" -s 512 -m "$(hostcore)" --json "init-$VIA.json" --ib Nvme0n1 --of "$1" \
    --bs 1048576 --skip "$2" --count "$3" >dd.log 2>&1 || { tail -20 dd.log; fail "read over NVMe/TCP"; }
}
put() {
  head -c "$(($2 << 20))" /dev/urandom >"$1.bin"
  dd_to "$1.bin" "$3" || { tail -20 dd.log; fail "write $1 over NVMe/TCP"; }
  dd if="$1.bin" of=expected.bin bs=1M seek="$3" conv=notrunc status=none
}
expect() {
  dd_from rb.bin 0 "$1"
  cmp -n "$(($1 << 20))" rb.bin expected.bin || fail "vol1 read-back differs"
  echo "  vol1 [0, $1 MiB) reads back correctly"
}

step "1. etcd and four nodes (pool, data plane, agent each)"
"$ETCD_BIN" --data-dir etcd-data --name t --listen-client-urls "http://$EP" --advertise-client-urls "http://$EP" \
  --listen-peer-urls http://127.0.0.1:23801 --initial-advertise-peer-urls http://127.0.0.1:23801 \
  --initial-cluster t=http://127.0.0.1:23801 --log-level error >etcd.log 2>&1 &
ETCD_PID=$!
wait_for 20 "etcd" ctl node list
for n in a b c d; do
  "$BUILD/korslab-disk" format "$n.img" --size 8G --tier0 --ring-mb 64 --meta-mb 256 --label "node-$n" --yes >/dev/null
  "$BUILD/korslab-disk" pool-create "$n.img" >/dev/null
  start_dp "$n"
  start_agent "$n"
done
wait_for 20 "four nodes up" bash -c "! \"$BUILD/korsctl\" --etcd \"$EP\" node list | grep -q DOWN"
ctl node list | sed 's/^/  /'

step "2. korsctl rvol create vol1: three members and one spare"
ctl rvol create --name vol1 --size "${VOL_MB}MiB" --replicas 3 | sed 's/^/  /'
wait_for 60 "volume ready" state_ready
wait_for 60 "PG in sync on three members" three_sync
ctl rvol info vol1 | sed 's/^/  /'

NEXUS_NODE=$(vol 'v["nexus_node"]')
VICTIM_NODE=$(vol "next(m['node'] for m in v['members'] if m['node'] != '$NEXUS_NODE')")
SPARE_NODE=$(for n in node-a node-b node-c node-d; do
  [[ "$n" != "$NEXUS_NODE" && "$n" != "$VICTIM_NODE" && $(vol_member_nodes) != *"$n"* ]] && echo "$n" && break
done)
VICTIM_ID=$(vol "next(m['id'] for m in v['members'] if m['node'] == '$VICTIM_NODE')")
SPARE_ID=$(vol 'max(m["id"] for m in v["members"])')
SPARE_ID=$((SPARE_ID + 1))
VICTIM=${VICTIM_NODE#node-}
VIA=${NEXUS_NODE#node-}
echo "  nexus=$NEXUS_NODE victim=$VICTIM_NODE (id $VICTIM_ID) spare=$SPARE_NODE (new id $SPARE_ID)"
[[ -n "$SPARE_NODE" ]] || fail "no spare node"
[[ "$VIA" =~ ^[abcd]$ ]] || fail "unexpected Nexus node: $VIA"
client_json "$VIA"

step "3. 128 MiB through vol1"
put d1 128 0
expect 128

step "4. kill member $VICTIM_NODE: DOWN and ejected, no replacement during ${GRACE} grace"
stop_agent "$VICTIM"
kill_dp "$VICTIM"
wait_for 15 "node $VICTIM_NODE DOWN" node_down "$VICTIM_NODE"
wait_for 15 "failed member ejected from in-sync set" victim_out
no_pending || fail "replacement started during grace: $(pending)"
put d2 32 128
expect 160
no_pending || fail "replacement started during grace: $(pending)"
echo "  in-sync=$(in_sync) members=$(vol_member_nodes)"

step "5. after grace: $SPARE_NODE replaces the failed member"
wait_for 35 "pending replacement on $SPARE_NODE" has_pending
echo "  pending: $(pending)"
wait_for 90 "replacement reaches in-sync" spare_in_sync
wait_for 30 "failed member retired from the volume" victim_retired
no_pending || fail "pending list not cleared: $(pending)"
echo "  members now $(vol_member_nodes), in-sync $(in_sync)"
put d3 32 160
expect 192

step "6. restart old node: its stale shard is never reused; the PG moves back (make-before-break)"
# Phase 3.3: the old node is back in the HRW placement, so the rebalancer moves the PG
# onto it again: a new membership (the lowest free id), an empty shard (the stale one is dropped first, either
# because the node is no longer a member or when it rejoins), a full copy, and only then
# the spare's member is retired.
UUID=$(vol 'v["uuid"]')
start_dp "$VICTIM"
start_agent "$VICTIM"
wait_for 30 "node $VICTIM_NODE back up" node_up "$VICTIM_NODE"
stale_dropped() { grep -qE 'shard deleted|stale shard dropped' "$WORK/agent-$VICTIM.log"; }
wait_for 60 "stale shard dropped on $VICTIM_NODE" stale_dropped
balanced() { ctl rebalance status | grep -q '^balanced' && three_sync && no_pending; }
wait_for 180 "PG back on its HRW placement" balanced
[[ "$(vol_member_nodes)" == *"$VICTIM_NODE"* ]] || fail "old node $VICTIM_NODE not back in its HRW placement"
in_sync_ok() { [[ "$(vol 'sorted(v["PGs"][0]["in_sync"]) == sorted(v["PGs"][0]["members"])')" == True ]]; }
wait_for 30 "in-sync set equals the members" in_sync_ok
wait_for 60 "displaced spare's shard dropped" shard_gone "${SPARE_NODE#node-}" "$UUID"
expect 192
echo "  members=$(vol_member_nodes) in-sync=$(in_sync)"

step "7. korsctl rvol delete: every shard and record gone"
ctl rvol delete vol1 | sed 's/^/  /'
wait_for 30 "vol1 records gone" vol_gone
for n in a b c d; do
  wait_for 20 "node $n shard deleted" shard_gone "$n" "$UUID"
done
echo "  no shard or record of vol1 left"

echo
echo "NODE FAILURE TEST PASSED"
