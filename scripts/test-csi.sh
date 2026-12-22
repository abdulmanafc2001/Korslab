#!/usr/bin/env bash
# CSI controller end-to-end test (Phase 2 M8): etcd, three data planes, three node
# agents and the CSI controller binary on one machine act as a three-node cluster.
# The CSI controller is driven over its Unix socket by scripts/csi_call.go:
#
#   1. etcd, nodes A/B/C (own pool, data plane and agent), korslab-csi controller
#   2. CreateVolume (256 MiB, 3 copies): records, shards, Nexus and exports come up
#   3. ControllerPublishVolume to k8s-node-1: export is restricted to that host's NQN;
#      another host NQN is refused; a second node cannot publish the same RWO volume
#   4. I/O over NVMe/TCP with the allowed host NQN works
#   5. CreateSnapshot while a large background write is running: the Nexus freezes
#      writes, members snapshot local shards, the Nexus thaws and the snapshot is ready
#   6. the volume is overwritten; restoring the snapshot clones shards, and the
#      restored volume still has the data from before the overwrite
#   7. DeleteSnapshot removes the snapshot volumes on every node while the restored
#      volume keeps working
#   8. ControllerExpandVolume grows the restored volume online to 384 MiB; data at
#      the new end can be written and read back, old data is unchanged
#   9. per-volume QoS: korsctl sets a 2 MB/s bandwidth limit, the Nexus takes the
#      etcd rate lease, the data plane reports the limits and throttles a 4 MiB
#      read; clearing the limit removes the lease
#  10. unpublish re-opens the exports, DeleteVolume removes shards/exports/records
#
# NVX_CORES="a b c host" (default "1 2 3 4"); NVX_HUGE=1 uses hugepages.
#   scripts/test-csi.sh [workdir]      default workdir: build/csi-test
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SPDK="$ROOT/third_party/spdk"
BUILD="$ROOT/build"
WORK="${1:-$BUILD/csi-test}"
read -r CA CB CC CH <<<"${NVX_CORES:-1 2 3 4}"
if [[ "${NVX_HUGE:-0}" == 1 ]]; then NOHUGE=(); else NOHUGE=(--no-huge); fi
export LD_LIBRARY_PATH="$SPDK/build/lib:$SPDK/dpdk/build/lib:$SPDK/isa-l/.libs:$SPDK/isa-l-crypto/.libs${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
ETCD_BIN="${NVX_ETCD_BIN:-$ROOT/.tools/bin/etcd}"
EP=127.0.0.1:23793
NQN=nqn.2026-12.io.korslab
declare -A PORT=([a]=4420 [b]=4421 [c]=4422) CORE=([a]=$CA [b]=$CB [c]=$CC) PID=() AGENT=()
STARTED=()
ETCD_PID="" CSI_PID=""

