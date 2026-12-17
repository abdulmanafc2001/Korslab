#!/usr/bin/env bash
# Disk discovery end-to-end test (Phase 2 M4.5a): etcd plus a node agent with --disks
# that scans a fake host (a sysfs tree and image files under --disk-root). No real disk
# is opened, so it is safe on any machine.
#
#   1. disks: an empty one, one with a real ext4 (mkfs.ext4, or its magic), one with
#      partitions, one held by device-mapper, one mounted, a real Korslab pool disk
#      (korslab-disk format), a loop device and a removable one (not listed)
#   2. the agent publishes the inventory; korsctl disk list shows each state and reason
#   3. hot add: a new empty disk appears as eligible within a rescan
#   4. a disk gets written (data in its first MiB): it turns ineligible
#   5. hot remove: the disk's record is deleted
#   6. a filter (--disk-tiers nvme) lists the other disks as filtered
#   7. korsctl disk probe on the images (read-only check on this machine)
#
# Hot attach (M4.5b): a data plane with a pool (its Tier 0 disk outside the fake host)
# and a volume exported over NVMe/TCP; the agent runs with --rpc.
#   8. the formatted image of step 1 shows as another pool's disk, not this one's
#   9. --disk-claim manual: korsctl disk add of an ineligible disk is refused; of an
#      eligible one while a host writes the volume: the disk joins the pool, every
#      write succeeds and reads back; the inventory shows it as this pool's disk
#  10. a disk written between the scan and the claim is not added (agent re-probe), and
#      the data plane itself refuses a non-empty disk (require_empty: -ENOTEMPTY)
#  11. --disk-claim auto: every eligible disk is added, a hot-added one too
#  12. kill -9 of the data plane; the pool reopens from the disks it had, and the
#      volume's data is intact
#
# Drain and remove (M4.5c):
#  13. korsctl disk remove while a host writes the volume: the agent drains the disk
#      (its extents move to the other NVMe disk), removes it and wipes its superblocks;
#      every write succeeds and reads back; the disk shows as empty again and auto claim
#      leaves it alone
#  14. refused: another pool's disk; the only SSD without --any-tier (no room in its
#      tier); the Tier 0 disk (journal and checkpoints)
#  15. a drain through the data plane's RPC (korsctl pool drain-disk), kill -9 in the
#      middle: the pool reopens still draining and finishes on its own; remove-disk
#      --no-wipe; the inventory shows the disk as removed but not wiped
#  16. the removed NVMe disk joins again (korsctl disk add); kill -9 and reopen: every
#      byte of the volume is intact
#
# NVX_CORES="dataplane host" (default "1 2"); NVX_HUGE=1 uses hugepages.
#   scripts/test-disks.sh [workdir]      default workdir: build/disks-test
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="$ROOT/build"
SPDK="$ROOT/third_party/spdk"
export LD_LIBRARY_PATH="$SPDK/build/lib:$SPDK/dpdk/build/lib:$SPDK/isa-l/.libs:$SPDK/isa-l-crypto/.libs${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
WORK="${1:-$BUILD/disks-test}"
ETCD_BIN="${NVX_ETCD_BIN:-$ROOT/.tools/bin/etcd}"
EP=127.0.0.1:23791
FAKE="$WORK/host"
ETCD_PID="" AGENT_PID="" DP_PID=""
STARTED=()   # every data plane started: kill -9 leaves its /dev/shm trace file behind
read -r CD CH _ <<<"${NVX_CORES:-1 2}"
if [[ "${NVX_HUGE:-0}" == 1 ]]; then NOHUGE=(); else NOHUGE=(--no-huge); fi
NQN=nqn.2026-12.io.korslab:vol-v1
PORT=4430

