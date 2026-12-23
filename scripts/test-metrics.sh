#!/usr/bin/env bash
# Phase 3.10 end-to-end: Prometheus telemetry from the agents.
#
#   1. etcd; three nodes A..C (pool, data plane, agent with --metrics-addr each); a real
#      Prometheus server scraping the three agents every second
#   2. every agent's /metrics parses strictly (scripts/metrics_check.py), its data plane and
#      pool are up, and exactly one agent (the lowest node id) exports the cluster series
#   3. vol1 (1 GiB, 2 copies, 4 PGs): writes and reads over NVMe/TCP show up in the Nexus
#      node's byte counters and latency histograms; Prometheus has every target up, the
#      same byte count, and histogram_quantile gives a p99 write latency
#   4. a member's data plane is killed: its agent reports korslab_dataplane_up 0, writes
#      eject the member (ejection counter, members "out") and the cluster series show
#      degraded PGs, in Prometheus too
#   5. the data plane comes back: the member rejoins, the rejoin counter rises and the
#      degraded PG count returns to 0
#   6. the reporter's agent stops: another agent takes over the cluster series; the
#      restarted agent takes them back
#   7. delete vol1: its Nexus series are gone and the cluster counts are 0
#
# Prometheus: $PROM_BIN, else .tools/prometheus-$PROM_VERSION/prometheus (downloaded once).
# NVX_CORES="a b c host" (default "1 2 3 4").
#   scripts/test-metrics.sh [workdir]      default workdir: build/metrics-test
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SPDK="$ROOT/third_party/spdk"
BUILD="$ROOT/build"
WORK="${1:-$BUILD/metrics-test}"
read -r CA CB CC CH <<<"${NVX_CORES:-1 2 3 4}"
if [[ "${NVX_HUGE:-0}" == 1 ]]; then NOHUGE=(); else NOHUGE=(--no-huge); fi
export LD_LIBRARY_PATH="$SPDK/build/lib:$SPDK/dpdk/build/lib:$SPDK/isa-l/.libs:$SPDK/isa-l-crypto/.libs${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
ETCD_BIN="${NVX_ETCD_BIN:-$ROOT/.tools/bin/etcd}"
PROM_VERSION="${PROM_VERSION:-3.5.0}"
PROM_BIN="${PROM_BIN:-$ROOT/.tools/prometheus-$PROM_VERSION/prometheus}"
EP=127.0.0.1:23796
PROM_ADDR=127.0.0.1:19490
NQN=nqn.2026-12.io.korslab
NODES=(a b c)
VOL_MB=1024
declare -A PORT=([a]=4470 [b]=4471 [c]=4472) MPORT=([a]=19470 [b]=19471 [c]=19472) \
  CORE=([a]=$CA [b]=$CB [c]=$CC) PID=() AGENT=()
STARTED=()
ETCD_PID=""
PROM_PID=""