cleanup() {
  [[ -n "$CSI_PID" ]] && kill "$CSI_PID" 2>/dev/null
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
  for n in a b c; do echo "--- agent $n"; tail -12 "$WORK/agent-$n.log" 2>/dev/null; done
  echo "--- csi"; tail -20 "$WORK/csi.log" 2>/dev/null
  echo "--- data plane a"; grep -E 'nvx_rvol|ERROR' "$WORK/a.log" 2>/dev/null | tail -15
  exit 1
}
rpc() { local n=$1; shift; "$ROOT/scripts/rpc_call.py" -s "$WORK/$n.sock" "$@"; }
ctl() { "$BUILD/korsctl" --etcd "$EP" "$@"; }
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
    --no-auto-failover >>"$WORK/agent-$n.log" 2>&1 &
  AGENT[$n]=$!
}
hostcore() { printf '0x%x' $((1 << CH)); }
write_init() {  # write_init file port subnqn hostnqn
  cat >"$1" <<JSON
{"subsystems":[{"subsystem":"bdev","config":[{"method":"bdev_nvme_set_options","params":{"enable_flush":true}},
 {"method":"bdev_nvme_attach_controller",
 "params":{"name":"Nvme0","trtype":"tcp","adrfam":"ipv4","traddr":"127.0.0.1","trsvcid":"$2","subnqn":"$3","hostnqn":"$4"}}]}]}
JSON
}
host_dd() {  # host_dd init log args...
  local init=$1 log=$2; shift 2
  "$SPDK/build/bin/spdk_dd" "${NOHUGE[@]}" -s 512 -m "$(hostcore)" --json "$init" "$@" >"$log" 2>&1 || return 1
  ! grep -q 'print_completion.*qid:[1-9]' "$log"
}
host_read() {  # host_read init outfile skip count log
  host_dd "$1" "$5" --ib Nvme0n1 --of "$2" --bs 1048576 --skip "$3" --count "$4"
}
host_write() {  # host_write init infile seek log
  host_dd "$1" "$4" --if "$2" --ob Nvme0n1 --bs 1048576 --seek "$3"
}
subsys_restricted() {  # subsys_restricted node subnqn hostnqn
  rpc "$1" nvmf_get_subsystems | python3 -c "
import json,sys
d=json.load(sys.stdin)
s=[x for x in d if x.get('nqn')=='$2']
h=[y.get('nqn') for y in (s[0].get('hosts') or [])] if s else []
sys.exit(0 if s and not s[0].get('allow_any_host') and h==['$3'] else 1)"
}
subsys_open() {  # subsys_open node subnqn: allow_any_host true and no host allow-list
  rpc "$1" nvmf_get_subsystems | python3 -c "
import json,sys
d=json.load(sys.stdin)
s=[x for x in d if x.get('nqn')=='$2']
sys.exit(0 if s and s[0].get('allow_any_host') and not (s[0].get('hosts') or []) else 1)"
}
nexus_letter() {  # nexus_letter volume-id
  local node; node=$(ctl --json rvol info "$1" | python3 -c 'import json,sys; print(json.load(sys.stdin)["nexus_node"])')
  echo "${node#node-}"
}
shard_gone() { ! rpc "$1" nvx_vol_list | grep -q "s-$2"; }
sub_gone() { ! rpc "$1" nvmf_get_subsystems | grep -q "$2"; }
qos_lease() { ctl rvol lease "$1" >/dev/null 2>&1; }
qos_lease_gone() { ! ctl rvol lease "$1" >/dev/null 2>&1; }
qos_limits() {  # qos_limits node name iops bytes-per-sec
  rpc "$1" nvx_rvol_info "{\"name\":\"$2\"}" | python3 -c "
import json,sys
q=json.load(sys.stdin)['qos']
sys.exit(0 if q['max_iops']==$3 and q['max_bytes_per_sec']==$4 else 1)"
}

