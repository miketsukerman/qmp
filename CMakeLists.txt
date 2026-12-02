# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.20)

# The version is defined once, in include/qmp/qmp_version.h (ADR-011).
set(QMP_VERSION_HEADER "${CMAKE_CURRENT_SOURCE_DIR}/include/qmp/qmp_version.h")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${QMP_VERSION_HEADER}")
foreach(_part MAJOR MINOR PATCH)
  file(STRINGS "${QMP_VERSION_HEADER}" _line REGEX "^#define QMP_VERSION_${_part} [0-9]+$")
  if(NOT _line MATCHES "^#define QMP_VERSION_${_part} ([0-9]+)$")
    message(FATAL_ERROR "QMP_VERSION_${_part} not found in ${QMP_VERSION_HEADER}")
  endif()
  set(_qmp_version_${_part} "${CMAKE_MATCH_1}")
endforeach()

project(qmp VERSION ${_qmp_version_MAJOR}.${_qmp_version_MINOR}.${_qmp_version_PATCH}
        LANGUAGES C CXX)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# As a subproject (add_subdirectory from a git submodule or FetchContent) only the library
# and qmpctl are built by default: the tests and examples are qmp's own. The consuming
# project calls qmp_add_service() and links qmp::qmp.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  set(_qmp_top_level ON)
else()
  set(_qmp_top_level OFF)
endif()
option(QMP_BUILD_TESTS "Build unit and end-to-end tests" ${_qmp_top_level})
option(QMP_BUILD_TOOLS "Build qmpctl" ON)
option(QMP_BUILD_BENCH "Build benchmarks (W4)" OFF)
option(QMP_BUILD_ADAPTER "Build the uProtocol UTransport adapter (W4, stretch)" OFF)
option(QMP_BUILD_EXAMPLES "Build the joint example (host: fake transport only)"
       ${_qmp_top_level})
option(QMP_INSTALL "Generate install rules (library, headers, qmpctl, CMake package)"
       ${_qmp_top_level})
set(QMP_SANITIZER "none" CACHE STRING "none|asan|ubsan|tsan")
set_property(CACHE QMP_SANITIZER PROPERTY STRINGS none asan ubsan tsan)

if(CMAKE_SYSTEM_NAME STREQUAL "QNX")
  set(QMP_ON_QNX ON)
else()
  set(QMP_ON_QNX OFF)
endif()
# ADR-004: UDS is a bench and host-test transport with NO priority inheritance. It is
# built on QNX too (io-sock) so W4 can compare both transports on the same board; native
# message passing stays the default there.
option(QMP_TRANSPORT_UDS "Build the UDS bench-only transport (no priority inheritance)" ON)

option(QMP_BUILD_FUZZ "Build the libFuzzer targets in fuzz/ (host, Clang only)" OFF)
if(QMP_BUILD_FUZZ)
  if(NOT CMAKE_C_COMPILER_ID MATCHES "Clang" OR NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "QMP_BUILD_FUZZ needs Clang (libFuzzer): use the host-fuzz preset")
  endif()
  # Coverage instrumentation for everything the targets link, plus ASan and UBSan as the
  # judges. The targets themselves add -fsanitize=fuzzer for the driver.
  add_compile_options(-fsanitize=fuzzer-no-link,address,undefined
                      -fno-sanitize-recover=undefined -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=address,undefined)
endif()

include(QmpWarnings)
include(QmpCodegen)

# Build identifier (git hash + dirty flag) and build version (release version plus the
# distance from its tag) regenerated on every build; the script only rewrites the header
# when either changes, so dependents rebuild exactly then.
set(QMP_BUILD_ID_DIR "${CMAKE_BINARY_DIR}/gen/buildid")
set(QMP_BUILD_ID_HEADER "${QMP_BUILD_ID_DIR}/qmp_build_id.h")
add_custom_target(qmp_build_id
  COMMAND ${CMAKE_COMMAND} -DOUT=${QMP_BUILD_ID_HEADER} -DSRC=${CMAKE_CURRENT_SOURCE_DIR}
          -DVERSION=${PROJECT_VERSION}
          -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/QmpBuildId.cmake
  BYPRODUCTS ${QMP_BUILD_ID_HEADER}
  COMMENT "Refreshing qmp_build_id.h")

