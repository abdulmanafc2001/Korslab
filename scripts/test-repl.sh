#!/usr/bin/env bash
# Replication end-to-end test (Phase 2 M3): three data-plane processes on one machine act
# as three nodes. Node A runs the Nexus of a 3-way replicated volume; its members are a
# local shard on A and shards on B and C, reached over NVMe/TCP (header + data digests).
#
#   1. start A, B, C (own pool, RPC socket and NVMe/TCP port each); every node creates a
#      shard volume (volume size + 4356 MiB of thin metadata space); B and C export theirs
#   2. A creates the replicated volume rvol1 over the three shards and exports it
#   3. write 192 MiB through rvol1 over NVMe/TCP; read it back; every shard holds it
#   4. kill -9 C; a write still succeeds (C is ejected); C restarts, reconnects within 5 s,
#      rejoins and is rebuilt; its shard equals the others
#   5. write without FLUSH, then kill -9 B (its unflushed writes may be lost); the next
#      write ejects B; B restarts and the rebuild also restores what it lost
#   6. SIGSTOP C: a write waits for io_timeout (2 s), then C is ejected and the write
#      completes; while C stays frozen, reconnect attempts must not stall later writes;
#      SIGCONT C: it reconnects, rejoins and is rebuilt
#   6b. an unflushed write, kill -9 B and restart it with no write after: B is ejected and
#      rebuilt all the same
#   7. kill -9 A (the Nexus) after an unflushed write; restart A with the in-sync sets it
#      committed: recovery re-syncs the write-intent grains; all shards agree, data intact
#   8. bdevperf 4 KB QD32 random write and read: rvol1 (3 copies) and a plain volume
#   9. delete rvol1; its local shard can be deleted again
#
# No root or kernel NVMe/TCP driver needed. NVX_CORES="a b c host" picks the cores
# (default "1 2 3 4"); NVX_HUGE=1 uses hugepages.
#   scripts/test-repl.sh [workdir]        default workdir: build/repl-test
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SPDK="$ROOT/third_party/spdk"
BUILD="$ROOT/build"
WORK="${1:-$BUILD/repl-test}"
read -r CA CB CC CH <<<"${NVX_CORES:-1 2 3 4}"
if [[ "${NVX_HUGE:-0}" == 1 ]]; then NOHUGE=(); else NOHUGE=(--no-huge); fi
export LD_LIBRARY_PATH="$SPDK/build/lib:$SPDK/dpdk/build/lib:$SPDK/isa-l/.libs:$SPDK/isa-l-crypto/.libs${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
NQN=nqn.2026-12.io.korslab
VOL_MB=1024
META_MB=4356                      # NVX_NEXUS_META_BLOCKS * 4 KiB
SHARD_MB=$((VOL_MB + META_MB))
declare -A PORT=([a]=4420 [b]=4421 [c]=4422) CORE=([a]=$CA [b]=$CB [c]=$CC) PID=()
STARTED=()