mkdir -p "$WORK"
cd "$WORK"
rm -f -- ./*.img ./*.log ./*.bin ./*.json ./*.sock; rm -rf -- ./*.pr
rm -rf -- etcd-data
(cd "$ROOT/controlplane" && go build -o "$WORK/csi_call" "$ROOT/scripts/csi_call.go")
csi() { CSI_ENDPOINT="unix://$WORK/csi.sock" "$WORK/csi_call" "$@"; }

step "1. etcd, three nodes and the CSI controller"
"$ETCD_BIN" --data-dir etcd-data --name t --listen-client-urls "http://$EP" --advertise-client-urls "http://$EP" \
  --listen-peer-urls http://127.0.0.1:23803 --initial-advertise-peer-urls http://127.0.0.1:23803 \
  --initial-cluster t=http://127.0.0.1:23803 --log-level error >"$WORK/etcd.log" 2>&1 &
ETCD_PID=$!
wait_for 20 "etcd" ctl node list
for n in a b c; do
  "$BUILD/korslab-disk" format "$n.img" --size 4G --tier0 --ring-mb 64 --meta-mb 256 --label "node-$n" --yes >/dev/null
  "$BUILD/korslab-disk" pool-create "$n.img" >/dev/null
  start_dp "$n"
  start_agent "$n"
done
wait_for 20 "three nodes up" bash -c "'$BUILD/korsctl' --etcd '$EP' node list | grep -q '3 nodes, 3 up'"
"$BUILD/korslab-csi" --mode controller --endpoint "unix://$WORK/csi.sock" --etcd "$EP" --nqn "$NQN" \
  --timeout 2m >"$WORK/csi.log" 2>&1 &
CSI_PID=$!
for _ in $(seq 100); do [[ -S "$WORK/csi.sock" ]] && break; sleep 0.1; done
[[ -S "$WORK/csi.sock" ]] || fail "CSI socket did not appear"

step "2. CreateVolume 256 MiB x3"
VOL=$(csi create --name vol1 --size-mib 256 --replicas 3)
[[ "$VOL" =~ ^[0-9a-f-]{36}$ ]] || fail "CreateVolume returned '$VOL'"
echo "  volume $VOL ready"
[[ "$(nexus_letter "$VOL")" =~ ^[abc]$ ]] || fail "cannot find Nexus node"

step "3. Publish to k8s-node-1: host allow-list and RWO refusal"
csi publish --volume "$VOL" --node k8s-node-1 >"$WORK/pc1"
traddr=$(sed -n 's/^traddr=//p' "$WORK/pc1"); trsvcid=$(sed -n 's/^trsvcid=//p' "$WORK/pc1")
subnqn=$(sed -n 's/^subnqn=//p' "$WORK/pc1"); hostnqn=$(sed -n 's/^hostnqn=//p' "$WORK/pc1")
[[ "$traddr" == 127.0.0.1 && "$subnqn" == "$NQN:vol-vol1" && "$hostnqn" == "nqn.2026-12.io.korslab:host-k8s-node-1" ]] \
  || fail "unexpected publish context: $(cat "$WORK/pc1")"
NEXUS=$(nexus_letter "$VOL")
wait_for 15 "vol1 export restricted to $hostnqn" subsys_restricted "$NEXUS" "$subnqn" "$hostnqn"
echo "  export allow_any_host=false, hosts=[$hostnqn]"
if csi publish --volume "$VOL" --node k8s-node-2 >/dev/null 2>&1; then fail "second node published an RWO volume"; fi
write_init "$WORK/init1.json" "$trsvcid" "$subnqn" "$hostnqn"
write_init "$WORK/init-wrong.json" "$trsvcid" "$subnqn" "nqn.2026-12.io.korslab:host-intruder"
head -c $((8 << 20)) /dev/urandom >"$WORK/payload.bin"
if host_write "$WORK/init-wrong.json" "$WORK/payload.bin" 0 "$WORK/wrong.log"; then fail "wrong host NQN connected"; fi
echo "  wrong host NQN refused"

step "4. I/O over NVMe/TCP with the allowed host NQN"
host_write "$WORK/init1.json" "$WORK/payload.bin" 0 "$WORK/write1.log" || { tail -20 "$WORK/write1.log"; fail "write vol1"; }
host_read "$WORK/init1.json" "$WORK/read1.bin" 0 8 "$WORK/read1.log" || { tail -20 "$WORK/read1.log"; fail "read vol1"; }
cmp "$WORK/read1.bin" "$WORK/payload.bin" || fail "vol1 read-back differs"
echo "  vol1 [0, 8 MiB) reads back correctly"

step "5. CreateSnapshot while a background write is running"
truncate -s $((128 << 20)) "$WORK/zeros.bin"
host_write "$WORK/init1.json" "$WORK/zeros.bin" 128 "$WORK/bg.log" &
BG_PID=$!
sleep 0.05
SNAP=$(csi snapshot-create --name snap1 --source "$VOL")
[[ "$SNAP" =~ ^[0-9a-f-]{36}$ ]] || fail "CreateSnapshot returned '$SNAP'"
echo "  snapshot $SNAP ready"
wait "$BG_PID" || { tail -20 "$WORK/bg.log"; fail "background write"; }
host_write "$WORK/init1.json" "$WORK/payload.bin" 0 "$WORK/write-over.log" || { tail -20 "$WORK/write-over.log"; fail "overwrite vol1"; }
echo "  vol1 prefix overwritten after the snapshot"

step "6. Restore snapshot and verify the pre-overwrite data"
REST=$(csi create --name vol2 --size-mib 256 --replicas 3 --snapshot "$SNAP")
[[ "$REST" =~ ^[0-9a-f-]{36}$ ]] || fail "restore CreateVolume returned '$REST'"
csi publish --volume "$REST" --node k8s-node-2 >"$WORK/pc2"
trsvcid2=$(sed -n 's/^trsvcid=//p' "$WORK/pc2"); subnqn2=$(sed -n 's/^subnqn=//p' "$WORK/pc2")
hostnqn2=$(sed -n 's/^hostnqn=//p' "$WORK/pc2")
NEXUS2=$(nexus_letter "$REST")
wait_for 15 "vol2 export restricted to $hostnqn2" subsys_restricted "$NEXUS2" "$subnqn2" "$hostnqn2"
write_init "$WORK/init2.json" "$trsvcid2" "$subnqn2" "$hostnqn2"
host_read "$WORK/init2.json" "$WORK/read-rest.bin" 0 8 "$WORK/read-rest.log" || { tail -20 "$WORK/read-rest.log"; fail "read restored"; }
cmp "$WORK/read-rest.bin" "$WORK/payload.bin" || fail "restored volume does not match snapshot data"
echo "  vol2 has the snapshot's pre-overwrite data"

step "7. DeleteSnapshot while the restored volume stays live"
csi snapshot-delete --id "$SNAP" >/dev/null
for n in a b c; do wait_for 15 "snapshot volume removed on node $n" bash -c "! '$ROOT/scripts/rpc_call.py' -s '$WORK/$n.sock' nvx_vol_list | grep -q 'snap-$SNAP'"; done
host_read "$WORK/init2.json" "$WORK/read-rest.bin" 0 8 "$WORK/read-rest2.log" || { tail -20 "$WORK/read-rest2.log"; fail "read restored after snapshot delete"; }
cmp "$WORK/read-rest.bin" "$WORK/payload.bin" || fail "restored volume changed after snapshot delete"
echo "  snapshot gone on all nodes; vol2 still reads correctly"

step "8. Expand vol2 online to 384 MiB"
csi expand --volume "$REST" --size-mib 384 >/dev/null
head -c $((4 << 20)) /dev/urandom >"$WORK/tail.bin"
host_write "$WORK/init2.json" "$WORK/tail.bin" 300 "$WORK/write-tail.log" || { tail -20 "$WORK/write-tail.log"; fail "write grown range"; }
host_read "$WORK/init2.json" "$WORK/read-tail.bin" 300 4 "$WORK/read-tail.log" || { tail -20 "$WORK/read-tail.log"; fail "read grown range"; }
cmp "$WORK/read-tail.bin" "$WORK/tail.bin" || fail "grown range differs"
host_read "$WORK/init2.json" "$WORK/read-rest.bin" 0 8 "$WORK/read-old.log" || { tail -20 "$WORK/read-old.log"; fail "read old range after expand"; }
cmp "$WORK/read-rest.bin" "$WORK/payload.bin" || fail "expand changed old data"
echo "  vol2 is 384 MiB; [300, 304 MiB) and old prefix both read back"

step "9. Per-volume QoS: limit, lease, throttled read, clear"
ctl rvol qos "$REST" --max-bw-mbps 2 >/dev/null
wait_for 10 "vol2 QoS lease" qos_lease "$REST"
wait_for 10 "vol2 QoS applied on its Nexus" qos_limits "$NEXUS2" vol2 0 2000000
t0=$(date +%s%N)
host_read "$WORK/init2.json" "$WORK/read-qos.bin" 0 4 "$WORK/read-qos.log" || { tail -20 "$WORK/read-qos.log"; fail "QoS read vol2"; }
t1=$(date +%s%N)
cmp -n $((4 << 20)) "$WORK/read-qos.bin" "$WORK/payload.bin" || fail "QoS read-back differs"
elapsed_ms=$(( (t1 - t0) / 1000000 ))
(( elapsed_ms >= 500 )) || fail "4 MiB read at 2 MB/s took only ${elapsed_ms} ms"
echo "  vol2 throttled: 4 MiB read took ${elapsed_ms} ms; lease active"
ctl rvol qos "$REST" --max-bw-mbps 0 >/dev/null
wait_for 10 "vol2 QoS cleared" qos_limits "$NEXUS2" vol2 0 0
wait_for 10 "vol2 QoS lease released" qos_lease_gone "$REST"
echo "  QoS cleared and lease released"

step "10. Unpublish re-opens exports; DeleteVolume removes everything"
csi unpublish --volume "$VOL" --node k8s-node-1 >/dev/null
csi unpublish --volume "$REST" --node k8s-node-2 >/dev/null
wait_for 15 "vol1 export open again" subsys_open "$NEXUS" "$NQN:vol-vol1"
wait_for 15 "vol2 export open again" subsys_open "$NEXUS2" "$NQN:vol-vol2"
for v in "$VOL" "$REST"; do csi delete --volume "$v" >/dev/null; done
for n in a b c; do
  wait_for 20 "vol1 shard gone on $n" shard_gone "$n" "$VOL"
  wait_for 20 "vol2 shard gone on $n" shard_gone "$n" "$REST"
  wait_for 20 "vol1 export gone on $n" sub_gone "$n" "$NQN:vol-vol1"
  wait_for 20 "vol2 export gone on $n" sub_gone "$n" "$NQN:vol-vol2"
done
for id in "$VOL" "$REST"; do
  for _ in $(seq 40); do ctl rvol info "$id" >/dev/null 2>&1 || break; sleep 0.25; done
  ! ctl rvol info "$id" >/dev/null 2>&1 || fail "record $id still present"
done
step "PASS: CSI create/publish/snapshot/restore/expand/qos/unpublish/delete through real data planes"
