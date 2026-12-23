#!/usr/bin/env bash
# Phase 3.5 end-to-end: shared (RWX) volumes over HA NFS-Ganesha gateways.
#
# Needs root in a PRIVILEGED container or on a host (it loads the nbd and nfs kernel
# modules, uses /dev/nbd*, mounts ext4/xfs/NFS), and the packages kmod nfs-ganesha
# nfs-ganesha-vfs nfs-common e2fsprogs xfsprogs. It never touches a real disk: the pools
# are image files in the work directory.
#
#   1. etcd, nodes A..C on 127.0.0.11-13, CSI controller; two CSI node plugins with their
#      own host names act as two NFS clients; scripts/nfs_proxy.py plays kube-proxy
#   2. shared volumes through CSI: ext4 (3 copies) and xfs (3 copies): gateways serve; the
#      block path is refused; expansion is refused
#   3. both clients stage and publish both volumes; files written by one are read by the
#      other, both ways; a lock held by one is refused to the other
#   4. for ext4, then xfs: the gateway's node dies (all its processes killed at once) under
#      a locked, fsyncing writer: another node serves, the writer goes on without an error,
#      every acknowledged record is there, and it still holds its lock. The node returns:
#      its stale mount is removed and every PG is in sync again
#   5. planned move (korsctl rvol move) under the same load
#   6. only NFS-Ganesha dies, then only the data plane: the gateway heals on the same node
#   7. snapshot of the xfs volume under use, restored as a second shared volume on the same
#      node: it holds the files of the snapshot
#   8. unpublish, unstage, delete: no mount, NFS server, NBD device, port or record is left
#
# NVX_CORES="a b c" (default "1 2 3").
#   scripts/test-nfs.sh [workdir]      default workdir: build/nfs-test
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SPDK="$ROOT/third_party/spdk"
BUILD="$ROOT/build"
WORK="${1:-$BUILD/nfs-test}"
read -r CA CB CC _ <<<"${NVX_CORES:-1 2 3}"
if [[ "${NVX_HUGE:-0}" == 1 ]]; then NOHUGE=(); else NOHUGE=(--no-huge); fi
export LD_LIBRARY_PATH="$SPDK/build/lib:$SPDK/dpdk/build/lib:$SPDK/isa-l/.libs:$SPDK/isa-l-crypto/.libs${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
ETCD_BIN="${NVX_ETCD_BIN:-$ROOT/.tools/bin/etcd}"
EP=127.0.0.1:23797
NODES=(a b c)
PROXY_IP=127.0.0.20
PORT_EXT=12049 PORT_XFS=12050 PORT_REST=12051
GRACE=10s
declare -A IP=([a]=127.0.0.11 [b]=127.0.0.12 [c]=127.0.0.13) CORE=([a]=$CA [b]=$CB [c]=$CC) PID=() AGENT=()
NODEP=() STARTED=()
ETCD_PID="" CSI_PID="" PROXY_PID="" WRITER=""

mounts_under() { awk -v p="$1" 'index($5, p) == 1 {print $5}' /proc/self/mountinfo | sort -r; }
ganeshas() { pgrep -f "ganesha.nfsd .*$WORK/node-${1:-}" || true; }
nbd_used() { local d; for d in /sys/block/nbd*/pid; do if [[ -e "$d" ]]; then echo "$d"; fi; done; }

