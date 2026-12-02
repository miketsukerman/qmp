# SPDX-License-Identifier: Apache-2.0
# qmp_add_service(NAME <name> PROTO <path/to/svc.proto> [OUT_DIR <dir>] [SOURCES_VAR <var>]
#                 [IMPORT_DIRS <dir>...])
#
# Runs protoc with protoc-gen-qmp. Creates INTERFACE target qmp_gen_<name> exposing the
# generated include dir and sets <var> to the generated .c source. IMPORT_DIRS adds proto
# search roots for a .proto that lives outside idl/. Tool lookup:
#   protoc:          QMP_PROTOC, then `protoc` on PATH, then `python3 -m grpc_tools.protoc`
#   protoc-gen-qmp:  QMP_PROTOC_GEN_QMP, then on PATH, then `python3 -m protoc_gen_qmp`
#                    (dev fallback using <qmp>/codegen on PYTHONPATH)
#
# The function works from any project: one that added qmp with add_subdirectory() (a git
# submodule, FetchContent) and one that found an installed qmp with find_package(qmp). The
# generator, idl/ and the uProtocol protos are located relative to this file, never through
# PROJECT_SOURCE_DIR, which names the calling project. A relative PROTO or IMPORT_DIRS is
# relative to the caller's CMAKE_CURRENT_SOURCE_DIR.

find_package(Python3 COMPONENTS Interpreter QUIET)

set(QMP_PROTOC "" CACHE FILEPATH "protoc executable (empty = auto)")
set(QMP_PROTOC_GEN_QMP "" CACHE FILEPATH "protoc-gen-qmp executable (empty = auto)")

# The qmp source tree, or share/qmp of an installation, which mirrors the same layout
# (cmake/, codegen/, idl/, third_party/up-spec/).
macro(_qmp_locate_root)
  get_filename_component(_qmp_root "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/.." ABSOLUTE)
endmacro()