cleanup() {
  for n in a b c; do
    [[ -n "${PID[$n]:-}" ]] && kill -CONT "${PID[$n]}" 2>/dev/null && kill -9 "${PID[$n]}" 2>/dev/null
  done
  wait 2>/dev/null
  # SPDK leaves a trace file in /dev/shm per process; a killed one never removes its own
  for p in "${STARTED[@]}"; do rm -f -- /dev/shm/*_trace.pid"$p"; done
  true
}
trap cleanup EXIT
step() { printf '\n== %s\n' "$*"; }
fail() { echo "FAILED: $*"; exit 1; }
rpc() { local n=$1; shift; "$ROOT/scripts/rpc_call.py" -s "$WORK/$n.sock" "$@"; }

start_node() {  # start_node a|b|c [create]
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
  [[ "${2:-}" == create ]] && rpc "$n" nvx_vol_create "{\"name\":\"shard\",\"size_mb\":$SHARD_MB}" >/dev/null
  rpc "$n" nvmf_create_transport '{"trtype":"TCP"}' >/dev/null
  [[ $n == a ]] || export_bdev "$n" "shard-$n" shard
}

export_bdev() {  # export_bdev node nqn-suffix bdev
  rpc "$1" nvmf_create_subsystem "{\"nqn\":\"$NQN:$2\",\"allow_any_host\":true,\"serial_number\":\"NVX$RANDOM\",\"model_number\":\"Korslab\"}" >/dev/null
  rpc "$1" nvmf_subsystem_add_ns "{\"nqn\":\"$NQN:$2\",\"namespace\":{\"bdev_name\":\"$3\"}}" >/dev/null
  rpc "$1" nvmf_subsystem_add_listener "{\"nqn\":\"$NQN:$2\",\"listen_address\":{\"trtype\":\"tcp\",\"adrfam\":\"ipv4\",\"traddr\":\"127.0.0.1\",\"trsvcid\":\"${PORT[$1]}\"}}" >/dev/null
}

trid() { echo "trtype:TCP adrfam:IPv4 traddr:127.0.0.1 trsvcid:${PORT[$1]} subnqn:$NQN:shard-$1"; }

initiator() {  # initiator file port nqn-suffix
  cat >"$1" <<EOF
{"subsystems":[{"subsystem":"bdev","config":[{"method":"bdev_nvme_set_options","params":{"enable_flush":true}},
 {"method":"bdev_nvme_attach_controller",
 "params":{"name":"Nvme0","trtype":"tcp","adrfam":"ipv4","traddr":"127.0.0.1","trsvcid":"$2","subnqn":"$NQN:$3"}}]}]}
EOF
}

hostcore() { printf '0x%x' $((1 << CH)); }

dd_to() {  # dd_to json infile seek_mb
  "$SPDK/build/bin/spdk_dd" "${NOHUGE[@]}" -s 512 -m "$(hostcore)" --json "$1" --if "$2" --ob Nvme0n1 --bs 1048576 \
    --seek "$3" >"$WORK/dd.log" 2>&1 || { tail -20 "$WORK/dd.log"; fail "write over NVMe/TCP"; }
}

dd_from() {  # dd_from json outfile skip_mb count_mb
  "$SPDK/build/bin/spdk_dd" "${NOHUGE[@]}" -s 512 -m "$(hostcore)" --json "$1" --ib Nvme0n1 --of "$2" --bs 1048576 \
    --skip "$3" --count "$4" >"$WORK/dd.log" 2>&1 || { tail -20 "$WORK/dd.log"; fail "read over NVMe/TCP"; }
}

flush_rvol() {
  "$SPDK/build/examples/bdevperf" "${NOHUGE[@]}" -s 512 -m "$(hostcore)" --json "$WORK/init-rvol.json" -q 1 -o 4096 \
    -w flush -t 1 >"$WORK/flush.log" 2>&1 || { tail -20 "$WORK/flush.log"; fail "flush"; }
}

put() {  # put name size_mb offset_mb: random data into rvol1 and into expected.bin
  head -c "$(($2 << 20))" /dev/urandom >"$WORK/$1.bin"
  dd if="$WORK/$1.bin" of="$WORK/expected.bin" bs=1M seek="$3" conv=notrunc status=none
  dd_to "$WORK/init-rvol.json" "$WORK/$1.bin" "$3"
}

expect_rvol() {  # expect_rvol mb: rvol1 [0, mb) equals expected.bin
  dd_from "$WORK/init-rvol.json" "$WORK/rb.bin" 0 "$1"
  cmp -n "$(($1 << 20))" "$WORK/rb.bin" "$WORK/expected.bin" || fail "rvol1 read-back differs"
  echo "  rvol1 [0, $1 MiB) reads back correctly"
}

expect_shard() {  # expect_shard node mb: the shard's client range [0, mb) equals expected.bin
  dd_from "$WORK/init-$1.json" "$WORK/sh.bin" "$META_MB" "$2"
  cmp -n "$(($2 << 20))" "$WORK/sh.bin" "$WORK/expected.bin" || fail "shard $1 differs"
  echo "  shard $1 [0, $2 MiB) holds the same data"
}

info() { rpc a nvx_rvol_info '{"name":"rvol1"}'; }

summary() {
  info | python3 -c "$(cat <<'PY'
import json, sys
d = json.load(sys.stdin)
st = {}
for pg in d["pgs"]:
    for m in pg:
        s = st.setdefault(m["id"], {"state": set(), "deg": 0})
        s["state"].add(m["state"]); s["deg"] += m["degraded_grains"]
print("  members: " + ", ".join(f"{k}={'/'.join(sorted(v['state']))}({v['deg']} grains to copy)" for k, v in sorted(st.items())))
x = d["stats"]
print(f"  stats: {x['writes']} writes, {x['ejections']} ejections, {x['rejoins']} rejoins, "
      f"{x['rebuild_grains']} grains rebuilt, {x['intent_persists']} intent syncs")
PY
)"
}

# state_of ID: in_sync if every PG has it in sync, out if any PG has it out, else rebuilding
state_of() {
  info | python3 -c "$(cat <<'PY'
import json, sys
d = json.load(sys.stdin); i = int(sys.argv[1])
s = {m["state"] for pg in d["pgs"] for m in pg if m["id"] == i}
print("out" if "out" in s else "in_sync" if s == {"in_sync"} else "rebuilding")
PY
)" "$1"
}

wait_in_sync() {  # wait_in_sync seconds
  for _ in $(seq $(($1 * 2))); do
    [[ "$(state_of 1)$(state_of 2)$(state_of 3)" == in_syncin_syncin_sync ]] && { summary; return 0; }
    sleep 0.5
  done
  summary; fail "members not back in sync after $1 s"
}

create_rvol() {  # create_rvol [in_sync-json]
  local extra=""
  [[ -n "${1:-}" ]] && extra=",\"in_sync\":$1"
  [[ -n "${NVX_INTENT_CHUNK_KIB:-}" ]] && extra+=",\"intent_chunk_kib\":$NVX_INTENT_CHUNK_KIB"
  rpc a nvx_rvol_create "{\"name\":\"rvol1\",\"size_mb\":$VOL_MB,\"io_timeout_ms\":2000,\"members\":[
    {\"id\":1,\"shard\":\"shard\"},{\"id\":2,\"trid\":\"$(trid b)\"},{\"id\":3,\"trid\":\"$(trid c)\"}]$extra}"
}

mkdir -p "$WORK"
cd "$WORK"
rm -f -- a.img b.img c.img a.log b.log c.log ./*.bin ./*.json
truncate -s 0 expected.bin
truncate -s "${VOL_MB}M" expected.bin
initiator init-rvol.json "${PORT[a]}" rvol1
for n in a b c; do initiator "init-$n.json" "${PORT[$n]}" "shard-$n"; done

step "1. three nodes, one pool and one ${SHARD_MB} MiB thin shard each"
for n in a b c; do
  "$BUILD/korslab-disk" format "$n.img" --size 8G --tier0 --ring-mb 64 --meta-mb 256 --label "node-$n" --yes >/dev/null
  "$BUILD/korslab-disk" pool-create "$n.img" >/dev/null
  start_node "$n" create
done
echo "  nodes up: A port ${PORT[a]}, B port ${PORT[b]}, C port ${PORT[c]}"

step "2. A creates rvol1 (${VOL_MB} MiB, 3 copies) and exports it"
create_rvol | tr -d '\n ' ; echo
export_bdev a rvol1 rvol1
export_bdev a shard-a shard
summary

step "3. 192 MiB through rvol1; every shard holds it"
put d1 192 0
flush_rvol
expect_rvol 192
for n in a b c; do expect_shard "$n" 192; done

step "4. kill -9 C; writes go on; C restarts, rejoins and is rebuilt"
kill -9 "${PID[c]}"; wait "${PID[c]}" 2>/dev/null || true
put d2 64 192
flush_rvol
[[ "$(state_of 3)" == out ]] || fail "C should be out"
summary
start_node c
wait_in_sync 60
expect_shard c 256

step "5. unflushed write, kill -9 B; the next write ejects B; its rebuild restores what it lost"
put d3 32 256
kill -9 "${PID[b]}"; wait "${PID[b]}" 2>/dev/null || true
put d4 8 288
flush_rvol
[[ "$(state_of 2)" == out ]] || fail "B should be out"
summary
start_node b
wait_in_sync 60
expect_shard b 296

step "6. SIGSTOP C: a write waits io_timeout (2 s), C is ejected; SIGCONT: it rejoins"
kill -STOP "${PID[c]}"
t0=$(date +%s%N)
put d5 16 296
t=$((($(date +%s%N) - t0) / 1000000))
echo "  write with C frozen took $t ms"
[[ $t -ge 1500 ]] || fail "the write did not wait for the timeout"
[[ "$(state_of 3)" == out ]] || fail "C should be out after the timeout"
# Still frozen while the Nexus retries it (every 5 s): the retry must not stall I/O.
sleep 7
t0=$(date +%s%N)
put d5b 1 300
t=$((($(date +%s%N) - t0) / 1000000))
echo "  write while frozen C is being reconnected took $t ms"
[[ $t -lt 2500 ]] || fail "a reconnect attempt to the frozen node stalled the volume"
[[ "$(state_of 2)" == in_sync ]] || fail "B dropped out while C was frozen"
kill -CONT "${PID[c]}"
wait_in_sync 60
flush_rvol
expect_shard c 312

step "6b. idle: unflushed write, kill -9 B, B is back, and no write follows; B still catches up"
ejections() { info | python3 -c 'import json,sys; print(json.load(sys.stdin)["stats"]["ejections"])'; }
put d5c 4 304
e0=$(ejections)
kill -9 "${PID[b]}"; wait "${PID[b]}" 2>/dev/null || true
start_node b
for _ in $(seq 40); do (($(ejections) > e0)) && break; sleep 0.5; done
(($(ejections) > e0)) || fail "an unreachable copy still counts as in sync on an idle volume"
wait_in_sync 60
expect_shard b 312

step "7. kill -9 A (the Nexus) after an unflushed write; restart with the committed in-sync sets"
put d6 8 312
in_sync=$(info | python3 -c 'import json,sys; print(json.dumps(json.load(sys.stdin)["in_sync"]))')
kill -9 "${PID[a]}"; wait "${PID[a]}" 2>/dev/null || true
start_node a
create_rvol "$in_sync" | tr -d '\n ' ; echo
export_bdev a rvol1 rvol1
export_bdev a shard-a shard
summary
wait_in_sync 60
# The unflushed 8 MiB may be old or new on A (it crashed), but every copy must agree.
dd_from init-rvol.json rb.bin 0 320
cmp -n $((312 << 20)) rb.bin expected.bin || fail "flushed data changed after the Nexus restart"
for n in a b c; do
  dd_from "init-$n.json" "sh-$n.bin" "$META_MB" 320
  cmp rb.bin "sh-$n.bin" || fail "shard $n differs from rvol1 after recovery"
done
echo "  every shard equals rvol1 after recovery; flushed data intact"

step "8. bdevperf 4 KB QD 32 (5 s): rvol1 with 3 copies, then a plain local volume"
rpc a nvx_vol_create '{"name":"plain","size_mb":1024}' >/dev/null
export_bdev a plain plain
initiator init-plain.json "${PORT[a]}" plain
# PERF_RUNS: extra "target:workload:qd" runs (NVX_PERF_EXTRA adds more); rvol runs also
# print what one client write cost the Nexus (member writes, intent syncs, flushes)
PERF_RUNS="rvol:randwrite:32 rvol:randread:32 plain:randwrite:32 plain:randread:32 ${NVX_PERF_EXTRA:-}"
for run in $PERF_RUNS; do
  IFS=: read -r target wl qd <<<"$run"
  log="perf-$target-$wl-q$qd.log"
  [[ $target == rvol ]] && rpc a nvx_rvol_info '{"name":"rvol1"}' >stats-before.json
  cg0=$(cat /sys/fs/cgroup/cpu.stat 2>/dev/null || true)
  "$SPDK/build/examples/bdevperf" "${NOHUGE[@]}" -s 512 -m "$(hostcore)" --json "init-$target.json" -q "$qd" -o 4096 \
    -w "$wl" -t 5 >"$log" 2>&1 || { tail -20 "$log"; fail "bdevperf"; }
  cg1=$(cat /sys/fs/cgroup/cpu.stat 2>/dev/null || true)
  [[ $target == rvol ]] && rpc a nvx_rvol_info '{"name":"rvol1"}' >stats-after.json
  python3 - "$target" "$wl" "$qd" "$log" "$cg0" "$cg1" <<'PY'
import json, os, sys
target, wl, qd, path, cg0, cg1 = sys.argv[1:7]
for line in open(path, errors="replace"):
    t = line.strip()
    if t.startswith("Total") and ":" in t:
        f = t.split(":", 1)[1].split()
        print(f"  {target:<6} {wl:<10} QD{qd:<3} {float(f[0]):>10,.0f} IOPS  {float(f[1]):8.2f} MiB/s  avg latency {float(f[4]) / 1000:8.2f} ms")
if target == "rvol" and os.path.exists("stats-after.json"):
    def st(p):
        j = json.load(open(p))
        return (j[0] if isinstance(j, list) else j)["stats"]
    a, b = st("stats-before.json"), st("stats-after.json")
    d = {k: b[k] - a[k] for k in b}
    n = d["writes"] or d["reads"] or 1
    print("         per client I/O: " + ", ".join(f"{k} {d[k] / n:.3f}" for k in
          ("member_writes", "intent_persists", "intent_clears", "flushes") ) + f"  ({d['writes']} writes, {d['reads']} reads)")
    os.remove("stats-after.json")
# A CPU-limited container (cgroup v2 cpu.max) is paused once it used its quota for the period
c0 = dict(l.split() for l in cg0.splitlines() if len(l.split()) == 2)
c1 = dict(l.split() for l in cg1.splitlines() if len(l.split()) == 2)
if "nr_periods" in c0 and "nr_periods" in c1:
    per = int(c1["nr_periods"]) - int(c0["nr_periods"]) or 1
    thr = int(c1["nr_throttled"]) - int(c0["nr_throttled"])
    tus = int(c1.get("throttled_usec", 0)) - int(c0.get("throttled_usec", 0))
    cpu = (int(c1["usage_usec"]) - int(c0["usage_usec"])) / (per * 100000)
    print(f"         cgroup: throttled in {thr}/{per} periods ({100 * thr / per:.0f}%), paused {tus / 1000:.0f} ms, {cpu:.2f} CPUs busy")
PY
done
summary

step "9. delete rvol1; its local shard is free again"
rpc a nvmf_delete_subsystem "{\"nqn\":\"$NQN:rvol1\"}" >/dev/null
rpc a nvmf_delete_subsystem "{\"nqn\":\"$NQN:shard-a\"}" >/dev/null
if rpc a nvx_vol_delete '{"name":"shard"}' >/dev/null 2>&1; then fail "a shard in use was deleted"; fi
rpc a nvx_rvol_delete '{"name":"rvol1"}' >/dev/null
rpc a nvx_vol_delete '{"name":"shard"}' >/dev/null
echo "  rvol1 deleted, shard released"

for n in a b c; do kill -INT "${PID[$n]}"; wait "${PID[$n]}" 2>/dev/null || true; PID[$n]=""; done
grep -h "nvx_rvol" a.log | sed 's/^.*nvx_rvol/nvx_rvol/' | sort | uniq -c | sort -rn | head -12 || true
echo
echo "REPLICATION TEST PASSED"