cleanup() {
  set +e
  touch "$WORK/stop"
  [[ -n "$WRITER" ]] && kill -9 "$WRITER" 2>/dev/null
  # The NFS clients go first (forced: a hard mount would wait for its server for ever).
  for m in $(mounts_under "$WORK/client-"); do timeout 20 umount -f "$m" 2>/dev/null || umount -f -l "$m"; done
  for p in "${NODEP[@]}" "$CSI_PID" "$PROXY_PID"; do [[ -n "$p" ]] && kill "$p" 2>/dev/null; done
  for n in "${NODES[@]}"; do [[ -n "${AGENT[$n]:-}" ]] && kill -9 "${AGENT[$n]}" 2>/dev/null; done
  for p in $(ganeshas); do kill -9 "$p"; done
  sleep 0.5
  for m in $(mounts_under "$WORK/node-"); do timeout 20 umount "$m" 2>/dev/null || umount -l "$m"; done
  for n in "${NODES[@]}"; do [[ -n "${PID[$n]:-}" ]] && kill -9 "${PID[$n]}" 2>/dev/null; done
  [[ -n "$ETCD_PID" ]] && kill "$ETCD_PID" 2>/dev/null
  wait 2>/dev/null
  for p in "${STARTED[@]}"; do rm -f -- /dev/shm/*_trace.pid"${p:?}"; done
  true
}
trap cleanup EXIT
step() { printf '\n== %s\n' "$*"; }
fail() {
  echo "FAILED: $*"
  ctl nfs list 2>/dev/null | sed 's/^/  /'
  for n in "${NODES[@]}"; do echo "--- agent $n"; tail -15 "$WORK/agent-$n.log" 2>/dev/null; done
  for f in "$WORK"/node-*/nfs/*.ganesha.log; do echo "--- $f"; tail -15 "$f" 2>/dev/null; done
  echo "--- csi, proxy, writer"
  tail -5 "$WORK/csi.log" "$WORK"/csi-client-*.log "$WORK/proxy.log" "$WORK/writer.log" 2>/dev/null || true
  echo "--- kernel"; dmesg 2>/dev/null | tail -15
  exit 1
}
rpc() { local n=$1; shift; "$ROOT/scripts/rpc_call.py" -s "$WORK/$n.sock" "$@"; }
ctl() { "$BUILD/korsctl" --etcd "$EP" "$@"; }
csi() { CSI_ENDPOINT="unix://$WORK/csi.sock" "$WORK/csi_call" "$@"; }
csin() { local c=$1; shift; CSI_ENDPOINT="unix://$WORK/csi-client-$c.sock" timeout 180 "$WORK/csi_call" "$@"; }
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
serving_on() {  # serving_on VOLUME [NODE]: served by its Nexus node (NODE if given)
  ctl --json nfs list | python3 -c "
import json, sys
r = [x for x in json.load(sys.stdin) if x['volume'] == sys.argv[1]][0]
g = r.get('gateway') or {}
sys.exit(0 if g.get('state') == 'serving' and g['node'] == r['nexus_node'] and sys.argv[2] in ('', g['node']) else 1)" "$1" "${2:+node-$2}"
}
moved_from() { [[ "$(nexus "$1")" != "$2" ]] && serving_on "$1"; }
all_sync() {
  [[ "$(vol "$1" 'all(sorted(p["in_sync"]) == sorted(p.get("members") or []) and not p.get("pending")
    and len(p["in_sync"]) == v["replicas"] for p in v["PGs"])')" == True ]]
}
clean_node() {  # clean_node VOLUME-ID NODE: nothing of the volume's gateway runs there
  [[ -z "$(mounts_under "$WORK/node-$2/nfs/$1")" ]] && [[ -z "$(ganeshas "$2/nfs/$1")" ]]
}
start_dp() {
  local n=$1
  rm -f -- "${WORK:?}/${n:?}.sock"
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
  "$BUILD/korslab-agent" --etcd "$EP" --id "node-$n" --rack "rack-$n" --addr "${IP[$n]}:4480" \
    --rpc "$WORK/$n.sock" --commit-socket "$WORK/$n.agent.sock" --pr-dir "$WORK/$n.pr" --ttl 3s \
    --down-out-interval 10m --nfs-dir "$WORK/node-$n/nfs" --nfs-grace "$GRACE" >>"$WORK/agent-$n.log" 2>&1 &
  AGENT[$n]=$!
}
kill_node() {  # power loss: the NFS servers, the agent and the data plane at once
  local n=$1
  # shellcheck disable=SC2046
  kill -9 $(ganeshas "$n/") "${AGENT[$n]}" "${PID[$n]}"
  wait "${AGENT[$n]}" "${PID[$n]}" 2>/dev/null || true
  AGENT[$n]="" PID[$n]=""
}
start_client() {  # a CSI node plugin in its own UTS namespace: a distinct NFS client
  local c=$1
  unshare --uts sh -c "hostname korslab-client-$c && exec '$BUILD/korslab-csi' --mode node --node-id client-$c \
    --endpoint 'unix://$WORK/csi-client-$c.sock' --etcd '' --state-dir '$WORK/client-$c-state'" >"$WORK/csi-client-$c.log" 2>&1 &
  NODEP+=("$!")
  for _ in $(seq 100); do [[ -S "$WORK/csi-client-$c.sock" ]] && return 0; sleep 0.1; done
  fail "CSI node plugin $c did not start"
}
stage() {  # stage CLIENT VOLUME-ID LABEL PORT: mount at $WORK/client-CLIENT/LABEL
  csin "$1" node-stage --volume "$2" --staging "$WORK/client-$1/stage-$3" --nfs-server "$PROXY_IP" --nfs-port "$4" >/dev/null ||
    fail "NodeStage $3 on client $1"
  csin "$1" node-publish --volume "$2" --staging "$WORK/client-$1/stage-$3" --target "$WORK/client-$1/$3" >/dev/null ||
    fail "NodePublish $3 on client $1"
}
unstage() {
  csin "$1" node-unpublish --volume "$2" --target "$WORK/client-$1/$3" >/dev/null || fail "NodeUnpublish $3 on client $1"
  csin "$1" node-unstage --volume "$2" --staging "$WORK/client-$1/stage-$3" >/dev/null || fail "NodeUnstage $3 on client $1"
}
acks() { if [[ -f "$WORK/$1.ack" ]]; then wc -l <"$WORK/$1.ack"; else echo 0; fi; }
more_acks() { (($(acks "$1") >= $2)); }
start_writer() {  # start_writer LABEL FILE: client 1 locks and appends to LABEL/FILE
  rm -f -- "${WORK:?}/stop" "${WORK:?}/${2:?}.ack"
  "$ROOT/scripts/nfs_client.py" write "$WORK/client-1/$1/$2" "$WORK/$2.ack" "$WORK/stop" >"$WORK/writer.log" 2>&1 &
  WRITER=$!
  wait_for 30 "writer started on $1" more_acks "$2" 50
}
trylock() { timeout 90 "$ROOT/scripts/nfs_client.py" trylock "$1"; }
stop_writer() {  # stop_writer LABEL FILE: no error, all acknowledged records seen by client 2
  local rc=0
  trylock "$WORK/client-2/$1/$2" || rc=$?
  [[ $rc == 3 ]] || fail "client 1's lock on $1/$2 was lost (trylock exit $rc)"
  touch "$WORK/stop"
  rc=0; wait "$WRITER" || rc=$?
  WRITER=""
  [[ $rc == 0 ]] || fail "the writer on $1 saw an error"
  "$ROOT/scripts/nfs_client.py" verify "$WORK/client-2/$1/$2" "$WORK/$2.ack" | sed 's/^/  /' || fail "lost acknowledged data on $1"
  trylock "$WORK/client-2/$1/$2" || fail "the released lock is not free"
}
continues() {  # continues SECONDS FILE: 100 more records are acknowledged
  local want=$(($(acks "$2") + 100))
  for _ in $(seq $(($1 * 4))); do
    more_acks "$2" "$want" && return 0
    kill -0 "$WRITER" 2>/dev/null || fail "the writer ended"
    sleep 0.25
  done
  fail "the writer did not go on within $1 s"
}

[[ $EUID == 0 ]] || { echo "needs root" >&2; exit 2; }
for c in modprobe ganesha.nfsd mount.nfs4 mkfs.ext4 mkfs.xfs unshare; do
  command -v "$c" >/dev/null || { echo "needs $c (packages: kmod nfs-ganesha nfs-ganesha-vfs nfs-common e2fsprogs xfsprogs)" >&2; exit 2; }
done
[[ -e /sys/block/nbd0 ]] || modprobe nbd nbds_max=16
modprobe nfsv4 2>/dev/null || true
for s in /sys/block/nbd*; do  # a container's /dev does not get new devices by itself
  d=/dev/${s##*/}
  if [[ ! -e "$d" ]]; then IFS=: read -r maj min <"$s/dev"; mknod "$d" b "$maj" "$min"; fi
