#!/usr/bin/env bash
# Phase 3.3 end-to-end: make-before-break rebalancing (spec 5.9).
#
#   1. etcd; four nodes A..D (pool, data plane and agent each)
#   2. vol1 (2 GiB, 2 copies, 16 PGs) with data in every 256 MiB segment
#   3. node E joins: the rebalancer moves PGs onto it while data is written; a monitor
#      samples etcd twice a second and fails the test if any PG ever has fewer than 2
#      in-sync copies or more PGs move at once than the limit allows
#   4. drain the Nexus node: every PG leaves it, its shard is deleted, the Nexus of the
#      (unattached) volume moves to another member and serves the same data
#   5. weight override: node C gets weight 3 and gains PGs
#   6. undrain and reset the weight: balanced again; Nexus and etcd agree on every PG
#   7. snapshot and restore after the moves: vol2 reads back the snapshot's data and
#      needs no move (it is placed like its source)
#   8. delete the snapshot and both volumes: no snapshot, shard or record left
#
# NVX_CORES="a b c d e host" (default "1 2 3 4 5 6").
#   scripts/test-rebalance.sh [workdir]      default workdir: build/rebalance-test
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SPDK="$ROOT/third_party/spdk"
BUILD="$ROOT/build"
WORK="${1:-$BUILD/rebalance-test}"
read -r CA CB CC CD CE CH <<<"${NVX_CORES:-1 2 3 4 5 6}"
if [[ "${NVX_HUGE:-0}" == 1 ]]; then NOHUGE=(); else NOHUGE=(--no-huge); fi
export LD_LIBRARY_PATH="$SPDK/build/lib:$SPDK/dpdk/build/lib:$SPDK/isa-l/.libs:$SPDK/isa-l-crypto/.libs${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
ETCD_BIN="${NVX_ETCD_BIN:-$ROOT/.tools/bin/etcd}"
EP=127.0.0.1:23793
NQN=nqn.2026-12.io.korslab
NODES=(a b c d e)
VOL_MB=2048
SEG_MB=256
PGS=16
MAX_MOVING=0.15 # of 16 PGs: 2 at once
LIMIT=2
declare -A PORT=([a]=4440 [b]=4441 [c]=4442 [d]=4443 [e]=4444) \
  CORE=([a]=$CA [b]=$CB [c]=$CC [d]=$CD [e]=$CE) PID=() AGENT=()
STARTED=()
ETCD_PID=""
MON_PID=""

