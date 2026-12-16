#!/usr/bin/env bash
# Disk discovery end-to-end test (Phase 2 M4.5a): etcd plus a node agent with --disks
# that scans a fake host (a sysfs tree and image files under --disk-root). No real disk
# is opened, so it is safe on any machine.
#
#   1. disks: an empty one, one with a real ext4 (mkfs.ext4, or its magic), one with
#      partitions, one held by device-mapper, one mounted, a real Nuvex pool disk
#      (nuvex-disk format), a loop device and a removable one (not listed)
#   2. the agent publishes the inventory; nuvctl disk list shows each state and reason
#   3. hot add: a new empty disk appears as eligible within a rescan
#   4. a disk gets written (data in its first MiB): it turns ineligible
#   5. hot remove: the disk's record is deleted
#   6. a filter (--disk-tiers nvme) lists the other disks as filtered
#   7. nuvctl disk probe on the images (read-only check on this machine)
#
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
ETCD_PID="" AGENT_PID=""

cleanup() {
  [[ -n "$AGENT_PID" ]] && kill "$AGENT_PID" 2>/dev/null
  [[ -n "$ETCD_PID" ]] && kill "$ETCD_PID" 2>/dev/null
  wait 2>/dev/null
  true
}
trap cleanup EXIT
step() { printf '\n== %s\n' "$*"; }
fail() {
  echo "FAILED: $*"
  echo "--- agent"; tail -20 "$WORK/agent.log" 2>/dev/null
  echo "--- nuvctl disk list"; ctl disk list 2>&1 || true
  exit 1
}
ctl() { "$BUILD/nuvctl" --etcd "$EP" "$@"; }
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
  "$BUILD/nuvex-agent" --etcd "$EP" --id node-a --rack rack-a --ttl 3s --disks --disk-root "$FAKE" \
    --disk-rescan 1s "$@" >>"$WORK/agent.log" 2>&1 &
  AGENT_PID=$!
}

[[ -x "$ETCD_BIN" && -x "$BUILD/nuvctl" && -x "$BUILD/nuvex-agent" && -x "$BUILD/nuvex-disk" ]] ||
  { echo "need $ETCD_BIN and build/{nuvctl,nuvex-agent,nuvex-disk} (make dataplane controlplane)"; exit 2; }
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
disk nvme0n1 4096 259:0                   # a real Nuvex pool disk
"$BUILD/nuvex-disk" format "$FAKE/dev/nvme0n1" --size 4G --tier0 --ring-mb 64 --meta-mb 256 --label disks-test --yes >/dev/null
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
is_state nvme0n1 member "Nuvex pool" || fail "nvme0n1 (pool disk): $(state_of nvme0n1)"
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

step "7. nuvctl disk probe"
"$BUILD/nuvctl" disk probe "$FAKE/dev/sdb" | sed 's/^/  /'
"$BUILD/nuvctl" disk probe "$FAKE/dev/nvme0n1" | sed 's/^/  /'
if out=$("$BUILD/nuvctl" disk probe "$FAKE/dev/sdc"); then fail "probe called ext4 empty: $out"; fi
echo "  $out"

echo
echo "DISKS TEST PASSED"