cleanup() {
  [[ -n "$AGENT_PID" ]] && kill -CONT "$AGENT_PID" 2>/dev/null && kill "$AGENT_PID" 2>/dev/null
  [[ -n "$ETCD_PID" ]] && kill "$ETCD_PID" 2>/dev/null
  [[ -n "$DP_PID" ]] && kill -9 "$DP_PID" 2>/dev/null
  wait 2>/dev/null
  for p in "${STARTED[@]}"; do rm -f -- /dev/shm/*_trace.pid"$p"; done
  true
}
trap cleanup EXIT
step() { printf '\n== %s\n' "$*"; }
fail() {
  echo "FAILED: $*"
  echo "--- agent"; tail -20 "$WORK/agent.log" 2>/dev/null
  echo "--- data plane"; grep -E 'nvx_|ERROR' "$WORK/dp.log" 2>/dev/null | tail -12
  echo "--- korsctl disk list"; ctl disk list 2>&1 || true
  exit 1
}
ctl() { "$BUILD/korsctl" --etcd "$EP" "$@"; }
wait_for() {  # wait_for secs what cmd...
  local t=$1 what=$2; shift 2
  for ((i = 0; i < t * 5; i++)); do
    if "$@"; then return 0; fi
    sleep 0.2
  done
  fail "timed out waiting for $what"
}
state_of() {  # state_of dev -> "state|reason"
  ctl --json disk list | python3 -c '
import json, sys
for d in json.load(sys.stdin) or []:
    if d["name"] == sys.argv[1]:
        print(d["state"] + "|" + d.get("reason", ""))' "$1"
}
is_state() {  # is_state dev state [reason-substring]
  local s; s=$(state_of "$1")
  [[ "${s%%|*}" == "$2" && "${s#*|}" == *"${3:-}"* ]]
}
is_gone() { [[ -z "$(state_of "$1")" ]]; }

# disk name size_mib major:minor [rotational] [removable]
disk() {
  local s="$FAKE/sys/block/$1"
  mkdir -p "$s/queue" "$s/device" "$s/holders"
  echo $(($2 * 2048)) >"$s/size"
  echo "$3" >"$s/dev"
  echo "${4:-0}" >"$s/queue/rotational"
  echo "${5:-0}" >"$s/removable"
  echo "Fake Disk $1" >"$s/device/model"
  echo "SN-$1" >"$s/device/serial"
  truncate -s "$(($2))M" "$FAKE/dev/$1"
}
start_agent() {  # start_agent [extra flags]
  "$BUILD/korslab-agent" --etcd "$EP" --id node-a --rack rack-a --ttl 3s --disks --disk-root "$FAKE" \
    --disk-rescan 1s "$@" >>"$WORK/agent.log" 2>&1 &
  AGENT_PID=$!
}

[[ -x "$ETCD_BIN" && -x "$BUILD/korsctl" && -x "$BUILD/korslab-agent" && -x "$BUILD/korslab-disk" ]] ||
  { echo "need $ETCD_BIN and build/{korsctl,korslab-agent,korslab-disk} (make dataplane controlplane)"; exit 2; }
rm -f -r -- "$WORK"
mkdir -p "$WORK" "$FAKE/sys/block" "$FAKE/dev/disk/by-id" "$FAKE/proc"
cd "$WORK"

step "1. a fake host with nine disks"
disk sdb 2048 8:16 1                      # empty HDD
disk sdc 2048 8:32                        # ext4
if command -v mkfs.ext4 >/dev/null; then
  mkfs.ext4 -q -F "$FAKE/dev/sdc"
  echo "  sdc: real ext4 (mkfs.ext4)"
else
  printf '\x53\xef' | dd of="$FAKE/dev/sdc" bs=1 seek=1080 conv=notrunc status=none
  echo "  sdc: ext4 magic (no mkfs.ext4 here)"
fi
disk sdd 2048 8:48                        # partitions
mkdir -p "$FAKE/sys/block/sdd/sdd1" && echo 1 >"$FAKE/sys/block/sdd/sdd1/partition" && echo 8:49 >"$FAKE/sys/block/sdd/sdd1/dev"
disk sde 2048 8:64                        # held by device-mapper (LVM)
mkdir -p "$FAKE/sys/block/sde/holders/dm-3"
disk sdf 2048 8:80                        # mounted
disk nvme0n1 4096 259:0                   # a real Korslab pool disk
"$BUILD/korslab-disk" format "$FAKE/dev/nvme0n1" --size 4G --tier0 --ring-mb 64 --meta-mb 256 --label disks-test --yes >/dev/null
ln -s ../../nvme0n1 "$FAKE/dev/disk/by-id/nvme-eui.00aa"
disk nvme1n1 4096 259:1                   # empty NVMe
ln -s ../../nvme1n1 "$FAKE/dev/disk/by-id/nvme-eui.00bb"
disk loop0 2048 7:0                       # not listed
disk sdz 2048 8:240 0 1                   # removable: not listed
echo "30 1 8:80 / /var/lib/docker rw - xfs /dev/sdf rw" >"$FAKE/proc/mountinfo"
printf 'Filename\tType\tSize\tUsed\tPriority\n' >"$FAKE/proc/swaps"

"$ETCD_BIN" --name t --data-dir "$WORK/etcd-data" --listen-client-urls "http://$EP" --advertise-client-urls "http://$EP" \
  --listen-peer-urls http://127.0.0.1:23891 --initial-advertise-peer-urls http://127.0.0.1:23891 \
  --initial-cluster t=http://127.0.0.1:23891 >etcd.log 2>&1 &
ETCD_PID=$!
etcd_up() { ctl node list >/dev/null 2>&1; }
wait_for 20 "etcd" etcd_up
start_agent

step "2. the agent's inventory in etcd"
wait_for 20 "the inventory" is_state sdb eligible
ctl disk list | sed 's/^/  /'
is_state sdb eligible || fail "sdb (empty) not eligible"
is_state nvme1n1 eligible || fail "nvme1n1 (empty) not eligible"
is_state sdc ineligible "ext2/3/4" || fail "sdc (ext4): $(state_of sdc)"
is_state sdd ineligible "has partitions: sdd1" || fail "sdd (partitions): $(state_of sdd)"
is_state sde ineligible "held by dm-3" || fail "sde (dm): $(state_of sde)"
is_state sdf ineligible "mounted on /var/lib/docker" || fail "sdf (mounted): $(state_of sdf)"
is_state nvme0n1 member "Korslab pool" || fail "nvme0n1 (pool disk): $(state_of nvme0n1)"
is_gone loop0 || fail "loop0 listed"
is_gone sdz || fail "removable sdz listed"
ctl --json disk list | python3 -c '
import json, sys
d = {x["name"]: x for x in json.load(sys.stdin)}
assert d["nvme1n1"]["id"] == "nvme-eui.00bb" and d["nvme1n1"]["tier"] == "nvme", d["nvme1n1"]
assert d["sdb"]["tier"] == "hdd" and d["sdb"]["id"] == "Fake_Disk_sdb_SN-sdb", d["sdb"]
assert d["sdc"]["tier"] == "ssd", d["sdc"]
' || fail "ids or tiers wrong"
echo "  7 disks listed with the right state; loop and removable devices skipped"

step "3. hot add: a new empty disk"
disk sdg 3072 8:96
wait_for 10 "sdg listed" is_state sdg eligible
echo "  sdg: $(state_of sdg)"

step "4. sdg gets written: it turns ineligible"
printf 'some user data' | dd of="$FAKE/dev/sdg" bs=4096 seek=10 conv=notrunc status=none
wait_for 10 "sdg ineligible" is_state sdg ineligible "unrecognized data at byte 40960"
echo "  sdg: $(state_of sdg)"

step "5. hot remove"
rm -f -r -- "$FAKE/sys/block/sdg" "$FAKE/dev/sdg"
wait_for 10 "sdg's record deleted" is_gone sdg
grep -q 'msg="disk gone" .*id=Fake_Disk_sdg_SN-sdg' agent.log || fail "no 'disk gone' log line"
echo "  sdg's record is gone"

step "6. filter: --disk-tiers nvme"
kill "$AGENT_PID"; wait "$AGENT_PID" 2>/dev/null || true
start_agent --disk-tiers nvme
wait_for 10 "sdb filtered" is_state sdb ineligible "filter: tier hdd"
is_state nvme1n1 eligible || fail "nvme1n1 not eligible under --disk-tiers nvme"
is_state sdc ineligible "ext2/3/4" && fail "sdc was probed although the filter excludes it"
echo "  sdb: $(state_of sdb); nvme1n1 still eligible"

step "7. korsctl disk probe"
"$BUILD/korsctl" disk probe "$FAKE/dev/sdb" | sed 's/^/  /'
"$BUILD/korsctl" disk probe "$FAKE/dev/nvme0n1" | sed 's/^/  /'
if out=$("$BUILD/korsctl" disk probe "$FAKE/dev/sdc"); then fail "probe called ext4 empty: $out"; fi
echo "  $out"

# ---------------------------------------------------------------- hot attach (M4.5b)
rpc() { "$ROOT/scripts/rpc_call.py" -s "$WORK/dp.sock" "$@"; }
SPDK_DD="$SPDK/build/bin/spdk_dd"
start_dp() {
  rm -f -- "$WORK/dp.sock"
  "$BUILD/korslab-dataplane" "${NOHUGE[@]}" -s 1024 -r "$WORK/dp.sock" -m "$(printf '0x%x' $((1 << CD)))" >>"$WORK/dp.log" 2>&1 &
  DP_PID=$!; STARTED+=("$!")
  for _ in $(seq 100); do
    [[ -S "$WORK/dp.sock" ]] && rpc spdk_get_version >/dev/null 2>&1 && return 0
    kill -0 "$DP_PID" 2>/dev/null || fail "data plane died"
    sleep 0.1
  done
  fail "data plane did not start"
}
export_v1() {
  rpc nvmf_create_transport '{"trtype":"TCP"}' >/dev/null
  rpc nvmf_create_subsystem "{\"nqn\":\"$NQN\",\"allow_any_host\":true,\"serial_number\":\"NVX1\"}" >/dev/null
  rpc nvmf_subsystem_add_ns "{\"nqn\":\"$NQN\",\"namespace\":{\"bdev_name\":\"v1\"}}" >/dev/null
  rpc nvmf_subsystem_add_listener "{\"nqn\":\"$NQN\",\"listen_address\":{\"trtype\":\"tcp\",\"adrfam\":\"ipv4\",\"traddr\":\"127.0.0.1\",\"trsvcid\":\"$PORT\"}}" >/dev/null
}
printf '%s\n' '{"subsystems":[{"subsystem":"bdev","config":[{"method":"bdev_nvme_set_options","params":{"enable_flush":true}},' \
  " {\"method\":\"bdev_nvme_attach_controller\",\"params\":{\"name\":\"Nvme0\",\"trtype\":\"tcp\",\"adrfam\":\"ipv4\",\"traddr\":\"127.0.0.1\",\"trsvcid\":\"$PORT\",\"subnqn\":\"$NQN\"}}]}]}" \
  >"$WORK/host.json"
dd_to() {  # dd_to infile seek_mb: spdk_dd ignores failed writes, so its log is checked too
  "$SPDK_DD" "${NOHUGE[@]}" -s 512 -m "$(printf '0x%x' $((1 << CH)))" --json "$WORK/host.json" --if "$1" --ob Nvme0n1 \
    --bs 1048576 --seek "$2" >"$1.dd.log" 2>&1 && ! grep -q 'print_completion.*qid:[1-9]' "$1.dd.log"
}
dd_from() {  # dd_from outfile mb
  "$SPDK_DD" "${NOHUGE[@]}" -s 512 -m "$(printf '0x%x' $((1 << CH)))" --json "$WORK/host.json" --ib Nvme0n1 --of "$1" \
    --bs 1048576 --count "$2" >"$1.dd.log" 2>&1 || { tail -5 "$1.dd.log"; fail "read over NVMe/TCP"; }
}
pool_disks() { rpc nvx_pool_info | python3 -c 'import json,sys; print(json.load(sys.stdin)["ndisks"])'; }
id_of() {
  ctl --json disk list | python3 -c '
import json, sys
print(next(d["id"] for d in json.load(sys.stdin) if d["name"] == sys.argv[1]))' "$1"
}
claim_error() {
  "${ETCD_BIN%/etcd}/etcdctl" --endpoints "$EP" get --print-value-only "/korslab/v1/diskclaims/node-a/$1" 2>/dev/null |
    python3 -c 'import json,sys; t=sys.stdin.read(); print(json.loads(t).get("error","") if t.strip() else "")'
}
claim_answered() { [[ -n "$(claim_error "$1")" ]]; }
start_rpc_agent() {  # start_rpc_agent manual|auto
  start_agent --rpc "$WORK/dp.sock" --addr 127.0.0.1:4431 --commit-socket "$WORK/agent.sock" --disk-claim "$1"
}

step "8. a data plane with a pool and an exported volume; the agent with --rpc"
kill "$AGENT_PID"; wait "$AGENT_PID" 2>/dev/null || true
"$BUILD/korslab-disk" format "$WORK/pool.img" --size 4G --tier0 --ring-mb 64 --meta-mb 256 --label disks-pool --yes >/dev/null
"$BUILD/korslab-disk" pool-create "$WORK/pool.img" >/dev/null
start_dp
rpc nvx_pool_open "{\"path\":\"$WORK/pool.img\"}" >/dev/null
rpc nvx_vol_create '{"name":"v1","size_mb":1024}' >/dev/null
export_v1
start_rpc_agent manual
wait_for 10 "the other pool's disk marked" is_state nvme0n1 member "another Korslab pool"
echo "  nvme0n1: $(state_of nvme0n1)"
[[ "$(pool_disks)" == 1 ]] || fail "pool has $(pool_disks) disks, want 1"

step "9. manual claim while a host writes the volume"
SDC=$(id_of sdc)
if out=$(ctl disk add node-a "$SDC" 2>&1); then fail "korsctl disk add of the ext4 disk succeeded: $out"; fi
echo "  ext4 disk refused: ${out##*: }"
truncate -s 1G expected.bin
writer() {  # 64 MiB chunks over the volume until ./stop exists
  local i=0
  while [[ ! -e stop ]]; do
    head -c $((64 << 20)) /dev/urandom >"w$i.bin"
    dd_to "w$i.bin" $(((i % 16) * 64)) || { echo "write $i failed" >writer.err; return 1; }
    dd if="w$i.bin" of=expected.bin bs=1M seek=$(((i % 16) * 64)) conv=notrunc status=none
    rm -f -- "w$i.bin" "w$i.bin.dd.log"
    i=$((i + 1))
  done
  echo "$i" >writer.count
}
rm -f -- stop writer.err writer.count
writer &
WRITER=$!
sleep 2
NV1=$(id_of nvme1n1)
ctl disk add node-a "$NV1" --wait 60s | sed 's/^/  /' || fail "korsctl disk add $NV1"
sleep 2
touch stop
wait "$WRITER" || fail "the host's writes failed while the disk was added: $(cat writer.err 2>/dev/null)"
echo "  the host wrote $(cat writer.count) x 64 MiB while the disk was added; all acknowledged"
[[ "$(pool_disks)" == 2 ]] || fail "pool has $(pool_disks) disks, want 2"
wait_for 10 "nvme1n1 shown as this pool's" is_state nvme1n1 member "this node's pool, disk 1"
dd_from rb.bin 1024
cmp rb.bin expected.bin || fail "volume read-back differs"
echo "  pool: 2 disks; nvme1n1: $(state_of nvme1n1); 1 GiB read back correctly"

step "10. a disk written after it was requested is not added; the data plane re-checks too"
disk sdh 2048 8:112
wait_for 10 "sdh eligible" is_state sdh eligible
SDH=$(id_of sdh)
kill -STOP "$AGENT_PID"                         # hold the agent until the disk is written
ctl disk add node-a "$SDH" --wait 0 >/dev/null
printf 'written meanwhile' | dd of="$FAKE/dev/sdh" bs=1 seek=8192 conv=notrunc status=none
kill -CONT "$AGENT_PID"
wait_for 20 "the claim answered" claim_answered "$SDH"
err=$(claim_error "$SDH")
[[ "$err" == *"not empty"* ]] || fail "claim of a written disk: '$err'"
echo "  agent: $err"
[[ "$(pool_disks)" == 2 ]] || fail "the written disk was added"
truncate -s 2G "$WORK/junk.img"
printf 'x' | dd of="$WORK/junk.img" bs=1 seek=$(((2 << 30) - 100)) conv=notrunc status=none
if out=$(rpc nvx_pool_add_disk "{\"path\":\"$WORK/junk.img\",\"tier\":\"ssd\",\"require_empty\":true}" 2>&1); then
  fail "the data plane added a non-empty disk: $out"
fi
echo "  data plane, disk with one byte 100 bytes before its end: $(echo "$out" | tr '\n' ' ' | cut -c1-120)"
[[ "$(pool_disks)" == 2 ]] || fail "pool has $(pool_disks) disks after the refused add"

step "11. --disk-claim auto"
kill "$AGENT_PID"; wait "$AGENT_PID" 2>/dev/null || true
start_rpc_agent auto
wait_for 30 "sdb added" is_state sdb member "this node's pool"
disk sdi 3072 8:128
wait_for 30 "hot-added sdi added" is_state sdi member "this node's pool"
is_state sdc ineligible "ext2/3/4" || fail "sdc: $(state_of sdc)"
is_state sdh ineligible || fail "sdh: $(state_of sdh)"
[[ "$(pool_disks)" == 4 ]] || fail "pool has $(pool_disks) disks, want 4"
ctl disk list | sed 's/^/  /'

step "12. kill -9 of the data plane; the pool reopens with every disk"
kill "$AGENT_PID"; wait "$AGENT_PID" 2>/dev/null || true
AGENT_PID=""
PATHS=$(rpc nvx_pool_info | python3 -c '
import json, sys
print(json.dumps([d["path"] for d in json.load(sys.stdin)["disks"] if not d["tier0"]]))')
kill -9 "$DP_PID"; wait "$DP_PID" 2>/dev/null || true
start_dp
rpc nvx_pool_open "{\"path\":\"$WORK/pool.img\",\"data_paths\":$PATHS}" >/dev/null || fail "pool reopen"
[[ "$(pool_disks)" == 4 ]] || fail "reopened pool has $(pool_disks) disks"
export_v1
dd_from rb.bin 1024
cmp rb.bin expected.bin || fail "volume read-back differs after the restart"
echo "  pool reopened with 4 disks; 1 GiB read back correctly"

# ---------------------------------------------------------------- drain and remove (M4.5c)
pdisk() {  # pdisk disk_id -> "state data_extents"
  rpc nvx_pool_info | python3 -c '
import json, sys
p = json.load(sys.stdin)
d = next(d for d in p["disks"] if d["disk_id"] == int(sys.argv[1]))
print(d["state"], d["data_extents"])' "$1"
}
pdisk_id() {  # pdisk_id path-substring -> disk_id
  rpc nvx_pool_info | python3 -c '
import json, sys
print(next(d["disk_id"] for d in json.load(sys.stdin)["disks"] if sys.argv[1] in d["path"]))' "$1"
}
member_paths() {  # data disks to pass to nvx_pool_open (removed members have no path)
  rpc nvx_pool_info | python3 -c '
import json, sys
print(json.dumps([d["path"] for d in json.load(sys.stdin)["disks"] if not d["tier0"] and d["state"] != "removed"]))'
}
dpctl() { "$BUILD/korsctl" --rpc "$WORK/dp.sock" "$@"; }
reopen_dp() {  # kill -9, restart, reopen with the members' paths, export v1
  local paths; paths=$(member_paths)
  kill -9 "$DP_PID"; wait "$DP_PID" 2>/dev/null || true
  start_dp
  rpc nvx_pool_open "{\"path\":\"$WORK/pool.img\",\"data_paths\":$paths}" >/dev/null || fail "pool reopen"
  export_v1
}

step "13. korsctl disk remove while a host writes the volume"
start_rpc_agent auto
wait_for 10 "nvme1n1 shown as this pool's" is_state nvme1n1 member "this node's pool"
NV1D=$(pdisk_id nvme-eui.00bb)
rm -f -- stop writer.err writer.count
writer &
WRITER=$!
sleep 2
ctl disk remove node-a "$NV1" --wait 180s | sed 's/^/  /' || fail "korsctl disk remove $NV1"
touch stop
wait "$WRITER" || fail "the host's writes failed during the drain: $(cat writer.err 2>/dev/null)"
echo "  the host wrote $(cat writer.count) x 64 MiB during the drain; all acknowledged"
[[ "$(pdisk "$NV1D")" == "removed 0" ]] || fail "pool disk $NV1D: $(pdisk "$NV1D")"
[[ "$(pool_disks)" == 3 ]] || fail "pool has $(pool_disks) disks, want 3"
grep -q 'drain complete' "$WORK/dp.log" || fail "no 'drain complete' in the data plane log"
dd_from rb.bin 1024
cmp rb.bin expected.bin || fail "volume read-back differs after the drain"
probe=$(ctl disk probe "$FAKE/dev/nvme1n1")
[[ "$probe" == *": empty"* ]] || fail "removed disk not wiped: $probe"
wait_for 10 "nvme1n1 shown as removed" is_state nvme1n1 eligible "removed from the pool on request"
sleep 3                                         # three rescans in auto mode
is_state nvme1n1 eligible "removed from the pool" || fail "auto claim took the removed disk back: $(state_of nvme1n1)"
[[ "$(pool_disks)" == 3 ]] || fail "the removed disk was added again"
echo "  pool disk $NV1D removed; 1 GiB read back correctly; $probe"
echo "  nvme1n1: $(state_of nvme1n1)"

step "14. refusals: another pool's disk, no room in the tier, the Tier 0 disk"
if out=$(ctl disk remove node-a "$(id_of nvme0n1)" --wait 0 2>&1); then fail "removed another pool's disk: $out"; fi
echo "  nvme0n1: ${out##*: }"
# v1 is not pinned to a tier and may leave sdi empty; a thick SSD volume puts data there.
rpc nvx_vol_create '{"name":"v2","size_mb":512,"tier":"ssd","thick":true}' >/dev/null
SDID=$(pdisk_id /sdi)
[[ "$(pdisk "$SDID")" == "active "[1-9]* ]] || fail "sdi holds no data: $(pdisk "$SDID")"
SDI=$(id_of sdi)
if out=$(ctl disk remove node-a "$SDI" --wait 60s 2>&1); then fail "removed the only SSD without --any-tier: $out"; fi
[[ "$out" == *"cannot hold its data"* ]] || fail "sdi: $out"
echo "  sdi: ${out#*removed: }"
[[ "$(pdisk "$SDID")" == active* ]] || fail "sdi after the refusal: $(pdisk "$SDID")"
if out=$(dpctl pool drain-disk 0 2>&1); then fail "drained the Tier 0 disk: $out"; fi
echo "  Tier 0 disk: $(echo "$out" | tail -1 | cut -c1-100)"

step "15. drain through the RPC, kill -9 in the middle, reopen, finish, remove --no-wipe"
before=$(pdisk "$SDID")
dpctl pool drain-disk "$SDID" --any-tier | sed 's/^/  /'
sleep 0.3
mid=$(pdisk "$SDID")
reopen_dp
after=$(pdisk "$SDID")
echo "  sdi (disk $SDID): before '$before', at kill -9 about '$mid', after reopen '$after'"
[[ "$after" == draining* ]] || fail "the drain did not survive the restart: $after"
dpctl pool drain-disk "$SDID" --any-tier --wait 120s | sed 's/^/  /' || fail "drain after restart"
dpctl pool remove-disk "$SDID" --no-wipe | sed 's/^/  /' || fail "remove-disk"
[[ "$(pdisk "$SDID")" == "removed 0" ]] || fail "sdi: $(pdisk "$SDID")"
dd_from rb.bin 1024
cmp rb.bin expected.bin || fail "volume read-back differs after the interrupted drain"
wait_for 15 "sdi shown as removed, not wiped" is_state sdi ineligible "not wiped"
echo "  sdi: $(state_of sdi); 1 GiB read back correctly"
dpctl pool info | sed -n '/^ID/,$p' | sed 's/^/  /'

step "16. the removed NVMe disk joins again; kill -9 and reopen"
ctl disk add node-a "$NV1" --wait 60s | sed 's/^/  /' || fail "korsctl disk add of the removed disk"
wait_for 10 "nvme1n1 member again" is_state nvme1n1 member "this node's pool"
[[ "$(pool_disks)" == 3 ]] || fail "pool has $(pool_disks) disks, want 3"
kill "$AGENT_PID"; wait "$AGENT_PID" 2>/dev/null || true
AGENT_PID=""
reopen_dp
[[ "$(pool_disks)" == 3 ]] || fail "reopened pool has $(pool_disks) disks"
dd_from rb.bin 1024
cmp rb.bin expected.bin || fail "volume read-back differs at the end"
echo "  pool reopened: $(pool_disks) disks in use, 2 removed members kept in its table; 1 GiB read back correctly"

echo
echo "DISKS TEST PASSED"
