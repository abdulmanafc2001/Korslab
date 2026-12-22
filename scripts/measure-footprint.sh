#!/usr/bin/env bash
# Node resource footprint (Phase 3 step 3.2a): how much hugepage memory (the SPDK/DPDK
# heap) and RAM each data plane really uses, idle and under load.
#
# Three data-plane processes on one machine act as three nodes. Node A runs the Nexus of
# NVOL replicated volumes (3 copies: a local shard plus shards on B and C over NVMe/TCP).
# At each phase every node reports:
#   heap     DPDK heap in use: what hugepages must hold (bounded by -s / DP_MEM)
#   rss/hwm  resident RAM now / peak (with --no-huge the touched part of the heap is in it)
#   top pools: the largest DPDK mempools (fixed at start: buffer and I/O pools)
# Phases: started (pool open, NVMe/TCP transport), volumes created and exported, 4 KiB
# random write, 128 KiB sequential write and 4 KiB random read on every volume (QD per
# volume: 1024 / NVOL, at most 128; QD / 4 for 128 KiB), and a rebuild of every volume
# onto C (killed, written to, restarted) under load.
#
# DP_MEM (MiB, default 2048) sizes each data plane (-s). A run with a small DP_MEM that
# still passes shows the floor. NVOL (default 8) volumes. NVX_CORES="a b c host"
# (default "1 2 3 4"); NVX_HUGE=1 uses hugepages. Results also in $WORK/footprint.json.
#   scripts/measure-footprint.sh [workdir]     default workdir: build/footprint
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SPDK="$ROOT/third_party/spdk"
BUILD="$ROOT/build"
WORK="${1:-$BUILD/footprint}"
read -r CA CB CC CH <<<"${NVX_CORES:-1 2 3 4}"
if [[ "${NVX_HUGE:-0}" == 1 ]]; then NOHUGE=(); else NOHUGE=(--no-huge); fi
export LD_LIBRARY_PATH="$SPDK/build/lib:$SPDK/dpdk/build/lib:$SPDK/isa-l/.libs:$SPDK/isa-l-crypto/.libs${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
NQN=nqn.2026-12.io.korslab
DP_MEM="${DP_MEM:-2048}"
NVOL="${NVOL:-8}"
VOL_MB=1024
META_MB=4356                      # NVX_NEXUS_META_BLOCKS * 4 KiB
SHARD_MB=$((VOL_MB + META_MB))
LOAD_S="${LOAD_S:-12}"
# Host queue depth per volume: the same total load (about 1024 random I/Os in flight)
# whatever NVOL is, so single-core test nodes are not overloaded into I/O timeouts
QD="${QD:-$(( (1024 / NVOL) > 128 ? 128 : (1024 / NVOL) > 4 ? 1024 / NVOL : 4 ))}"
QDSEQ=$(( QD / 4 > 1 ? QD / 4 : 1 ))
DP_ARGS=(${DP_EXTRA_ARGS:-})      # extra data plane options (pool sizes under test)
declare -A PORT=([a]=4430 [b]=4431 [c]=4432) CORE=([a]=$CA [b]=$CB [c]=$CC) PID=()
STARTED=()
BGPID=""

