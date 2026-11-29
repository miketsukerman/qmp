# SPDX-License-Identifier: Apache-2.0
# libFuzzer targets (host, Clang). Configure with the host-fuzz preset and run them with
# scripts/fuzz.sh. The Kitchen test service is used because it has every field kind.
qmp_add_service(NAME fuzz_kitchen PROTO "${PROJECT_SOURCE_DIR}/tools/qmpctl/tests/kitchen.proto"
                IMPORT_DIRS "${PROJECT_SOURCE_DIR}/tools/qmpctl/tests" SOURCES_VAR _fuzz_kitchen_src)
add_library(qmp_fuzz_kitchen STATIC "${_fuzz_kitchen_src}")
target_link_libraries(qmp_fuzz_kitchen PUBLIC qmp_gen_fuzz_kitchen)

function(qmp_add_fuzz_target name)
  add_executable(${name} ${ARGN})
  target_link_options(${name} PRIVATE -fsanitize=fuzzer)
  qmp_set_warnings(${name})
endfunction()

qmp_add_fuzz_target(qmp_fuzz_dispatch fuzz_dispatch.c)
target_include_directories(qmp_fuzz_dispatch PRIVATE "${PROJECT_SOURCE_DIR}/runtime")
target_link_libraries(qmp_fuzz_dispatch PRIVATE qmp_fuzz_kitchen)
target_compile_definitions(qmp_fuzz_dispatch PRIVATE _POSIX_C_SOURCE=200809L)

qmp_add_fuzz_target(qmp_fuzz_hdr fuzz_hdr.c)
target_link_libraries(qmp_fuzz_hdr PRIVATE qmp::qmp)

qmp_add_fuzz_target(qmp_fuzz_qmpctl fuzz_qmpctl.cpp)
target_link_libraries(qmp_fuzz_qmpctl PRIVATE qmpctl_lib qmp_fuzz_kitchen)