function(_qmp_resolve_codegen_tools)
  _qmp_locate_root()
  if(QMP_PROTOC)
    set(_protoc_cmd "${QMP_PROTOC}")
  else()
    find_program(_protoc_path protoc)
    if(_protoc_path)
      set(_protoc_cmd "${_protoc_path}")
    elseif(Python3_Interpreter_FOUND)
      set(_protoc_cmd "${Python3_EXECUTABLE}" -m grpc_tools.protoc)
    else()
      message(FATAL_ERROR "protoc not found: install protobuf-compiler or grpcio-tools")
    endif()
  endif()
  if(QMP_PROTOC_GEN_QMP)
    set(_plugin "${QMP_PROTOC_GEN_QMP}")
  else()
    # On PATH (an activated virtualenv), else in the checkout's own virtualenv, so that a
    # new shell that only sourced the QNX environment still finds it.
    find_program(_plugin_path protoc-gen-qmp
                 HINTS "${_qmp_root}/.venv/bin" "${_qmp_root}/venv/bin"
                       "${CMAKE_SOURCE_DIR}/.venv/bin" "${CMAKE_SOURCE_DIR}/venv/bin")
    if(_plugin_path)
      set(_plugin "${_plugin_path}")
    else()
      if(NOT Python3_Interpreter_FOUND)
        message(FATAL_ERROR "protoc-gen-qmp not found and no python3 for the dev fallback")
      endif()
      # The fallback runs the generator from the source tree: fail now, with the remedy,
      # instead of in the middle of the build with "No module named 'google'".
      execute_process(COMMAND "${Python3_EXECUTABLE}" -c "import google.protobuf, jinja2"
                      RESULT_VARIABLE _qmp_py_deps OUTPUT_QUIET ERROR_QUIET)
      if(NOT _qmp_py_deps EQUAL 0)
        message(FATAL_ERROR
          "protoc-gen-qmp is not installed and ${Python3_EXECUTABLE} lacks protobuf/jinja2.\n"
          "Install the generator into a virtualenv in the checkout, then configure again:\n"
          "  python3 -m venv .venv && . .venv/bin/activate && pip install -e codegen")
      endif()
      set(_plugin "${CMAKE_BINARY_DIR}/protoc-gen-qmp")
      file(WRITE "${_plugin}"
        "#!/bin/sh\nexport PYTHONPATH=\"${_qmp_root}/codegen\${PYTHONPATH:+:\$PYTHONPATH}\"\nexec \"${Python3_EXECUTABLE}\" -m protoc_gen_qmp \"\$@\"\n")
      file(CHMOD "${_plugin}" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ
           GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
    endif()
  endif()
  set(QMP_PROTOC_CMD "${_protoc_cmd}" PARENT_SCOPE)
  set(QMP_PLUGIN_PATH "${_plugin}" PARENT_SCOPE)
endfunction()

function(qmp_add_service)
  _qmp_locate_root()
  cmake_parse_arguments(ARG "" "NAME;PROTO;OUT_DIR;SOURCES_VAR" "IMPORT_DIRS" ${ARGN})
  if(NOT ARG_NAME OR NOT ARG_PROTO)
    message(FATAL_ERROR "qmp_add_service: NAME and PROTO are required")
  endif()
  _qmp_resolve_codegen_tools()
  get_filename_component(_proto_abs "${ARG_PROTO}" ABSOLUTE)
  get_filename_component(_proto_stem "${ARG_PROTO}" NAME_WE)
  if(NOT ARG_OUT_DIR)
    set(ARG_OUT_DIR "${CMAKE_BINARY_DIR}/gen/${ARG_NAME}")
  endif()
  file(MAKE_DIRECTORY "${ARG_OUT_DIR}")
  set(_extra_imports "")
  foreach(_dir IN LISTS ARG_IMPORT_DIRS)
    get_filename_component(_dir_abs "${_dir}" ABSOLUTE)
    list(APPEND _extra_imports "-I${_dir_abs}")
  endforeach()
  set(_outputs
    "${ARG_OUT_DIR}/${_proto_stem}.qmp.h"
    "${ARG_OUT_DIR}/${_proto_stem}.qmp.c"
    "${ARG_OUT_DIR}/${_proto_stem}.qmp.hpp"
    "${ARG_OUT_DIR}/${_proto_stem}.reflect.json")
  file(GLOB_RECURSE _plugin_sources CONFIGURE_DEPENDS
    "${_qmp_root}/codegen/protoc_gen_qmp/*.py"
    "${_qmp_root}/codegen/protoc_gen_qmp/templates/*.j2")
  # Protos are addressed relative to the idl/ root so the generated output path is flat.
  add_custom_command(
    OUTPUT ${_outputs}
    COMMAND ${QMP_PROTOC_CMD}
      "--plugin=protoc-gen-qmp=${QMP_PLUGIN_PATH}"
      "--qmp_out=flat:${ARG_OUT_DIR}"
      "-I${_qmp_root}/third_party/up-spec/up-core-api"
      "-I${_qmp_root}/idl"
      ${_extra_imports}
      "${_proto_abs}"
    DEPENDS "${_proto_abs}" "${_qmp_root}/idl/qmp/options.proto" ${_plugin_sources}
    COMMENT "protoc-gen-qmp: ${ARG_PROTO}"
    VERBATIM)
  add_custom_target(qmp_gen_${ARG_NAME}_files DEPENDS ${_outputs})
  add_library(qmp_gen_${ARG_NAME} INTERFACE)
  add_dependencies(qmp_gen_${ARG_NAME} qmp_gen_${ARG_NAME}_files)
  target_include_directories(qmp_gen_${ARG_NAME} INTERFACE "${ARG_OUT_DIR}")
  target_link_libraries(qmp_gen_${ARG_NAME} INTERFACE qmp::qmp)
  if(ARG_SOURCES_VAR)
    set(${ARG_SOURCES_VAR} "${ARG_OUT_DIR}/${_proto_stem}.qmp.c" PARENT_SCOPE)
  endif()
endfunction()