cleanup() {
  [[ -n "$MON_PID" ]] && kill "$MON_PID" 2>/dev/null
  for n in "${NODES[@]}"; do
    [[ -n "${AGENT[$n]:-}" ]] && kill "${AGENT[$n]}" 2>/dev/null
    [[ -n "${PID[$n]:-}" ]] && kill -9 "${PID[$n]}" 2>/dev/null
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
  ctl rebalance status --max-moving "$MAX_MOVING" 2>/dev/null | sed 's/^/  /'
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
dpinfo() {
  rpc "$1" nvx_rvol_info "{\"name\":\"$2\"}" 2>/dev/null |
    python3 -c "import json,sys; r=json.load(sys.stdin); print(eval(sys.argv[1]))" "$3"
}
pg_sets() { vol "$1" '[sorted(p.get("members") or []) for p in v["PGs"]]'; }
all_sync() {
  [[ "$(vol "$1" 'all(sorted(p["in_sync"]) == sorted(p.get("members") or []) and not p.get("pending")
    and len(p["in_sync"]) == v["replicas"] for p in v["PGs"])')" == True ]]
}
balanced() { ctl rebalance status --max-moving "$MAX_MOVING" 2>/dev/null | grep -q '^balanced' && all_sync vol1; }
state_ready() { ctl rvol list | awk -v n="$1" '$1==n && / ready /{ok=1} END{exit !ok}'; }
vol_gone() { ! ctl rvol info "$1" >/dev/null 2>&1; }
wait_for() {
  local t=$1 what=$2; shift 2
  for _ in $(seq $((t * 4))); do
    "$@" >/dev/null 2>&1 && return 0
    sleep 0.25
  done
  fail "timed out after ${t}s waiting for: $what"
}
# pgs_on NODE: PGs of vol1 that list NODE's member id.
pgs_on() { vol vol1 "sum(1 for p in v['PGs'] for m in v['members'] if m['node'] == '$1' and m['id'] in p['members'])"; }
nexus_not() { [[ "$(vol vol1 'v["nexus_node"]')" != "$1" ]]; }
not_member() { [[ "$(vol vol1 "any(m['node'] == '$1' for m in v['members'])")" == False ]]; }
shard_gone() { ! rpc "$1" nvx_vol_list | grep -q "s-$2"; }
hosts_pgs() { (( $(pgs_on "$1") >= 1 )); }
exported() { rpc "$1" nvmf_get_subsystems | grep -q "vol-$2"; }
nexus_dp_matches() {
  local via; via=$(vol vol1 'v["nexus_node"]'); via=${via#node-}
  [[ "$(dpinfo "$via" vol1 '[sorted(m["id"] for m in pg) for pg in r["pgs"]]')" == "$(pg_sets vol1)" ]]
}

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
    --down-out-interval 60s --rebuild-qos-mbps 200 --rebalance-max-moving "$MAX_MOVING" \
    >>"$WORK/agent-$n.log" 2>&1 &
  AGENT[$n]=$!
}
start_node() {
  "$BUILD/korslab-disk" format "$1.img" --size 12G --tier0 --ring-mb 64 --meta-mb 256 --label "node-$1" --yes >/dev/null
  "$BUILD/korslab-disk" pool-create "$1.img" >/dev/null
  start_dp "$1"
  start_agent "$1"
}

# monitor: twice a second, record the fewest in-sync copies of any PG and the PGs moving.
monitor() {
  while :; do
    ctl --json rvol info vol1 2>/dev/null | python3 -c '
import json, sys
v = json.load(sys.stdin)
low = min(len(p["in_sync"]) for p in v["PGs"])
mv = sum(1 for p in v["PGs"] if any(x.get("move") for x in p.get("pending") or []))
print(low, mv)' >>monitor.txt 2>/dev/null || true
    sleep 0.5
  done
}
check_monitor() {
  python3 - "$LIMIT" <<'EOF' || fail "make-before-break violated (see monitor.txt)"
import sys
limit = int(sys.argv[1])
rows = [tuple(map(int, l.split())) for l in open("monitor.txt") if l.strip()]
low = min(r[0] for r in rows)
peak = max(r[1] for r in rows)
moving = sum(1 for r in rows if r[1] > 0)
print(f"  monitor: {len(rows)} samples, fewest in-sync copies {low}, most PGs moving {peak} (limit {limit}), {moving} samples with moves")
sys.exit(0 if low >= 2 and peak <= limit and moving > 0 else 1)
EOF
  : >monitor.txt
}

mkdir -p "$WORK"
cd "$WORK"
rm -f -- ./*.img ./*.log ./*.bin ./*.json ./*.sock monitor.txt
rm -f -r -- etcd-data ./*.pr

client_json() {
  cat >"init-$1.json" <<JSON
{"subsystems":[{"subsystem":"bdev","config":[{"method":"bdev_nvme_set_options","params":{"enable_flush":true}},
 {"method":"bdev_nvme_attach_controller",
 "params":{"name":"Nvme0","trtype":"tcp","adrfam":"ipv4","traddr":"127.0.0.1","trsvcid":"${PORT[$2]}","subnqn":"$NQN:vol-$1"}}]}]}
JSON
}
hostcore() { printf '0x%x' $((1 << CH)); }
dd_to() {
  "$SPDK/build/bin/spdk_dd" "${NOHUGE[@]}" -s 512 -m "$(hostcore)" --json "init-$1.json" --if "$2" --ob Nvme0n1 \
    --bs 1048576 --seek "$3" >dd.log 2>&1 && ! grep -q 'print_completion.*qid:[1-9]' dd.log
}
dd_from() {
  "$SPDK/build/bin/spdk_dd" "${NOHUGE[@]}" -s 512 -m "$(hostcore)" --json "init-$1.json" --ib Nvme0n1 --of "$2" \
    --bs 1048576 --skip "$3" --count "$4" >dd.log 2>&1 || { tail -20 dd.log; fail "read $1 over NVMe/TCP"; }
}
put() {  # put NAME MB SEEK_MB
  head -c "$(($2 << 20))" /dev/urandom >"$1.bin"
  dd_to vol1 "$1.bin" "$3" || { tail -20 dd.log; fail "write $1 over NVMe/TCP"; }
  dd if="$1.bin" of=expected.bin bs=1M seek="$3" conv=notrunc status=none
}
zero() {  # zero MB SEEK_MB: overwrite with zeros (a moved copy must not keep old data)
  head -c "$(($1 << 20))" /dev/zero >z.bin
  dd_to vol1 z.bin "$2" || { tail -20 dd.log; fail "write zeros over NVMe/TCP"; }
  dd if=z.bin of=expected.bin bs=1M seek="$2" conv=notrunc status=none
}
expect() {  # expect VOLUME MB [REFERENCE]
  dd_from "$1" rb.bin 0 "$2"
  cmp -n "$(($2 << 20))" rb.bin "${3:-expected.bin}" || fail "$1 read-back differs"
  echo "  $1 [0, $2 MiB) reads back correctly"
}
use_nexus() { local nx; nx=$(vol vol1 'v["nexus_node"]'); VIA=${nx#node-}; client_json vol1 "$VIA"; }

step "1. etcd and four nodes A..D"
"$ETCD_BIN" --data-dir etcd-data --name t --listen-client-urls "http://$EP" --advertise-client-urls "http://$EP" \
  --listen-peer-urls http://127.0.0.1:23803 --initial-advertise-peer-urls http://127.0.0.1:23803 \
  --initial-cluster t=http://127.0.0.1:23803 --log-level error >etcd.log 2>&1 &
ETCD_PID=$!
wait_for 20 "etcd" ctl node list
for n in a b c d; do start_node "$n"; done
nodes_up() { [[ "$(ctl node list | awk '$3=="up"{n++} END{print n+0}')" == "$1" ]]; }
wait_for 20 "four nodes up" nodes_up 4

step "2. vol1: 2 copies, $PGS PGs, data in every segment"
ctl rvol create --name vol1 --size "${VOL_MB}MiB" --replicas 2 --pg-count "$PGS" | sed 's/^/  /'
wait_for 90 "vol1 ready" state_ready vol1
wait_for 90 "every PG in sync" all_sync vol1
balanced || fail "a fresh volume is not balanced: $(ctl rebalance status --max-moving "$MAX_MOVING")"
use_nexus
truncate -s "${VOL_MB}M" expected.bin
for s in $(seq 0 $((VOL_MB / SEG_MB - 1))); do put "seg$s" 48 $((s * SEG_MB + 16)); done
expect vol1 "$VOL_MB"
monitor & MON_PID=$!

step "3. node E joins: PGs move onto it, make-before-break, at most $LIMIT at once"
start_node e
wait_for 20 "five nodes up" nodes_up 5
wait_for 60 "first PG moved onto node E" hosts_pgs node-e
ctl rebalance status --max-moving "$MAX_MOVING" | sed 's/^/  /'
put during-add 32 300
zero 16 $((2 * SEG_MB + 16))
wait_for 300 "balanced after E joined" balanced
ON_E=$(pgs_on node-e)
(( ON_E >= 3 )) || fail "node E hosts only $ON_E PGs"
echo "  node E hosts $ON_E PGs"
wait_for 30 "Nexus PG members match etcd" nexus_dp_matches
check_monitor
expect vol1 "$VOL_MB"

step "4. drain the Nexus node: every PG leaves it and the Nexus moves"
DRAINED_NODE=$(vol vol1 'v["nexus_node"]')
DRAINED=${DRAINED_NODE#node-}
GEN0=$(vol vol1 'v["generation"]')
UUID1=$(vol vol1 'v["uuid"]')
ctl node drain "$DRAINED_NODE" | sed 's/^/  /'
put during-drain 32 700
wait_for 300 "balanced after draining $DRAINED_NODE" balanced
wait_for 60 "Nexus moved off $DRAINED_NODE" nexus_not "$DRAINED_NODE"
[[ "$(pgs_on "$DRAINED_NODE")" == 0 ]] || fail "drained node still hosts PGs"
wait_for 60 "$DRAINED_NODE no longer a member" not_member "$DRAINED_NODE"
wait_for 60 "shard deleted on $DRAINED_NODE" shard_gone "$DRAINED" "$UUID1"
(( $(vol vol1 'v["generation"]') > GEN0 )) || fail "Nexus moved without a new generation"
use_nexus
wait_for 60 "vol1 exported by the new Nexus on node $VIA" exported "$VIA" vol1
echo "  Nexus now on node-$VIA (generation $(vol vol1 'v["generation"]'))"
check_monitor
expect vol1 "$VOL_MB"

step "5. weight override: a node that is not drained gets weight 3 and gains PGs"
WNODE=node-c; [[ "$DRAINED_NODE" == node-c ]] && WNODE=node-d
C_BEFORE=$(pgs_on "$WNODE")
ctl node weight "$WNODE" 3 | sed 's/^/  /'
ctl node list | sed 's/^/  /'
put during-weight 32 1200
wait_for 300 "balanced after reweighting $WNODE" balanced
C_AFTER=$(pgs_on "$WNODE")
(( C_AFTER > C_BEFORE )) || fail "$WNODE has $C_AFTER PGs after weight 3, $C_BEFORE before"
echo "  $WNODE: $C_BEFORE -> $C_AFTER PGs"
check_monitor
expect vol1 "$VOL_MB"

step "6. undrain and reset the weight: balanced again"
ctl node undrain "$DRAINED_NODE" | sed 's/^/  /'
ctl node weight "$WNODE" reset | sed 's/^/  /'
wait_for 300 "balanced after undrain and weight reset" balanced
wait_for 30 "Nexus PG members match etcd" nexus_dp_matches
check_monitor
ctl rvol info vol1 | sed 's/^/  /'
use_nexus
expect vol1 "$VOL_MB"
STALE=$(cat agent-*.log | grep -c 'stale shard dropped' || true)
echo "  nodes that rejoined a volume dropped $STALE stale shard(s)"

step "7. snapshot and restore after the moves"
kill "$MON_PID"; MON_PID=""
SNAP_OUT=$(ctl rvol snapshot --volume vol1 --name snap1) || fail "snapshot: $SNAP_OUT"
echo "  $SNAP_OUT"
cp expected.bin snap.bin
put after 32 200
ctl rvol create --name vol2 --size "${VOL_MB}MiB" --snapshot snap1 | sed 's/^/  /'
wait_for 90 "vol2 ready" state_ready vol2
wait_for 90 "vol2 PGs in sync" all_sync vol2
V2_NEXUS=$(vol vol2 'v["nexus_node"]')
client_json vol2 "${V2_NEXUS#node-}"
expect vol2 "$VOL_MB" snap.bin
ctl rebalance status --max-moving "$MAX_MOVING" | grep -q 'vol2' && fail "the restored volume needs moves: $(ctl rebalance status --max-moving "$MAX_MOVING")"
expect vol1 "$VOL_MB"

step "8. delete the snapshot and both volumes"
UUID2=$(vol vol2 'v["uuid"]')
ctl rvol snapshot-delete snap1 | sed 's/^/  /'
ctl rvol delete vol2 | sed 's/^/  /'
wait_for 30 "vol2 records gone" vol_gone vol2
ctl rvol delete vol1 | sed 's/^/  /'
wait_for 30 "vol1 records gone" vol_gone vol1
for n in "${NODES[@]}"; do
  wait_for 30 "node $n shards and snapshots deleted" bash -c "! \"$ROOT/scripts/rpc_call.py\" -s \"$WORK/$n.sock\" nvx_vol_list | grep -qE 's-($UUID1|$UUID2)|snap-'"
done
echo "  no shard, snapshot or record left"

echo
echo "REBALANCE TEST PASSED"
