#!/usr/bin/env python3
"""Call any JSON-RPC method on an SPDK-based daemon (including our own methods).

  scripts/rpc_call.py -s /tmp/korslab.sock bdev_crashsim_crash '{"name":"Crash0","seed":1}'
"""
import argparse
import json
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "third_party", "spdk", "python"))
from spdk.rpc.client import JSONRPCClient, JSONRPCException  # noqa: E402

ap = argparse.ArgumentParser()
ap.add_argument("-s", "--sock", default="/var/tmp/spdk.sock")
ap.add_argument("method")
ap.add_argument("params", nargs="?", default=None, help="JSON object")
a = ap.parse_args()
client = JSONRPCClient(a.sock)
try:
    res = client.call(a.method, json.loads(a.params) if a.params else None)
except JSONRPCException as e:
    msg = str(getattr(e, "message", e))
    resp = msg.split("response:", 1)[-1].strip()
    try:
        err = json.loads(resp)
        print(f"error {err.get('code')}: {err.get('message')}", file=sys.stderr)
    except ValueError:
        print(f"error: {msg}", file=sys.stderr)
    sys.exit(1)
print(json.dumps(res, indent=2))
