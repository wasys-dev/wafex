# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.14)
project(fex_libx11_thunk LANGUAGES CXX)

if(NOT FEX_LIBX11_THUNK_SIDE)
  add_library(fex_x11_bridge STATIC
    X11BridgeRuntime.cpp)
  target_compile_features(fex_x11_bridge PUBLIC cxx_std_20)
  target_include_directories(fex_x11_bridge PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/../libwayland-client"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../include")
  return()
endif()

set(_required_vars
  FEX_HOST_THUNKGEN
  FEX_SOURCE_ROOT
  FEX_WASM_JIT_SOURCE_ROOT
  FEX_X86_DEV_ROOTFS)
foreach(_required IN LISTS _required_vars)
  if(NOT ${_required})
    message(FATAL_ERROR "Set ${_required} when configuring the libX11 thunk")
  endif()
endforeach()

set(_common_includes
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${CMAKE_CURRENT_SOURCE_DIR}/../libwayland-client"
  "${CMAKE_CURRENT_SOURCE_DIR}/../../include"
  "${FEX_WASM_JIT_SOURCE_ROOT}/Source"
  "${FEX_SOURCE_ROOT}/ThunkLibs/include")

foreach(_required_path IN ITEMS
    "${FEX_HOST_THUNKGEN}"
    "${CMAKE_CURRENT_SOURCE_DIR}/libX11_interface.cpp")
  if(NOT EXISTS "${_required_path}")
    message(FATAL_ERROR "Required libX11 thunk input is missing: ${_required_path}")
  endif()
endforeach()

set(_generated_dir "${CMAKE_CURRENT_BINARY_DIR}/generated-libX11-${FEX_LIBX11_THUNK_SIDE}")
file(MAKE_DIRECTORY "${_generated_dir}")

if(FEX_LIBX11_THUNK_SIDE STREQUAL "host")
  foreach(_required IN ITEMS
      FEX_THUNKGEN_HOST_ARGS_FILE
      FEX_WASM_HOST_THUNK_STUB
      FEX_GENERATED_CONFIG_INCLUDE
      FEX_WASM64_SDK_ROOT)
    if(NOT ${_required})
      message(FATAL_ERROR "Set ${_required} for the wasm64 libX11 host thunk")
    endif()
  endforeach()

  set(_generated_interface "${_generated_dir}/thunkgen_host_libX11.inl")
  add_custom_command(
    OUTPUT "${_generated_interface}"
    COMMAND "${FEX_HOST_THUNKGEN}"
      "${CMAKE_CURRENT_SOURCE_DIR}/libX11_interface.cpp" libX11 -host "${_generated_interface}"
      "${FEX_X86_DEV_ROOTFS}"
      "--host-clang-args-file=${FEX_THUNKGEN_HOST_ARGS_FILE}" -- -std=c++20
      -DARCHITECTURE_wasm64=1
      "-I${CMAKE_CURRENT_SOURCE_DIR}"
      "-I${CMAKE_CURRENT_SOURCE_DIR}/../libwayland-client"
      "-I${CMAKE_CURRENT_SOURCE_DIR}/../../include"
      "-isystem${FEX_SOURCE_ROOT}/ThunkLibs/include"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/libX11_interface.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/X11BridgeRuntime.h"
      "${FEX_THUNKGEN_HOST_ARGS_FILE}"
    VERBATIM
    COMMENT "Generating wasm64 host thunk interface for libX11")

  add_library(X11-host-64 SHARED
    libX11_Host.cpp
    X11BridgeRuntime.cpp
    ../libwayland-client/WaylandBridgeRuntime.cpp
    "${_generated_interface}")
  target_compile_features(X11-host-64 PRIVATE cxx_std_20)
  target_compile_definitions(X11-host-64 PRIVATE ARCHITECTURE_wasm64=1)
  set_source_files_properties(
    X11BridgeRuntime.cpp
    ../libwayland-client/WaylandBridgeRuntime.cpp
    PROPERTIES COMPILE_OPTIONS "-fno-exceptions;-fno-rtti")
  target_include_directories(X11-host-64 PRIVATE
    ${_common_includes}
    "${_generated_dir}"
    "${FEX_GENERATED_CONFIG_INCLUDE}"
    "${FEX_SOURCE_ROOT}/Source"
    "${FEX_SOURCE_ROOT}/FEXCore/include"
    "${FEX_SOURCE_ROOT}/External/fmt/include")
  set_target_properties(X11-host-64 PROPERTIES
    OUTPUT_NAME X11-host
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/HostLibs_64")
  target_link_options(X11-host-64 PRIVATE
    "${FEX_WASM_HOST_THUNK_STUB}"
    "LINKER:--unresolved-symbols=report-all")
elseif(FEX_LIBX11_THUNK_SIDE STREQUAL "guest")
  set(_generated_interface "${_generated_dir}/thunkgen_guest_libX11.inl")
  add_custom_command(
    OUTPUT "${_generated_interface}"
    COMMAND "${FEX_HOST_THUNKGEN}"
      "${CMAKE_CURRENT_SOURCE_DIR}/libX11_interface.cpp" libX11 -guest "${_generated_interface}"
      "${FEX_X86_DEV_ROOTFS}" --
      -std=c++20 --target=x86_64-linux-gnu --sysroot "${FEX_X86_DEV_ROOTFS}"
      "-I${CMAKE_CURRENT_SOURCE_DIR}"
      "-I${CMAKE_CURRENT_SOURCE_DIR}/../libwayland-client"
      "-I${CMAKE_CURRENT_SOURCE_DIR}/../../include"
      "-isystem${FEX_SOURCE_ROOT}/ThunkLibs/include"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/libX11_interface.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/X11BridgeRuntime.h"
    VERBATIM
    COMMENT "Generating x86-64 guest thunk interface for libX11")

  add_library(X11-guest SHARED
    libX11_Guest.cpp
    "${_generated_interface}")
  target_compile_features(X11-guest PRIVATE cxx_std_20)
  target_compile_definitions(X11-guest PRIVATE GUEST_THUNK_LIBRARY)
  target_compile_options(X11-guest PRIVATE -fno-exceptions -fno-rtti)
  target_include_directories(X11-guest PRIVATE
    ${_common_includes}
    "${_generated_dir}")
  set_target_properties(X11-guest PROPERTIES
    OUTPUT_NAME X11
    NO_SONAME ON)
  target_link_options(X11-guest PRIVATE
    -Wl,--as-needed
    "LINKER:-soname,libX11.so.6"
    "LINKER:--version-script,${CMAKE_CURRENT_SOURCE_DIR}/libX11-guest.map")
  set_property(TARGET X11-guest APPEND PROPERTY LINK_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/libX11-guest.map")
else()
  message(FATAL_ERROR "Unsupported FEX_LIBX11_THUNK_SIDE: ${FEX_LIBX11_THUNK_SIDE}")
endif()
