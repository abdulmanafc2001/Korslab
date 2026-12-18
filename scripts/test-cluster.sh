#!/usr/bin/env bash
# Control-plane end-to-end test (Phase 2 M4): etcd, three data planes and three node
# agents on one machine act as a three-node cluster. Volumes are created only through
# etcd (korsctl rvol create); the agents build shards, exports and the Nexus, and every
# in-sync change the Nexus makes is committed to etcd through its agent.
#
#   1. etcd; nodes A, B, C: own pool, data plane and agent each; all three show up
#   2. korsctl rvol create vol1 (1 GiB, 3 copies, Nexus on A): every agent creates and
#      exports its shard, A claims generation 1, starts the Nexus and exports vol1
#   3. 128 MiB through vol1 over NVMe/TCP, read back
#   4. kill -9 C's data plane; a write ejects C and etcd records the smaller in-sync set
#      (the commit went through A's agent); C restarts, its agent re-exports the shard,
#      the Nexus rejoins it, and etcd shows every member in sync again
#   5. A's agent stops; kill -9 B; the next write's ejection cannot be committed, so the
#      Nexus fences itself within 15 s and fails the write instead of acknowledging it;
#      B restarts, A's agent starts: it replaces the fenced Nexus (new generation, in-sync
#      sets from etcd), the acknowledged data is intact and writes work again
#   6. the generation is bumped in etcd behind the Nexus's back (as a new owner would):
#      A's agent replaces the stale instance; the data is intact
#   7. kill -9 A's data plane (the Nexus node); it restarts; the agent starts the Nexus
#      from the in-sync sets in etcd; the data is intact
#   8. A's agent restarts while the Nexus runs: the generation is not bumped (a claim
#      would fence a healthy Nexus)
#   9. failover (spec 10.1): A's agent stops, so A's Nexus runs on unaware (a node cut off
#      from the control plane); korsctl rvol move hands vol1 to B. B's Nexus takes every
#      shard's reservation (A's own included) before serving; a write through A fails at
#      once, refused by the shards (not after the 15 s commit timeout) and nothing of it
#      lands; the data reads back through B; A's agent comes back and drops its stale
#      Nexus; C's data plane restarts and its shard is still reserved by B (persisted)
#  10. korsctl rvol delete: every shard, export and record is gone
#
# NVX_CORES="a b c host" (default "1 2 3 4"); NVX_HUGE=1 uses hugepages.
#   scripts/test-cluster.sh [workdir]      default workdir: build/cluster-test
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SPDK="$ROOT/third_party/spdk"
BUILD="$ROOT/build"
WORK="${1:-$BUILD/cluster-test}"
read -r CA CB CC CH <<<"${NVX_CORES:-1 2 3 4}"
if [[ "${NVX_HUGE:-0}" == 1 ]]; then NOHUGE=(); else NOHUGE=(--no-huge); fi
export LD_LIBRARY_PATH="$SPDK/build/lib:$SPDK/dpdk/build/lib:$SPDK/isa-l/.libs:$SPDK/isa-l-crypto/.libs${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
ETCD_BIN="${NVX_ETCD_BIN:-$ROOT/.tools/bin/etcd}"
EP=127.0.0.1:23790
NQN=nqn.2026-12.io.korslab
VOL_MB=1024
declare -A PORT=([a]=4420 [b]=4421 [c]=4422) CORE=([a]=$CA [b]=$CB [c]=$CC) PID=() AGENT=()
STARTED=()
ETCD_PID=""

cleanup() {
  for n in a b c; do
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
  for n in a b c; do echo "--- agent $n"; tail -8 "$WORK/agent-$n.log" 2>/dev/null; done
  echo "--- data plane a"; grep -E 'nvx_rvol|ERROR' "$WORK/a.log" 2>/dev/null | tail -12
  exit 1
}
rpc() { local n=$1; shift; "$ROOT/scripts/rpc_call.py" -s "$WORK/$n.sock" "$@"; }
ctl() { "$BUILD/korsctl" --etcd "$EP" "$@"; }

