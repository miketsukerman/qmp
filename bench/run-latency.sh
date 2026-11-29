#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Run the W4 latency benchmark (bench/latency.c) on a QNX target over SSH and write one CSV.
#
# Runs, every one pinned to a single CPU with `on -C`, for the qnx and the uds transport:
#   rtt-<size>          100 000 back-to-back echo calls at 16 B, 1 KiB, 16 KiB and 64 KiB:
#                       round-trip percentiles, throughput and CPU time per call
#   rtt-16-c, -cpp      the 16 B call through the C stubs and through the C++ wrappers
#                       (bench/latency_cpp.cpp), to show what the C++ layer costs
#   jit-quiet           16 B call at about 1 kHz, nothing else running
#   jit-hog             ... with a priority-15 CPU hog (20 ms bursts, 5 ms idle)
#   jit-flood           ... with K priority-8 clients calling the same server back to back
#   jit-flood-hog       ... with both: the priority-inversion scenario
# plus jit-flood-hog on a native channel without priority inheritance (qnx-fixed), the
# negative control.
#
# Usage:   QMP_TARGET=qnxuser@192.168.1.50 bench/run-latency.sh [quick]
#          "quick" divides every call count by 20 (a check that everything runs).
#
# Environment:
#   QMP_TARGET       required  SSH destination
#   QMP_BUILD_DIR    optional  build tree root (default: build/qnx-aarch64le)
#   QMP_TARGET_DIR   optional  directory on the target (default: /tmp/qmp)
#   QMP_BENCH_CPU    optional  CPU all threads are pinned to (default: 3)
#   QMP_BENCH_FLOOD  optional  number of flood clients K (default: 4)
#   QMP_BENCH_OUT    optional  local results directory (default: bench/results/<build id>)
#
# Output: <out>/latency.csv. Lines starting with '#' record the run conditions (SDP and
# image, clock and throttling state before and after, runmask, priorities, compiler and
# flags); then one header line and one row per run. bench/plot_latency.py reads it.
# bench/results/ is not tracked by git.

set -eu

if [ -z "${QMP_TARGET:-}" ]; then
    echo "error: QMP_TARGET is not set (e.g. QMP_TARGET=qnxuser@192.168.1.50)" >&2
    exit 2
fi
QMP_BUILD_DIR="${QMP_BUILD_DIR:-build/qnx-aarch64le}"
QMP_TARGET_DIR="${QMP_TARGET_DIR:-/tmp/qmp}"
CPU="${QMP_BENCH_CPU:-3}"
FLOOD="${QMP_BENCH_FLOOD:-4}"
div=1
[ "${1:-}" = "quick" ] && div=20
local_bin="$QMP_BUILD_DIR/bench/qmp_bench_latency"
BIN="$QMP_TARGET_DIR/qmp_bench_latency"
local_cpp="$QMP_BUILD_DIR/bench/qmp_bench_latency_cpp"
BINCPP="$QMP_TARGET_DIR/qmp_bench_latency_cpp"
if [ ! -f "$local_bin" ] || [ ! -f "$local_cpp" ]; then
    echo "error: binary not found: $local_bin (configure with -DQMP_BUILD_BENCH=ON)" >&2
    exit 2
fi

SSH_OPTS="-o LogLevel=ERROR"
# Client-side expansion into remote commands is intentional (paths are repo-controlled).
# shellcheck disable=SC2029,SC2086
t() { ssh $SSH_OPTS "$QMP_TARGET" "$@"; }

t "mkdir -p '$QMP_TARGET_DIR'; slay -f -9 qmp_bench_latency qmp_bench_latency_cpp 2>/dev/null; true" || true
# shellcheck disable=SC2086
scp -q $SSH_OPTS "$local_bin" "$QMP_TARGET:$BIN.new"
# shellcheck disable=SC2086
scp -q $SSH_OPTS "$local_cpp" "$QMP_TARGET:$BINCPP.new"
t "mv -f '$BIN.new' '$BIN' && mv -f '$BINCPP.new' '$BINCPP' && chmod +x '$BIN' '$BINCPP'"

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT INT TERM
csv="$tmp/latency.csv"
fails=0

