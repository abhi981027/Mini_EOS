#!/usr/bin/env bash
# ─── Mini-EOS: Launch all nodes defined in topology.json (Linux/macOS) ────────
set -euo pipefail

CONFIG="../topology.json"
EXE="../build/mini_eos"

if [[ ! -x "$EXE" ]]; then
    echo "[ERROR] Executable not found: $EXE"
    echo "Build first:"
    echo "  cd ../build && cmake --build ."
    exit 1
fi

PIDS=()

cleanup() {
    echo ""
    echo "Stopping all nodes..."
    for pid in "${PIDS[@]}"; do
        kill "$pid" 2>/dev/null || true
    done
    wait
    echo "Done."
}
trap cleanup SIGINT SIGTERM

NODES=(A B C D)
for i in "${!NODES[@]}"; do
    NODE_ID="${NODES[$i]}"
    UI_PORT=$((8081 + i))
    echo "Starting node $NODE_ID ..."
    "$EXE" "$CONFIG" "$NODE_ID" --debug --ui-port "$UI_PORT" &
    PIDS+=($!)
    sleep 0.3   # stagger starts so server ports bind before clients connect
done

echo ""
echo "All 4 nodes running. PIDs: ${PIDS[*]}"
echo "Dashboards:"
for i in "${!NODES[@]}"; do
    echo "  ${NODES[$i]}: http://127.0.0.1:$((8081 + i))/"
done
echo "Press Ctrl+C to stop all nodes."
wait
