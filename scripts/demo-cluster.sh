#!/usr/bin/env bash
# Local control-plane demo: one etcd + N agents (no data plane yet).
#   scripts/demo-cluster.sh start [DIR]   start etcd on 127.0.0.1:23790 and 6 agents in 3 racks
#   scripts/demo-cluster.sh stop  [DIR]   stop everything started by "start"
#   scripts/demo-cluster.sh kill  NODE [DIR]  hard-kill one agent (simulate a crash)
# Then: NVX_ETCD=127.0.0.1:23790 build/korsctl node list
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cmd="${1:-}"; shift || true
node=""; [[ "$cmd" == kill ]] && { node="$1"; shift; }
DIR="${1:-${TMPDIR:-/tmp}/korslab-demo}"
EP=127.0.0.1:23790

case "$cmd" in
start)
  mkdir -p "$DIR"
  "$ROOT/.tools/bin/etcd" --data-dir "$DIR/etcd" --name demo \
    --listen-client-urls "http://$EP" --advertise-client-urls "http://$EP" \
    --listen-peer-urls http://127.0.0.1:23800 --initial-advertise-peer-urls http://127.0.0.1:23800 \
    --initial-cluster demo=http://127.0.0.1:23800 --log-level error >"$DIR/etcd.log" 2>&1 &
  echo $! >"$DIR/etcd.pid"
  for _ in $(seq 50); do (exec 3<>/dev/tcp/127.0.0.1/23790) 2>/dev/null && break; sleep 0.1; done
  i=0
  while read -r id rack tb; do
    i=$((i + 1))
    "$ROOT/build/korslab-agent" --etcd "$EP" --id "$id" --rack "$rack" --weight-tb "$tb" \
      --addr "10.0.0.$i:4420" --ttl 3s >"$DIR/$id.log" 2>&1 &
    echo $! >"$DIR/$id.pid"
  done <<'NODES'
node-a rack1 20
node-b rack1 20
node-c rack2 20
node-d rack2 40
node-e rack3 20
node-f rack3 40
NODES
  sleep 1
  echo "started in $DIR; try: NVX_ETCD=$EP $ROOT/build/korsctl node list"
  ;;
stop)
  for f in "$DIR"/*.pid; do [[ -e "$f" ]] && kill "$(cat "$f")" 2>/dev/null || true; rm -f "$f"; done
  echo "stopped"
  ;;
kill)
  kill -9 "$(cat "$DIR/$node.pid")" && rm -f "$DIR/$node.pid" && echo "killed $node (no clean shutdown)"
  ;;
*)
  sed -n '2,7p' "$0"; exit 2 ;;
esac
