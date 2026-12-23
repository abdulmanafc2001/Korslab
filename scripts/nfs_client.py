#!/usr/bin/env python3
"""NFS client workloads for scripts/test-nfs.sh.

  write FILE ACKLOG STOPFILE   take an exclusive lock on FILE and append 4 KiB records, each
                               fsynced, logging "seq time" to ACKLOG after the ack, until
                               STOPFILE exists. Any I/O error, or losing the lock, fails.
  verify FILE ACKLOG           every acknowledged record is in FILE, whole and in order;
                               prints the count and the longest gap between two acks
  trylock FILE                 exit 0 if the lock was free, 3 if another client holds it
"""
import errno
import fcntl
import hashlib
import os
import sys
import time

REC = 4096


def record(seq):
    head = b"%016d" % seq
    body = hashlib.sha256(head).digest() * (REC // 32)
    return head + body[: REC - 16]


def write(path, acklog, stop):
    fd = os.open(path, os.O_RDWR | os.O_CREAT, 0o644)
    fcntl.lockf(fd, fcntl.LOCK_EX)
    seq = os.fstat(fd).st_size // REC
    with open(acklog, "a", buffering=1) as log:
        while not os.path.exists(stop):
            if os.pwrite(fd, record(seq), seq * REC) != REC:
                sys.exit("short write")
            os.fsync(fd)
            log.write(f"{seq} {time.time():.3f}\n")
            seq += 1
            time.sleep(0.005)
    fcntl.lockf(fd, fcntl.LOCK_UN)
    os.close(fd)


def verify(path, acklog):
    acks = [l.split() for l in open(acklog) if l.endswith("\n")]
    seqs = [int(a[0]) for a in acks]
    times = [float(a[1]) for a in acks]
    if seqs != list(range(seqs[0], seqs[0] + len(seqs))):
        sys.exit("ack log has gaps")
    with open(path, "rb") as f:
        f.seek(seqs[0] * REC)
        for s in seqs:
            if f.read(REC) != record(s):
                sys.exit(f"acknowledged record {s} is missing or damaged")
    gap = max((b - a for a, b in zip(times, times[1:])), default=0)
    print(f"{len(seqs)} acknowledged records present, longest pause {gap:.1f} s")


def trylock(path):
    fd = os.open(path, os.O_RDWR)
    try:
        fcntl.lockf(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError as e:
        if e.errno in (errno.EAGAIN, errno.EACCES):
            sys.exit(3)
        raise


{"write": write, "verify": verify, "trylock": trylock}[sys.argv[1]](*sys.argv[2:])
