#!/usr/bin/env bash
# Phase 3.7: TLS 1.3 PSK on every NVMe/TCP path, on three nodes in one machine.
#   1-2  a cluster in clear; the capture sees the data (the control for step 4)
#   3    TLS switched on node by node, redundancy restored after each
#   4    attach a host; data verified; nothing readable on the wire
#   5    refused: clear, wrong key, an unattached host, another host's name
#   6    failover and rebuild over TLS
#   7    NVX_KERNEL=1: the Linux initiator through the CSI node plugin;
#        NVX_KERNEL_RECONNECT=1 adds the kernel's own reconnect, in the host's network namespace only
# Needs CAP_NET_RAW and tcpdump. NVX_KERNEL=1 needs root, the nvme-tcp and tls modules,
# tlshd and nvme-cli. NVX_CORES="a b c d" (default "1 2 3 4": three nodes, the client).
#   scripts/test-tls.sh [new workdir]
# NVX_BENCH=1 also measures speed in clear and over TLS.
# The work directory must not exist (default: a new one under build/); the test deletes
# nothing, so remove old ones by hand.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SPDK="$ROOT/third_party/spdk"
BUILD="$ROOT/build"
WORK="${1:-$BUILD/tls-test-$(date +%Y%m%d-%H%M%S)-$$}"
read -r CA CB CC CL _ <<<"${NVX_CORES:-1 2 3 4}"
if [[ "${NVX_HUGE:-0}" == 1 ]]; then NOHUGE=(); else NOHUGE=(--no-huge); fi
export LD_LIBRARY_PATH="$SPDK/build/lib:$SPDK/dpdk/build/lib:$SPDK/isa-l/.libs:$SPDK/isa-l-crypto/.libs${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
ETCD_BIN="${NVX_ETCD_BIN:-$ROOT/.tools/bin/etcd}"
EP=127.0.0.1:23811
NODES=(a b c)
PORT=4431
NQN=nqn.2026-12.io.korslab
HOST=$NQN:host
declare -A IP=([a]=127.0.0.31 [b]=127.0.0.32 [c]=127.0.0.33) CORE=([a]=$CA [b]=$CB [c]=$CC) PID=() AGENT=()
ETCD_PID="" CSI_PID="" NODE_PID="" TLSHD_PID="" DUMP_PID="" KERNEL="" KDEV=""
OUT=0

