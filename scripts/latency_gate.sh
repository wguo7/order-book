#!/bin/sh
# CI latency gate: replays the recorded feed with the base commit's engine and
# with this commit's, on the same machine, and fails if this commit's p99 is
# more than MAX_RATIO times the base's. Falls back to the stored baseline
# when the base commit has no replay benchmark.
#   scripts/latency_gate.sh BASE_SHA [MAX_RATIO]
set -e
cd "$(dirname "$0")/.."
BASE=$1
RATIO=${2:-1.5}
make build/bench_replay build/itch_extract >/dev/null
scripts/fetch_itch.sh
BASELINE=results/replay_baseline_linux.txt
if [ -n "$BASE" ] && git cat-file -e "$BASE:bench/bench_replay.cpp" 2>/dev/null; then
    rm -rf build/base && git worktree add -f build/base "$BASE" >/dev/null 2>&1
    (cd build/base && make build/bench_replay >/dev/null && ./build/bench_replay ../../data/replay.bin --write-baseline ../base_baseline.txt >/dev/null)
    git worktree remove --force build/base
    BASELINE=build/base_baseline.txt
fi
echo "baseline: $BASELINE"
./build/bench_replay data/replay.bin --baseline "$BASELINE" --max-ratio "$RATIO"
