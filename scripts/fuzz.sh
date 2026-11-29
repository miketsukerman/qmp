#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Build the libFuzzer targets in fuzz/ and run each for a while (host, Clang).
#
#   qmp_fuzz_dispatch   arbitrary bytes as a received message into the server's dispatch:
#                       header checks, control opcodes, payload validators, handlers
#   qmp_fuzz_hdr        request and reply header validation
#   qmp_fuzz_qmpctl     qmpctl's reflection parser and its JSON <-> payload codec
#
# Usage: scripts/fuzz.sh [SECONDS_PER_TARGET]     (default 60)
#
# Environment:
#   QMP_FUZZ_BUILD_DIR  build tree (default: build/host-fuzz)
#   QMP_FUZZ_CORPUS     corpus root, one directory per target (default: <build>/corpus);
#                       kept between runs, so later runs start where earlier ones stopped
#   Python3_EXECUTABLE  interpreter with the generator's dependencies (default: python3)
#
# Exit code 0 when no target found a crash; a crashing input is left in <build>/crashes/.
set -eu
cd "$(dirname "$0")/.."

secs="${1:-60}"
build="${QMP_FUZZ_BUILD_DIR:-build/host-fuzz}"
corpus="${QMP_FUZZ_CORPUS:-$build/corpus}"
py="${Python3_EXECUTABLE:-$(command -v python3)}"

cmake --preset host-fuzz -B "$build" -DPython3_EXECUTABLE="$py" > /dev/null
cmake --build "$build" --target qmp_fuzz_dispatch qmp_fuzz_hdr qmp_fuzz_qmpctl > /dev/null
mkdir -p "$build/crashes"

rc=0
for target in qmp_fuzz_dispatch qmp_fuzz_hdr qmp_fuzz_qmpctl; do
    mkdir -p "$corpus/$target"
    log="$build/$target.log"
    echo "=== $target: $secs s"
    if QMP_FUZZ_WRITE_SEEDS="$corpus/$target" "$build/fuzz/$target" \
        -max_total_time="$secs" -max_len=4096 -use_value_profile=1 -print_final_stats=1 \
        -artifact_prefix="$build/crashes/$target-" "$corpus/$target" > "$log" 2>&1; then
        grep -E '^stat::(number_of_executed_units|new_units_added)|^Done ' "$log" || true
        echo "ok:   $target ($(find "$corpus/$target" -type f | wc -l) corpus files)"
    else
        tail -n 40 "$log"
        echo "CRASH: $target (log: $log)"
        rc=1
    fi
done
exit "$rc"
