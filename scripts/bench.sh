#!/usr/bin/env bash
# Standard storage benchmarks (spec 12.1 performance gates) against an SPDK bdev.
#
#   scripts/bench.sh                          # bdevperf, RAM disk, no hugepages (dev/WSL2)
#   NVX_BENCH_RUNTIME=30 scripts/bench.sh
#   NVX_BENCH_TOOL=fio scripts/bench.sh       # fio + SPDK plugin; needs hugepages (servers)
#   NVX_BENCH_JSON=nvme.json NVX_BENCH_BDEV=Nvme0n1 NVX_BENCH_TOOL=fio scripts/bench.sh
#
# Six profiles: 4k random read/write at QD1 (latency) and QD128 (IOPS), 128k
# sequential read/write at QD32 (bandwidth). Results: build/bench/<UTC>-<sha>-<tool>.json
#
# Note: fio without hugepages is not possible on SPDK v26.01: passing --no-huge in the
# plugin's env_context makes SPDK add the flag twice and DPDK refuses to start.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SPDK="$ROOT/third_party/spdk"
TOOL="${NVX_BENCH_TOOL:-bdevperf}"
JSONCFG="${NVX_BENCH_JSON:-$ROOT/tests/bench/bdev.json}"
BDEV="${NVX_BENCH_BDEV:-Malloc0}"
RUNTIME="${NVX_BENCH_RUNTIME:-5}"
MEM="${NVX_BENCH_MEM:-2048}"
export LD_LIBRARY_PATH="$SPDK/build/lib:$SPDK/dpdk/build/lib:$SPDK/isa-l/.libs:$SPDK/isa-l-crypto/.libs${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"

out="$ROOT/build/bench"; mkdir -p "$out"
sha="$(git -C "$ROOT" rev-parse --short HEAD 2>/dev/null || echo nogit)"
res="$out/$(date -u +%Y%m%dT%H%M%SZ)-$sha-$TOOL.json"
tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT

#        name               pattern    bs      qd
PROFILES="randread-4k-qd1    randread   4096    1
randwrite-4k-qd1   randwrite  4096    1
randread-4k-qd128  randread   4096    128
randwrite-4k-qd128 randwrite  4096    128
seqread-128k-qd32  read       131072  32
seqwrite-128k-qd32 write      131072  32"

echo "tool $TOOL | bdev $BDEV | ${RUNTIME}s per profile | git $sha"
case "$TOOL" in
bdevperf)
  [[ -x "$SPDK/build/examples/bdevperf" ]] || { echo "build first: make spdk"; exit 1; }
  while read -r name rw bs qd; do
    "$SPDK/build/examples/bdevperf" --no-huge -s "$MEM" --json "$JSONCFG" -T "$BDEV" \
      -w "$rw" -o "$bs" -q "$qd" -t "$RUNTIME" >"$tmp/$name.txt" 2>&1 \
      || { cat "$tmp/$name.txt"; exit 1; }
  done <<<"$PROFILES"
  ;;
fio)
  [[ -x "$ROOT/third_party/fio/fio" && -e "$SPDK/build/fio/spdk_bdev" ]] || { echo "build first: make fio spdk"; exit 1; }
  while read -r name rw bs qd; do
    LD_PRELOAD="$SPDK/build/fio/spdk_bdev" "$ROOT/third_party/fio/fio" --output-format=json \
      --output="$tmp/$name.json" --name="$name" --ioengine=spdk_bdev --spdk_json_conf="$JSONCFG" \
      --spdk_mem="$MEM" --filename="$BDEV" --thread=1 --direct=1 --time_based=1 --ramp_time=1 \
      --runtime="$RUNTIME" --norandommap=1 --randrepeat=0 --rw="$rw" --bs="$bs" --iodepth="$qd"
  done <<<"$PROFILES"
  ;;
*) echo "unknown NVX_BENCH_TOOL=$TOOL (bdevperf|fio)"; exit 2 ;;
esac

python3 - "$TOOL" "$tmp" "$res" "$sha" "$BDEV" "$RUNTIME" <<'PY'
import json, re, sys, time
tool, tmp, res, sha, bdev, runtime = sys.argv[1:]
names = ["randread-4k-qd1", "randwrite-4k-qd1", "randread-4k-qd128",
         "randwrite-4k-qd128", "seqread-128k-qd32", "seqwrite-128k-qd32"]
rows = []
for n in names:
    if tool == "bdevperf":
        txt = open(f"{tmp}/{n}.txt").read()
        m = re.search(r"^\s*Total\s*:\s*([\d.]+)\s+([\d.]+)\s+([\d.]+)\s+([\d.]+)\s+([\d.]+)\s+([\d.]+)\s+([\d.]+)", txt, re.M)
        if not m:
            sys.exit(f"could not parse bdevperf output for {n}:\n{txt[-800:]}")
        iops, mibs, fail, to, avg, mn, mx = map(float, m.groups())
        rows.append(dict(profile=n, iops=iops, mb_s=mibs * 1.048576, avg_us=avg, p99_us=None, max_us=mx, fail_s=fail))
    else:
        j = json.load(open(f"{tmp}/{n}.json"))["jobs"][0]
        side = j["read"] if j["read"]["io_bytes"] else j["write"]
        lat = side["clat_ns"]
        rows.append(dict(profile=n, iops=side["iops"], mb_s=side["bw_bytes"] / 1e6, avg_us=lat["mean"] / 1e3,
                         p99_us=lat.get("percentile", {}).get("99.000000", 0) / 1e3, max_us=lat["max"] / 1e3, fail_s=0))
json.dump(dict(tool=tool, git=sha, bdev=bdev, runtime_s=int(runtime),
               time_utc=time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()), results=rows), open(res, "w"), indent=2)
print(f"{'profile':<22}{'IOPS':>12}{'MB/s':>10}{'avg us':>10}{'p99 us':>10}{'max us':>10}")
for r in rows:
    p99 = f"{r['p99_us']:.1f}" if r["p99_us"] is not None else "-"
    print(f"{r['profile']:<22}{r['iops']:>12,.0f}{r['mb_s']:>10,.0f}{r['avg_us']:>10.2f}{p99:>10}{r['max_us']:>10.0f}")
PY
echo "saved: $res"