done
[[ -z "$(nbd_used)" ]] || { echo "NBD devices are in use: $(nbd_used)" >&2; exit 2; }

mkdir -p "$WORK"
cd "$WORK"
[[ -z "$(mounts_under "$WORK/")" ]] || { echo "mounts left under $WORK from an earlier run" >&2; exit 2; }
rm -f -- ./*.img ./*.log ./*.bin ./*.json ./*.sock ./*.ack ./stop
rm -f -r -- ./etcd-data ./a.pr ./b.pr ./c.pr ./node-a ./node-b ./node-c ./client-1 ./client-2 ./client-1-state ./client-2-state
mkdir -p client-1 client-2
(cd "$ROOT/controlplane" && go build -o "$WORK/csi_call" "$ROOT/scripts/csi_call.go")

step "1. etcd, three nodes, CSI controller, two client hosts"
"$ETCD_BIN" --data-dir etcd-data --name t --listen-client-urls "http://$EP" --advertise-client-urls "http://$EP" \
  --listen-peer-urls http://127.0.0.1:23807 --initial-advertise-peer-urls http://127.0.0.1:23807 \
  --initial-cluster t=http://127.0.0.1:23807 --log-level error >"$WORK/etcd.log" 2>&1 &
ETCD_PID=$!
wait_for 20 "etcd" ctl node list
for n in "${NODES[@]}"; do
  "$BUILD/korslab-disk" format "$n.img" --size 6G --tier0 --ring-mb 64 --meta-mb 256 --label "node-$n" --yes >/dev/null
  "$BUILD/korslab-disk" pool-create "$n.img" >/dev/null
  start_dp "$n"
  start_agent "$n"
done
wait_for 20 "three nodes up" bash -c "'$BUILD/korsctl' --etcd '$EP' node list | grep -q '3 nodes, 3 up'"
"$BUILD/korslab-csi" --mode controller --endpoint "unix://$WORK/csi.sock" --etcd "$EP" --timeout 2m >"$WORK/csi.log" 2>&1 &
CSI_PID=$!
for _ in $(seq 100); do [[ -S "$WORK/csi.sock" ]] && break; sleep 0.1; done
start_client 1
start_client 2

step "2. shared volumes: ext4 and xfs"
EXT=$(csi create --name share-ext4 --size-mib 512 --replicas 3 --rwx)
XFS=$(csi create --name share-xfs --size-mib 512 --replicas 3 --rwx --fs xfs)
declare -A ID=([ext4]=$EXT [xfs]=$XFS)
wait_for 60 "share-ext4 served" serving_on share-ext4
wait_for 60 "share-xfs served" serving_on share-xfs
ctl nfs list | sed 's/^/  /'
"$ROOT/scripts/nfs_proxy.py" "$BUILD/korsctl" "$EP" "$PROXY_IP" \
  $PORT_EXT=share-ext4 $PORT_XFS=share-xfs $PORT_REST=share-restored >"$WORK/proxy.log" 2>&1 &
PROXY_PID=$!
wait_for 10 "proxy" grep -q ready "$WORK/proxy.log"
for k in 1 2; do
  csi publish --volume "$EXT" --node "client-$k" --rwx >"$WORK/pc-$k"
  grep -qx "nfs_server=${IP[$(nexus share-ext4)]}" "$WORK/pc-$k" || fail "publish context: $(cat "$WORK/pc-$k")"
done
csi publish --volume "$EXT" --node client-1 >"$WORK/pc-rwo" 2>&1 || true
! grep -q '^traddr=.' "$WORK/pc-rwo" || fail "a shared volume was attached as a block device"
if csi expand --volume "$EXT" --size-mib 1024 2>"$WORK/expand.log"; then fail "a shared volume was expanded"; fi
grep -q 'cannot be expanded' "$WORK/expand.log" || fail "expand error: $(cat "$WORK/expand.log")"
echo "  published to two hosts at once; block attach and expansion refused"

step "3. two clients share files and locks"
for k in 1 2; do stage "$k" "$EXT" ext4 $PORT_EXT; stage "$k" "$XFS" xfs $PORT_XFS; done
for f in ext4 xfs; do
  head -c $((64 << 20)) /dev/urandom >"client-1/$f/big"
  sync "client-1/$f/big"
  [[ "$(sha256sum <"client-1/$f/big")" == "$(sha256sum <"client-2/$f/big")" ]] || fail "$f: client 2 reads different data"
  mkdir "client-2/$f/dir"; echo hello >"client-2/$f/dir/x"
  [[ "$(cat "client-1/$f/dir/x")" == hello ]] || fail "$f: client 1 does not see client 2's file"
  start_writer "$f" "lock-$f"
  stop_writer "$f" "lock-$f"
done
[[ "$(grep -c ' nfs4 ' /proc/self/mountinfo)" -ge 4 ]] || fail "want four NFS mounts"

step "4. gateway node failure under a locked, fsyncing writer"
for f in ext4 xfs; do
  V=$(nexus "share-$f")
  start_writer "$f" "fail-$f"
  kill_node "$V"
  echo "  $f: node-$V killed"
  wait_for 60 "$f served by another node" moved_from "share-$f" "$V"
  continues 120 "fail-$f"
  echo "  $f: node-$(nexus "share-$f") serves"
  stop_writer "$f" "fail-$f"
  start_dp "$V"
  start_agent "$V"
  wait_for 60 "stale gateway of $f removed on node-$V" clean_node "${ID[$f]}" "$V"
  for s in ext4 xfs; do
    wait_for 180 "share-$s in sync" all_sync "share-$s"
    wait_for 60 "share-$s served" serving_on "share-$s"
  done
  echo "  node-$V back: stale gateway removed, every PG in sync"
done

step "5. planned move under load"
for f in ext4 xfs; do
  V=$(nexus "share-$f")
  TO=a; if [[ $V == a ]]; then TO=b; fi
  start_writer "$f" "move-$f"
  ctl rvol move "share-$f" --to "node-$TO" >/dev/null
  wait_for 60 "$f served by node-$TO" serving_on "share-$f" "$TO"
  continues 120 "move-$f"
  wait_for 30 "old gateway of $f stopped on node-$V" clean_node "${ID[$f]}" "$V"
  echo "  $f: node-$V -> node-$TO"
  stop_writer "$f" "move-$f"
done

step "6. NFS-Ganesha crash, then data plane crash: healed"
wait_for 60 "in sync" all_sync share-ext4
V=$(nexus share-ext4)
start_writer ext4 heal
kill -9 "$(ganeshas "$V/nfs/$EXT")"
continues 120 heal
echo "  NFS-Ganesha restarted on node-$V"
kill -9 "${PID[$V]}"; wait "${PID[$V]}" 2>/dev/null || true
no_ganesha() { [[ -z "$(ganeshas "$V/")" ]]; }
wait_for 3 "NFS-Ganesha killed with its data plane" no_ganesha
start_dp "$V"
# A write that NFS-Ganesha had in the dying device may fail with EIO (a known limit); nothing
# else may, no acknowledged record may be lost, and the client goes on with a new open.
sleep 1
if ! kill -0 "$WRITER" 2>/dev/null; then
  wait "$WRITER" 2>/dev/null || true
  WRITER=""
  grep -q "Errno 5" "$WORK/writer.log" || fail "the writer ended without an I/O error: $(tail -1 "$WORK/writer.log")"
  echo "  the write in flight got an I/O error"
  wait_for 90 "share-ext4 served again" serving_on share-ext4
  "$ROOT/scripts/nfs_client.py" verify "$WORK/client-2/ext4/heal" "$WORK/heal.ack" | sed 's/^/  /' || fail "lost acknowledged data on ext4"
  start_writer ext4 heal
fi
continues 180 heal
serving_on share-ext4 || fail "share-ext4 is not served"
echo "  data plane restarted, share-ext4 served by node-$(nexus share-ext4)"
stop_writer ext4 heal
wait_for 180 "share-ext4 in sync" all_sync share-ext4
wait_for 180 "share-xfs in sync" all_sync share-xfs

step "7. snapshot and restore as a second shared volume on the same node"
wait_for 60 "share-xfs served" serving_on share-xfs
echo before >client-1/xfs/state; sync client-1/xfs/state
SNAP=$(csi snapshot-create --name snap-xfs --source "$XFS")
echo after >client-1/xfs/state; sync client-1/xfs/state
V=$(nexus share-xfs)
REST=$(csi create --name share-restored --size-mib 512 --replicas 3 --snapshot "$SNAP" --rwx --fs xfs)
[[ "$(nexus share-restored)" == "$V" ]] || ctl rvol move share-restored --to "node-$V" >/dev/null
wait_for 60 "share-restored served by node-$V" serving_on share-restored "$V"
stage 2 "$REST" rest $PORT_REST
[[ "$(cat client-2/rest/state)" == before ]] || fail "restored file: $(cat client-2/rest/state)"
[[ "$(sha256sum <client-2/rest/big)" == "$(sha256sum <client-1/xfs/big)" ]] || fail "restored data differs"
[[ "$(cat client-2/xfs/state)" == after ]] || fail "the source changed"
echo "  the copy has the snapshot's files; source and copy served side by side by node-$V"

step "8. unpublish, unstage, delete: nothing left"
for k in 1 2; do unstage "$k" "$EXT" ext4; unstage "$k" "$XFS" xfs; done
unstage 2 "$REST" rest
[[ -z "$(mounts_under "$WORK/client-")" ]] || fail "client mounts left"
csi snapshot-delete --id "$SNAP" >/dev/null
for v in "$EXT" "$XFS" "$REST"; do csi delete --volume "$v" >/dev/null; done
none_left() { [[ "$(ctl --json nfs list | python3 -c 'import json,sys; print(len(json.load(sys.stdin) or []))')" == 0 ]]; }
wait_for 60 "volumes gone" none_left
[[ -z "$(ganeshas)" ]] || fail "NFS-Ganesha left: $(ganeshas)"
[[ -z "$(mounts_under "$WORK/")" ]] || fail "mounts left: $(mounts_under "$WORK/")"
no_nbd() { [[ -z "$(nbd_used)" ]]; }
wait_for 10 "NBD devices released" no_nbd
left=$("$ROOT/.tools/bin/etcdctl" --endpoints "$EP" get --prefix /korslab/v1/nfs --keys-only 2>/dev/null | grep . || true)
[[ -z "$left" ]] || fail "records left: $left"
echo "  no mount, NFS server, NBD device, port or record left"

echo
echo "PASSED: shared volumes over HA NFS gateways (3.5)"