# vol PYEXPR: evaluate PYEXPR on `korsctl --json rvol info vol1` (as v), plus helpers
vol() {
  ctl --json rvol info vol1 2>/dev/null | python3 -c "$(cat <<'PY'
import json, sys
v = json.load(sys.stdin)
def node_id(n): return next(m["id"] for m in v["members"] if m["node"] == n)
def in_sync(): return sorted({i for p in v["PGs"] for i in p["in_sync"]}) if all(p["in_sync"] == v["PGs"][0]["in_sync"] for p in v["PGs"]) else "mixed"
print(eval(sys.argv[1]))
PY
)" "$1"
}

wait_for() {  # wait_for seconds description command...
  local t=$1 what=$2; shift 2
  for _ in $(seq $((t * 4))); do
    "$@" >/dev/null 2>&1 && return 0
    sleep 0.25
  done
  fail "timed out after ${t}s waiting for: $what"
}

start_dp() {  # start_dp a|b|c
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

start_agent() {  # start_agent a|b|c
  local n=$1
  "$BUILD/korslab-agent" --etcd "$EP" --id "node-$n" --rack "rack-$n" --addr "127.0.0.1:${PORT[$n]}" \
    --rpc "$WORK/$n.sock" --commit-socket "$WORK/$n.agent.sock" --pr-dir "$WORK/$n.pr" --ttl 3s \
    --no-auto-failover >>"$WORK/agent-$n.log" 2>&1 &
  AGENT[$n]=$!
}

stop_agent() { kill "${AGENT[$1]}"; wait "${AGENT[$1]}" 2>/dev/null || true; AGENT[$1]=""; }
kill_dp() { kill -9 "${PID[$1]}"; wait "${PID[$1]}" 2>/dev/null || true; PID[$1]=""; }

mkdir -p "$WORK"
cd "$WORK"
rm -f -- ./*.img ./*.log ./*.bin ./*.json ./*.sock
rm -f -r -- etcd-data ./*.pr
client_json() {  # client_json node: the host's spdk_dd config for vol1 exported by node
  cat >"init-$1.json" <<EOF
{"subsystems":[{"subsystem":"bdev","config":[{"method":"bdev_nvme_set_options","params":{"enable_flush":true}},
 {"method":"bdev_nvme_attach_controller",
 "params":{"name":"Nvme0","trtype":"tcp","adrfam":"ipv4","traddr":"127.0.0.1","trsvcid":"${PORT[$1]}","subnqn":"$NQN:vol-vol1"}}]}]}
EOF
}
for n in a b c; do client_json "$n"; done
VIA=a     # the node whose export of vol1 the host uses
truncate -s "${VOL_MB}M" expected.bin
hostcore() { printf '0x%x' $((1 << CH)); }
dd_to() {  # dd_to infile seek_mb -> 0 on success
  # spdk_dd ignores failed bdev writes and still exits 0: an I/O-queue error completion
  # in its log is the only sign, so treat one as a failed write.
  "$SPDK/build/bin/spdk_dd" "${NOHUGE[@]}" -s 512 -m "$(hostcore)" --json "init-$VIA.json" --if "$1" --ob Nvme0n1 \
    --bs 1048576 --seek "$2" >dd.log 2>&1 && ! grep -q 'print_completion.*qid:[1-9]' dd.log
}
dd_from() {  # dd_from outfile skip_mb count_mb
  "$SPDK/build/bin/spdk_dd" "${NOHUGE[@]}" -s 512 -m "$(hostcore)" --json "init-$VIA.json" --ib Nvme0n1 --of "$1" \
    --bs 1048576 --skip "$2" --count "$3" >dd.log 2>&1 || { tail -20 dd.log; fail "read over NVMe/TCP"; }
}
put() {  # put name size_mb offset_mb
  head -c "$(($2 << 20))" /dev/urandom >"$1.bin"
  dd_to "$1.bin" "$3" || { tail -20 dd.log; fail "write $1 over NVMe/TCP"; }
  dd if="$1.bin" of=expected.bin bs=1M seek="$3" conv=notrunc status=none
}
expect() {  # expect mb: vol1 [0, mb) equals expected.bin
  dd_from rb.bin 0 "$1"
  cmp -n "$(($1 << 20))" rb.bin expected.bin || fail "vol1 read-back differs"
  echo "  vol1 [0, $1 MiB) reads back correctly"
}
exported() { rpc "${1:-a}" nvmf_get_subsystems | grep -q "$NQN:vol-vol1"; }
nexus_ok() {  # nexus_ok [node]: running, not fenced, etcd-backed, generation as in etcd
  local g; g=$(vol 'v["generation"]')
  rpc "${1:-a}" nvx_rvol_info '{"name":"vol1"}' | python3 -c "import json,sys; d=json.load(sys.stdin); sys.exit(0 if (not d['fenced'] and d['etcd'] and d['generation']==$g) else 1)"
}
rinfo() {  # rinfo node PYEXPR: evaluate on node's nvx_rvol_info vol1 (as d)
  rpc "$1" nvx_rvol_info '{"name":"vol1"}' | python3 -c "import json,sys; d=json.load(sys.stdin); print(eval(sys.argv[1]))" "$2"
}
no_rvol() { ! rpc "$1" nvx_rvol_info '{"name":"vol1"}' >/dev/null 2>&1; }
# shard_held node host_id key: node's shard of vol1 is reserved by host_id with key (spec 10.1)
shard_held() {
  rpc "$1" nvx_pr_info | python3 -c "
import json, sys
d = json.load(sys.stdin)
ns = [n for n in d['namespaces'] if n['bdev'] == 's-$UUID']
sys.exit(0 if ns and ns[0]['holder'] == '$2' and ns[0]['key'] == $3 and ns[0]['rtype'] == 2 else 1)"
}
full_sync() { [[ "$(vol 'in_sync()')" == "[1, 2, 3]" ]]; }
three_up() { ctl node list | grep -q '3 nodes, 3 up'; }
shards_ready() { [[ "$(ctl --json rvol info vol1 | grep -c '"ready": true')" == 3 ]]; }
state_ready() { ctl rvol list | grep -q ' ready '; }
not_in_sync() { [[ "$(vol "$1 in v['PGs'][0]['in_sync']")" == False ]]; }
gen_above() { (( $(vol 'v["generation"]') > $1 )); }
vol_gone() { ! ctl rvol info vol1 >/dev/null 2>&1; }
shard_gone() { ! rpc "$1" nvx_vol_list | grep -q "s-$2"; }

step "1. etcd and three nodes (pool, data plane, agent each)"
"$ETCD_BIN" --data-dir etcd-data --name t --listen-client-urls "http://$EP" --advertise-client-urls "http://$EP" \
  --listen-peer-urls http://127.0.0.1:23800 --initial-advertise-peer-urls http://127.0.0.1:23800 \
  --initial-cluster t=http://127.0.0.1:23800 --log-level error >etcd.log 2>&1 &
ETCD_PID=$!
wait_for 20 "etcd" ctl node list
for n in a b c; do
  "$BUILD/korslab-disk" format "$n.img" --size 8G --tier0 --ring-mb 64 --meta-mb 256 --label "node-$n" --yes >/dev/null
  "$BUILD/korslab-disk" pool-create "$n.img" >/dev/null
  start_dp "$n"
  start_agent "$n"
done
wait_for 20 "three nodes up" three_up
ctl node list | sed 's/^/  /'

step "2. korsctl rvol create vol1: the agents build it"
ctl rvol create --name vol1 --size "${VOL_MB}MiB" --replicas 3 --nexus node-a | sed 's/^/  /'
wait_for 60 "three shards ready" shards_ready
wait_for 60 "vol1 exported" exported
wait_for 30 "state ready" state_ready
[[ "$(vol 'v["generation"]')" == 1 ]] || fail "generation $(vol 'v["generation"]'), want 1"
ctl rvol info vol1 | sed 's/^/  /'
C_ID=$(vol 'node_id("node-c")')

step "3. 128 MiB through vol1"
put d1 128 0
expect 128

step "4. kill -9 C: the ejection is committed to etcd; C comes back and rejoins"
EPOCH0=$(vol 'v["PGs"][0]["epoch"]')
kill_dp c
put d2 64 128
wait_for 10 "etcd in-sync set without C" not_in_sync "$C_ID"
echo "  etcd: in-sync $(vol 'in_sync()'), PG 0 epoch $EPOCH0 -> $(vol 'v["PGs"][0]["epoch"]'), generation $(vol 'v["generation"]')"
start_dp c
wait_for 90 "C back in sync in etcd" full_sync
echo "  etcd: in-sync $(vol 'in_sync()') again after the rebuild"
expect 192

step "5. agent A down: an ejection cannot be committed, the Nexus fences instead of acknowledging"
G0=$(vol 'v["generation"]')
stop_agent a
kill_dp b
head -c $((16 << 20)) /dev/urandom >lost.bin
t0=$(date +%s)
if dd_to lost.bin 512; then fail "a write was acknowledged although its ejection was never committed"; fi
echo "  the write failed after $(( $(date +%s) - t0 )) s (Nexus fenced: $(rpc a nvx_rvol_info '{"name":"vol1"}' | python3 -c 'import json,sys; print(json.load(sys.stdin)["fenced"])'))"
[[ "$(vol 'in_sync()')" == "[1, 2, 3]" ]] || fail "etcd in-sync set changed without the agent: $(vol 'in_sync()')"
start_dp b
start_agent a
wait_for 60 "a new Nexus generation" gen_above "$G0"
wait_for 60 "the new Nexus running" nexus_ok
wait_for 30 "vol1 exported again" exported
echo "  generation $G0 -> $(vol 'v["generation"]'): the agent replaced the fenced Nexus"
expect 192
put d3 32 192
wait_for 90 "every member in sync" full_sync
expect 224

step "6. generation bumped in etcd behind the Nexus: the agent replaces the stale instance"
G0=$(vol 'v["generation"]')
KEY="/korslab/v1/volumes/$(vol 'v["uuid"]')"
ETCDCTL="${ETCD_BIN%/etcd}/etcdctl"
"$ETCDCTL" --endpoints "$EP" get --print-value-only "$KEY" |
  python3 -c 'import json,sys; v=json.load(sys.stdin); v["generation"]+=1; print(json.dumps(v))' >bumped.json
"$ETCDCTL" --endpoints "$EP" put "$KEY" "$(cat bumped.json)" >/dev/null
wait_for 60 "a Nexus of the new generation" nexus_ok
(( $(vol 'v["generation"]') == G0 + 2 )) || fail "generation $(vol 'v["generation"]'), want $((G0 + 2))"
wait_for 30 "vol1 exported again" exported
echo "  generation $G0 -> $((G0 + 1)) (outside) -> $(vol 'v["generation"]') (agent restarted the Nexus)"
expect 224

step "7. kill -9 A's data plane (the Nexus node); restart: Nexus from etcd's in-sync sets"
G0=$(vol 'v["generation"]')
R0=$(grep -c 'restart=true' agent-a.log || true)
kill_dp a
start_dp a
wait_for 60 "the Nexus back" nexus_ok
wait_for 30 "vol1 exported again" exported
(( $(grep -c 'restart=true' agent-a.log) > R0 )) || fail "the agent did not start the Nexus as a restart"
echo "  generation $G0 -> $(vol 'v["generation"]'), started with the committed in-sync sets"
expect 224
wait_for 90 "every member in sync" full_sync

step "8. agent A restarts while the Nexus runs: no new generation"
G0=$(vol 'v["generation"]')
stop_agent a
start_agent a
sleep 8
[[ "$(vol 'v["generation"]')" == "$G0" ]] || fail "generation $G0 -> $(vol 'v["generation"]') after an agent restart"
nexus_ok || fail "the Nexus is not running after an agent restart"
echo "  generation stays $G0"
expect 224

step "9. failover: A cut off from the control plane, vol1 moves to B; the shards fence A"
UUID=$(vol 'v["uuid"]')
G0=$(vol 'v["generation"]')
HB=$(rpc b nvx_pr_config '{}' | python3 -c 'import json,sys; print(json.load(sys.stdin)["host_id"])')
HA=$(rpc a nvx_pr_config '{}' | python3 -c 'import json,sys; print(json.load(sys.stdin)["host_id"])')
[[ -n "$HB" && "$HA" != "$HB" ]] || fail "host ids: a=$HA b=$HB"
for n in a b c; do shard_held "$n" "$HA" "$G0" || fail "node $n: shard not reserved by A with key $G0"; done
echo "  before: every shard reserved by A (host $HA), key = generation $G0"
stop_agent a
ctl rvol move vol1 --to node-b | sed 's/^/  /'
wait_for 60 "B's Nexus running" nexus_ok b
wait_for 30 "vol1 exported by B" exported b
GB=$(vol 'v["generation"]')
(( GB == G0 + 2 )) || fail "generation $GB after the move, want $((G0 + 2)) (move, then B's claim)"
for n in a b c; do shard_held "$n" "$HB" "$GB" || fail "node $n: shard not reserved by B with key $GB"; done
echo "  B's Nexus (generation $GB) holds every shard's reservation, A's own shard included"
head -c $((16 << 20)) /dev/urandom >stale.bin
t0=$(date +%s)
if dd_to stale.bin 768; then fail "the stale Nexus on A acknowledged a write after the failover"; fi
dt=$(( $(date +%s) - t0 ))
(( dt < 10 )) || fail "the stale write took ${dt}s to fail: fenced by the commit timeout, not by the shards"
[[ "$(rinfo a 'd["fenced"]')" == True ]] || fail "A's Nexus is not fenced after a refused write"
(( $(rinfo a 'd["stats"]["pr_conflicts"]') > 0 )) || fail "A's Nexus saw no reservation conflict"
echo "  a write through A failed after ${dt}s: refused by the shards ($(rinfo a 'd["stats"]["pr_conflicts"]') conflicts), A fenced"
VIA=b
dd_from stale-rb.bin 768 16
cmp -s stale-rb.bin <(head -c $((16 << 20)) /dev/zero) || fail "the refused write reached a shard: [768, 784) MiB is not zeroes"
echo "  nothing of it landed: [768, 784) MiB still reads as zeroes through B"
expect 224
put d4 32 224
expect 256
start_agent a
wait_for 30 "A drops its stale Nexus" no_rvol a
! exported a || fail "A still exports vol1"
echo "  A's agent is back: it stopped the stale Nexus and its export"
kill_dp c
start_dp c
wait_for 60 "C's shard exported again" shard_held c "$HB" "$GB"
echo "  C restarted: its shard is still reserved by B with key $GB (persisted)"
wait_for 90 "every member in sync" full_sync
expect 256
(( $(rinfo b 'd["stats"]["pr_conflicts"]') == 0 )) || fail "B's Nexus saw a reservation conflict"

step "10. korsctl rvol delete: shards, exports and records are gone"
UUID=$(vol 'v["uuid"]')
ctl rvol delete vol1 | sed 's/^/  /'
wait_for 30 "vol1 records gone" vol_gone
for n in a b c; do
  wait_for 20 "node $n shard deleted" shard_gone "$n" "$UUID"
  ! rpc "$n" nvmf_get_subsystems | grep -q "$UUID" || fail "node $n still exports a shard of vol1"
done
for n in a b c; do ! rpc "$n" nvmf_get_subsystems | grep -q "vol-vol1" || fail "vol1 still exported by $n"; done
echo "  no shard, export or record of vol1 left"
for n in a b c; do { grep -h 'in-sync commit' "agent-$n.log" || true; } | sed 's/^.*msg=//' ; done | sort | uniq -c | sed 's/^/  /'

echo
echo "CLUSTER TEST PASSED"