if(NOT QMP_SANITIZER STREQUAL "none")
  if(QMP_ON_QNX AND QMP_SANITIZER STREQUAL "tsan")
    message(FATAL_ERROR "tsan is not available on QNX; use the host build (ADR-004)")
  endif()
  if(QMP_SANITIZER STREQUAL "asan")
    set(_qmp_san_flags -fsanitize=address -fno-omit-frame-pointer)
  elseif(QMP_SANITIZER STREQUAL "tsan")
    set(_qmp_san_flags -fsanitize=thread)
  elseif(QMP_SANITIZER STREQUAL "ubsan")
    set(_qmp_san_flags -fsanitize=undefined -fno-sanitize-recover=all)
  else()
    message(FATAL_ERROR "QMP_SANITIZER must be none|asan|ubsan|tsan")
  endif()
  add_compile_options(${_qmp_san_flags} -g)
  add_link_options(${_qmp_san_flags})
  if(QMP_ON_QNX AND QMP_SANITIZER STREQUAL "ubsan")
    # qcc/q++ do not add the UBSan runtime themselves, and SDP 8.0 ships it only as a
    # shared library (V-QNX-022): link it by name. The target needs libubsan.so.1 on its
    # library path (copy it from $QNX_TARGET/aarch64le/lib if the image lacks it).
    link_libraries(ubsan)
  endif()
endif()

if(QMP_BUILD_TESTS)
  enable_testing()
  include(FetchContent)
  FetchContent_Declare(googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG v1.15.2
    GIT_SHALLOW TRUE)
  set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
  set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(googletest)
  if(CMAKE_SYSTEM_NAME STREQUAL "QNX")
    target_compile_definitions(gtest PUBLIC _QNX_SOURCE)
  endif()
endif()

add_subdirectory(runtime)

if(QMP_BUILD_TOOLS)
  add_subdirectory(tools/qmpctl)
  if(CMAKE_SYSTEM_NAME STREQUAL "QNX")
    add_subdirectory(tools/probe)
  endif()
endif()

if(QMP_BUILD_EXAMPLES)
  add_subdirectory(examples/joint_demo)
  add_subdirectory(examples/smoke)
endif()

if(QMP_BUILD_BENCH)
  add_subdirectory(bench)
endif()
if(QMP_BUILD_FUZZ)
  if(NOT QMP_BUILD_TOOLS)
    message(FATAL_ERROR "QMP_BUILD_FUZZ needs QMP_BUILD_TOOLS=ON (the qmpctl codec is a fuzz target)")
  endif()
  add_subdirectory(fuzz)
endif()

# ---- install: `cmake --install` then find_package(qmp) in another project ----------------
# share/qmp mirrors the source layout (cmake/, codegen/, idl/, third_party/up-spec/), so
# qmp_add_service() finds the generator and the protos the same way in both cases.
if(QMP_INSTALL)
  include(GNUInstallDirs)
  include(CMakePackageConfigHelpers)
  set(_qmp_share "${CMAKE_INSTALL_DATADIR}/qmp")
  set(_qmp_cmake_dir "${CMAKE_INSTALL_LIBDIR}/cmake/qmp")
  install(TARGETS qmp EXPORT qmpTargets ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}")
  install(DIRECTORY include/qmp DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
  install(EXPORT qmpTargets NAMESPACE qmp:: DESTINATION "${_qmp_cmake_dir}")
  if(QMP_BUILD_TOOLS)
    install(TARGETS qmpctl RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
  endif()
  install(FILES cmake/QmpCodegen.cmake cmake/QmpWarnings.cmake cmake/qnx-common.cmake
                cmake/qnx-aarch64le.cmake cmake/qnx-x86_64.cmake
          DESTINATION "${_qmp_share}/cmake")
  install(DIRECTORY codegen/protoc_gen_qmp DESTINATION "${_qmp_share}/codegen"
          PATTERN "__pycache__" EXCLUDE PATTERN "*.pyc" EXCLUDE)
  install(DIRECTORY idl/qmp DESTINATION "${_qmp_share}/idl")
  install(DIRECTORY third_party/up-spec DESTINATION "${_qmp_share}/third_party")
  install(FILES LICENSE NOTICE DESTINATION "${_qmp_share}")
  configure_package_config_file(cmake/qmpConfig.cmake.in
    "${CMAKE_CURRENT_BINARY_DIR}/qmpConfig.cmake"
    INSTALL_DESTINATION "${_qmp_cmake_dir}" PATH_VARS _qmp_share)
  write_basic_package_version_file("${CMAKE_CURRENT_BINARY_DIR}/qmpConfigVersion.cmake"
    VERSION ${PROJECT_VERSION} COMPATIBILITY SameMinorVersion)
  install(FILES "${CMAKE_CURRENT_BINARY_DIR}/qmpConfig.cmake"
                "${CMAKE_CURRENT_BINARY_DIR}/qmpConfigVersion.cmake"
          DESTINATION "${_qmp_cmake_dir}")
endif()
