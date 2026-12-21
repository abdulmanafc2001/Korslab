#!/usr/bin/env python3
"""M7 concurrent 4 KiB workload and history checker for one replicated volume.

Every worker owns a disjoint set of 4 KiB slots and issues a random sequence of
writes and reads over NVMe/TCP through the endpoint named in --endpoint.  Each
write changes the slot to the next sequence number (encoded in the block), and a
read is valid only if it returns a sequence in [last acked, last attempted]:
  * never older than an acknowledged write  -> no stale read
  * never a block that is not our pattern   -> no torn/corrupt read
A write that fails may still have reached some replicas; its sequence becomes
the new upper bound, so a later read may legitimately see it.  Once a later write
is acknowledged, the acknowledged sequence becomes the lower bound.

At shutdown the same rule is checked for every slot through the current owner:
the surviving value must be >= every acknowledged write, so no acked write was
lost.  Exits 0 only when the workload ran and every check passed.
"""
import argparse
import hashlib
import os
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time

BLOCK = 4096
MAGIC = b"KORSJEP1"
HEADER = 24
ZERO = bytes(BLOCK)
ERR_RE = re.compile(r"print_completion.*qid:[1-9]")


def pattern(slot, seq):
    if seq == 0:
        return ZERO
    h = hashlib.sha256(b"korslab-m7" + struct.pack("<QQ", slot, seq)).digest()
    body = (h * ((BLOCK - HEADER) // len(h) + 1))[:BLOCK - HEADER]
    return MAGIC + struct.pack("<QQ", slot, seq) + body


def decode(data, slot):
    if len(data) != BLOCK:
        return None
    if data == ZERO:
        return 0
    if data[:8] != MAGIC:
        return None
    s, seq = struct.unpack("<QQ", data[8:24])
    if s != slot or data != pattern(slot, seq):
        return None
    return seq


class Params:
    def __init__(self, a):
        self.spdk_dd = a.spdk_dd
        self.json_prefix = a.json_prefix
        self.endpoint = a.endpoint
        self.stop = a.stop
        self.work = a.work
        self.slots = a.slots
        self.workers = a.workers
        self.seed = a.seed
        self.masks = a.host_mask
        self.nohuge = a.no_huge
        self.timeout = a.op_timeout
        self.min_acked = a.min_acked
        self.min_reads = a.min_reads

    def command(self, json_file, write, path, slot, mask):
        c = [self.spdk_dd]
        if self.nohuge:
            c.append("--no-huge")
        c += ["-s", "512", "-m", mask, "--json", json_file]
        if write:
            c += ["--if", path, "--ob", "Nvme0n1", "--bs", str(BLOCK), "--seek", str(slot)]
        else:
            c += ["--ib", "Nvme0n1", "--of", path, "--bs", str(BLOCK), "--skip", str(slot), "--count", "1"]
        return c

    def run_op(self, json_file, write, path, log_file, slot, mask, timeout=None):
        """Run one spdk_dd operation. Returns True only on a clean completion."""
        with open(log_file, "wb") as lf:
            try:
                r = subprocess.run(self.command(json_file, write, path, slot, mask),
                                   stdout=lf, stderr=subprocess.STDOUT,
                                   timeout=timeout or self.timeout)
            except subprocess.TimeoutExpired:
                return False
        if r.returncode != 0:
            return False
        try:
            txt = open(log_file, "r", errors="replace").read()
        except OSError:
            return False
        if ERR_RE.search(txt):
            return False
        if not write:
            try:
                return os.path.getsize(path) == BLOCK
            except OSError:
                return False
        return True

    def endpoint_now(self):
        try:
            ep = open(self.endpoint).read().strip()
        except OSError:
            return None
        return ep or None


class Stats:
    def __init__(self):
        self.lock = threading.Lock()
        self.ops = 0
        self.reads_ok = 0
        self.writes_ok = 0
        self.failed = 0


def worker(idx, p, stop_ev, stats, error, results):
    rng = random.Random(p.seed * 1000003 + idx)
    slots = [s for s in range(p.slots) if s % p.workers == idx]
    mask = p.masks[idx % len(p.masks)]
    acked = {s: 0 for s in slots}
    attempted = {s: 0 for s in slots}
    tmp = tempfile.mkdtemp(prefix=f"worker-{idx}-", dir=p.work)
    data_file = os.path.join(tmp, "data.bin")
    out_file = os.path.join(tmp, "out.bin")
    log_file = os.path.join(tmp, "spdk_dd.log")
    try:
        while not stop_ev.is_set() and not os.path.exists(p.stop):
            ep = p.endpoint_now()
            if not ep:
                time.sleep(0.05)
                continue
            json_file = p.json_prefix + ep + ".json"
            if not os.path.exists(json_file):
                time.sleep(0.05)
                continue
            slot = rng.choice(slots)
            do_write = rng.random() < 0.55
            if do_write:
                seq = attempted[slot] + 1
                attempted[slot] = seq
                with open(data_file, "wb") as f:
                    f.write(pattern(slot, seq))
                ok = p.run_op(json_file, True, data_file, log_file, slot, mask)
                with stats.lock:
                    stats.ops += 1
                    if ok:
                        stats.writes_ok += 1
                        acked[slot] = seq
                    else:
                        stats.failed += 1
            else:
                try:
                    os.unlink(out_file)
                except OSError:
                    pass
                ok = p.run_op(json_file, False, out_file, log_file, slot, mask)
                with stats.lock:
                    stats.ops += 1
                    if not ok:
                        stats.failed += 1
                        continue
                    stats.reads_ok += 1
                try:
                    data = open(out_file, "rb").read()
                except OSError:
                    data = b""
                seen = decode(data, slot)
                if seen is None:
                    error.append(f"worker {idx}: slot {slot} returned corrupt data "
                                 f"(len {len(data)}): {data[:32].hex()}")
                    stop_ev.set()
                    return
                if seen < acked[slot] or seen > attempted[slot]:
                    error.append(f"worker {idx}: STALE/IMPOSSIBLE READ slot {slot}: "
                                 f"saw seq {seen}, acked {acked[slot]}, attempted {attempted[slot]} "
                                 f"via endpoint {ep}")
                    stop_ev.set()
                    return
        results[idx] = (acked, attempted, slots)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--spdk-dd", required=True)
    ap.add_argument("--json-prefix", required=True)
    ap.add_argument("--endpoint", required=True)
    ap.add_argument("--stop", required=True)
    ap.add_argument("--work", required=True)
    ap.add_argument("--slots", type=int, default=16)
    ap.add_argument("--workers", type=int, default=2)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--host-mask", action="append", required=True)
    ap.add_argument("--no-huge", action="store_true")
    ap.add_argument("--op-timeout", type=float, default=12.0)
    ap.add_argument("--min-acked", type=int, default=0)
    ap.add_argument("--min-reads", type=int, default=0)
    a = ap.parse_args()
    p = Params(a)
    if a.min_acked == 0:
        p.min_acked = a.slots
    if a.min_reads == 0:
        p.min_reads = a.slots

    stop_ev = threading.Event()
    error = []
    stats = Stats()
    results = {}
    threads = [threading.Thread(target=worker, args=(i, p, stop_ev, stats, error, results),
                                name=f"wl-{i}", daemon=True)
               for i in range(p.workers)]
    for t in threads:
        t.start()
    print(f"jepsen workload: {p.workers} workers, {p.slots} slots, seed {p.seed}", flush=True)
    for t in threads:
        t.join()
    if error:
        print("JEPSEN FAILED: " + error[0], flush=True)
        return 1

    acked_all = {}
    attempted_all = {}
    for idx in range(p.workers):
        if idx not in results:
            print(f"JEPSEN FAILED: worker {idx} produced no state", flush=True)
            return 1
        acked, attempted, slots = results[idx]
        acked_all.update(acked)
        attempted_all.update(attempted)

    if stats.writes_ok < p.min_acked or stats.reads_ok < p.min_reads:
        print(f"JEPSEN FAILED: too few successful operations: writes {stats.writes_ok} "
              f"(need {p.min_acked}), reads {stats.reads_ok} (need {p.min_reads}), "
              f"failed ops {stats.failed}", flush=True)
        return 1

    print(f"workload stopped: ops {stats.ops}, writes acked {stats.writes_ok}, "
          f"reads ok {stats.reads_ok}, failed ops {stats.failed}", flush=True)

    ep = p.endpoint_now()
    if not ep:
        print("JEPSEN FAILED: no endpoint for final verification", flush=True)
        return 1
    tmp = tempfile.mkdtemp(prefix="verify-", dir=p.work)
    out_file = os.path.join(tmp, "out.bin")
    log_file = os.path.join(tmp, "spdk_dd.log")
    json_file = p.json_prefix + ep + ".json"
    try:
        for slot in range(p.slots):
            seen = None
            last_err = ""
            for _ in range(8):
                try:
                    os.unlink(out_file)
                except OSError:
                    pass
                ok = p.run_op(json_file, False, out_file, log_file, slot, p.masks[0], timeout=max(p.timeout, 15.0))
                if not ok:
                    last_err = "I/O failed"
                    time.sleep(0.25)
                    continue
                data = open(out_file, "rb").read()
                seen = decode(data, slot)
                if seen is None:
                    print(f"JEPSEN FAILED: final slot {slot} corrupt: {data[:32].hex()}", flush=True)
                    return 1
                break
            if seen is None:
                print(f"JEPSEN FAILED: final read slot {slot} failed: {last_err}", flush=True)
                return 1
            if not (acked_all[slot] <= seen <= attempted_all[slot]):
                kind = "acked write lost" if seen < acked_all[slot] else "future value"
                print(f"JEPSEN FAILED: final slot {slot}: {kind}: saw seq {seen}, "
                      f"acked {acked_all[slot]}, attempted {attempted_all[slot]}", flush=True)
                return 1
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    print(f"final verification: {p.slots} slots match an acknowledged/attempted write "
          f"through endpoint {ep}; no acked write lost, no stale read", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
