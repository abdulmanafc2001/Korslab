#!/usr/bin/env bash
# Phase 2 M7 end-to-end / Jepsen-style test on three real cluster nodes (processes
# on one machine, image-backed pools).
#
# A concurrent history-checked workload writes and reads 4 KiB slots over
# NVMe/TCP.  Each write puts the next sequence number in the slot; every read must
# return the last acknowledged write or a later attempted (possibly failed) write,
# never an older one and never corrupt bytes.  While it runs:
#
#   1. kill -9 a follower's data plane, wait for its ejection from etcd's in-sync
#      set, restart it, and wait for rejoin/rebuild
#   2. SIGSTOP the other follower past io_timeout: the write stalls, the Nexus
#      ejects it, the write completes; SIGCONT and wait for rejoin
#   3. stop etcd for a few seconds while all copies are healthy: I/O continues
#      (the Nexus does not need the control plane when the in-sync set is stable)
#   4. stop a follower's agent (the node leaves etcd) while its data plane keeps
#      serving: no replacement in grace, I/O continues, agent returns
#   5. kill -9 the Nexus data plane: its agent restarts the Nexus from etcd's
#      committed in-sync sets and the workload resumes
#   6. stop A's agent (Nexus cut off from etcd), move vol1 to B, keep the old
#      Nexus running and prove it cannot serve a stale read or accept a write;
#      restart A's agent so the stale instance is removed
#   7. stop the workload, wait for all members in sync, and read every slot back
#      from the current owner: no acknowledged write was lost, no stale read was
#      served (the workload verifier exits non-zero on any violation)
#
# NVX_CORES="a b c host host2 host3" (default "1 2 3 4 5 6"; the three host
# cores are used by the two workload clients and the direct client);
# NVX_HUGE=1 uses hugepages;
# NVX_SEED picks the workload randomness (default 1).
#   scripts/test-jepsen.sh [workdir]      default workdir: build/jepsen-test
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SPDK="$ROOT/third_party/spdk"
BUILD="$ROOT/build"
WORK="${1:-$BUILD/jepsen-test}"
read -r CA CB CC CH CH2 CH3 <<<"${NVX_CORES:-1 2 3 4 5 6}"
CL1=$CH
CL2=${CH2:-$((CH + 1))}
CL3=${CH3:-$((CH + 2))}
if [[ "${NVX_HUGE:-0}" == 1 ]]; then NOHUGE=(); else NOHUGE=(--no-huge); fi
export LD_LIBRARY_PATH="$SPDK/build/lib:$SPDK/dpdk/build/lib:$SPDK/isa-l/.libs:$SPDK/isa-l-crypto/.libs${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
ETCD_BIN="${NVX_ETCD_BIN:-$ROOT/.tools/bin/etcd}"
EP=127.0.0.1:23792
NQN=nqn.2026-12.io.korslab
VOL_MB=256
SEED="${NVX_SEED:-1}"
MARK_SLOT=63
declare -A PORT=([a]=4420 [b]=4421 [c]=4422) CORE=([a]=$CA [b]=$CB [c]=$CC) PID=() AGENT=()
STARTED=()
ETCD_PID=""
WL_PID=""

