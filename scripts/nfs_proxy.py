#!/usr/bin/env python3
"""Stand-in for a Kubernetes Service with kube-proxy, for scripts/test-nfs.sh.

Usage: nfs_proxy.py KORSCTL ETCD LISTEN_IP PORT=VOLUME...

Every new connection to LISTEN_IP:PORT goes to VOLUME's NFS gateway as recorded at that
moment (korsctl --json nfs list), and only if it serves on the volume's current Nexus node;
otherwise it is closed. Open connections are never moved, just like kube-proxy's.
"""
import json
import socket
import subprocess
import sys
import threading


def gateway(korsctl, etcd, volume):
    out = subprocess.run([korsctl, "--etcd", etcd, "--json", "nfs", "list"], capture_output=True, timeout=10, check=True)
    for r in json.loads(out.stdout) or []:
        g = r.get("gateway")
        if r["volume"] == volume and g and g["state"] == "serving" and g["node"] == r["nexus_node"]:
            host, port = g["addr"].rsplit(":", 1)
            return host, int(port)
    return None


def pump(src, dst):
    try:
        while True:
            b = src.recv(1 << 16)
            if not b:
                break
            dst.sendall(b)
    except OSError:
        pass
    for s in (src, dst):  # one side ended: end both, as a dead server's reset would
        try:
            s.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass


def handle(conn, korsctl, etcd, volume):
    gw = up = None
    try:
        gw = gateway(korsctl, etcd, volume)
        up = socket.create_connection(gw, timeout=5) if gw else None
    except (OSError, subprocess.SubprocessError, ValueError) as e:
        print(f"{volume}: {e}", flush=True)
    if up is None:
        conn.close()
        return
    print(f"{volume}: {conn.getpeername()} -> {gw}", flush=True)
    up.settimeout(None)
    for s in (conn, up):
        s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    t = threading.Thread(target=pump, args=(up, conn), daemon=True)
    t.start()
    pump(conn, up)
    t.join()
    conn.close()
    up.close()


def listen(ip, port, *args):
    s = socket.socket()
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind((ip, port))
    s.listen(16)
    while True:
        c, _ = s.accept()
        threading.Thread(target=handle, args=(c, *args), daemon=True).start()


def main():
    korsctl, etcd, ip = sys.argv[1:4]
    for spec in sys.argv[4:]:
        port, volume = spec.split("=", 1)
        threading.Thread(target=listen, args=(ip, int(port), korsctl, etcd, volume)).start()
    print("ready", flush=True)


main()
