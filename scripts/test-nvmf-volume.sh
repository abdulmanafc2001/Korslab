#!/usr/bin/env bash
# End-to-end test: a thin volume on a two-disk pool, served over NVMe/TCP, survives a
# target crash.
#
#   1. format a sparse Tier 0 (NVMe) pool image, create the pool
#   2. start sds_dataplane, open the pool, add a second (HDD) disk image, create a thin
#      volume (its extents spread over both disks), export it over NVMe/TCP
#   3. build an ext4 filesystem image with test files (mkfs.ext4 -d, no root needed)
#   4. copy it onto the volume through the network with an SPDK NVMe/TCP initiator (spdk_dd)
#   5. kill -9 the target (no clean shutdown, no final checkpoint)
#   6. restart; opening without the HDD must fail; reopen with both disks, passed in the
#      other order (journal replay), export again
#   7. read the volume back over NVMe/TCP, fsck it, and compare every file's checksum
#   8. quick bdevperf run over NVMe/TCP (4 KB random write and read, QD 32)
#
# No root, no kernel NVMe/TCP driver and no hugepages needed (WSL2 friendly).
#   scripts/test-nvmf-volume.sh [workdir]        default workdir: build/nvmf-test
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SPDK="$ROOT/third_party/spdk"
BUILD="$ROOT/build"
WORK="${1:-$BUILD/nvmf-test}"
SOCK="$WORK/sds.sock"
PORT="${SDS_NVMF_PORT:-4420}"
NQN="nqn.2026-12.io.sds:vol1"
RPC=("$ROOT/scripts/rpc_call.py" -s "$SOCK")
export LD_LIBRARY_PATH="$SPDK/build/lib:$SPDK/dpdk/build/lib:$SPDK/isa-l/.libs:$SPDK/isa-l-crypto/.libs${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
PATH="$PATH:/usr/sbin:/sbin"

for t in mkfs.ext4 e2fsck debugfs; do
  command -v "$t" >/dev/null || { echo "missing $t (apt install e2fsprogs)"; exit 2; }
done
[[ -x "$BUILD/sds_dataplane" && -x "$SPDK/build/bin/spdk_dd" ]] || { echo "build first: make spdk dataplane"; exit 2; }

TGT_PID=""
cleanup() { [[ -n "$TGT_PID" ]] && kill -9 "$TGT_PID" 2>/dev/null || true; }
trap cleanup EXIT

step() { printf '\n== %s\n' "$*"; }

start_target() {
  "$BUILD/sds_dataplane" --no-huge -s 1024 -r "$SOCK" -m 0x1 >>"$WORK/target.log" 2>&1 &
  TGT_PID=$!
  for _ in $(seq 100); do
    [[ -S "$SOCK" ]] && "${RPC[@]}" spdk_get_version >/dev/null 2>&1 && return 0
    kill -0 "$TGT_PID" 2>/dev/null || { tail -20 "$WORK/target.log"; echo "target died"; exit 1; }
    sleep 0.1
  done
  echo "target did not come up"; exit 1
}

export_volume() {
  "${RPC[@]}" nvmf_create_transport '{"trtype":"TCP"}' >/dev/null
  "${RPC[@]}" nvmf_create_subsystem "{\"nqn\":\"$NQN\",\"allow_any_host\":true,\"serial_number\":\"SDS00000000000001\",\"model_number\":\"SDS Thin Volume\"}" >/dev/null
  "${RPC[@]}" nvmf_subsystem_add_ns "{\"nqn\":\"$NQN\",\"namespace\":{\"bdev_name\":\"vol1\"}}" >/dev/null
  "${RPC[@]}" nvmf_subsystem_add_listener "{\"nqn\":\"$NQN\",\"listen_address\":{\"trtype\":\"tcp\",\"adrfam\":\"ipv4\",\"traddr\":\"127.0.0.1\",\"trsvcid\":\"$PORT\"}}" >/dev/null
  echo "exported vol1 as $NQN on 127.0.0.1:$PORT"
}

mkdir -p "$WORK"
cd "$WORK"
rm -f -- pool.img hdd.img fs.img readback.img target.log "$SOCK"
rm -rf -- files out
cat >initiator.json <<EOF
{"subsystems":[{"subsystem":"bdev","config":[{"method":"bdev_nvme_attach_controller",
 "params":{"name":"Nvme0","trtype":"tcp","adrfam":"ipv4","traddr":"127.0.0.1","trsvcid":"$PORT","subnqn":"$NQN"}}]}]}
EOF

step "1. format a 4 GiB sparse pool image and create the pool"
"$BUILD/sds_disk" format pool.img --size 4G --tier0 --ring-mb 64 --meta-mb 256 --label nvmf-test --yes | tail -2
"$BUILD/sds_disk" pool-create pool.img | head -1

disks() {
  "${RPC[@]}" sds_pool_info | python3 -c "$(cat <<'PY'
import json, sys
d = json.load(sys.stdin)
for k in d["disks"]:
    t0 = "[Tier 0]" if k["tier0"] else ""
    name = k["path"].rsplit("/", 1)[-1]
    print(f"  disk {k['disk_id']} {k['tier']:<4} {t0:<8} {name:<9} extents {k['extents_used']:>4}/{k['extents_total']:<4}"
          f"  write I/Os {k['write_ios']:>7}  read I/Os {k['read_ios']:>7}")
PY
)"
}

