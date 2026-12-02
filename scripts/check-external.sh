#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Builds examples/external, a project outside the qmp build, in the two ways a project can
# consume qmp, and runs its test each time:
#   1. qmp added as a subproject with add_subdirectory()
#   2. qmp installed to a prefix and found with find_package(qmp)
#
# Usage: scripts/check-external.sh [extra cmake configure arguments...]
#   e.g. scripts/check-external.sh -DPython3_EXECUTABLE=$PWD/venv/bin/python
# Environment: QMP_EXTERNAL_BUILD_DIR (default: build/external)
set -eu
cd "$(dirname "$0")/.."
root=$PWD
out="${QMP_EXTERNAL_BUILD_DIR:-$root/build/external}"
rm -rf "$out"

echo "=== 1/2 subproject: add_subdirectory(qmp) ==="
cmake -S examples/external -B "$out/sub" -G Ninja -DQMP_SOURCE_DIR="$root" "$@"
cmake --build "$out/sub"
ctest --test-dir "$out/sub" --output-on-failure

echo "=== 2/2 installed: find_package(qmp) ==="
cmake -S . -B "$out/qmp" -G Ninja -DQMP_BUILD_TESTS=OFF -DQMP_BUILD_EXAMPLES=OFF \
    -DCMAKE_INSTALL_PREFIX="$out/prefix" "$@"
cmake --build "$out/qmp"
cmake --install "$out/qmp" >/dev/null
cmake -S examples/external -B "$out/inst" -G Ninja -DCMAKE_PREFIX_PATH="$out/prefix" "$@"
cmake --build "$out/inst"
ctest --test-dir "$out/inst" --output-on-failure

echo "check-external: ok"
