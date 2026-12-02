# SPDX-License-Identifier: Apache-2.0
# A project of its own that uses qmp: NOT part of the qmp build (the top-level CMakeLists
# does not add this directory). It shows the two ways to consume qmp and is built both
# ways by scripts/check-external.sh.
#
#   as a subproject (git submodule, FetchContent):
#     cmake -S examples/external -B build/external -DQMP_SOURCE_DIR=$PWD
#   against an installed qmp:
#     cmake -S examples/external -B build/external -DCMAKE_PREFIX_PATH=<prefix>
cmake_minimum_required(VERSION 3.20)
project(qmp_external_example LANGUAGES C CXX)

set(QMP_SOURCE_DIR "" CACHE PATH "qmp checkout to add as a subproject (empty = find_package)")
if(QMP_SOURCE_DIR)
  # In your project: add_subdirectory(third_party/qmp)
  add_subdirectory("${QMP_SOURCE_DIR}" qmp)
else()
  find_package(qmp 0.4 REQUIRED)
endif()

qmp_add_service(NAME trial PROTO idl/trial/v1/trial.proto IMPORT_DIRS idl SOURCES_VAR _trial_src)

add_executable(trial_service trial_service.c "${_trial_src}")
target_link_libraries(trial_service PRIVATE qmp_gen_trial)
target_compile_definitions(trial_service PRIVATE _POSIX_C_SOURCE=200809L)
qmp_set_warnings(trial_service)

enable_testing()
add_test(NAME trial_service COMMAND trial_service)
