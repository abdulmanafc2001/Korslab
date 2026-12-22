#!/usr/bin/env bash
# Phase 3.2 end-to-end: parallel rebuild across nodes (spec 5.8).
#
# The same node failure is run twice on a fresh six-node cluster, first with
# --rebuild-parallel 1 (one PG copied at a time, as before 3.2), then with the default 8:
#   1. etcd; six nodes A..F (pool, data plane and agent each), rebuild cap 8 MB/s per
#      target node, at most 2 PG rebuilds into one node at once
#   2. korsctl rvol create vol1 (8 GiB, 2 copies, 32 PGs striped over the nodes); 16 MiB of
#      data written into every 256 MiB segment through the Nexus
#   3. kill the non-Nexus member that hosts the most PGs; after the grace period each PG it
#      hosted is rebuilt onto its own replacement node
#   4. while it runs, korsctl rebuild list shows the rebuilds (target node, progress, rate);
#      with parallel 8 at least two copy at the same time, with parallel 1 never more than
#      one
#   5. every PG back to 2 in-sync members, the failed member retired, data intact; the
#      failed node's PGs now live on at least three different replacement nodes
# The total rebuild rate of both runs is reported (from the Nexus's "back in sync" log
# lines); parallel 8 must be at least 1.5 times faster.
#
# NVX_CORES="a b c d e f host" (default "1 2 3 4 5 6 7").
#   scripts/test-rebuild.sh [workdir]      default workdir: build/rebuild-test
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SPDK="$ROOT/third_party/spdk"
BUILD="$ROOT/build"
WORK="${1:-$BUILD/rebuild-test}"
read -r CA CB CC CD CE CF CH <<<"${NVX_CORES:-1 2 3 4 5 6 7}"
if [[ "${NVX_HUGE:-0}" == 1 ]]; then NOHUGE=(); else NOHUGE=(--no-huge); fi
export LD_LIBRARY_PATH="$SPDK/build/lib:$SPDK/dpdk/build/lib:$SPDK/isa-l/.libs:$SPDK/isa-l-crypto/.libs${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
ETCD_BIN="${NVX_ETCD_BIN:-$ROOT/.tools/bin/etcd}"
EP=127.0.0.1:23793
NQN=nqn.2026-12.io.korslab
NODES=(a b c d e f)
VOL_MB=8192
SEG_MB=256
DATA_MB=16
PGS=32
GRACE=10s
CAP_MBPS=8
INBOUND=2
declare -A PORT=([a]=4440 [b]=4441 [c]=4442 [d]=4443 [e]=4444 [f]=4445) \
  CORE=([a]=$CA [b]=$CB [c]=$CC [d]=$CD [e]=$CE [f]=$CF) PID=() AGENT=()
STARTED=()
ETCD_PID=""
PAR=1

