#!/usr/bin/env bash
# End-to-end test: a thin volume and its snapshot on a two-disk pool, served over
# NVMe/TCP, survive a target crash; a clone diverges without touching the snapshot.
#
#   1. format a sparse Tier 0 (NVMe) pool image, create the pool
#   2. start korslab-dataplane, open the pool, add a second (HDD) disk image and a third
#      (NVMe) one as the metadata mirror, create a thin volume (its extents spread over
#      the disks), export it over NVMe/TCP
#   3. build an ext4 filesystem image with test files (mkfs.ext4 -d, no root needed)
#   4. copy it onto the volume through the network with an SPDK NVMe/TCP initiator (spdk_dd)
#   5. snapshot the volume, then overwrite its first 64 MiB (copy-on-write) over NVMe/TCP
#   6. kill -9 the target (no clean shutdown, no final checkpoint), then destroy the
#      primary's checkpoint headers and whole journal ring (a failed metadata copy)
#   7. restart; opening without the HDD must fail; reopen with all disks, passed in
#      another order: checkpoint and journal replay come from the mirror; export again
#   8. read the snapshot back: identical to the filesystem image, fsck it, compare every
#      file's checksum; the volume holds the new 64 MiB followed by the old data
#   9. clone the snapshot, write into the clone; the snapshot is unchanged and refuses writes
#  9b. restore vol1 from snap1 over the overwrite; vol1 == the filesystem again
#  9c. an I/O across the 256 MiB segment boundary of a 2-PG volume
#  9d. grow vol1 online from 1 GiB to 1.5 GiB: a connected host sees the new size
#      (Namespace Attribute Changed AEN), data past the old end reads back, shrink fails
#  10. delete clone1 and snap1, then a quick bdevperf run over NVMe/TCP (4 KB random write and read, QD 32)
#  10b. TRIM over NVMe/TCP (bdevperf unmap, 4 MiB): space goes back to the pool, reads as zeroes
#  11. degraded open: the HDD image is gone; opening needs allow_missing; a new volume works,
#      a volume on the HDD fails its reads cleanly; with the HDD back the pool is whole again
#
# No root, no kernel NVMe/TCP driver and no hugepages needed (WSL2 friendly).
#   scripts/test-nvmf-volume.sh [workdir]        default workdir: build/nvmf-test
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SPDK="$ROOT/third_party/spdk"
BUILD="$ROOT/build"
NVX_CTL="$BUILD/korsctl"
WORK="${1:-$BUILD/nvmf-test}"
SOCK="$WORK/korslab.sock"
PORT="${NVX_NVMF_PORT:-4420}"
# NVX_HUGE=1 uses real hugepages (a server or k8s pod); the default --no-huge suits WSL.
if [[ "${NVX_HUGE:-0}" == 1 ]]; then NOHUGE=(); else NOHUGE=(--no-huge); fi
NQN="nqn.2026-12.io.korslab:vol1"
RPC=("$ROOT/scripts/rpc_call.py" -s "$SOCK")
export LD_LIBRARY_PATH="$SPDK/build/lib:$SPDK/dpdk/build/lib:$SPDK/isa-l/.libs:$SPDK/isa-l-crypto/.libs${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
PATH="$PATH:/usr/sbin:/sbin"

for t in mkfs.ext4 e2fsck debugfs; do
  command -v "$t" >/dev/null || { echo "missing $t (apt install e2fsprogs)"; exit 2; }
done
[[ -x "$BUILD/korslab-dataplane" && -x "$NVX_CTL" && -x "$SPDK/build/bin/spdk_dd" ]] || {
  echo "build first: make spdk dataplane controlplane"; exit 2
}