cleanup() {
  for n in "${NODES[@]}"; do
    [[ -n "${AGENT[$n]:-}" ]] && kill "${AGENT[$n]}" 2>/dev/null
    [[ -n "${PID[$n]:-}" ]] && kill -9 "${PID[$n]}" 2>/dev/null
  done
  [[ -n "$PROM_PID" ]] && kill "$PROM_PID" 2>/dev/null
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
  echo "--- prometheus"; tail -8 "$WORK/prometheus.log" 2>/dev/null
  exit 1
}
rpc() { local n=$1; shift; "$ROOT/scripts/rpc_call.py" -s "$WORK/$n.sock" "$@"; }
ctl() { "$BUILD/korsctl" --etcd "$EP" "$@"; }
vol() {
  ctl --json rvol info "$1" 2>/dev/null |
    python3 -c "import json,sys; v=json.load(sys.stdin); print(eval(sys.argv[1]))" "$2"
}
# m NODE EXPR: evaluate EXPR (scripts/metrics_check.py helpers) on NODE's /metrics.
m() { "$ROOT/scripts/metrics_check.py" "http://127.0.0.1:${MPORT[$1]}/metrics" "$2"; }
mtrue() { [[ "$(m "$1" "$2" 2>/dev/null)" == True ]]; }
# pq EXPR: a PromQL instant query; prints the first result's value, or "none".
pq() {
  curl -fsS --max-time 10 "http://$PROM_ADDR/api/v1/query" --data-urlencode "query=$1" |
    python3 -c "import json,sys; r=json.load(sys.stdin)['data']['result']; print(r[0]['value'][1] if r else 'none')"
}
pqtrue() { local v; v=$(pq "$1" 2>/dev/null) && [[ "$v" != none ]] && python3 -c "import sys; sys.exit(0 if float(sys.argv[1]) $2 else 1)" "$v"; }
all_sync() {
  [[ "$(vol "$1" 'all(sorted(p["in_sync"]) == sorted(p.get("members") or []) and not p.get("pending")
    and len(p["in_sync"]) == v["replicas"] for p in v["PGs"])')" == True ]]
}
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
    --down-out-interval 10m --metrics-addr "127.0.0.1:${MPORT[$n]}" \
    >>"$WORK/agent-$n.log" 2>&1 &
  AGENT[$n]=$!
}
stop_agent() { kill "${AGENT[$1]}"; wait "${AGENT[$1]}" 2>/dev/null || true; AGENT[$1]=""; }
kill_dp() { kill -9 "${PID[$1]}"; wait "${PID[$1]}" 2>/dev/null || true; PID[$1]=""; }

get_prometheus() {
  [[ -x "$PROM_BIN" ]] && return 0
  local dir="$ROOT/.tools" tgz="prometheus-$PROM_VERSION.linux-amd64.tar.gz"
  local url="https://github.com/prometheus/prometheus/releases/download/v$PROM_VERSION"
  echo "  downloading Prometheus $PROM_VERSION"
  mkdir -p "$dir"
  curl -fsSL --retry 3 -o "$dir/$tgz" "$url/$tgz" || fail "download $url/$tgz (set PROM_BIN to a local prometheus)"
  curl -fsSL --retry 3 -o "$dir/prom-sha256sums.txt" "$url/sha256sums.txt" || fail "download sha256sums.txt"
  (cd "$dir" && grep " $tgz\$" prom-sha256sums.txt | sha256sum -c --quiet -) || fail "Prometheus checksum mismatch"
  mkdir -p "$dir/prometheus-$PROM_VERSION"
  tar -xzf "$dir/$tgz" -C "$dir/prometheus-$PROM_VERSION" --strip-components 1
  rm -f -- "$dir/$tgz" "$dir/prom-sha256sums.txt"
  [[ -x "$PROM_BIN" ]] || fail "no $PROM_BIN after unpacking"
}

