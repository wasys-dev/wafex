# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.14)
project(fex_libasound_thunk LANGUAGES CXX)

if(NOT FEX_LIBASOUND_THUNK_SIDE)
  add_library(fex_asound_bridge STATIC
    AlsaBridgeRuntime.cpp)
  target_compile_features(fex_asound_bridge PUBLIC cxx_std_20)
  target_include_directories(fex_asound_bridge PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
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
    message(FATAL_ERROR "Set ${_required} when configuring the libasound thunk")
  endif()
endforeach()

set(_common_includes
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${CMAKE_CURRENT_SOURCE_DIR}/../../include"
  "${FEX_WASM_JIT_SOURCE_ROOT}/Source"
  "${FEX_SOURCE_ROOT}/ThunkLibs/include")

foreach(_required_path IN ITEMS
    "${FEX_HOST_THUNKGEN}"
    "${CMAKE_CURRENT_SOURCE_DIR}/libasound_interface.cpp")
  if(NOT EXISTS "${_required_path}")
    message(FATAL_ERROR "Required libasound thunk input is missing: ${_required_path}")
  endif()
endforeach()

set(_generated_dir "${CMAKE_CURRENT_BINARY_DIR}/generated-libasound-${FEX_LIBASOUND_THUNK_SIDE}")
file(MAKE_DIRECTORY "${_generated_dir}")

if(FEX_LIBASOUND_THUNK_SIDE STREQUAL "host")
  foreach(_required IN ITEMS
      FEX_THUNKGEN_HOST_ARGS_FILE
      FEX_WASM_HOST_THUNK_STUB
      FEX_GENERATED_CONFIG_INCLUDE
      FEX_WASM64_SDK_ROOT)
    if(NOT ${_required})
      message(FATAL_ERROR "Set ${_required} for the wasm64 libasound host thunk")
    endif()
  endforeach()

  set(_generated_interface "${_generated_dir}/thunkgen_host_libasound.inl")
  add_custom_command(
    OUTPUT "${_generated_interface}"
    COMMAND "${FEX_HOST_THUNKGEN}"
      "${CMAKE_CURRENT_SOURCE_DIR}/libasound_interface.cpp" libasound -host "${_generated_interface}"
      "${FEX_X86_DEV_ROOTFS}"
      "--host-clang-args-file=${FEX_THUNKGEN_HOST_ARGS_FILE}" -- -std=c++20
      -DARCHITECTURE_wasm64=1
      "-I${CMAKE_CURRENT_SOURCE_DIR}"
      "-I${CMAKE_CURRENT_SOURCE_DIR}/../../include"
      "-isystem${FEX_SOURCE_ROOT}/ThunkLibs/include"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/libasound_interface.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/AlsaBridgeRuntime.h"
      "${FEX_THUNKGEN_HOST_ARGS_FILE}"
    VERBATIM
    COMMENT "Generating wasm64 host thunk interface for libasound")

  add_library(asound-host-64 SHARED
    libasound_Host.cpp
    AlsaBridgeRuntime.cpp
    "${_generated_interface}")
  target_compile_features(asound-host-64 PRIVATE cxx_std_20)
  target_compile_definitions(asound-host-64 PRIVATE ARCHITECTURE_wasm64=1)
  set_source_files_properties(
    AlsaBridgeRuntime.cpp
    PROPERTIES COMPILE_OPTIONS "-fno-exceptions;-fno-rtti")
  target_include_directories(asound-host-64 PRIVATE
    ${_common_includes}
    "${_generated_dir}"
    "${FEX_GENERATED_CONFIG_INCLUDE}"
    "${FEX_SOURCE_ROOT}/Source"
    "${FEX_SOURCE_ROOT}/FEXCore/include"
    "${FEX_SOURCE_ROOT}/External/fmt/include")
  set_target_properties(asound-host-64 PROPERTIES
    OUTPUT_NAME asound-host
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/HostLibs_64")
  target_link_options(asound-host-64 PRIVATE
    "${FEX_WASM_HOST_THUNK_STUB}"
    "LINKER:--unresolved-symbols=report-all")
elseif(FEX_LIBASOUND_THUNK_SIDE STREQUAL "guest")
  set(_generated_interface "${_generated_dir}/thunkgen_guest_libasound.inl")
  add_custom_command(
    OUTPUT "${_generated_interface}"
    COMMAND "${FEX_HOST_THUNKGEN}"
      "${CMAKE_CURRENT_SOURCE_DIR}/libasound_interface.cpp" libasound -guest "${_generated_interface}"
      "${FEX_X86_DEV_ROOTFS}" --
      -std=c++20 --target=x86_64-linux-gnu --sysroot "${FEX_X86_DEV_ROOTFS}"
      "-I${CMAKE_CURRENT_SOURCE_DIR}"
      "-I${CMAKE_CURRENT_SOURCE_DIR}/../../include"
      "-isystem${FEX_SOURCE_ROOT}/ThunkLibs/include"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/libasound_interface.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/AlsaBridgeRuntime.h"
    VERBATIM
    COMMENT "Generating x86-64 guest thunk interface for libasound")

  add_library(asound-guest SHARED
    libasound_Guest.cpp
    "${_generated_interface}")
  target_compile_features(asound-guest PRIVATE cxx_std_20)
  target_compile_definitions(asound-guest PRIVATE GUEST_THUNK_LIBRARY)
  target_compile_options(asound-guest PRIVATE -fno-exceptions -fno-rtti)
  target_include_directories(asound-guest PRIVATE
    ${_common_includes}
    "${_generated_dir}")
  target_link_options(asound-guest PRIVATE
    "LINKER:-soname,libasound.so.2"
    "LINKER:--version-script,${CMAKE_CURRENT_SOURCE_DIR}/libasound-guest.map"
    "LINKER:--as-needed")
  set_target_properties(asound-guest PROPERTIES
    OUTPUT_NAME asound
    SOVERSION 2
    VERSION 2.0.0)
else()
  message(FATAL_ERROR "Unsupported FEX_LIBASOUND_THUNK_SIDE: ${FEX_LIBASOUND_THUNK_SIDE}")
endif()