cleanup() {
  [[ -n "$BGPID" ]] && kill -9 "$BGPID" 2>/dev/null
  for n in a b c; do [[ -n "${PID[$n]:-}" ]] && kill -9 "${PID[$n]}" 2>/dev/null; done
  wait 2>/dev/null
  for p in "${STARTED[@]}"; do rm -f -- /dev/shm/*_trace.pid"$p"; done
  true
}
trap cleanup EXIT
step() { printf '\n== %s\n' "$*"; }
fail() { echo "FAILED: $*"; exit 1; }
rpc() { local n=$1; shift; "$ROOT/scripts/rpc_call.py" -s "$WORK/$n.sock" "$@"; }

export_bdev() {  # export_bdev node nqn-suffix bdev
  rpc "$1" nvmf_create_subsystem "{\"nqn\":\"$NQN:$2\",\"allow_any_host\":true,\"serial_number\":\"NVX$RANDOM\",\"model_number\":\"Korslab\"}" >/dev/null
  rpc "$1" nvmf_subsystem_add_ns "{\"nqn\":\"$NQN:$2\",\"namespace\":{\"bdev_name\":\"$3\"}}" >/dev/null
  rpc "$1" nvmf_subsystem_add_listener "{\"nqn\":\"$NQN:$2\",\"listen_address\":{\"trtype\":\"tcp\",\"adrfam\":\"ipv4\",\"traddr\":\"127.0.0.1\",\"trsvcid\":\"${PORT[$1]}\"}}" >/dev/null
}

start_node() {  # start_node a|b|c [create]
  local n=$1 i
  rm -f -- "$WORK/$n.sock"
  "$BUILD/korslab-dataplane" "${NOHUGE[@]}" -s "$DP_MEM" "${DP_ARGS[@]}" -r "$WORK/$n.sock" \
    -m "$(printf '0x%x' $((1 << ${CORE[$n]})))" >>"$WORK/$n.log" 2>&1 &
  PID[$n]=$!; STARTED+=("$!")
  for _ in $(seq 100); do
    [[ -S "$WORK/$n.sock" ]] && rpc "$n" spdk_get_version >/dev/null 2>&1 && break
    kill -0 "${PID[$n]}" 2>/dev/null || { tail -20 "$WORK/$n.log"; fail "node $n died"; }
    sleep 0.1
  done
  rpc "$n" nvx_pool_open "{\"path\":\"$WORK/$n.img\"}" >/dev/null
  rpc "$n" nvmf_create_transport '{"trtype":"TCP"}' >/dev/null
  for i in $(seq "$NVOL"); do
    [[ "${2:-}" == create ]] && rpc "$n" nvx_vol_create "{\"name\":\"shard$i\",\"size_mb\":$SHARD_MB}" >/dev/null
    [[ $n == a ]] || export_bdev "$n" "shard-$n-$i" "shard$i"
  done
}

trid() { echo "trtype:TCP adrfam:IPv4 traddr:127.0.0.1 trsvcid:${PORT[$1]} subnqn:$NQN:shard-$1-$2"; }

# One host bdevperf over every exported volume (one NVMe/TCP controller each)
host_json() {
  local i sep=""
  {
    printf '{"subsystems":[{"subsystem":"bdev","config":[{"method":"bdev_nvme_set_options","params":{"enable_flush":true}}'
    for i in $(seq "$NVOL"); do
      printf ',{"method":"bdev_nvme_attach_controller","params":{"name":"V%d","trtype":"tcp","adrfam":"ipv4","traddr":"127.0.0.1","trsvcid":"%s","subnqn":"%s:rvol%d"}}' \
        "$i" "${PORT[a]}" "$NQN" "$i"
    done
    printf ']}]}\n'
  } >"$WORK/host.json"
}

load_bg() {  # load_bg workload io_size qd seconds: host load in the background
  "$SPDK/build/examples/bdevperf" "${NOHUGE[@]}" -s 1024 -m "$(printf '0x%x' $((1 << CH)))" --json "$WORK/host.json" \
    -q "$3" -o "$2" -w "$1" -t "$4" >"$WORK/load-$1-$2.log" 2>&1 &
  BGPID=$!
}

load_wait() {
  wait "$BGPID" || { tail -20 "$WORK/load-"*.log; fail "host load"; }
  BGPID=""
  python3 - "$WORK"/load-*.log <<'PY'
import sys
for p in sys.argv[1:]:
    for line in open(p, errors="replace"):
        t = line.strip()
        if t.startswith("Total") and ":" in t:
            f = t.split(":", 1)[1].split()
            print(f"  load: {float(f[0]):,.0f} IOPS, {float(f[1]):,.0f} MiB/s")
PY
  rm -f "$WORK"/load-*.log
}

sample() {  # sample PHASE: memory of every running node into samples.jsonl
  local n
  for n in a b c; do
    [[ -n "${PID[$n]:-}" ]] || continue
    rpc "$n" env_dpdk_get_mem_stats >/dev/null 2>&1 || continue
    python3 - "$1" "$n" "${PID[$n]}" /tmp/spdk_mem_dump.txt >>"$WORK/samples.jsonl" <<'PY'
import json, re, sys
phase, node, pid, dump = sys.argv[1:]
txt = open(dump).read()
heap = {}
for k, v in re.findall(r"(Heap_size|Alloc_size):(\d+)", txt):   # summed over every heap
    heap[k] = heap.get(k, 0) + int(v)
pools = []
for m in re.finditer(r"mempool <([^>]+)>@\S+\n(.*?)(?=\nmempool <|\Z)", txt, re.S):
    f = dict(re.findall(r"^\s*(\w+)=(\d+)", m.group(2), re.M))
    if "size" in f and "total_obj_size" in f:
        pools.append((m.group(1), int(f["size"]) * int(f["total_obj_size"])))
st = dict(l.split(":", 1) for l in open(f"/proc/{pid}/status") if ":" in l)
kb = lambda k: int(st.get(k, "0 kB").split()[0])
pools.sort(key=lambda p: -p[1])
# Resident memory split: DPDK heap mappings (hugepages, or memfd segments with --no-huge)
# versus everything else (malloc'd metadata, code, stacks): the RAM a node needs besides hugepages
dpdk = other = 0
name = ""
for l in open(f"/proc/{pid}/smaps"):
    f = l.split()
    if f and "-" in f[0] and len(f) >= 5 and not f[0].endswith(":"):
        name = f[5] if len(f) > 5 else ""
    elif f and f[0] == "Rss:":
        if any(k in name for k in ("memfd", "rtemap", "hugepage", "map_")):
            dpdk += int(f[1])
        else:
            other += int(f[1])
print(json.dumps(dict(phase=phase, node=node, heap_mb=heap.get("Heap_size", 0) / 2**20,
                      heap_used_mb=heap.get("Alloc_size", 0) / 2**20, rss_mb=kb("VmRSS") / 1024,
                      hwm_mb=kb("VmHWM") / 1024, rss_dpdk_mb=dpdk / 1024, rss_other_mb=other / 1024, pools=[(p, s / 2**20) for p, s in pools[:6]])))
PY
  done
  python3 - "$1" "$WORK/samples.jsonl" <<'PY'
import json, sys
phase, path = sys.argv[1:]
for l in open(path):
    s = json.loads(l)
    if s["phase"] == phase:
        print(f"  {phase:<14} node {s['node']}: heap used {s['heap_used_mb']:7.1f} MiB of {s['heap_mb']:.0f}"
              f" | RSS {s['rss_mb']:6.1f} MiB (peak {s['hwm_mb']:.1f}; outside the heap {s['rss_other_mb']:.1f})")
PY
}

not_in_sync() {  # members of all volumes that are not in sync
  for i in $(seq "$NVOL"); do rpc a nvx_rvol_info "{\"name\":\"rvol$i\"}"; done | grep -cE '"state": ?"(rebuilding|out)"' || true
}

mkdir -p "$WORK"; WORK="$(cd "$WORK" && pwd)"
cd "$WORK"
rm -f -- ./*.img ./*.log samples.jsonl footprint.json
echo "data plane -s $DP_MEM MiB ${NOHUGE[*]:-(hugepages)} ${DP_ARGS[*]:-}; $NVOL volumes x 3 copies"

step "1. three nodes, one pool and $NVOL thin shards each"
for n in a b c; do
  "$BUILD/korslab-disk" format "$n.img" --size 64G --tier0 --ring-mb 64 --meta-mb 256 --label "node-$n" --yes >/dev/null
  "$BUILD/korslab-disk" pool-create "$n.img" >/dev/null
  start_node "$n" create
done
sample started

step "2. A creates $NVOL replicated volumes (${VOL_MB} MiB, 3 copies) and exports them"
for i in $(seq "$NVOL"); do
  rpc a nvx_rvol_create "{\"name\":\"rvol$i\",\"size_mb\":$VOL_MB,\"io_timeout_ms\":2000,\"members\":[
    {\"id\":1,\"shard\":\"shard$i\"},{\"id\":2,\"trid\":\"$(trid b "$i")\"},{\"id\":3,\"trid\":\"$(trid c "$i")\"}]}" >/dev/null
  export_bdev a "rvol$i" "rvol$i"
done
host_json
sample volumes

step "3. 4 KiB random write QD$QD on every volume (${LOAD_S}s)"
load_bg randwrite 4096 "$QD" "$LOAD_S"; sleep $((LOAD_S / 2)); sample randwrite-4k; load_wait

step "4. 128 KiB sequential write QD$QDSEQ on every volume (${LOAD_S}s)"
load_bg write 131072 "$QDSEQ" "$LOAD_S"; sleep $((LOAD_S / 2)); sample write-128k; load_wait

step "5. 4 KiB random read QD$QD on every volume (${LOAD_S}s)"
load_bg randread 4096 "$QD" "$LOAD_S"; sleep $((LOAD_S / 2)); sample randread-4k; load_wait

step "6. kill -9 C, write, restart C: every volume rebuilds onto C under load"
kill -9 "${PID[c]}"; wait "${PID[c]}" 2>/dev/null || true; PID[c]=""
load_bg write 131072 "$QDSEQ" 6; load_wait
start_node c
load_bg randwrite 4096 $(( QD / 2 > 1 ? QD / 2 : 1 )) $((LOAD_S * 2))
for _ in $(seq $((LOAD_S * 2))); do
  sleep 1
  busy=$(not_in_sync)
  [[ $busy -gt 0 ]] && { sample rebuild; break; }
done
load_wait
for _ in $(seq $((120 + 15 * NVOL))); do
  busy=$(not_in_sync)
  [[ $busy -eq 0 ]] && break
  sleep 1
done
[[ $busy -eq 0 ]] || fail "volumes not back in sync"
sample after-rebuild

step "Summary (per node: peak heap in use, peak RSS)"
python3 - "$WORK/samples.jsonl" "$WORK/footprint.json" "$DP_MEM" <<'PY'
import json, sys
path, out, mem = sys.argv[1], sys.argv[2], int(sys.argv[3])
S = [json.loads(l) for l in open(path)]
res = {}
for n in "abc":
    x = [s for s in S if s["node"] == n]
    res[n] = dict(heap_used_max_mb=max(s["heap_used_mb"] for s in x), rss_max_mb=max(s["hwm_mb"] for s in x),
                  ram_other_max_mb=max(s["rss_other_mb"] for s in x),
                  heap_used_idle_mb=x[0]["heap_used_mb"], pools=x[0]["pools"])
    print(f"  node {n}: heap in use idle {res[n]['heap_used_idle_mb']:.0f} MiB, peak {res[n]['heap_used_max_mb']:.0f} MiB;"
          f" peak RSS {res[n]['rss_max_mb']:.0f} MiB, of it outside the heap {res[n]['ram_other_max_mb']:.0f} MiB")
print("  largest pools (node a, at start):")
for p, s in res["a"]["pools"]:
    print(f"    {p:<28} {s:7.1f} MiB")
json.dump(dict(dp_mem_mb=mem, nodes=res, samples=S), open(out, "w"), indent=1)
PY
for n in a b c; do kill -INT "${PID[$n]}"; wait "${PID[$n]}" 2>/dev/null || true; PID[$n]=""; done
echo
echo "FOOTPRINT MEASURED"