cleanup() {
  set +e
  if [[ -n "$KERNEL" ]]; then
    umount -l "$WORK/k-target" 2>/dev/null
    umount -l "$WORK/k-stage" 2>/dev/null
    nvme disconnect -n "$NQN:vol-kvol" >/dev/null 2>&1
    [[ -n "$KDEV" ]] && umount -l "$WORK/kdev" 2>/dev/null
    local ring key  # the test's key must not stay in the kernel
    ring=$(awk '$8 == "keyring" && $9 == ".nvme:" {print $1}' /proc/keys)
    key=$(awk -v h="$HOST-kernel" -v v="$NQN:vol-kvol" '$8 == "psk" && $10 == h && index($11, v) == 1 {print $1}' /proc/keys)
    [[ -n "$ring" && -n "$key" ]] && keyctl unlink "0x$key" "0x$ring" >/dev/null
  fi
  for p in "$DUMP_PID" "$CSI_PID" "$NODE_PID" "$TLSHD_PID"; do [[ -n "$p" ]] && kill "$p" 2>/dev/null; done
  for n in "${NODES[@]}"; do
    [[ -n "${AGENT[$n]:-}" ]] && kill -9 "${AGENT[$n]}" 2>/dev/null
    [[ -n "${PID[$n]:-}" ]] && kill -9 "${PID[$n]}" 2>/dev/null
  done
  [[ -n "$ETCD_PID" ]] && kill "$ETCD_PID" 2>/dev/null
  wait 2>/dev/null
  true
}
trap cleanup EXIT
step() { printf '\n== %s\n' "$*"; }
fail() {
  echo "FAILED: $*"
  for n in "${NODES[@]}"; do echo "--- agent $n"; tail -12 "$WORK/agent-$n.log" 2>/dev/null; done
  for n in "${NODES[@]}"; do echo "--- data plane $n"; grep -E 'korslab|nvx_|ERROR' "$WORK/$n.log" 2>/dev/null | tail -10; done
  echo "--- client, csi"
  tail -n 12 "$WORK"/dd.log "$WORK"/csi*.log "$WORK/tlshd.log" 2>/dev/null
  if [[ -n "$KERNEL" ]]; then echo "--- kernel"; dmesg 2>/dev/null | tail -15; fi
  exit 1
}
rpc() { local n=$1; shift; "$ROOT/scripts/rpc_call.py" -s "$WORK/$n.sock" "$@"; }
ctl() { "$BUILD/korsctl" --etcd "$EP" --tls-secret-file "$WORK/secret" "$@"; }
csi() { CSI_ENDPOINT="unix://$WORK/csi.sock" "$WORK/csi_call" "$@"; }
csin() { CSI_ENDPOINT="unix://$WORK/csi-node.sock" timeout 90 "$WORK/csi_call" "$@"; }
wait_for() {
  local t=$1 what=$2; shift 2
  for _ in $(seq $((t * 4))); do
    "$@" >/dev/null 2>&1 && return 0
    sleep 0.25
  done
  fail "timed out after ${t}s waiting for: $what"
}
vol() {
  ctl --json rvol info "$1" 2>/dev/null |
    python3 -c "import json,sys; v=json.load(sys.stdin); print(eval(sys.argv[1]))" "$2"
}
nexus() { local x; x=$(vol "$1" 'v["nexus_node"]'); echo "${x#node-}"; }
on_node() { [[ "$(nexus "$1")" == "$2" ]]; }
all_up() { ctl node list | grep -q '3 nodes, 3 up'; }
node_tls() { ctl node list | grep -qE "^node-$1 .* yes "; }
model_tls() { rpc "$1" nvmf_get_subsystems | grep -q 'Korslab TLS'; }
all_sync() {
  [[ "$(vol "$1" 'all(sorted(p["in_sync"]) == sorted(p.get("members") or []) and not p.get("pending")
    and len(p["in_sync"]) == v["replicas"] for p in v["PGs"])')" == True ]]
}
settled() {  # settled VOLUME: in sync, and the Nexus is connected to both remote copies
  all_sync "$1" && rpc "$(nexus "$1")" nvx_rvol_info "{\"name\":\"$1\"}" | python3 -c "
import json, sys
m = [x for x in json.load(sys.stdin)['members'] if 'trid' in x]
sys.exit(0 if len(m) == 2 and all(x['connected'] for x in m) else 1)"
}
members_tls() {  # members_tls VOLUME: the running Nexus reaches both remote copies over TLS
  rpc "$(nexus "$1")" nvx_rvol_info "{\"name\":\"$1\"}" | python3 -c "
import json, sys
m = [x for x in json.load(sys.stdin)['members'] if 'trid' in x]
sys.exit(0 if len(m) == 2 and all(x['connected'] and x['tls'] for x in m) else 1)"
}
exported_to() {  # exported_to VOLUME HOSTNQN|any|none
  rpc "$(nexus "$1")" nvmf_get_subsystems | python3 -c "
import json, sys
s = [x for x in json.load(sys.stdin) if x['nqn'].endswith(':vol-' + sys.argv[1])][0]
h, any_, want = [x['nqn'] for x in s['hosts']], s['allow_any_host'], sys.argv[2]
sys.exit(0 if (any_ if want == 'any' else not any_ and h == ([] if want == 'none' else [want])) else 1)" "$1" "$2"
}
start_dp() {  # SPDK replaces a socket file that a killed process left
  local n=$1
  "$BUILD/korslab-dataplane" "${NOHUGE[@]}" -s 1024 -r "$WORK/$n.sock" -m "$(printf '0x%x' $((1 << CORE[$n])))" \
    >>"$WORK/$n.log" 2>&1 &
  PID[$n]=$!
  for _ in $(seq 100); do
    [[ -S "$WORK/$n.sock" ]] && rpc "$n" spdk_get_version >/dev/null 2>&1 && break
    kill -0 "${PID[$n]}" 2>/dev/null || { tail -20 "$WORK/$n.log"; fail "node $n died"; }
    sleep 0.1
  done
  rpc "$n" nvx_pool_open "{\"path\":\"$WORK/$n.img\"}" >/dev/null
}
start_agent() {  # start_agent NODE [flags]
  local n=$1; shift
  "$BUILD/korslab-agent" --etcd "$EP" --id "node-$n" --rack "rack-$n" --addr "${IP[$n]}:$PORT" \
    --rpc "$WORK/$n.sock" --commit-socket "$WORK/$n.agent.sock" --pr-dir "$WORK/$n.pr" --ttl 5s \
    --down-out-interval 10m "$@" >>"$WORK/agent-$n.log" 2>&1 &
  AGENT[$n]=$!
}
stop_agent() { kill "${AGENT[$1]}"; wait "${AGENT[$1]}" 2>/dev/null || true; AGENT[$1]=""; }
kill_dp() { kill -9 "${PID[$1]}"; wait "${PID[$1]}" 2>/dev/null || true; PID[$1]=""; }

# client VOLUME HOSTID KEYFILE|- : the SPDK initiator's configuration for spdk_dd
client() {
  local tls="" ring=""
  if [[ "$3" != - ]]; then
    ring="{\"subsystem\":\"keyring\",\"config\":[{\"method\":\"keyring_file_add_key\",\"params\":{\"name\":\"k\",\"path\":\"$WORK/$3\"}}]},"
    tls=',"psk":"k"'
  fi
  cat >client.json <<JSON
{"subsystems":[$ring{"subsystem":"bdev","config":[{"method":"bdev_nvme_set_options","params":{"enable_flush":true}},
 {"method":"bdev_nvme_attach_controller","params":{"name":"Nvme0","trtype":"tcp","adrfam":"ipv4",
 "traddr":"${IP[$(nexus "$1")]}","trsvcid":"$PORT","subnqn":"$NQN:vol-$1","hostnqn":"$HOST-$2"$tls}}]}]}
JSON
}
dd_run() {
  timeout 60 "$SPDK/build/bin/spdk_dd" "${NOHUGE[@]}" -s 512 -m "$(printf '0x%x' $((1 << CL)))" --json client.json \
    --bs 131072 "$@" >dd.log 2>&1 && ! grep -q 'print_completion.*qid:[1-9]' dd.log
}
put() { client "$1" "$2" "$3"; dd_run --if "$4" --ob Nvme0n1; }  # put VOLUME HOSTID KEY FILE
get() {  # get VOLUME HOSTID KEY FILE: read the volume into a new file, compare with FILE
  OUT=$((OUT + 1))
  client "$1" "$2" "$3"
  dd_run --ib Nvme0n1 --of "back$OUT.bin" --count "$((SIZE / 131072))" && cmp -s "$4" "back$OUT.bin"
}
refused() {  # refused WHAT VOLUME HOSTID KEYFILE
  if get "$2" "$3" "$4" data.bin; then fail "$1: the read succeeded"; fi
  [[ ! -s "back$OUT.bin" ]] || fail "$1: data came back"
  # Refused by the target, not by a client that never got there.
  grep -qE 'Failed to attach nvme ctrlr' dd.log || fail "$1: the client did not try"
  if grep -qiE 'PSK interchange|Failed to construct|Connection refused' dd.log; then
    fail "$1: the client failed by itself"
  fi
  echo "  refused: $1"
}
capture_start() {
  tcpdump -i lo -s 0 -w "$1" "tcp port $PORT" 2>"$1.log" &
  DUMP_PID=$!
  wait_for 5 "tcpdump" grep -q listening "$1.log"
}
capture_stop() { sleep 1; kill "$DUMP_PID"; wait "$DUMP_PID" 2>/dev/null || true; DUMP_PID=""; }
marks() { { grep -a -o KORSLAB-PLAINTEXT-MARK "$1" || true; } | wc -l; }
nqns() { { grep -a -o "$NQN:vol-" "$1" || true; } | wc -l; }  # Connect commands in clear
bench() {  # bench LABEL VOLUME HOSTID KEY: the data on the volume is lost
  local x
  [[ "${NVX_BENCH:-0}" == 1 ]] || return 0
  client "$2" "$3" "$4"
  for x in "write 131072 16" "read 131072 16" "randwrite 4096 32" "randread 4096 32"; do
    read -r op bs qd <<<"$x"
    timeout 60 "$SPDK/build/examples/bdevperf" "${NOHUGE[@]}" -s 512 -m "$(printf '0x%x' $((1 << CL)))" --json client.json \
      -q "$qd" -o "$bs" -w "$op" -t 8 >bench.log 2>&1 || fail "bdevperf $op ($1): $(tail -3 bench.log)"
    printf '  %-6s %-9s %6s  %s\n' "$1" "$op" "$bs" "$(awk '/Total/ {print "IOPS " $(NF-6) "  MiB/s " $(NF-5) "  avg us " $(NF-2)}' bench.log | tail -1)"
  done
}
make_data() {  # every 4 KiB block starts with the mark
  python3 -c "
import os, sys
m = b'KORSLAB-PLAINTEXT-MARK'
open(sys.argv[1], 'wb').write(b''.join(m + os.urandom(4096 - len(m)) for _ in range(int(sys.argv[2]) // 4096)))" "$1" "$SIZE"
}

command -v tcpdump >/dev/null || { echo "needs tcpdump" >&2; exit 2; }
[[ ! -e "$WORK" ]] || { echo "$WORK exists; give a new directory" >&2; exit 2; }
umask 077
mkdir -p "$WORK"
cd "$WORK"
echo "work directory: $WORK"
head -c 32 /dev/urandom >secret
head -c 32 /dev/urandom >wrong
SIZE=$((32 << 20))
make_data data.bin
make_data data2.bin

step "1. a cluster in clear: etcd, three nodes, one volume with 3 copies"
"$ETCD_BIN" --data-dir etcd-data --name t --listen-client-urls "http://$EP" --advertise-client-urls "http://$EP" \
  --listen-peer-urls http://127.0.0.1:23812 --initial-advertise-peer-urls http://127.0.0.1:23812 \
  --initial-cluster t=http://127.0.0.1:23812 --log-level error >etcd.log 2>&1 &
ETCD_PID=$!
wait_for 20 "etcd" ctl node list
for n in "${NODES[@]}"; do
  "$BUILD/korslab-disk" format "$n.img" --size 6G --tier0 --ring-mb 64 --meta-mb 256 --label "node-$n" --yes >/dev/null
  "$BUILD/korslab-disk" pool-create "$n.img" >/dev/null
  start_dp "$n"
  start_agent "$n"
done
wait_for 20 "three nodes up" all_up
ctl rvol create --name vol1 --size 512MiB --replicas 3 >/dev/null
wait_for 60 "vol1 exported" exported_to vol1 any
wait_for 30 "vol1 in sync" all_sync vol1

step "2. in clear, the capture sees the data"
capture_start clear.pcap
put vol1 app - data.bin || fail "write in clear"
get vol1 app - data.bin || fail "read in clear"
capture_stop
seen=$(marks clear.pcap)
# The client's write, its copies to two nodes and the read are 4 x SIZE; allow for marks
# that fall on a packet boundary.
((seen > SIZE / 4096 * 3)) || fail "the control capture has only $seen marks"
(($(nqns clear.pcap) > 0)) || fail "the control capture has no Connect command"
echo "  $seen marked blocks readable on the wire"
bench clear vol1 app -
put vol1 app - data.bin || fail "write in clear"

step "3. TLS on, node by node"
for n in "${NODES[@]}"; do stop_agent "$n"; start_agent "$n" --tls-secret-file "$WORK/secret" --tls-connect-only; done
wait_for 20 "agents back" all_up
sleep 2  # every agent has given its data plane the node's key
for n in "${NODES[@]}"; do
  stop_agent "$n"
  start_agent "$n" --tls-secret-file "$WORK/secret"
  wait_for 20 "node $n registered with TLS" node_tls "$n"
  wait_for 40 "node $n exports over TLS" model_tls "$n"
  sleep 1
  wait_for 60 "vol1 in sync after node $n" settled vol1
done
wait_for 30 "both remote copies over TLS" members_tls vol1
wait_for 20 "the unattached volume closed" exported_to vol1 none
ctl node list | sed 's/^/  /'

step "4. an attached host, and nothing readable on the wire"
# SPDK's file keyring takes the newline as part of the key.
ctl tls host-key app | tr -d '\n' >app.key
ctl tls host-key evil | tr -d '\n' >evil.key
"$BUILD/korsctl" --tls-secret-file "$WORK/wrong" tls host-key app | tr -d '\n' >wrong.key
refused "a host the volume is not attached to" vol1 app app.key
ctl rvol attach vol1 app | sed 's/^/  /'
wait_for 20 "vol1 open for the host" exported_to vol1 "$HOST-app"
get vol1 app app.key data.bin || fail "data written in clear, read over TLS"
capture_start tls.pcap
put vol1 app app.key data2.bin || fail "write over TLS"
get vol1 app app.key data2.bin || fail "read over TLS"
capture_stop
bytes=$(stat -c%s tls.pcap)
((bytes > SIZE * 7 / 2)) || fail "the TLS capture has only $bytes bytes"
# The TLS identity in the ClientHello names the host and the volume by design, so only the
# data and the number of names count: two connections per run, and no Connect beside them.
[[ "$(marks tls.pcap)" == 0 ]] || fail "$(marks tls.pcap) marked blocks readable on the wire"
all_sync vol1 || fail "a copy was dropped"
echo "  $((bytes >> 20)) MiB captured (the host and both remote copies), no marked block readable"
bench TLS vol1 app app.key
put vol1 app app.key data2.bin || fail "write over TLS"

step "5. refused connections"
refused "no TLS" vol1 app -
refused "a wrong key" vol1 app wrong.key
refused "another host's key" vol1 app evil.key
refused "a host that is not attached" vol1 evil evil.key
ctl rvol create --name vol2 --size 256MiB --replicas 3 >/dev/null
wait_for 60 "vol2 exported" exported_to vol2 none
n1=$(nexus vol1)
if ! on_node vol2 "$n1"; then ctl rvol move vol2 --to "node-$n1" >/dev/null; fi
wait_for 30 "vol2 on vol1's node" on_node vol2 "$n1"
ctl rvol attach vol2 evil >/dev/null
wait_for 30 "vol2 open for the other host" exported_to vol2 "$HOST-evil"
as() {  # as WANTED-EXIT WHAT  KEY TLS-HOST TLS-SUBSYSTEM CONNECT-HOST CONNECT-SUBSYSTEM
  local want=$1 what=$2 rc=0; shift 2
  "$BUILD/tls_connect_as" "${IP[$n1]}" $PORT "$@" >as.log 2>&1 || rc=$?
  [[ $rc == "$want" ]] || fail "$what: exit $rc instead of $want: $(cat as.log)"
  echo "  $what: $(cat as.log)"
}
E_HOST=$HOST-evil E_VOL=$NQN:vol-vol2 A_HOST=$HOST-app A_VOL=$NQN:vol-vol1
SHARD=$NQN:shard-$(vol vol1 'v["uuid"]')
NODENQN=$(rpc "$n1" nvmf_get_subsystems | python3 -c "
import json, sys
print([x for x in json.load(sys.stdin) if x['nqn'] == sys.argv[1]][0]['hosts'][0]['nqn'])" "$SHARD")
as 0 "a host on its own volume (control)" evil.key "$E_HOST" "$E_VOL" "$E_HOST" "$E_VOL"
as 3 "its key, another host's name and volume" evil.key "$E_HOST" "$E_VOL" "$A_HOST" "$A_VOL"
as 3 "its key and name, another volume" evil.key "$E_HOST" "$E_VOL" "$E_HOST" "$A_VOL"
as 3 "its key, a storage node's name, a shard" evil.key "$E_HOST" "$E_VOL" "$NODENQN" "$SHARD"
as 4 "its key under a storage node's identity" evil.key "$NODENQN" "$SHARD" "$NODENQN" "$SHARD"

step "6. failover and rebuild over TLS"
stop_agent "$n1"; kill_dp "$n1"
moved() { ! on_node vol1 "$n1" && exported_to vol1 "$A_HOST"; }
wait_for 60 "vol1 failed over" moved
get vol1 app app.key data2.bin || fail "read after the failover"
put vol1 app app.key data.bin || fail "write with one node down"
start_dp "$n1"
start_agent "$n1" --tls-secret-file "$WORK/secret"
wait_for 20 "node $n1 up" all_up
wait_for 90 "vol1 rebuilt" all_sync vol1
wait_for 20 "remote copies over TLS" members_tls vol1
ctl rvol move vol1 --to "node-$n1" >/dev/null
back() { on_node vol1 "$n1" && exported_to vol1 "$A_HOST" && members_tls vol1; }
wait_for 60 "vol1 back on node $n1" back
get vol1 app app.key data.bin || fail "read from the rebuilt node"
echo "  node $n1 lost and back: served by the others, rebuilt and verified"

if [[ "${NVX_KERNEL:-0}" != 1 ]]; then
  step "7. SKIPPED (the Linux initiator): set NVX_KERNEL=1 where it can run"
  printf '\nTLS: every step that ran passed\n'
  exit 0
fi
step "7. the Linux initiator, through the CSI driver"
[[ $EUID == 0 && -c /dev/nvme-fabrics ]] || fail "NVX_KERNEL=1 needs root and /dev/nvme-fabrics"
KERNEL=1
if ! pgrep -x tlshd >/dev/null; then
  tlshd -s >tlshd.log 2>&1 &
  TLSHD_PID=$!
fi
(cd "$ROOT/controlplane" && go build -o "$WORK/csi_call" "$ROOT/scripts/csi_call.go")
"$BUILD/korslab-csi" --mode controller --endpoint "unix://$WORK/csi.sock" --etcd "$EP" --timeout 1m >csi.log 2>&1 &
CSI_PID=$!
ctl tls host-key kernel >kernel.key
DEVROOT=()
if [[ "$(stat -f -c %T /dev)" != devtmpfs && "$(findmnt -no FSTYPE /dev)" != devtmpfs ]]; then
  # A container's /dev does not show new disks: give the driver a view that does.
  mkdir kdev
  mount -t devtmpfs devtmpfs kdev
  KDEV=1
  DEVROOT=(--dev-root "$WORK/kdev")
fi
"$BUILD/korslab-csi" --mode node --node-id kernel --endpoint "unix://$WORK/csi-node.sock" --etcd "" \
  --state-dir "$WORK/k-state" --tls-key-file "$WORK/kernel.key" "${DEVROOT[@]}" --timeout 30s >csi-node.log 2>&1 &
NODE_PID=$!
wait_for 10 "CSI controller" test -S csi.sock
wait_for 10 "CSI node" test -S csi-node.sock
KV=$(csi create --name kvol --size-mib 512 --replicas 3)
csi publish --volume "$KV" --node kernel >context
grep -qx tls=true context || fail "publish context: $(cat context)"
if grep -q NVMeTLSkey context; then fail "the key is in the publish context"; fi
wait_for 20 "kvol open for the host" exported_to kvol "$HOST-kernel"
mkdir k-target
csin node-stage --volume "$KV" --staging "$WORK/k-stage" --context context >/dev/null || fail "NodeStage"
csin node-publish --volume "$KV" --staging "$WORK/k-stage" --target "$WORK/k-target" --context context >/dev/null ||
  fail "NodePublish"
capture_start kernel.pcap
cp data.bin k-target/data
sync k-target/data
dd if=k-target/data of=kread.bin bs=1M iflag=direct status=none
cmp data.bin kread.bin || fail "the kernel read other data"
capture_stop
(($(stat -c%s kernel.pcap) > SIZE * 7 / 2)) || fail "the kernel capture is too small"
[[ "$(marks kernel.pcap)" == 0 ]] || fail "the kernel's traffic is readable"
echo "  ext4 written and read by the kernel, nothing readable on the wire"
kn=$(nexus kvol)
if [[ "${NVX_KERNEL_RECONNECT:-0}" == 1 ]]; then
  kill_dp "$kn"
  start_dp "$kn"
  cp data2.bin k-target/data2 && sync k-target/data2 || fail "write across a reconnect"
  dd if=k-target/data2 of=kread2.bin bs=1M iflag=direct status=none
  cmp data2.bin kread2.bin || fail "data after the reconnect"
  echo "  the kernel reconnected over TLS after its node's data plane was killed"
else
  # The kernel reconnects from a worker in the host's network namespace, which cannot reach
  # this one's loopback: detach, lose the data plane, attach again.
  csin node-unpublish --volume "$KV" --target "$WORK/k-target" >/dev/null || fail "NodeUnpublish"
  csin node-unstage --volume "$KV" --staging "$WORK/k-stage" >/dev/null || fail "NodeUnstage"
  kill_dp "$kn"
  start_dp "$kn"
  sleep 1
  wait_for 40 "kvol served again" exported_to kvol "$HOST-kernel"
  csin node-stage --volume "$KV" --staging "$WORK/k-stage" --context context >/dev/null || fail "NodeStage again"
  csin node-publish --volume "$KV" --staging "$WORK/k-stage" --target "$WORK/k-target" --context context >/dev/null ||
    fail "NodePublish again"
  dd if=k-target/data of=kread2.bin bs=1M iflag=direct status=none
  cmp data.bin kread2.bin || fail "the data after a restart and a new connection"
  echo "  detached, data plane killed, attached again over TLS: same data"
  echo "  SKIPPED: the kernel's own reconnect (NVX_KERNEL_RECONNECT=1, in the host's network namespace)"
fi
csin node-unpublish --volume "$KV" --target "$WORK/k-target" >/dev/null || fail "NodeUnpublish"
csin node-unstage --volume "$KV" --staging "$WORK/k-stage" >/dev/null || fail "NodeUnstage"
csi unpublish --volume "$KV" --node kernel >/dev/null
csi delete --volume "$KV" >/dev/null
printf '\nTLS: all steps passed\n'
