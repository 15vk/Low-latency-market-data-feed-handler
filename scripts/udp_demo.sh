#!/usr/bin/env bash
# Live UDP demo: the C++ receiver listens on loopback, the Python tool replays a capture at a fixed rate, then the alert rules run.
# Usage: scripts/udp_demo.sh [build_dir] [results_dir]      env: PORT RATE EVENTS POLL DROP_EVERY
set -euo pipefail
BUILD=${1:-build}; RES=${2:-results}; PORT=${PORT:-19000}; RATE=${RATE:-50000}; EVENTS=${EVENTS:-1000000}; POLL=${POLL:-spin}; DROP=${DROP_EVERY:-0}
UDP_RUN_NAME=udp_run
mkdir -p "$RES" data
CAP=data/udp_capture.mdf
python3 tools/gen_feed.py --events "$EVENTS" --seed 1 --out "$CAP" >/dev/null
LOG=$(mktemp)
"$BUILD/pipeline" --mode udp --port "$PORT" --poll "$POLL" --capture "$CAP" --idle-ms 800 --out "$RES/$UDP_RUN_NAME.json" --samples "$RES/$UDP_RUN_NAME.samples.csv" --hist "$RES/$UDP_RUN_NAME.hist.csv" --label "udp-$POLL" 2>"$LOG" >"$RES/$UDP_RUN_NAME.log" &
PID=$!
for _ in $(seq 1 100); do grep -q listening "$LOG" 2>/dev/null && break; sleep 0.1; done
grep -q listening "$LOG" || { echo "receiver did not start:"; cat "$LOG"; kill $PID 2>/dev/null || true; exit 1; }
N0=$(nproc); [ "$N0" -ge 4 ] || echo "WARNING: only $N0 CPUs: the Python sender competes with the two spinning pipeline threads, so the latencies below are inflated by CPU contention (use a machine with >= 4 CPUs for meaningful UDP latencies)."
# keep the Python sender off the receiver's cores when there are spare CPUs
PYPIN=""; N=$(nproc); if command -v taskset >/dev/null && [ "$N" -ge 4 ]; then PYPIN="taskset -c $((N-1))"; fi
$PYPIN python3 tools/replay.py "$CAP" --port "$PORT" --rate "$RATE" --drop-every "$DROP" --stats "$RES/$UDP_RUN_NAME.sender.json"
wait $PID || { echo "pipeline exited with an error"; cat "$LOG"; exit 1; }
cat "$RES/$UDP_RUN_NAME.log"
set +e
python3 tools/alert.py "$RES/$UDP_RUN_NAME.json" --samples "$RES/$UDP_RUN_NAME.samples.csv" --max-drops 0 --p99-us 2000 --window 2000 --window-p99-us 5000 | tee "$RES/$UDP_RUN_NAME.alert.txt"
true