TGT_PID=""
HOST_PID=""
STARTED=()
cleanup() {
  [[ -n "$HOST_PID" ]] && kill -9 "$HOST_PID" 2>/dev/null || true
  [[ -n "$TGT_PID" ]] && kill -9 "$TGT_PID" 2>/dev/null || true
  wait 2>/dev/null
  # SPDK leaves a trace file in /dev/shm per process; a killed one never removes its own
  for p in "${STARTED[@]}"; do rm -f -- /dev/shm/*_trace.pid"$p"; done
  true
}
trap cleanup EXIT

step() { printf '\n== %s\n' "$*"; }

start_target() {
  "$BUILD/korslab-dataplane" "${NOHUGE[@]}" -s 1024 -r "$SOCK" -m 0x1 >>"$WORK/target.log" 2>&1 &
  TGT_PID=$!; STARTED+=("$!")
  for _ in $(seq 100); do
    [[ -S "$SOCK" ]] && "${RPC[@]}" spdk_get_version >/dev/null 2>&1 && return 0
    kill -0 "$TGT_PID" 2>/dev/null || { tail -20 "$WORK/target.log"; echo "target died"; exit 1; }
    sleep 0.1
  done
  echo "target did not come up"; exit 1
}

add_ns() {  # namespaces are numbered in the order they are added: vol1 n1, snap1 n2, clone1 n3
  "${RPC[@]}" nvmf_subsystem_add_ns "{\"nqn\":\"$NQN\",\"namespace\":{\"bdev_name\":\"$1\"}}" >/dev/null
}

export_volume() {  # export_volume bdev...
  "${RPC[@]}" nvmf_create_transport '{"trtype":"TCP"}' >/dev/null
  "${RPC[@]}" nvmf_create_subsystem "{\"nqn\":\"$NQN\",\"allow_any_host\":true,\"serial_number\":\"NVX00000000000001\",\"model_number\":\"Korslab Thin Volume\"}" >/dev/null
  for b in "$@"; do add_ns "$b"; done
  "${RPC[@]}" nvmf_subsystem_add_listener "{\"nqn\":\"$NQN\",\"listen_address\":{\"trtype\":\"tcp\",\"adrfam\":\"ipv4\",\"traddr\":\"127.0.0.1\",\"trsvcid\":\"$PORT\"}}" >/dev/null
  echo "exported $* as $NQN on 127.0.0.1:$PORT"
}

dd_nvmf() {  # dd_nvmf logname spdk_dd-args...
  local log="$1"; shift
  "$SPDK/build/bin/spdk_dd" "${NOHUGE[@]}" -s 512 -m 0x2 --json initiator.json --bs 1048576 "$@" >"$log" 2>&1
}

# spdk_dd never sends FLUSH: without one, a crash may lose its last writes (as on any disk
# with a write cache). A FLUSH command per namespace over NVMe/TCP makes them durable.
flush_nvmf() {
  "$SPDK/build/examples/bdevperf" "${NOHUGE[@]}" -s 512 -m 0x2 --json initiator.json -q 1 -o 4096 -w flush -t 1 \
    >flush.log 2>&1 || { tail -20 flush.log; exit 1; }
}

vols() {
  "${RPC[@]}" nvx_vol_list | python3 -c "$(cat <<'PY'
import json, sys
for v in json.load(sys.stdin):
    kind = "snapshot" if v["snapshot"] else ("clone" if "origin" in v else "volume")
    org = f" of {v['origin']}" if "origin" in v else ""
    print(f"  {v['name']:<7} {kind + org:<18} {v['size_mb']:>5} MiB  allocated {v['allocated_mb']:>4} MiB"
          f"  shared {v['shared_mb']:>4} MiB")
PY
)"
}

# check_nexus NAME EXPECTED_PG_COUNT READ_ONLY
check_nexus() {
  "${RPC[@]}" nvx_nexus_info "{\"name\":\"$1\"}" | python3 -c "$(cat <<'PY'
import json, sys
n = json.load(sys.stdin)
pg, ro = int(sys.argv[1]), sys.argv[2] == "true"
assert n["segment_mb"] == 256, n
assert n["pg_count"] == pg, n
assert n["read_only"] == ro, n
assert n["snapshot"] == ro, n
assert len(n["targets"]) == n["pg_count"], n
assert all(t == "local" for t in n["targets"]), n
print(f"  nexus {n['name']}: {n['pg_count']} PG(s) of {n['segment_mb']} MiB, uuid {n['uuid']},"
      f" targets {n['targets']}")
PY
)" "$2" "$3"
}

mkdir -p "$WORK"
cd "$WORK"
rm -f -- pool.img hdd.img hdd.away nvme2.img fs.img cold.img cold-readback.img deg.img deg-readback.img zero64.img \
  trim-readback.img readback.img snap-readback.img clone-readback.img junk.img junk2.img \
  xseg.img xseg-readback.img grow.img grow-readback.img target.log "$SOCK" "$WORK/host.sock"
rm -rf -- files out
# enable_flush: SPDK's initiator completes FLUSH locally unless told otherwise (default off);
# the Linux initiator always sends it when the namespace reports a volatile write cache.
cat >initiator.json <<EOF
{"subsystems":[{"subsystem":"bdev","config":[{"method":"bdev_nvme_set_options","params":{"enable_flush":true}},
 {"method":"bdev_nvme_attach_controller",
 "params":{"name":"Nvme0","trtype":"tcp","adrfam":"ipv4","traddr":"127.0.0.1","trsvcid":"$PORT","subnqn":"$NQN"}}]}]}
EOF

step "1. format a 4 GiB sparse pool image and create the pool"
"$BUILD/korslab-disk" format pool.img --size 4G --tier0 --ring-mb 64 --meta-mb 256 --label nvmf-test --yes | tail -2
"$BUILD/korslab-disk" pool-create pool.img | head -1

disks() {
  "${RPC[@]}" nvx_pool_info | python3 -c "$(cat <<'PY'
import json, sys
d = json.load(sys.stdin)
for k in d["disks"]:
    t0 = "[mirror]" if k.get("metadata_mirror") else ("[Tier 0]" if k["tier0"] else "")
    name = k["path"].rsplit("/", 1)[-1]
    print(f"  disk {k['disk_id']} {k['tier']:<4} {t0:<8} {name:<9} extents {k['extents_used']:>4}/{k['extents_total']:<4}"
          f"  write I/Os {k['write_ios']:>7}  read I/Os {k['read_ios']:>7}")
PY
)"
}

step "2. start the target, open the pool, add a 2 GiB HDD and a 2 GiB NVMe metadata mirror, create a 1 GiB thin volume, export it"
start_target
# Periodic checkpoints off (1 hour) so the crash in step 5 really leaves a journal to replay.
"${RPC[@]}" nvx_pool_open "{\"path\":\"$WORK/pool.img\",\"checkpoint_interval_ms\":3600000}" | tr -d '\n ' ; echo
truncate -s 2G hdd.img
"${RPC[@]}" nvx_pool_add_disk "{\"path\":\"$WORK/hdd.img\",\"tier\":\"hdd\",\"label\":\"hdd0\"}" | tr -d '\n ' ; echo
truncate -s 2G nvme2.img
"$NVX_CTL" --rpc "$SOCK" pool add-disk --path "$WORK/nvme2.img" --tier nvme --label mirror0 --mirror
"$NVX_CTL" --rpc "$SOCK" pool info | grep -c "mirror" >/dev/null || { echo "pool info does not show the mirror"; exit 1; }
MIRROR_ID=$("${RPC[@]}" nvx_pool_info | python3 -c 'import json,sys; print([d["disk_id"] for d in json.load(sys.stdin)["disks"] if d.get("metadata_mirror")][0])')
if "${RPC[@]}" nvx_pool_add_disk "{\"path\":\"$WORK/hdd.img\",\"tier\":\"hdd\",\"metadata_mirror\":true}" >/dev/null 2>&1; then
  echo "second mirror accepted: WRONG"; exit 1
fi
disks
"${RPC[@]}" nvx_vol_create '{"name":"vol1","size_mb":1024}' >/dev/null
check_nexus vol1 1 false

step "2a. the Go CLI drives the same data plane over JSON-RPC"
# grep -c, not grep -q: -q stops reading at the first match, and with pipefail an
# korsctl still writing would then fail the test with SIGPIPE (exit 141).
"$NVX_CTL" --rpc "$SOCK" volume list | grep -c vol1 >/dev/null
"$NVX_CTL" --rpc "$SOCK" volume create --name cli1 --size 1GiB >/dev/null
"$NVX_CTL" --rpc "$SOCK" volume snapshot cli1 cli-snap >/dev/null
"$NVX_CTL" --rpc "$SOCK" volume clone cli-snap cli-clone >/dev/null
"$NVX_CTL" --rpc "$SOCK" volume restore cli1 cli-snap >/dev/null
"$NVX_CTL" --rpc "$SOCK" volume list | grep -c cli1 >/dev/null
"$NVX_CTL" --rpc "$SOCK" volume info cli1 | grep -c "pg_count" >/dev/null
"$NVX_CTL" --rpc "$SOCK" nexus list | grep -c cli1 >/dev/null
"$NVX_CTL" --rpc "$SOCK" pool info | grep -c "extents" >/dev/null
"$NVX_CTL" --rpc "$SOCK" volume delete cli-clone >/dev/null
"$NVX_CTL" --rpc "$SOCK" volume delete cli-snap >/dev/null
"$NVX_CTL" --rpc "$SOCK" volume delete cli1 >/dev/null
echo "Go CLI: create/list/info/snapshot/clone/restore/delete ok"

step "2a2. thick provisioning reserves every extent at creation (spec 4.1)"
"$NVX_CTL" --rpc "$SOCK" volume create --name thick1 --size 32MiB --thick >/dev/null
"${RPC[@]}" nvx_vol_list | python3 -c 'import json,sys; v=[x for x in json.load(sys.stdin) if x["name"]=="thick1"][0]; assert v.get("thick") and v["allocated_mb"]==32 and v["size_mb"]==32, v; print("  thick1: thick, all 32 MiB reserved at creation")'
"$NVX_CTL" --rpc "$SOCK" volume info thick1 | grep -Ec "provisioning: +thick" >/dev/null
"$NVX_CTL" --rpc "$SOCK" volume delete thick1 >/dev/null
echo "Go CLI: thick provisioning reserves extents"

export_volume vol1

step "2b. a 100 GiB thin volume derives two PGs (spec 3.1) without allocating data"
"${RPC[@]}" nvx_vol_create '{"name":"big1","size_mb":102400}' >/dev/null
check_nexus big1 2 false
"${RPC[@]}" nvx_vol_delete '{"name":"big1"}' >/dev/null
echo "big1 deleted (thin: no extents were allocated)"

step "3. build an ext4 filesystem image with test files"
mkdir -p files/docs files/bin
for i in $(seq 1 20); do head -c $((RANDOM * 8 + 4096)) /dev/urandom >"files/docs/file$i.dat"; done
head -c $((24 << 20)) /dev/urandom >files/bin/large.bin
echo "hello from a thin volume served over NVMe/TCP" >files/hello.txt
(cd files && find . -type f -print0 | sort -z | xargs -0 md5sum) >files.md5
mkfs.ext4 -q -F -b 4096 -L nvxvol -d files fs.img 256M
echo "$(wc -l <files.md5) files, $(du -sh files | cut -f1) of data, 256 MiB filesystem image"

step "4. write the filesystem onto vol1 over NVMe/TCP"
t0=$(date +%s.%N)
dd_nvmf dd-write.log --if fs.img --ob Nvme0n1 || { tail -20 dd-write.log; exit 1; }
t1=$(date +%s.%N)
grep -o "Copying: .*" dd-write.log | tail -1 || true
echo "write: $(python3 -c "print(f'{256/($t1-$t0):.0f}')") MiB/s end to end (includes initiator start-up)"
"${RPC[@]}" nvx_vol_list | tr -d '\n ' ; echo
echo "vol1's extents over the two disks:"
disks

step "5. snapshot vol1, then overwrite its first 64 MiB over NVMe/TCP (copy-on-write)"
"${RPC[@]}" nvx_vol_snapshot '{"volume":"vol1","name":"snap1"}' >/dev/null
check_nexus snap1 1 true
add_ns snap1
head -c $((64 << 20)) /dev/urandom >junk.img
dd_nvmf dd-junk.log --if junk.img --ob Nvme0n1 || { tail -20 dd-junk.log; exit 1; }
flush_nvmf
echo "64 MiB overwrite written and flushed"
vols
"${RPC[@]}" nvx_pool_info | python3 -c 'import json,sys; d=json.load(sys.stdin); print("pool: extents used", d["extents_used"])'

step "6. kill -9 the target (no clean shutdown, no final checkpoint)"
kill -9 "$TGT_PID"; wait "$TGT_PID" 2>/dev/null || true; TGT_PID=""
rm -f -- "$SOCK"
echo "killed"
# Destroy the primary's metadata copy: both checkpoint headers and the whole journal ring
# (offsets from its superblock). Only the mirror on nvme2.img still has them.
python3 - pool.img <<'PY'
import os, struct, sys
with open(sys.argv[1], "r+b") as f:
    sb = f.read(4096)
    jstart, jblocks, mstart, _ = struct.unpack_from("<4Q", sb, 120)
    junk = os.urandom(4096)
    for lba in [mstart, mstart + 1] + list(range(jstart, jstart + jblocks)):
        f.seek(lba * 4096)
        f.write(junk)
    f.flush()
    os.fsync(f.fileno())
print(f"pool.img: destroyed both checkpoint headers and the {jblocks}-block journal ring")
PY

step "7. restart and reopen the pool (journal replay from the mirror)"
start_target
if "${RPC[@]}" nvx_pool_open "{\"path\":\"$WORK/pool.img\",\"data_paths\":[\"$WORK/nvme2.img\"]}" >open-missing.log 2>&1; then
  echo "opening without the HDD member succeeded: WRONG"; exit 1
fi
echo "open without the HDD refused: $(grep -o 'disk [0-9]* is missing' target.log | tail -1)"
# Members in another order: the Tier 0 disks are found by their superblocks, not their position.
"${RPC[@]}" nvx_pool_open "{\"path\":\"$WORK/hdd.img\",\"data_paths\":[\"$WORK/pool.img\",\"$WORK/nvme2.img\"]}" >open.json
tr -d '\n ' <open.json; echo
python3 - "$MIRROR_ID" open.json <<'PY'
import json, sys
r, m = json.load(open(sys.argv[2]))["recovery"], int(sys.argv[1])
assert r["metadata_copies"] == 2, r
assert r["checkpoint_disk_id"] == m and r["journal_disk_id"] == m, r
assert r["journal_records"] > 0, r
print(f"recovered from the mirror (disk {m}): checkpoint {r['checkpoint_generation']},"
      f" {r['journal_records']} journal records replayed")
PY
export_volume vol1 snap1

step "8. read snap1 and vol1 back over NVMe/TCP and verify"
dd_nvmf dd-read.log --ib Nvme0n2 --of snap-readback.img --count 256 || { tail -20 dd-read.log; exit 1; }
if cmp -s fs.img snap-readback.img; then echo "snap1: identical to the filesystem written before the snapshot (256 MiB)"; else echo "snap1: DIFFERENT"; exit 1; fi
dd_nvmf dd-read.log --ib Nvme0n1 --of readback.img --count 256 || { tail -20 dd-read.log; exit 1; }
if cmp -s -n $((64 << 20)) junk.img readback.img && cmp -s -i $((64 << 20)) fs.img readback.img; then
  echo "vol1:  first 64 MiB = the overwrite, remaining 192 MiB = the original filesystem"
else
  echo "vol1: DIFFERENT"; exit 1
fi
e2fsck -fn snap-readback.img >fsck.log 2>&1 || { cat fsck.log; echo "fsck failed"; exit 1; }
tail -1 fsck.log
mkdir -p out
while read -r sum path; do
  p="${path#./}"
  mkdir -p "out/$(dirname "$p")"
  debugfs -R "dump /$p out/$p" snap-readback.img >/dev/null 2>&1
done <files.md5
(cd out && md5sum -c --quiet ../files.md5) && echo "files in snap1: all $(wc -l <files.md5) checksums match"
debugfs -R "cat /hello.txt" snap-readback.img 2>/dev/null

step "9. clone snap1, write 8 MiB into the clone at 100 MiB; snap1 must not change"
"${RPC[@]}" nvx_vol_clone '{"snapshot":"snap1","name":"clone1"}' >/dev/null
check_nexus clone1 1 false
add_ns clone1
head -c $((8 << 20)) /dev/urandom >junk2.img
dd_nvmf dd-clone.log --if junk2.img --ob Nvme0n3 --seek 100 || { tail -20 dd-clone.log; exit 1; }
dd_nvmf dd-read.log --ib Nvme0n3 --of clone-readback.img --count 256 || { tail -20 dd-read.log; exit 1; }
python3 - <<'PY' || exit 1
fs, cl, j2 = (open(f, "rb").read() for f in ("fs.img", "clone-readback.img", "junk2.img"))
a, b = 100 << 20, 108 << 20
ok = cl[:a] == fs[:a] and cl[a:b] == j2 and cl[b:] == fs[b:]
print("clone1: snapshot data with the 8 MiB write at 100 MiB" if ok else "clone1: DIFFERENT")
raise SystemExit(0 if ok else 1)
PY
# spdk_dd exits 0 even when writes fail: look for the refusal on both sides.
dd_nvmf dd-snapw.log --if junk2.img --ob Nvme0n2 --count 1 || true
if grep -q "INTERNAL DEVICE ERROR" dd-snapw.log && grep -q "nvx_vol snap1: .* Read-only file system" target.log; then
  echo "snap1: write refused (read-only)"
else
  echo "write to snap1 was not refused: WRONG"; exit 1
fi
dd_nvmf dd-read.log --ib Nvme0n2 --of snap-readback.img --count 256 || { tail -20 dd-read.log; exit 1; }
cmp -s fs.img snap-readback.img && echo "snap1: still identical" || { echo "snap1: CHANGED"; exit 1; }
vols

step "9b. restore vol1 from snap1 (undo the 64 MiB overwrite); a snapshot cannot be the target"
if "${RPC[@]}" nvx_vol_restore '{"volume":"snap1","snapshot":"vol1"}' >/dev/null 2>&1; then
  echo "restore into a snapshot accepted: WRONG"; exit 1
fi
"${RPC[@]}" nvx_vol_restore '{"volume":"vol1","snapshot":"snap1"}' >/dev/null
dd_nvmf dd-restore.log --ib Nvme0n1 --of restore-readback.img --count 256 || { tail -20 dd-restore.log; exit 1; }
cmp -s fs.img restore-readback.img && echo "vol1: identical to snap1 again (the overwrite is gone)" \
  || { echo "vol1 after restore: DIFFERENT"; exit 1; }
cmp -s fs.img snap-readback.img && echo "snap1: unchanged" || { echo "snap1: CHANGED"; exit 1; }
vols

step "9c. Nexus splits an I/O that crosses the 256 MiB segment boundary (2 PGs)"
"${RPC[@]}" nvx_vol_create '{"name":"xseg","size_mb":102400}' >/dev/null
check_nexus xseg 2 false
add_ns xseg
head -c $((2 << 20)) /dev/urandom >xseg.img
dd_nvmf dd-xseg.log --if xseg.img --ob Nvme0n4 --seek 255 || { tail -20 dd-xseg.log; exit 1; }
flush_nvmf
dd_nvmf dd-xseg-read.log --ib Nvme0n4 --of xseg-readback.img --skip 255 --count 2 || { tail -20 dd-xseg-read.log; exit 1; }
cmp -s xseg.img xseg-readback.img && echo "xseg: 2 MiB written across 255/256 MiB read back identical" \
  || { echo "xseg: DIFFERENT"; exit 1; }
"${RPC[@]}" nvmf_subsystem_remove_ns "{\"nqn\":\"$NQN\",\"nsid\":4}" >/dev/null
"${RPC[@]}" nvx_vol_delete '{"name":"xseg"}' >/dev/null
echo "xseg removed and deleted"

step "9d. grow vol1 online from 1 GiB to 1.5 GiB while a host stays connected (spec 4.4)"
# A long-lived SPDK host (bdevperf waiting for RPC) keeps the NVMe/TCP connection open,
# so the new size must reach it through the Namespace Attribute Changed AEN.
HOST=("$ROOT/scripts/rpc_call.py" -s "$WORK/host.sock")
host_mb() {
  "${HOST[@]}" bdev_get_bdevs '{"name":"Nvme0n1"}' |
    python3 -c 'import json,sys; b=json.load(sys.stdin)[0]; print(b["num_blocks"]*b["block_size"]>>20)'
}
"$SPDK/build/examples/bdevperf" "${NOHUGE[@]}" -s 512 -m 0x2 -r "$WORK/host.sock" -z --json initiator.json \
  -q 1 -o 4096 -w read -t 1 >host.log 2>&1 &
HOST_PID=$!; STARTED+=("$!")
for _ in $(seq 100); do host_mb >/dev/null 2>&1 && break; sleep 0.1; done
[[ "$(host_mb)" == 1024 ]] || { tail -20 host.log; echo "host does not see vol1 as 1024 MiB"; exit 1; }
if "${RPC[@]}" nvx_vol_grow '{"name":"vol1","size_mb":512}' >/dev/null 2>&1; then
  echo "shrink accepted: WRONG"; exit 1
fi
if "${RPC[@]}" nvx_vol_grow '{"name":"snap1","size_mb":2048}' >/dev/null 2>&1; then
  echo "snapshot grow accepted: WRONG"; exit 1
fi
"$NVX_CTL" --rpc "$SOCK" volume grow vol1 1536MiB
for _ in $(seq 50); do [[ "$(host_mb)" == 1536 ]] && break; sleep 0.1; done
[[ "$(host_mb)" == 1536 ]] || { echo "connected host still sees $(host_mb) MiB"; exit 1; }
echo "connected host: Nvme0n1 grew 1024 -> 1536 MiB without reconnecting"
kill -INT "$HOST_PID"; wait "$HOST_PID" 2>/dev/null || true; HOST_PID=""
check_nexus vol1 1 false
head -c $((8 << 20)) /dev/urandom >grow.img
dd_nvmf dd-grow.log --if grow.img --ob Nvme0n1 --seek 1400 || { tail -20 dd-grow.log; exit 1; }
flush_nvmf
dd_nvmf dd-grow-read.log --ib Nvme0n1 --of grow-readback.img --skip 1400 --count 8 || { tail -20 dd-grow-read.log; exit 1; }
cmp -s grow.img grow-readback.img && echo "vol1: 8 MiB written at 1400 MiB (past the old end) read back identical" \
  || { echo "vol1 grown range: DIFFERENT"; exit 1; }
dd_nvmf dd-grow-old.log --ib Nvme0n1 --of restore-readback.img --count 256 || { tail -20 dd-grow-old.log; exit 1; }
cmp -s fs.img restore-readback.img && echo "vol1: first 256 MiB unchanged by the grow" \
  || { echo "vol1 old data: CHANGED"; exit 1; }
vols

step "10. delete clone1 and snap1, then bdevperf over NVMe/TCP (4 KB, QD 32, 5 s each)"
# Take the namespaces down first, then free the volumes: the space they held
# goes back to the pool and bdevperf below only sees vol1.
for nsid in 3 2; do
  "${RPC[@]}" nvmf_subsystem_remove_ns "{\"nqn\":\"$NQN\",\"nsid\":$nsid}" >/dev/null
done
before=$("${RPC[@]}" nvx_pool_info | python3 -c 'import json,sys; print(json.load(sys.stdin)["extents_used"])')
for v in clone1 snap1; do "${RPC[@]}" nvx_vol_delete "{\"name\":\"$v\"}" >/dev/null; done
after=$("${RPC[@]}" nvx_pool_info | python3 -c 'import json,sys; print(json.load(sys.stdin)["extents_used"])')
echo "deleted clone1 and snap1: extents in use $before -> $after"
[[ "$after" -lt "$before" ]] || { echo "delete freed nothing: WRONG"; exit 1; }
vols
for wl in randwrite randread; do
  "$SPDK/build/examples/bdevperf" "${NOHUGE[@]}" -s 512 -m 0x2 --json initiator.json -q 32 -o 4096 -w $wl -t 5 \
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
"${RPC[@]}" nvx_pool_info | python3 -c 'import json,sys; d=json.load(sys.stdin); print("pool:", ", ".join(f"{k}={d[k]}" for k in ("ndisks","extents_used","checkpoints","journal_records","dirty_marks","grain_first_writes","crc_errors")))'
disks

vol1_mb() {
  "${RPC[@]}" nvx_vol_list | python3 -c 'import json,sys; print([v for v in json.load(sys.stdin) if v["name"]=="vol1"][0]["allocated_mb"])'
}

step "10b. TRIM over NVMe/TCP (spec 4.5): 4 MiB unmaps give vol1's space back; it reads as zeroes"
before=$(vol1_mb)
"$SPDK/build/examples/bdevperf" "${NOHUGE[@]}" -s 512 -m 0x2 --json initiator.json -q 8 -o 4194304 -w unmap -t 3 \
  >perf-unmap.log 2>&1 || { tail -20 perf-unmap.log; exit 1; }
flush_nvmf
after=$(vol1_mb)
echo "vol1 allocated: $before MiB -> $after MiB after TRIM"
"${RPC[@]}" nvx_pool_info | python3 -c "$(cat <<'PY'
import json, sys
d = json.load(sys.stdin)
assert d["unmaps"] > 0 and d["unmap_extents"] > 0, d
print(f"  pool: {d['unmaps']} TRIMs, {d['unmap_extents']} extents and {d['unmap_grains']} grains given back")
PY
)"
[[ "$after" -lt "$before" ]] || { echo "TRIM freed nothing: WRONG"; exit 1; }
head -c $((64 << 20)) /dev/zero >zero64.img
dd_nvmf dd-trim.log --ib Nvme0n1 --of trim-readback.img --count 64 || { tail -20 dd-trim.log; exit 1; }
cmp -s zero64.img trim-readback.img && echo "vol1: first 64 MiB read back as zeroes after TRIM" \
  || { echo "vol1 after TRIM: NOT ZERO"; exit 1; }

step "11a. a volume on the HDD (cold1), then clean shutdown"
"${RPC[@]}" nvx_vol_create '{"name":"cold1","size_mb":16,"tier":"hdd"}' >/dev/null
add_ns cold1
head -c $((16 << 20)) /dev/urandom >cold.img
dd_nvmf dd-cold.log --if cold.img --ob Nvme0n2 || { tail -20 dd-cold.log; exit 1; }
flush_nvmf
HDD_ID=$("${RPC[@]}" nvx_pool_info | python3 -c 'import json,sys; print([d["disk_id"] for d in json.load(sys.stdin)["disks"] if d["tier"]=="hdd"][0])')
echo "cold1: 16 MiB written on the HDD (disk $HDD_ID)"
kill -INT "$TGT_PID"; wait "$TGT_PID" 2>/dev/null || true; TGT_PID=""
rm -f -- "$SOCK"

step "11b. degraded open: the HDD is gone; volumes elsewhere keep working"
mv hdd.img hdd.away
start_target
if "${RPC[@]}" nvx_pool_open "{\"path\":\"$WORK/pool.img\",\"data_paths\":[\"$WORK/nvme2.img\",\"$WORK/hdd.img\"]}" >open-missing2.log 2>&1; then
  echo "opening without the HDD succeeded without allow_missing: WRONG"; exit 1
fi
"$NVX_CTL" --rpc "$SOCK" pool open --path "$WORK/pool.img" --data "$WORK/nvme2.img" --data "$WORK/hdd.img" --allow-missing \
  | tee open-degraded.log
grep -c "DEGRADED: 1 disk" open-degraded.log >/dev/null || { echo "degraded open not reported"; exit 1; }
"${RPC[@]}" nvx_pool_info | python3 -c "$(cat <<'PY'
import json, sys
d = json.load(sys.stdin)
m = [k for k in d["disks"] if k["state"] == "missing"]
assert d["disks_missing"] == 1 and len(m) == 1 and m[0]["tier"] == "hdd" and m[0]["path"] == "", d
print(f"  pool info: disk {m[0]['disk_id']} (hdd) missing, {m[0]['data_extents']} extents of data on it")
PY
)"
"${RPC[@]}" nvx_vol_create '{"name":"deg1","size_mb":64}' >/dev/null
export_volume deg1 cold1
head -c $((32 << 20)) /dev/urandom >deg.img
dd_nvmf dd-deg.log --if deg.img --ob Nvme0n1 || { tail -20 dd-deg.log; exit 1; }
flush_nvmf
dd_nvmf dd-deg-read.log --ib Nvme0n1 --of deg-readback.img --count 32 || { tail -20 dd-deg-read.log; exit 1; }
cmp -s deg.img deg-readback.img && echo "deg1: 32 MiB written and read back while degraded" || { echo "deg1: DIFFERENT"; exit 1; }
dd_nvmf dd-cold-read.log --ib Nvme0n2 --of cold-readback.img --count 16 || true
if grep -q "nvx_vol cold1: .* Input/output error" target.log; then
  echo "cold1: reads fail cleanly (its data is on the missing HDD)"
else
  echo "cold1 read did not fail: WRONG"; exit 1
fi
kill -INT "$TGT_PID"; wait "$TGT_PID" 2>/dev/null || true; TGT_PID=""
rm -f -- "$SOCK"

step "11c. the HDD is back: the pool is whole again"
mv hdd.away hdd.img
start_target
"${RPC[@]}" nvx_pool_open "{\"path\":\"$WORK/pool.img\",\"data_paths\":[\"$WORK/nvme2.img\",\"$WORK/hdd.img\"]}" >open-whole.json
python3 -c 'import json,sys; r=json.load(open(sys.argv[1])); assert r["disks_missing"]==0 and r["disks"]==3, r; print("  opened with all 3 disks")' open-whole.json
export_volume cold1 deg1
dd_nvmf dd-cold-read.log --ib Nvme0n1 --of cold-readback.img --count 16 || { tail -20 dd-cold-read.log; exit 1; }
cmp -s cold.img cold-readback.img && echo "cold1: identical to what was written before the HDD went away" \
  || { echo "cold1: DIFFERENT"; exit 1; }
dd_nvmf dd-deg-read.log --ib Nvme0n2 --of deg-readback.img --count 32 || { tail -20 dd-deg-read.log; exit 1; }
cmp -s deg.img deg-readback.img && echo "deg1: still identical" || { echo "deg1: DIFFERENT"; exit 1; }

step "clean shutdown"
kill -INT "$TGT_PID"; wait "$TGT_PID" 2>/dev/null || true; TGT_PID=""
grep -E "closed cleanly|recovery replayed" target.log | sed 's/^.*nvx_vol/nvx_vol/' || true
echo
echo "NVMF VOLUME TEST PASSED"