cleanup() {
  [[ -n "$WL_PID" ]] && kill "$WL_PID" 2>/dev/null || true
  for n in a b c; do
    [[ -n "${AGENT[$n]:-}" ]] && kill "${AGENT[$n]}" 2>/dev/null || true
    [[ -n "${PID[$n]:-}" ]] && kill -CONT "${PID[$n]}" 2>/dev/null || true
    [[ -n "${PID[$n]:-}" ]] && kill -9 "${PID[$n]}" 2>/dev/null || true
  done
  [[ -n "$ETCD_PID" ]] && kill -CONT "$ETCD_PID" 2>/dev/null || true
  [[ -n "$ETCD_PID" ]] && kill "$ETCD_PID" 2>/dev/null || true
  wait 2>/dev/null || true
  for p in "${STARTED[@]}"; do rm -f -- /dev/shm/*_trace.pid"$p"; done
  true
}
trap cleanup EXIT
step() { printf '\n== %s\n' "$*"; }
fail() {
  echo "FAILED: $*"
  for n in a b c; do echo "--- agent $n"; tail -10 "$WORK/agent-$n.log" 2>/dev/null || true; done
  for n in a b c; do echo "--- data plane $n"; grep -E 'nvx_rvol|ERROR' "$WORK/$n.log" 2>/dev/null | tail -8 || true; done
  [[ -f "$WORK/workload.log" ]] && { echo "--- workload"; tail -20 "$WORK/workload.log"; }
  exit 1
}
rpc() { local n=$1; shift; "$ROOT/scripts/rpc_call.py" -s "$WORK/$n.sock" "$@"; }
ctl() { "$BUILD/korsctl" --etcd "$EP" "$@"; }

vol() {
  ctl --json rvol info vol1 2>/dev/null | python3 -c "import json,sys; v=json.load(sys.stdin); print(eval(sys.argv[1]))" "$1"
}
vol_node() { vol "next(m['node'] for m in v['members'] if m['id'] == $1)"; }
in_sync() { vol 'sorted(v["PGs"][0]["in_sync"])'; }
state_ready() { ctl rvol list | grep -q ' ready '; }
full_sync() { [[ "$(in_sync)" == "[1, 2, 3]" ]]; }
not_in_sync() { [[ "$(in_sync)" != *"$1"* ]]; }
vol_gone() { ! ctl rvol info vol1 >/dev/null 2>&1; }
nexus_ok() {  # nexus_ok NODE: running, not fenced, etcd-backed, current generation
  local g; g=$(vol 'v["generation"]')
  rpc "$1" nvx_rvol_info '{"name":"vol1"}' | python3 -c "import json,sys; d=json.load(sys.stdin); sys.exit(0 if (not d['fenced'] and d['etcd'] and d['generation']==$g) else 1)"
}
rinfo() {  # rinfo NODE PYEXPR
  rpc "$1" nvx_rvol_info '{"name":"vol1"}' | python3 -c "import json,sys; d=json.load(sys.stdin); print(eval(sys.argv[1]))" "$2"
}
no_rvol() { ! rpc "$1" nvx_rvol_info '{"name":"vol1"}' >/dev/null 2>&1; }
exported() { rpc "${1:-a}" nvmf_get_subsystems | grep -q "$NQN:vol-vol1"; }
node_up() { ctl node list | awk -v n="$1" '$1==n && $3=="up"{ok=1} END{exit !ok}'; }
node_down() { ctl node list | awk -v n="$1" '$1==n && $3=="DOWN"{ok=1} END{exit !ok}'; }
shard_gone() { ! rpc "$1" nvx_vol_list | grep -q "s-$2"; }
wl_check() {
  [[ -z "$WL_PID" ]] && return 0
  kill -0 "$WL_PID" 2>/dev/null || { wait "$WL_PID" 2>/dev/null || true; tail -30 "$WORK/workload.log" 2>/dev/null || true; fail "workload verifier stopped early"; }
}
wait_for() {  # wait_for seconds description command...
  local t=$1 what=$2; shift 2
  for _ in $(seq $((t * 4))); do
    "$@" >/dev/null 2>&1 && return 0
    wl_check
    sleep 0.25
  done
  fail "timed out after ${t}s waiting for: $what"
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
    --rpc "$WORK/$n.sock" --commit-socket "$WORK/$n.agent.sock" --pr-dir "$WORK/$n.pr" --ttl 8s \
    --down-out-interval 10m --no-auto-failover >>"$WORK/agent-$n.log" 2>&1 &
  AGENT[$n]=$!
}
stop_agent() { kill "${AGENT[$1]}"; wait "${AGENT[$1]}" 2>/dev/null || true; AGENT[$1]=""; }
kill_dp() { kill -9 "${PID[$1]}"; wait "${PID[$1]}" 2>/dev/null || true; PID[$1]=""; }

core_mask() { printf '0x%x' $((1 << $1)); }
hostcore() { core_mask "$CL1"; }
directcore() { core_mask "$CL3"; }
client_json() {
  cat >"$WORK/init-$1.json" <<JSON
{"subsystems":[{"subsystem":"bdev","config":[{"method":"bdev_nvme_set_options","params":{"enable_flush":true}},
 {"method":"bdev_nvme_attach_controller",
 "params":{"name":"Nvme0","trtype":"tcp","adrfam":"ipv4","traddr":"127.0.0.1","trsvcid":"${PORT[$1]}","subnqn":"$NQN:vol-vol1"}}]}]}
JSON
}
# Direct 4 KiB read/write through one node's export, used for deterministic stale
# read/write probes and rack/pause triggers.  spdk_dd exits 0 even after an I/O
# error completion on a data qid, so that log line is also a failure.
write_node() {  # write_node node infile slot
  timeout 60 "$SPDK/build/bin/spdk_dd" "${NOHUGE[@]}" -s 512 -m "$(directcore)" \
    --json "$WORK/init-$1.json" --if "$2" --ob Nvme0n1 --bs 4096 --seek "$3" \
    >"$WORK/direct-$1.log" 2>&1 && ! grep -q 'print_completion.*qid:[1-9]' "$WORK/direct-$1.log"
}
read_node() {  # read_node node outfile slot
  rm -f -- "$2"
  timeout 60 "$SPDK/build/bin/spdk_dd" "${NOHUGE[@]}" -s 512 -m "$(directcore)" \
    --json "$WORK/init-$1.json" --ib Nvme0n1 --of "$2" --bs 4096 --skip "$3" --count 1 \
    >"$WORK/direct-$1.log" 2>&1 && ! grep -q 'print_completion.*qid:[1-9]' "$WORK/direct-$1.log" \
    && [[ -f "$2" && $(stat -c%s "$2") == 4096 ]]
}
set_endpoint() { echo "$1" >"$WORK/endpoint.tmp"; mv "$WORK/endpoint.tmp" "$WORK/endpoint"; }
current_endpoint() { cat "$WORK/endpoint"; }
fault_victim() {  # a non-Nexus node, optionally excluding one
  local nx=$1 ex=${2:-}
  for n in b c; do [[ "$n" != "$nx" && "$n" != "$ex" ]] && { echo "$n"; return; }; done
  for n in a b c; do [[ "$n" != "$nx" && "$n" != "$ex" ]] && { echo "$n"; return; }; done
}

mkdir -p "$WORK"
cd "$WORK"
rm -f -- ./*.img ./*.log ./*.bin ./*.json ./*.sock ./*.txt endpoint endpoint.tmp stop
rm -f -r -- etcd-data ./*.pr workload-* verify-*
for n in a b c; do client_json "$n"; done

step "1. etcd and three nodes (pool, data plane, agent each)"
"$ETCD_BIN" --data-dir etcd-data --name t --listen-client-urls "http://$EP" --advertise-client-urls "http://$EP" \
  --listen-peer-urls http://127.0.0.1:23802 --initial-advertise-peer-urls http://127.0.0.1:23802 \
  --initial-cluster t=http://127.0.0.1:23802 --log-level error >etcd.log 2>&1 &
ETCD_PID=$!
wait_for 20 "etcd" ctl node list
for n in a b c; do
  "$BUILD/korslab-disk" format "$n.img" --size 8G --tier0 --ring-mb 64 --meta-mb 256 --label "node-$n" --yes >/dev/null
  "$BUILD/korslab-disk" pool-create "$n.img" >/dev/null
  start_dp "$n"
  start_agent "$n"
done
wait_for 20 "three nodes up" bash -c "[[ \$(\"$BUILD/korsctl\" --etcd \"$EP\" node list | grep -c \" up \") == 3 ]]"
ctl node list | sed 's/^/  /'

step "2. korsctl rvol create vol1: 3 copies, Nexus on A"
ctl rvol create --name vol1 --size "${VOL_MB}MiB" --replicas 3 --nexus node-a | sed 's/^/  /'
wait_for 60 "three shards ready" bash -c "[[ \$(\"$BUILD/korsctl\" --etcd \"$EP\" --json rvol info vol1 | grep -c 'ready\": true') == 3 ]]"
wait_for 60 "vol1 exported" exported
wait_for 30 "state ready" state_ready
[[ "$(vol 'v["generation"]')" == 1 ]] || fail "generation $(vol 'v["generation"]'), want 1"
[[ "$(in_sync)" == "[1, 2, 3]" ]] || fail "not full sync at create: $(in_sync)"

NEXUS_NODE=$(vol 'v["nexus_node"]')
NEXUS=${NEXUS_NODE#node-}
[[ "$NEXUS" == a ]] || fail "unexpected initial Nexus node $NEXUS_NODE"
set_endpoint "$NEXUS"
WL_ARGS=(--spdk-dd "$SPDK/build/bin/spdk_dd" --json-prefix "$WORK/init-" --endpoint "$WORK/endpoint"
         --stop "$WORK/stop" --work "$WORK" --slots 16 --workers 2 --seed "$SEED" \
         --host-mask "$(core_mask "$CL1")" --host-mask "$(core_mask "$CL2")")
[[ "${NVX_HUGE:-0}" == 1 ]] || WL_ARGS+=(--no-huge)
python3 "$ROOT/scripts/jepsen_workload.py" "${WL_ARGS[@]}" >"$WORK/workload.log" 2>&1 &
WL_PID=$!
sleep 2
wl_check
echo "  workload running through A (seed $SEED)"

step "3. kill -9 a follower data plane; eject, restart, rejoin under load"
VICTIM=$(fault_victim a)
VICTIM_ID=$(vol "next(m['id'] for m in v['members'] if m['node'] == 'node-$VICTIM')")
echo "  killing node-$VICTIM data plane (member id $VICTIM_ID)"
kill_dp "$VICTIM"
wait_for 15 "follower $VICTIM ejected from etcd in-sync set" not_in_sync "$VICTIM_ID"
wl_check
start_dp "$VICTIM"
wait_for 90 "follower $VICTIM back in sync" full_sync
echo "  node-$VICTIM rejoined; in-sync $(in_sync)"

step "4. freeze the other follower past io_timeout; write completes after eject, then rejoin"
VICTIM2=$(fault_victim a "$VICTIM")
VICTIM2_ID=$(vol "next(m['id'] for m in v['members'] if m['node'] == 'node-$VICTIM2')")
echo "  SIGSTOP node-$VICTIM2 data plane (member id $VICTIM2_ID)"
kill -STOP "${PID[$VICTIM2]}"
head -c 4096 /dev/urandom >freeze.bin
t0=$(date +%s%N)
write_node a freeze.bin 60 || fail "write through A failed while node-$VICTIM2 was frozen"
dt=$(( ($(date +%s%N) - t0) / 1000000 ))
echo "  write took ${dt} ms with node-$VICTIM2 frozen"
wait_for 15 "frozen follower $VICTIM2 ejected" not_in_sync "$VICTIM2_ID"
wl_check
kill -CONT "${PID[$VICTIM2]}"
wait_for 90 "frozen follower $VICTIM2 back in sync" full_sync
echo "  node-$VICTIM2 resumed; in-sync $(in_sync)"

step "5. stop etcd for a few seconds while all copies are healthy: I/O continues"
W0=$(rinfo a 'd["stats"]["writes"]')
kill -STOP "$ETCD_PID"
ok=0
for _ in $(seq 20); do
  W1=$(rinfo a 'd["stats"]["writes"]' 2>/dev/null || echo "$W0")
  if (( W1 > W0 )); then ok=1; break; fi
  sleep 0.25
done
kill -CONT "$ETCD_PID"
(( ok == 1 )) || fail "no write completed through A while etcd was stopped (stats $W0 -> $W1)"
echo "  writes continued through A while etcd was unreachable ($W0 -> $W1)"
wl_check

step "6. stop a follower's agent (node leaves etcd, data plane keeps serving)"
VICTIM3=$(fault_victim a)
VICTIM3_ID=$(vol "next(m['id'] for m in v['members'] if m['node'] == 'node-$VICTIM3')")
echo "  stopping agent node-$VICTIM3 (member id $VICTIM3_ID)"
stop_agent "$VICTIM3"
wait_for 20 "node-$VICTIM3 DOWN in etcd" node_down "node-$VICTIM3"
wait_for 20 "follower $VICTIM3 ejected after agent stop" not_in_sync "$VICTIM3_ID"
wl_check
[[ "$(vol 'len(v["members"])')" == 3 ]] || fail "member set replaced while only agent node-$VICTIM3 was stopped"
[[ "$(vol 'len(v["PGs"][0].get("pending") or [])')" == 0 ]] || fail "replacement started during grace while agent node-$VICTIM3 was stopped"
echo "  node-$VICTIM3 left in-sync; no replacement during grace; I/O continued"
start_agent "$VICTIM3"
wait_for 30 "node-$VICTIM3 back up" node_up "node-$VICTIM3"
wait_for 90 "follower $VICTIM3 back in sync after agent returned" full_sync
echo "  node-$VICTIM3 agent back; data path stayed available; in-sync $(in_sync)"

step "7. kill -9 the Nexus data plane; agent restarts it from etcd's in-sync sets"
G0=$(vol 'v["generation"]')
echo "  killing node-a data plane (Nexus)"
kill_dp a
sleep 1
start_dp a
wait_for 60 "Nexus back on A" nexus_ok a
wait_for 60 "vol1 exported again" exported a
wait_for 90 "all members in sync" full_sync
(( $(vol 'v["generation"]') >= G0 )) || fail "generation went backwards"
echo "  Nexus restarted at generation $(vol 'v["generation"]'); in-sync $(in_sync)"
wl_check

step "8. Nexus/etcd partition: move to B while stale A runs; stale read and write must be refused"
G0=$(vol 'v["generation"]')
A_ID=$(vol "next(m['id'] for m in v['members'] if m['node'] == 'node-a')")
stop_agent a
ctl rvol move vol1 --to node-b | sed 's/^/  /'
wait_for 60 "B Nexus running" nexus_ok b
wait_for 30 "vol1 exported by B" exported b
set_endpoint b
wait_for 90 "B Nexus ejects down A from in-sync" not_in_sync "$A_ID"
[[ "$(vol 'v["nexus_node"]')" == "node-b" ]] || fail "vol1 Nexus node is $(vol 'v["nexus_node"]'), want node-b"
echo "  endpoint is B, generation $(vol 'v["generation"]') (was $G0); A ejected, in-sync $(in_sync)"

head -c 4096 /dev/urandom >marker1.bin
write_node b marker1.bin "$MARK_SLOT" || fail "marker write through new owner B failed"
read_node b marker-read.bin "$MARK_SLOT" && cmp -s marker1.bin marker-read.bin || fail "marker read through B differs"
if read_node a stale-read.bin "$MARK_SLOT"; then
  fail "STALE READ: A's partitioned Nexus returned data after vol1 moved to B"
fi
head -c 4096 /dev/urandom >marker2.bin
if write_node a marker2.bin "$MARK_SLOT"; then
  fail "STALE WRITE: A's partitioned Nexus acknowledged a write after vol1 moved to B"
fi
read_node b marker-check.bin "$MARK_SLOT" && cmp -s marker1.bin marker-check.bin \
  || fail "a refused stale write changed the slot on B"
echo "  stale A refused both read and write; B's data is unchanged"
wl_check

UUID=$(vol 'v["uuid"]')
start_agent a
wait_for 30 "A's agent drops the stale Nexus" no_rvol a
wait_for 20 "A's stale export removed" bash -c "! \"$ROOT/scripts/rpc_call.py\" -s \"$WORK/a.sock\" nvmf_get_subsystems | grep -q '$NQN:vol-vol1'"
wait_for 90 "all members in sync after A agent returns" full_sync
wait_for 5 "workload still healthy on B" wl_check
echo "  A's stale Nexus and export removed; in-sync $(in_sync)"

step "9. stop workload, verify every slot from B and require no lost ack / stale read"
touch "$WORK/stop"
if ! wait "$WL_PID"; then WL_PID=""; tail -30 "$WORK/workload.log"; fail "workload history check failed"; fi
WL_PID=""
cat "$WORK/workload.log" | sed 's/^/  /'
echo "  all slot histories valid"

step "10. korsctl rvol delete: every shard and record gone"
ctl rvol delete vol1 | sed 's/^/  /'
wait_for 30 "vol1 records gone" vol_gone
for n in a b c; do wait_for 20 "node $n shard deleted" shard_gone "$n" "$UUID"; done
echo "  no shard or record of vol1 left"

echo
echo "JEPSEN TEST PASSED"