mkdir -p "$WORK"
cd "$WORK"
rm -f -- ./*.img ./*.log ./*.bin ./*.json ./*.sock ./prometheus.yml
rm -f -r -- etcd-data ./*.pr prom-data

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
    --bs 1048576 --seek "$3" --qd 4 >"dd-$1.log" 2>&1 && ! grep -q 'print_completion.*qid:[1-9]' "dd-$1.log"
}
dd_from() {
  "$SPDK/build/bin/spdk_dd" "${NOHUGE[@]}" -s 512 -m "$(hostcore)" --json "init-$1.json" --ib Nvme0n1 --of "$2" \
    --bs 1048576 --skip "$3" --count "$4" >"dd-$1.log" 2>&1 || { tail -20 "dd-$1.log"; fail "read $1 over NVMe/TCP"; }
}

step "1. etcd, three nodes A..C with --metrics-addr, Prometheus"
get_prometheus
"$ETCD_BIN" --data-dir etcd-data --name t --listen-client-urls "http://$EP" --advertise-client-urls "http://$EP" \
  --listen-peer-urls http://127.0.0.1:23806 --initial-advertise-peer-urls http://127.0.0.1:23806 \
  --initial-cluster t=http://127.0.0.1:23806 --log-level error >etcd.log 2>&1 &
ETCD_PID=$!
wait_for 20 "etcd" ctl node list
for n in "${NODES[@]}"; do
  "$BUILD/korslab-disk" format "$n.img" --size 8G --tier0 --ring-mb 64 --meta-mb 256 --label "node-$n" --yes >/dev/null
  "$BUILD/korslab-disk" pool-create "$n.img" >/dev/null
  start_dp "$n"
  start_agent "$n"
done
nodes_up() { [[ "$(ctl node list | awk '$3=="up"{n++} END{print n+0}')" == 3 ]]; }
wait_for 20 "three nodes up" nodes_up
"${PROM_BIN%/prometheus}/promtool" check rules "$ROOT/deploy/monitoring/korslab-alerts.yml" >promtool.log 2>&1 ||
  { cat promtool.log; fail "deploy/monitoring/korslab-alerts.yml does not pass promtool"; }
cp "$ROOT/deploy/monitoring/korslab-alerts.yml" .
cat >prometheus.yml <<YML
global:
  scrape_interval: 1s
  scrape_timeout: 900ms
  evaluation_interval: 1s
rule_files: [korslab-alerts.yml]
scrape_configs:
  - job_name: korslab
    static_configs:
      - targets: ['127.0.0.1:${MPORT[a]}', '127.0.0.1:${MPORT[b]}', '127.0.0.1:${MPORT[c]}']
YML
"$PROM_BIN" --config.file prometheus.yml --storage.tsdb.path prom-data --web.listen-address "$PROM_ADDR" \
  >prometheus.log 2>&1 &
PROM_PID=$!
wait_for 30 "Prometheus ready" curl -fsS "http://$PROM_ADDR/-/ready"
# Every alert rule evaluates without error against the real series.
rules_ok() {
  curl -fsS "http://$PROM_ADDR/api/v1/rules" | python3 -c "
import json,sys
g=json.load(sys.stdin)['data']['groups']
r=[x for grp in g for x in grp['rules']]
bad=[x['name'] for x in r if x.get('health')!='ok']
sys.exit(0 if len(r)>=10 and not bad else 1)"
}
echo "  Prometheus $("$PROM_BIN" --version 2>&1 | head -1 | awk '{print $3}') scraping 3 agents; alert rules pass promtool"

step "2. every agent's /metrics is valid; one cluster reporter"
for n in "${NODES[@]}"; do
  wait_for 20 "node-$n metrics" mtrue "$n" "get('korslab_dataplane_up', node='node-$n') == 1"
  m "$n" "get('korslab_pool_open', node='node-$n') == 1 and get('korslab_pool_capacity_bytes', node='node-$n') > 0
    and get('korslab_agent_etcd_up', node='node-$n') == 1 and count('korslab_agent_info') == 1
    and types['korslab_agent_reconcile_passes_total'] == 'counter'" | grep -qx True ||
    fail "node-$n base series: $(m "$n" "[get('korslab_pool_open', node='node-$n')]")"
  echo "  node-$n: $(m "$n" '') series, pool $(m "$n" "int(get('korslab_pool_capacity_bytes', node='node-$n')) >> 20") MiB"
done
reporters() { local r=0; for n in "${NODES[@]}"; do [[ -n "${AGENT[$n]}" ]] && r=$((r + $(m "$n" "int(total('korslab_cluster_reporter'))"))); done; echo "$r"; }
[[ "$(reporters)" == 1 ]] || fail "want exactly one cluster reporter, got $(reporters)"
mtrue a "get('korslab_cluster_reporter', node='node-a') == 1 and total('korslab_cluster_node_up') == 3" ||
  fail "node-a (lowest id) should report the cluster with 3 nodes up"
echo "  node-a reports the cluster series: 3 nodes up"

step "3. vol1: I/O shows up in the Nexus counters, latency histograms and Prometheus"
ctl rvol create --name vol1 --size "${VOL_MB}MiB" --replicas 2 --pg-count 4 | sed 's/^/  /'
wait_for 90 "vol1 ready" state_ready vol1
wait_for 90 "every PG in sync" all_sync vol1
NX=$(vol vol1 'v["nexus_node"]'); NXN=${NX#node-}
client_json vol1 "$NXN"
head -c $((64 << 20)) /dev/urandom >data.bin
dd_to vol1 data.bin 0 || { tail -20 dd-vol1.log; fail "write vol1"; }
dd_from vol1 rb.bin 0 64
cmp data.bin rb.bin || fail "vol1 read-back differs"
VL="volume='vol1', node='$NX'"
wait_for 10 "write bytes counted" mtrue "$NXN" "total('korslab_volume_io_bytes_total', $VL, op='write') >= 64 << 20"
m "$NXN" "total('korslab_volume_io_bytes_total', $VL, op='read') >= 64 << 20
  and total('korslab_volume_io_latency_seconds_count', $VL, op='write') >= 64
  and total('korslab_volume_io_latency_seconds_sum', $VL, op='write') > 0
  and total('korslab_volume_io_errors_total', $VL) == 0
  and total('korslab_volume_pg_members', $VL, state='in_sync') == 8
  and total('korslab_volume_member_writes_total', $VL) > 0" | grep -qx True ||
  fail "Nexus series on $NX: $(m "$NXN" "[total('korslab_volume_io_bytes_total', $VL, op=o) for o in ('read','write')] + [total('korslab_volume_pg_members', $VL, state='in_sync')]")"
WRITES=$(m "$NXN" "int(total('korslab_volume_io_latency_seconds_count', $VL, op='write'))")
echo "  $NX (Nexus): $WRITES writes, $(m "$NXN" "int(total('korslab_volume_io_bytes_total', $VL, op='write')) >> 20") MiB written, latency sum $(m "$NXN" "round(total('korslab_volume_io_latency_seconds_sum', $VL, op='write'), 3)") s"
m a "get('korslab_cluster_pgs') == 4 and get('korslab_cluster_pgs_degraded') == 0 and get('korslab_cluster_volumes', state='ready') == 1" |
  grep -qx True || fail "cluster series after create"
wait_for 20 "Prometheus: 3 targets up" pqtrue 'sum(up{job="korslab"})' '== 3'
wait_for 20 "Prometheus: write bytes" pqtrue "sum(korslab_volume_io_bytes_total{volume=\"vol1\",op=\"write\"})" '>= 64 * 2**20'
pqtrue 'count(korslab_cluster_reporter == 1)' '== 1' || fail "Prometheus: want one reporter"
wait_for 20 "every alert rule healthy" rules_ok
# Writes during the rate window, then a p99 from the histogram.
dd_to vol1 data.bin 128 || fail "write vol1 (2)"
wait_for 20 "Prometheus: p99 write latency" pqtrue \
  'histogram_quantile(0.99, sum by (le) (rate(korslab_volume_io_latency_seconds_bucket{volume="vol1",op="write"}[30s])))' '> 0'
P99=$(pq 'histogram_quantile(0.99, sum by (le) (rate(korslab_volume_io_latency_seconds_bucket{volume="vol1",op="write"}[30s])))')
echo "  Prometheus: 3 targets up, p99 write latency $(python3 -c "print(round(float('$P99') * 1000, 2))") ms"

step "4. a member's data plane dies: dataplane_up 0, ejection, degraded PGs"
VICTIM=""
for n in "${NODES[@]}"; do
  [[ "node-$n" != "$NX" ]] && [[ "$(vol vol1 "sum(1 for p in v['PGs'] for i in p['members'] if [x['node'] for x in v['members'] if x['id'] == i][0] == 'node-$n')")" -gt 0 ]] && { VICTIM=$n; break; }
done
[[ -n "$VICTIM" ]] || fail "no member node other than the Nexus"
kill_dp "$VICTIM"
wait_for 20 "node-$VICTIM dataplane_up 0" mtrue "$VICTIM" "get('korslab_dataplane_up', node='node-$VICTIM') == 0 and not has('korslab_pool_open', node='node-$VICTIM')"
dd_to vol1 data.bin 256 || fail "write vol1 with a member down"
wait_for 30 "ejection counted" mtrue "$NXN" "total('korslab_volume_member_ejections_total', $VL) >= 1 and total('korslab_volume_pg_members', $VL, state='out') >= 1"
REP=$(for n in "${NODES[@]}"; do mtrue "$n" "get('korslab_cluster_reporter', node='node-$n') == 1" && echo "$n" && break; done)
wait_for 30 "degraded PGs in the cluster series" mtrue "$REP" "get('korslab_cluster_pgs_degraded') >= 1 and get('korslab_cluster_volume_pgs_degraded', volume='vol1', uuid='$(vol vol1 'v["uuid"]')') >= 1"
DEG=$(m "$REP" "int(get('korslab_cluster_pgs_degraded'))")
wait_for 20 "Prometheus: degraded PGs" pqtrue 'max(korslab_cluster_pgs_degraded)' '>= 1'
wait_for 20 "Prometheus: data plane down" pqtrue "korslab_dataplane_up{node=\"node-$VICTIM\"}" '== 0'
echo "  node-$VICTIM data plane down: $DEG degraded PGs, $(m "$NXN" "int(total('korslab_volume_pg_members', $VL, state='out'))") member slots out"

step "5. the data plane comes back: rejoin, no degraded PGs"
start_dp "$VICTIM"
wait_for 120 "every PG in sync again" all_sync vol1
wait_for 20 "rejoin counted, degraded 0" mtrue "$REP" "get('korslab_cluster_pgs_degraded') == 0"
mtrue "$NXN" "total('korslab_volume_member_rejoins_total', $VL) >= 1 and total('korslab_volume_pg_members', $VL, state='in_sync') == 8" ||
  fail "rejoin series: $(m "$NXN" "[total('korslab_volume_member_rejoins_total', $VL), total('korslab_volume_pg_members', $VL, state='in_sync')]")"
mtrue "$VICTIM" "get('korslab_dataplane_up', node='node-$VICTIM') == 1" || fail "node-$VICTIM data plane up again"
echo "  $(m "$NXN" "int(total('korslab_volume_member_rejoins_total', $VL))") rejoins, $(m "$NXN" "int(total('korslab_volume_rebuild_bytes_total', $VL)) >> 10") KiB rebuilt, degraded 0"

step "6. the reporter's agent stops: another agent takes over the cluster series"
stop_agent a
wait_for 30 "a new reporter" mtrue b "get('korslab_cluster_reporter', node='node-b') == 1"
[[ "$(reporters)" == 1 ]] || fail "want one reporter with node-a stopped"
mtrue b "get('korslab_cluster_node_up', node='node-a', rack='rack-a') == 0" || fail "node-a should be down in node-b's series"
echo "  node-b reports, node-a shown down"
start_agent a
wait_for 30 "node-a reports again" mtrue a "get('korslab_cluster_reporter', node='node-a') == 1"
one_reporter() { [[ "$(reporters)" == 1 ]]; }
wait_for 10 "one reporter" one_reporter
echo "  node-a back: it reports again, node-b stopped"

step "7. delete vol1: Nexus series gone, cluster counts 0"
ctl rvol delete vol1 | sed 's/^/  /'
wait_for 60 "vol1 gone" vol_gone vol1
wait_for 20 "no Nexus series" mtrue "$NXN" "count('korslab_volume_nexus_info') == 0"
wait_for 20 "cluster counts 0" mtrue a "get('korslab_cluster_pgs') == 0 and get('korslab_cluster_volumes', state='ready') == 0"
for n in "${NODES[@]}"; do m "$n" '' >/dev/null || fail "node-$n exposition invalid at the end"; done
echo "  no volume series left"

echo
echo "PASSED: Prometheus telemetry (3.10)"
