#!/usr/bin/env bash
# Runs the benchmark matrix. Writes bench/results/<label>.md
# usage: bench/run.sh <build-dir> <label> [api...]
#   api: legacy (default), heap (legacy with the arena off), arena
# env: QUICK=1 for a short smoke run, REPS=n (default 5)
set -euo pipefail
build=${1:?build dir}
label=${2:?label}
shift 2
apis=("${@:-legacy}")
here=$(cd "$(dirname "$0")" && pwd)
bin="$build/bench/bench_runtime"
out="$here/results/$label.md"
reps=${REPS:-5}
mkdir -p "$here/results"

payloads=(128 4096 65536 1048576 6291456)
count_for() { # enough turns for stable numbers, bounded time for big payloads
    local p=$1
    if [[ -n "${QUICK:-}" ]]; then echo 200; return; fi
    if (( p <= 65536 )); then echo 5000; elif (( p <= 1048576 )); then echo 400; else echo 80; fi
}

{
    echo "# $label"
    echo
    echo "- commit: $(git -C "$here" rev-parse --short HEAD 2>/dev/null || echo unknown)$(git -C "$here" diff --quiet 2>/dev/null || echo '-dirty')"
    echo "- host: $(uname -srm), $(nproc) cpus, $(grep -m1 'model name' /proc/cpuinfo | cut -d: -f2 | xargs)"
    echo "- reps: $reps (median of per-rep means; p50/p99 are per-rep percentiles, median across reps)"
    echo
    echo "rt = runtime part of a loop turn (post previous response + get next). h = handler. loop = full turn."
    echo
} > "$out"
"$bin" --header --out "$out"
for api in "${apis[@]}"; do
    handlers=(noop echo work)
    [[ $api == arena ]] && handlers+=(work_arena) # mode 2: handler allocates from the arena
    for h in "${handlers[@]}"; do
        for p in "${payloads[@]}"; do
            c=$(count_for "$p")
            "$bin" --api "$api" --handler "$h" --payload "$p" --count "$c" --reps "$reps" \
                --label "$label" --out "$out" > /dev/null
            tail -1 "$out"
        done
    done
done
echo "wrote $out"