stop_all() {
  for n in "${NODES[@]}"; do
    [[ -n "${AGENT[$n]:-}" ]] && kill "${AGENT[$n]}" 2>/dev/null
    [[ -n "${PID[$n]:-}" ]] && kill -CONT "${PID[$n]}" 2>/dev/null && kill -9 "${PID[$n]}" 2>/dev/null
    AGENT[$n]=""; PID[$n]=""
  done
  [[ -n "$ETCD_PID" ]] && kill "$ETCD_PID" 2>/dev/null
  ETCD_PID=""
  wait 2>/dev/null
  for p in "${STARTED[@]}"; do rm -f -- /dev/shm/*_trace.pid"$p"; done
  STARTED=()
  true
}
trap stop_all EXIT
step() { printf '\n== %s\n' "$*"; }
fail() {
  echo "FAILED (parallel $PAR): $*"
  ctl rvol info vol1 2>/dev/null | sed 's/^/  /'
  ctl rebuild list 2>/dev/null | sed 's/^/  /'
  for n in "${NODES[@]}"; do echo "--- agent $n"; tail -10 "$WORK/agent-$n.log" 2>/dev/null; done
  for n in "${NODES[@]}"; do echo "--- data plane $n"; grep -E 'nvx_rvol|ERROR' "$WORK/$n.log" 2>/dev/null | tail -8; done
  exit 1
}
rpc() { local n=$1; shift; "$ROOT/scripts/rpc_call.py" -s "$WORK/$n.sock" "$@"; }
ctl() { "$BUILD/korsctl" --etcd "$EP" "$@"; }
vol() {
  ctl --json rvol info "$1" 2>/dev/null |
    python3 -c "import json,sys; v=json.load(sys.stdin); print(eval(sys.argv[1]))" "$2"
}
all_sync() {
  [[ "$(vol "$1" 'all(sorted(p["in_sync"]) == sorted(p.get("members") or []) and not p.get("pending")
    and len(p["in_sync"]) == v["replicas"] for p in v["PGs"])')" == True ]]
}
state_ready() { ctl rvol list | awk -v n="$1" '$1==n && / ready /{ok=1} END{exit !ok}'; }
wait_for() {  # wait_for seconds description command...
  local t=$1 what=$2; shift 2
  for _ in $(seq $((t * 4))); do
    "$@" >/dev/null 2>&1 && return 0
    sleep 0.25
  done
  fail "timed out after ${t}s waiting for: $what"
}
nodes_up() { [[ "$(ctl node list | awk '$3=="up"{n++} END{print n+0}')" == "${#NODES[@]}" ]]; }
node_down() { ctl node list | awk -v n="$1" '$1==n && $3=="DOWN"{ok=1} END{exit !ok}'; }
victim_retired() {
  [[ "$(vol vol1 "any(m['node'] == '$VICTIM_NODE' for m in v['members'])")" == False ]]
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
    --down-out-interval "$GRACE" --rebuild-inbound "$INBOUND" --rebuild-outbound 4 \
    --rebuild-qos-mbps "$CAP_MBPS" --rebuild-parallel "$PAR" \
    >>"$WORK/agent-$n.log" 2>&1 &
  AGENT[$n]=$!
}
stop_agent() { kill "${AGENT[$1]}"; wait "${AGENT[$1]}" 2>/dev/null || true; AGENT[$1]=""; }
kill_dp() { kill -9 "${PID[$1]}"; wait "${PID[$1]}" 2>/dev/null || true; PID[$1]=""; }

client_json() {  # client_json VOLUME NODE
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

# rebuild_rate NODE: "MIB SECONDS PGS" from the Nexus log's "back in sync ... copied in" lines:
# the bytes copied and the time from the first rebuild start to the last finish.
rebuild_rate() {
  python3 - "$WORK/$1.log" <<'PY'
import re, sys, datetime
pat = re.compile(r'^\[(\S+ \S+)\].*member \d+ back in sync in PG \d+ \((\d+) MiB copied in (\d+) ms\)')
mib, starts, ends = 0, [], []
for line in open(sys.argv[1], errors="replace"):
    m = pat.search(line)
    if not m:
        continue
    end = datetime.datetime.strptime(m.group(1), "%Y-%m-%d %H:%M:%S.%f").timestamp()
    mib += int(m.group(2))
    ends.append(end)
    starts.append(end - int(m.group(3)) / 1000.0)
secs = max(ends) - min(starts) if ends else 0
print(mib, f"{secs:.1f}", len(ends))
PY
}

# One failure and rebuild with --rebuild-parallel $PAR. Sets RATE (MB/s) and MAXRUN.
run_cycle() {
  stop_all
  mkdir -p "$WORK"
  cd "$WORK"
  rm -f -- ./*.img ./*.log ./*.bin ./*.json ./*.sock
  rm -f -r -- etcd-data ./*.pr

  step "[parallel $PAR] 1. etcd and six nodes, rebuild cap $CAP_MBPS MB/s per target node, inbound $INBOUND"
  "$ETCD_BIN" --data-dir etcd-data --name t --listen-client-urls "http://$EP" --advertise-client-urls "http://$EP" \
    --listen-peer-urls http://127.0.0.1:23803 --initial-advertise-peer-urls http://127.0.0.1:23803 \
    --initial-cluster t=http://127.0.0.1:23803 --log-level error >etcd.log 2>&1 &
  ETCD_PID=$!
  wait_for 20 "etcd" ctl node list
  for n in "${NODES[@]}"; do
    "$BUILD/korslab-disk" format "$n.img" --size 12G --tier0 --ring-mb 64 --meta-mb 256 --label "node-$n" --yes >/dev/null
    "$BUILD/korslab-disk" pool-create "$n.img" >/dev/null
    start_dp "$n"
    start_agent "$n"
  done
  wait_for 20 "six nodes up" nodes_up
  echo "  six nodes up"

  step "[parallel $PAR] 2. vol1: ${VOL_MB} MiB, 2 copies, $PGS PGs; ${DATA_MB} MiB in every segment"
  ctl rvol create --name vol1 --size "${VOL_MB}MiB" --replicas 2 --pg-count "$PGS" | sed 's/^/  /'
  wait_for 90 "vol1 ready" state_ready vol1
  wait_for 60 "vol1 PGs in sync" all_sync vol1
  NEXUS_NODE=$(vol vol1 'v["nexus_node"]')
  client_json vol1 "${NEXUS_NODE#node-}"
  : >expected.bin
  truncate -s "$((VOL_MB << 20))" expected.bin
  for ((s = 0; s < VOL_MB / SEG_MB; s++)); do
    head -c "$((DATA_MB << 20))" /dev/urandom >seg.bin
    dd_to vol1 seg.bin $((s * SEG_MB)) || { tail -20 dd.log; fail "write segment $s"; }
    dd if=seg.bin of=expected.bin bs=1M seek=$((s * SEG_MB)) conv=notrunc status=none
  done
  echo "  $((VOL_MB / SEG_MB * DATA_MB)) MiB written; nexus on $NEXUS_NODE"

  step "[parallel $PAR] 3. kill the non-Nexus member hosting the most PGs"
  VICTIM_ID=$(vol vol1 "max((m['id'] for m in v['members'] if m['node'] != '$NEXUS_NODE'),
    key=lambda i: sum(i in p['members'] for p in v['PGs']))")
  VICTIM_NODE=$(vol vol1 "next(m['node'] for m in v['members'] if m['id'] == $VICTIM_ID)")
  AFFECTED=$(vol vol1 "[pg for pg, p in enumerate(v['PGs']) if $VICTIM_ID in p['members']]")
  echo "  victim $VICTIM_NODE (member $VICTIM_ID) hosts PGs $AFFECTED"
  ctl --json rvol info vol1 >layout-before.json
  VICTIM=${VICTIM_NODE#node-}
  stop_agent "$VICTIM"
  kill_dp "$VICTIM"
  wait_for 20 "node $VICTIM_NODE DOWN" node_down "$VICTIM_NODE"

  step "[parallel $PAR] 4. rebuilds in progress (korsctl rebuild list)"
  MAXRUN=0
  SHOWN=0
  local deadline=$((SECONDS + 300))
  until all_sync vol1 && victim_retired; do
    ((SECONDS < deadline)) || fail "rebuild did not finish in 300 s"
    local snap
    snap=$(ctl --json rebuild list 2>/dev/null || echo '[]')
    read -r run <<<"$(python3 -c '
import json, sys
r = json.loads(sys.argv[1] or "[]") or []
print(sum(1 for x in r if x.get("running")))' "$snap")"
    ((run > MAXRUN)) && MAXRUN=$run
    if ((run > 0 && SHOWN == 0)); then
      ctl rebuild list | sed 's/^/  /'
      SHOWN=1
    fi
    sleep 0.5
  done
  ctl --json rvol info vol1 >layout-after.json
  # Replacement nodes: in each PG the victim was in, the node that took its place.
  read -r NTARGETS TGLIST <<<"$(python3 - layout-before.json layout-after.json "$VICTIM_NODE" <<'PY'
import json, sys
b, a, victim = json.load(open(sys.argv[1])), json.load(open(sys.argv[2])), sys.argv[3]
def nodes(v, p):
    by = {m["id"]: m["node"] for m in v["members"]}
    return {by.get(i, "?") for i in (p.get("members") or [])}
got = set()
for pb, pa in zip(b["PGs"], a["PGs"]):
    before = nodes(b, pb)
    if victim in before:
        got |= nodes(a, pa) - before
print(len(got), ",".join(sorted(got)) or "-")
PY
)"
  echo "  at most $MAXRUN rebuild(s) copying at once; replacements on $NTARGETS node(s): $TGLIST"

  step "[parallel $PAR] 5. every PG back to 2 in-sync members; data intact"
  read -r MIB SECS NPG <<<"$(rebuild_rate "${NEXUS_NODE#node-}")"
  [[ "$NPG" -ge 1 ]] || fail "no rebuild finished in the Nexus log"
  RATE=$(python3 -c "print(f'{$MIB * 1.048576 / max($SECS, 0.1):.1f}')")
  echo "  $NPG PG rebuild(s): $MIB MiB in $SECS s = $RATE MB/s"
  if ((PAR > 1)); then
    dd_from vol1 rb.bin 0 "$VOL_MB"
    cmp rb.bin expected.bin || fail "vol1 read-back differs after the rebuild"
    echo "  vol1 [0, $VOL_MB MiB) reads back correctly"
  fi
  [[ -z "$(ctl rebuild list | grep -v '^no rebuilds')" ]] || fail "rebuild records left after the rebuild"
  echo "  no rebuild record left"
}

PAR=1
run_cycle
SERIAL_RATE=$RATE
((NTARGETS >= 3)) || fail "the failed node's PGs went to $NTARGETS node(s), want at least 3"
((MAXRUN <= 1)) || fail "parallel 1 ran $MAXRUN rebuilds at once"

PAR=8
run_cycle
PARALLEL_RATE=$RATE
((NTARGETS >= 3)) || fail "the failed node's PGs went to $NTARGETS node(s), want at least 3"
((MAXRUN >= 2)) || fail "parallel 8 never ran two rebuilds at once"

python3 -c "import sys; sys.exit(0 if $PARALLEL_RATE >= 1.5 * $SERIAL_RATE else 1)" ||
  fail "parallel rebuild $PARALLEL_RATE MB/s is not 1.5x serial $SERIAL_RATE MB/s"

echo
echo "  rebuild rate: parallel 1 $SERIAL_RATE MB/s, parallel 8 $PARALLEL_RATE MB/s (cap $CAP_MBPS MB/s per target)"
echo "REBUILD TEST PASSED"