conditions() {
    t 'command -v vcgencmd >/dev/null 2>&1 && { vcgencmd measure_clock arm; vcgencmd measure_temp; vcgencmd get_throttled; } 2>/dev/null | tr "\n" " "' || true
}
cache() { sed -n "s/^$1:[A-Z]*=//p" "$QMP_BUILD_DIR/CMakeCache.txt" 2>/dev/null | head -n 1; }
ccfile=$(find "$QMP_BUILD_DIR/CMakeFiles" -name CMakeCCompiler.cmake 2>/dev/null | head -n 1)
cc=$(sed -n 's/^set(CMAKE_C_COMPILER "\(.*\)")$/\1/p' "${ccfile:-/dev/null}")
cc_ver=$(sed -n 's/^set(CMAKE_C_COMPILER_VERSION "\(.*\)")$/gcc \1/p' "${ccfile:-/dev/null}")
build_type=$(cache CMAKE_BUILD_TYPE)
bt_upper=$(echo "$build_type" | tr '[:lower:]' '[:upper:]')
# The flags the benchmark itself was compiled with, as ninja recorded them.
bench_flags=$(awk '/^build bench\/CMakeFiles\/qmp_bench_latency.dir\/latency.c.o:/ {f=1}
                   f && /^ *FLAGS = / {sub(/^ *FLAGS = /, ""); print; exit}' \
              "$QMP_BUILD_DIR/build.ninja" 2>/dev/null || true)
{
    echo "# qmp latency benchmark, $(date -u +%Y-%m-%dT%H:%M:%SZ)"
    echo "# target: $(t 'uname -a')"
    echo "# image: $(t 'cat /proc/boot/build.date 2>/dev/null | head -n 1' || true) (/proc/boot/build.date)"
    echo "# sdp: QNX_TARGET=${QNX_TARGET:-unset} compiler=$cc $cc_ver"
    echo "# build_type: $build_type  flags: ${bench_flags:-$(cache CMAKE_C_FLAGS) $(cache "CMAKE_C_FLAGS_$bt_upper")}"
    echo "# cpu governor: none on this image; ARM clock and throttling flags below"
    echo "# conditions before: $(conditions)"
    echo "# runmask: every thread on cpu $CPU (on -C $CPU)"
    echo "# priorities (SCHED_RR): client 30, hog 15, server 10 (receive), flood 8; K=$FLOOD flood clients"
    echo "# time base on QNX: ClockCycles(); cpu_ns_per_call = process CPU time / calls (client + server threads)"
} > "$csv"
t "'$BIN' --csv-header" >> "$csv"

summary() { # prints one line per CSV row in $tmp/row
    awk -F, '{printf "%-22s size=%-6s p50=%sns p99=%sns p99.9=%sns max=%sns calls/s=%s cpu/call=%sns\n", $1, $6, $21, $23, $24, $25, $29, $30}' "$tmp/row"
}
run() { # $1 = label, $2.. = benchmark arguments
    _label=$1
    shift
    if t "on -C $CPU '$BIN' --csv --label $_label $*" > "$tmp/row" 2> "$tmp/err"; then
        cat "$tmp/row" >> "$csv"
        summary
    else
        echo "FAILED: $_label: $(cat "$tmp/err")" >&2
        echo "# FAILED: $_label" >> "$csv"
        fails=$((fails + 1))
    fi
}

n_rtt=$((100000 / div))
n_jit=$((20000 / div))
for tr in qnx uds; do
    for size in 16 1024 16384 65536; do
        run "$tr-rtt-$size" --transport "$tr" --size "$size" --calls "$n_rtt" --warmup 1000
    done
done
for tr in qnx uds; do
    if t "on -C $CPU '$BINCPP' --csv --transport $tr --calls $n_rtt --warmup 1000" \
        > "$tmp/row" 2> "$tmp/err"; then
        cat "$tmp/row" >> "$csv"
        summary
    else
        echo "FAILED: $tr-rtt-16-c/cpp: $(cat "$tmp/err")" >&2
        echo "# FAILED: $tr-rtt-16-c/cpp" >> "$csv"
        fails=$((fails + 1))
    fi
done
for tr in qnx uds; do
    j="--transport $tr --size 16 --calls $n_jit --warmup 200 --period-us 1000"
    # shellcheck disable=SC2086
    {
        run "$tr-jit-quiet" $j
        run "$tr-jit-hog" $j --hog-burst-ms 20
        run "$tr-jit-flood" $j --flood "$FLOOD"
        run "$tr-jit-flood-hog" $j --flood "$FLOOD" --hog-burst-ms 20
    }
done
run "qnx-fixed-jit-flood-hog" --transport qnx --fixed-priority --size 16 --calls "$n_jit" \
    --warmup 200 --period-us 1000 --flood "$FLOOD" --hog-burst-ms 20
echo "# conditions after: $(conditions)" >> "$csv"

build=$(awk -F, '!/^#/ && NR > 1 && $3 != "build" {print $3; exit}' "$csv")
out="${QMP_BENCH_OUT:-bench/results/${build:-unknown}}"
mkdir -p "$out"
cp "$csv" "$out/latency.csv"
echo "results: $out/latency.csv"
grep '^# conditions' "$csv"
exit "$fails"
