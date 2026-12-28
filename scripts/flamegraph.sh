#!/usr/bin/env bash
# perf flame graph of the pipeline. Needs `perf` (linux-tools) and, on WSL/VMs, a kernel with perf events enabled.
# Usage: scripts/flamegraph.sh [build_dir] [out_dir]
set -euo pipefail
BUILD=${1:-build}; OUT=${2:-results}; FG=${FLAMEGRAPH_DIR:-third_party/FlameGraph}
command -v perf >/dev/null || { echo "perf not found. Ubuntu/WSL: sudo apt install linux-tools-generic linux-tools-$(uname -r) (WSL kernels: build perf from the WSL2 kernel sources)"; exit 1; }
if [ ! -x "$FG/flamegraph.pl" ]; then mkdir -p third_party && git clone --depth 1 https://github.com/brendangregg/FlameGraph "$FG"; fi
# frame pointers make the stacks reliable (the Makefile target `flame-build` adds -fno-omit-frame-pointer -g)
PERF_DATA=$(mktemp)
perf record -F 2999 -g -o "$PERF_DATA" -- "$BUILD/pipeline_prof" --events 6000000 --rate 0 --quiet --out "$OUT/flame_run.json"
perf script -i "$PERF_DATA" | "$FG/stackcollapse-perf.pl" | "$FG/flamegraph.pl" --title "market-data pipeline (receiver + strategy threads)" > "$OUT/flamegraph.svg"
perf report -i "$PERF_DATA" --no-children --sort symbol --stdio 2>/dev/null | head -60 > "$OUT/perf_top_symbols.txt"
echo "wrote $OUT/flamegraph.svg and $OUT/perf_top_symbols.txt"
