# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.14)
project(fex_libegl_thunk LANGUAGES CXX)

set(FEX_LIBEGL_THUNK_SIDE "" CACHE STRING "Build side: host or guest")
set_property(CACHE FEX_LIBEGL_THUNK_SIDE PROPERTY STRINGS "" host guest)

if (FEX_LIBEGL_THUNK_SIDE STREQUAL "host")
  set(_generated_dir "${CMAKE_CURRENT_BINARY_DIR}/gen")
  file(MAKE_DIRECTORY "${_generated_dir}")
  set(_generated_interface "${_generated_dir}/thunkgen_host_libEGL.inl")
  add_custom_command(
    OUTPUT "${_generated_interface}"
    COMMAND "${FEX_HOST_THUNKGEN}"
      "${CMAKE_CURRENT_SOURCE_DIR}/libEGL_interface.cpp" libEGL -host "${_generated_interface}"
      "${FEX_X86_DEV_ROOTFS}"
      "--host-clang-args-file=${FEX_THUNKGEN_HOST_ARGS_FILE}" -- -std=c++20
      -DARCHITECTURE_wasm64=1
      "-I${CMAKE_CURRENT_SOURCE_DIR}"
      "-I${CMAKE_CURRENT_SOURCE_DIR}/../libGL"
      "-I${CMAKE_CURRENT_SOURCE_DIR}/../../include"
      "-isystem${FEX_SOURCE_ROOT}/ThunkLibs/include"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/libEGL_interface.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/EGLBridgeRuntime.h" "${FEX_THUNKGEN_HOST_ARGS_FILE}"
    VERBATIM)

  add_library(EGL-host-64 SHARED
    libEGL_Host.cpp
    EGLBridgeRuntime.cpp
    "${CMAKE_CURRENT_SOURCE_DIR}/../libGL/GLBridgeRuntime.cpp"
    "${_generated_interface}")
  set_target_properties(EGL-host-64 PROPERTIES
    OUTPUT_NAME EGL-host
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/HostLibs_64")
  target_compile_features(EGL-host-64 PRIVATE cxx_std_20)
  target_compile_definitions(EGL-host-64 PRIVATE ARCHITECTURE_wasm64=1)
  set_source_files_properties(
    EGLBridgeRuntime.cpp
    "${CMAKE_CURRENT_SOURCE_DIR}/../libGL/GLBridgeRuntime.cpp"
    PROPERTIES COMPILE_OPTIONS "-fno-exceptions;-fno-rtti")
  target_include_directories(EGL-host-64 PRIVATE
    "${_generated_dir}"
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/../libGL"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../include"
    "${FEX_SOURCE_ROOT}/ThunkLibs/include"
    "${FEX_WASM_JIT_SOURCE_ROOT}/Source"
    "${FEX_SOURCE_ROOT}/FEXCore/include"
    "${FEX_GENERATED_CONFIG_INCLUDE}")
  target_link_options(EGL-host-64 PRIVATE
    "${FEX_WASM_HOST_THUNK_STUB}"
    "LINKER:--unresolved-symbols=report-all")
elseif (FEX_LIBEGL_THUNK_SIDE STREQUAL "guest")
  set(_generated_dir "${CMAKE_CURRENT_BINARY_DIR}/gen")
  file(MAKE_DIRECTORY "${_generated_dir}")
  set(_generated_interface "${_generated_dir}/thunkgen_guest_libEGL.inl")
  add_custom_command(
    OUTPUT "${_generated_interface}"
    COMMAND "${FEX_HOST_THUNKGEN}"
      "${CMAKE_CURRENT_SOURCE_DIR}/libEGL_interface.cpp" libEGL -guest "${_generated_interface}"
      "${FEX_X86_DEV_ROOTFS}" --
      -std=c++20 --target=x86_64-linux-gnu --sysroot "${FEX_X86_DEV_ROOTFS}"
      "-I${CMAKE_CURRENT_SOURCE_DIR}"
      "-I${CMAKE_CURRENT_SOURCE_DIR}/../../include"
      "-isystem${FEX_SOURCE_ROOT}/ThunkLibs/include"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/libEGL_interface.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/EGLBridgeRuntime.h"
    VERBATIM)

  add_library(EGL-guest SHARED libEGL_Guest.cpp "${_generated_interface}")
  target_compile_features(EGL-guest PRIVATE cxx_std_20)
  target_compile_definitions(EGL-guest PRIVATE GUEST_THUNK_LIBRARY)
  target_include_directories(EGL-guest PRIVATE
    "${_generated_dir}"
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../include"
    "${FEX_SOURCE_ROOT}/ThunkLibs/include")
  target_link_options(EGL-guest PRIVATE "LINKER:-soname,libEGL.so.1")
  target_link_options(EGL-guest PRIVATE
    "LINKER:--version-script,${CMAKE_CURRENT_SOURCE_DIR}/libEGL-guest.map")
  set_property(TARGET EGL-guest APPEND PROPERTY LINK_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/libEGL-guest.map")
  set_target_properties(EGL-guest PROPERTIES NO_SONAME ON)
else()
  add_library(fex_egl_bridge STATIC
    EGLBridgeRuntime.cpp)
  target_compile_features(fex_egl_bridge PUBLIC cxx_std_20)
  target_include_directories(fex_egl_bridge PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/../libGL"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../include")
endif()
