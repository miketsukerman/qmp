# SPDX-License-Identifier: Apache-2.0
# Benchmarks (W4). Built with -DQMP_BUILD_BENCH=ON; run on the target with bench/run.sh.
qmp_add_service(NAME bench_joint PROTO "${PROJECT_SOURCE_DIR}/idl/examples/demo/joint/v1/joint.proto"
                SOURCES_VAR _bench_joint_src)

add_executable(qmp_bench_prio_inversion prio_inversion.c "${_bench_joint_src}")
target_link_libraries(qmp_bench_prio_inversion PRIVATE qmp_gen_bench_joint)
target_compile_definitions(qmp_bench_prio_inversion PRIVATE _POSIX_C_SOURCE=200809L)
qmp_set_warnings(qmp_bench_prio_inversion)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "QNX" AND QMP_BUILD_TESTS)
  # Functional check only (--no-rt: no realtime priorities, no pinning): the numbers mean
  # something on the QNX target alone.
  add_test(NAME bench_prio_inversion_smoke
           COMMAND qmp_bench_prio_inversion --transport uds --calls 50 --warmup 5 --period-us 200
                   --hog-burst-ms 0 --no-rt)
endif()

# Round-trip latency at 16 B .. 64 KiB, throughput, CPU per call, jitter under load
# (bench/run-latency.sh, docs/BENCHMARKS.md).
qmp_add_service(NAME bench_echo PROTO "${PROJECT_SOURCE_DIR}/idl/examples/bench/echo/v1/echo.proto"
                SOURCES_VAR _bench_echo_src)
add_executable(qmp_bench_latency latency.c "${_bench_echo_src}")
target_link_libraries(qmp_bench_latency PRIVATE qmp_gen_bench_echo m)
target_compile_definitions(qmp_bench_latency PRIVATE _POSIX_C_SOURCE=200809L)
qmp_set_warnings(qmp_bench_latency)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "QNX" AND QMP_BUILD_TESTS)
  foreach(_size 16 1024 16384 65536)
    add_test(NAME bench_latency_smoke_${_size}
             COMMAND qmp_bench_latency --transport uds --size ${_size} --calls 200 --warmup 10
                     --no-rt)
  endforeach()
  add_test(NAME bench_latency_smoke_load
           COMMAND qmp_bench_latency --transport uds --calls 100 --warmup 10 --period-us 500
                   --flood 2 --hog-burst-ms 2 --hog-idle-ms 2 --no-rt --csv)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "QNX")
  # Raw-kernel reproducer for V-QNX-010 (no libqmp).
  add_executable(qmp_bench_raw_flood_inversion raw_flood_inversion.c)
  target_compile_definitions(qmp_bench_raw_flood_inversion PRIVATE _POSIX_C_SOURCE=200809L)
  qmp_set_warnings(qmp_bench_raw_flood_inversion)
endif()

# The same 16-byte call through the C stubs and through the C++ wrappers (overhead check).
add_executable(qmp_bench_latency_cpp latency_cpp.cpp "${_bench_echo_src}")
target_link_libraries(qmp_bench_latency_cpp PRIVATE qmp_gen_bench_echo)
target_compile_features(qmp_bench_latency_cpp PRIVATE cxx_std_17)
if(CMAKE_SYSTEM_NAME STREQUAL "QNX")
  target_compile_definitions(qmp_bench_latency_cpp PRIVATE _QNX_SOURCE)
else()
  target_compile_definitions(qmp_bench_latency_cpp PRIVATE _POSIX_C_SOURCE=200809L)
endif()
qmp_set_warnings(qmp_bench_latency_cpp)
if(NOT CMAKE_SYSTEM_NAME STREQUAL "QNX" AND QMP_BUILD_TESTS)
  add_test(NAME bench_latency_cpp_smoke
           COMMAND qmp_bench_latency_cpp --transport uds --calls 200 --warmup 10 --no-rt)
endif()
