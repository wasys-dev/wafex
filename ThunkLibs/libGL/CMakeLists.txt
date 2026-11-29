# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.14)
project(fex_libgl_thunk LANGUAGES CXX)

set(FEX_LIBGL_THUNK_SIDE "" CACHE STRING "Build side: host or guest")
set_property(CACHE FEX_LIBGL_THUNK_SIDE PROPERTY STRINGS "" host guest)

if (FEX_LIBGL_THUNK_SIDE STREQUAL "host")
  set(_generated_dir "${CMAKE_CURRENT_BINARY_DIR}/gen")
  file(MAKE_DIRECTORY "${_generated_dir}")
  set(_generated_interface "${_generated_dir}/thunkgen_host_libGL.inl")
  add_custom_command(
    OUTPUT "${_generated_interface}"
    COMMAND "${FEX_HOST_THUNKGEN}"
      "${CMAKE_CURRENT_SOURCE_DIR}/libGL_interface.cpp" libGL -host "${_generated_interface}"
      "${FEX_X86_DEV_ROOTFS}"
      "--host-clang-args-file=${FEX_THUNKGEN_HOST_ARGS_FILE}" -- -std=c++20
      -DARCHITECTURE_wasm64=1
      "-I${CMAKE_CURRENT_SOURCE_DIR}"
      "-I${CMAKE_CURRENT_SOURCE_DIR}/../../include"
      "-isystem${FEX_SOURCE_ROOT}/ThunkLibs/include"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/libGL_interface.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/GLBridgeRuntime.h" "${FEX_THUNKGEN_HOST_ARGS_FILE}"
    VERBATIM)

  add_library(GL-host-64 SHARED libGL_Host.cpp GLBridgeRuntime.cpp "${_generated_interface}")
  set_target_properties(GL-host-64 PROPERTIES
    OUTPUT_NAME GL-host
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/HostLibs_64")
  target_compile_features(GL-host-64 PRIVATE cxx_std_20)
  target_compile_definitions(GL-host-64 PRIVATE ARCHITECTURE_wasm64=1)
  set_source_files_properties(GLBridgeRuntime.cpp PROPERTIES COMPILE_OPTIONS "-fno-exceptions;-fno-rtti")
  target_include_directories(GL-host-64 PRIVATE
    "${_generated_dir}"
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../include"
    "${FEX_SOURCE_ROOT}/ThunkLibs/include"
    "${FEX_WASM_JIT_SOURCE_ROOT}/Source"
    "${FEX_SOURCE_ROOT}/FEXCore/include"
    "${FEX_GENERATED_CONFIG_INCLUDE}")
  target_link_options(GL-host-64 PRIVATE
    "${FEX_WASM_HOST_THUNK_STUB}"
    "LINKER:--unresolved-symbols=report-all")
elseif (FEX_LIBGL_THUNK_SIDE STREQUAL "guest")
  set(_generated_dir "${CMAKE_CURRENT_BINARY_DIR}/gen")
  file(MAKE_DIRECTORY "${_generated_dir}")
  set(_generated_interface "${_generated_dir}/thunkgen_guest_libGL.inl")
  add_custom_command(
    OUTPUT "${_generated_interface}"
    COMMAND "${FEX_HOST_THUNKGEN}"
      "${CMAKE_CURRENT_SOURCE_DIR}/libGL_interface.cpp" libGL -guest "${_generated_interface}"
      "${FEX_X86_DEV_ROOTFS}" --
      -std=c++20 --target=x86_64-linux-gnu --sysroot "${FEX_X86_DEV_ROOTFS}"
      "-I${CMAKE_CURRENT_SOURCE_DIR}"
      "-I${CMAKE_CURRENT_SOURCE_DIR}/../../include"
      "-isystem${FEX_SOURCE_ROOT}/ThunkLibs/include"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/libGL_interface.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/GLBridgeRuntime.h"
    VERBATIM)

  add_library(GL-guest SHARED libGL_Guest.cpp libGL_LegacyStubs_Guest.cpp "${_generated_interface}")
  target_compile_features(GL-guest PRIVATE cxx_std_20)
  target_compile_definitions(GL-guest PRIVATE GUEST_THUNK_LIBRARY)
  target_compile_options(GL-guest PRIVATE -fno-exceptions -fno-rtti)
  target_include_directories(GL-guest PRIVATE
    "${_generated_dir}"
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../include"
    "${FEX_SOURCE_ROOT}/ThunkLibs/include")
  target_link_options(GL-guest PRIVATE "LINKER:-soname,libGL.so.1")
  target_link_options(GL-guest PRIVATE
    "LINKER:--version-script,${CMAKE_CURRENT_SOURCE_DIR}/libGL-guest.map")
  set_property(TARGET GL-guest APPEND PROPERTY LINK_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/libGL-guest.map")
  set_target_properties(GL-guest PROPERTIES NO_SONAME ON)

  add_library(GLESv2-guest SHARED libGL_Guest.cpp "${_generated_interface}")
  target_compile_features(GLESv2-guest PRIVATE cxx_std_20)
  target_compile_definitions(GLESv2-guest PRIVATE GUEST_THUNK_LIBRARY)
  target_include_directories(GLESv2-guest PRIVATE
    "${_generated_dir}"
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../include"
    "${FEX_SOURCE_ROOT}/ThunkLibs/include")
  target_link_options(GLESv2-guest PRIVATE "LINKER:-soname,libGLESv2.so.2")
  target_link_options(GLESv2-guest PRIVATE
    "LINKER:--version-script,${CMAKE_CURRENT_SOURCE_DIR}/libGL-guest.map")
  set_property(TARGET GLESv2-guest APPEND PROPERTY LINK_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/libGL-guest.map")
  set_target_properties(GLESv2-guest PROPERTIES NO_SONAME ON)
else()
  add_library(fex_gl_bridge STATIC
    GLBridgeRuntime.cpp)
  target_compile_features(fex_gl_bridge PUBLIC cxx_std_20)
  target_include_directories(fex_gl_bridge PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../include")
endif()