step "2. start the target, open the pool, add a 2 GiB HDD disk, create a 1 GiB thin volume, export it"
start_target
# Periodic checkpoints off (1 hour) so the crash in step 5 really leaves a journal to replay.
"${RPC[@]}" sds_pool_open "{\"path\":\"$WORK/pool.img\",\"checkpoint_interval_ms\":3600000}" | tr -d '\n ' ; echo
truncate -s 2G hdd.img
"${RPC[@]}" sds_pool_add_disk "{\"path\":\"$WORK/hdd.img\",\"tier\":\"hdd\",\"label\":\"hdd0\"}" | tr -d '\n ' ; echo
"${RPC[@]}" sds_vol_create '{"name":"vol1","size_mb":1024}' >/dev/null
export_volume

step "3. build an ext4 filesystem image with test files"
mkdir -p files/docs files/bin
for i in $(seq 1 20); do head -c $((RANDOM * 8 + 4096)) /dev/urandom >"files/docs/file$i.dat"; done
head -c $((24 << 20)) /dev/urandom >files/bin/large.bin
echo "hello from a thin volume served over NVMe/TCP" >files/hello.txt
(cd files && find . -type f -print0 | sort -z | xargs -0 md5sum) >files.md5
mkfs.ext4 -q -F -b 4096 -L sdsvol -d files fs.img 256M
echo "$(wc -l <files.md5) files, $(du -sh files | cut -f1) of data, 256 MiB filesystem image"

step "4. write the filesystem onto vol1 over NVMe/TCP"
t0=$(date +%s.%N)
"$SPDK/build/bin/spdk_dd" --no-huge -s 512 -m 0x2 --json initiator.json --if fs.img --ob Nvme0n1 --bs 1048576 \
  >dd-write.log 2>&1 || { tail -20 dd-write.log; exit 1; }
t1=$(date +%s.%N)
grep -o "Copying: .*" dd-write.log | tail -1 || true
echo "write: $(python3 -c "print(f'{256/($t1-$t0):.0f}')") MiB/s end to end (includes initiator start-up)"
"${RPC[@]}" sds_vol_list | tr -d '\n ' ; echo
echo "vol1's extents over the two disks:"
disks

step "5. kill -9 the target (no clean shutdown, no final checkpoint)"
kill -9 "$TGT_PID"; wait "$TGT_PID" 2>/dev/null || true; TGT_PID=""
rm -f -- "$SOCK"
echo "killed"

step "6. restart and reopen the pool (journal replay)"
start_target
if "${RPC[@]}" sds_pool_open "{\"path\":\"$WORK/pool.img\"}" >open-missing.log 2>&1; then
  echo "opening without the HDD member succeeded: WRONG"; exit 1
fi
echo "open without the HDD refused: $(grep -o 'disk [0-9]* is missing' target.log | tail -1)"
# Members in the other order: the Tier 0 disk is found by its superblock, not its position.
"${RPC[@]}" sds_pool_open "{\"path\":\"$WORK/hdd.img\",\"data_paths\":[\"$WORK/pool.img\"]}" | tr -d '\n ' ; echo
export_volume

step "7. read vol1 back over NVMe/TCP and verify"
"$SPDK/build/bin/spdk_dd" --no-huge -s 512 -m 0x2 --json initiator.json --ib Nvme0n1 --of readback.img --bs 1048576 \
  --count 256 >dd-read.log 2>&1 || { tail -20 dd-read.log; exit 1; }
if cmp -s fs.img readback.img; then echo "image: identical to what was written (256 MiB)"; else echo "image: DIFFERENT"; exit 1; fi
e2fsck -fn readback.img >fsck.log 2>&1 || { cat fsck.log; echo "fsck failed"; exit 1; }
tail -1 fsck.log
mkdir -p out
while read -r sum path; do
  p="${path#./}"
  mkdir -p "out/$(dirname "$p")"
  debugfs -R "dump /$p out/$p" readback.img >/dev/null 2>&1
done <files.md5
(cd out && md5sum -c --quiet ../files.md5) && echo "files: all $(wc -l <files.md5) checksums match"
debugfs -R "cat /hello.txt" readback.img 2>/dev/null

step "8. bdevperf over NVMe/TCP (4 KB, QD 32, 5 s each)"
for wl in randwrite randread; do
  "$SPDK/build/examples/bdevperf" --no-huge -s 512 -m 0x2 --json initiator.json -q 32 -o 4096 -w $wl -t 5 \
    >"perf-$wl.log" 2>&1 || { tail -20 "perf-$wl.log"; exit 1; }
  python3 - "$wl" "perf-$wl.log" <<'PY'
import re, sys
wl, path = sys.argv[1], sys.argv[2]
for line in open(path, errors="replace"):
    t = line.strip()
    if t.startswith("Total") and ":" in t:
        f = t.split(":", 1)[1].split()
        print(f"{wl:<10} {float(f[0]):>10,.0f} IOPS  {float(f[1]):8.2f} MiB/s  avg latency {float(f[4]) / 1000:8.2f} ms")
PY
done
"${RPC[@]}" sds_pool_info | python3 -c 'import json,sys; d=json.load(sys.stdin); print("pool:", ", ".join(f"{k}={d[k]}" for k in ("ndisks","extents_used","checkpoints","journal_records","dirty_marks","grain_first_writes","crc_errors")))'
disks

step "clean shutdown"
kill -INT "$TGT_PID"; wait "$TGT_PID" 2>/dev/null || true; TGT_PID=""
grep -E "closed cleanly|recovery replayed" target.log | sed 's/^.*sds_vol/sds_vol/' || true
echo
echo "NVMF VOLUME TEST PASSED"
