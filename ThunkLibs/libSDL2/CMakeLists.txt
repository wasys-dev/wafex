# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.14)
project(fex_libsdl2_thunk LANGUAGES CXX)

set(FEX_LIBSDL2_THUNK_SIDE "" CACHE STRING "Build side: host or guest")
set_property(CACHE FEX_LIBSDL2_THUNK_SIDE PROPERTY STRINGS host guest)

foreach(_required IN ITEMS FEX_SOURCE_ROOT FEX_WASM_JIT_SOURCE_ROOT FEX_X86_DEV_ROOTFS FEX_HOST_THUNKGEN)
  if (NOT DEFINED ${_required} OR "${${_required}}" STREQUAL "")
    message(FATAL_ERROR "Set ${_required} when configuring the libSDL2 thunk")
  endif()
endforeach()

foreach(_required_path IN ITEMS
    "${FEX_SOURCE_ROOT}/ThunkLibs/include/common/Host.h"
    "${FEX_SOURCE_ROOT}/ThunkLibs/include/common/Guest.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/SDL2ThinABI.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/DisplayBridgeHooks.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/SDL2BridgeRuntime.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/SDL2BridgeRuntime.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/libSDL2_interface.cpp")
  if (NOT EXISTS "${_required_path}")
    message(FATAL_ERROR "Required libSDL2 thunk input is missing: ${_required_path}")
  endif()
endforeach()

set(_generated_dir "${CMAKE_CURRENT_BINARY_DIR}/gen")
file(MAKE_DIRECTORY "${_generated_dir}")

if (FEX_LIBSDL2_THUNK_SIDE STREQUAL "host")
  foreach(_required IN ITEMS
      FEX_WASM64_SDK_ROOT FEX_WASM_MAX_MEMORY_PAGES FEX_GENERATED_CONFIG_INCLUDE
      FEX_THUNKGEN_HOST_ARGS_FILE FEX_WASM_HOST_THUNK_STUB)
    if (NOT DEFINED ${_required} OR "${${_required}}" STREQUAL "")
      message(FATAL_ERROR "Set ${_required} for the wasm64 libSDL2 host thunk")
    endif()
  endforeach()

  set(_generated_interface "${_generated_dir}/thunkgen_host_libSDL2.inl")
  add_custom_command(
    OUTPUT "${_generated_interface}"
    COMMAND "${FEX_HOST_THUNKGEN}"
      "${CMAKE_CURRENT_SOURCE_DIR}/libSDL2_interface.cpp" libSDL2 -host "${_generated_interface}"
      "${FEX_X86_DEV_ROOTFS}"
      "--host-clang-args-file=${FEX_THUNKGEN_HOST_ARGS_FILE}" -- -std=c++20
      -DARCHITECTURE_wasm64=1
      "-I${CMAKE_CURRENT_SOURCE_DIR}"
      "-isystem${FEX_SOURCE_ROOT}/ThunkLibs/include"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/libSDL2_interface.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/SDL2ThinABI.h" "${CMAKE_CURRENT_SOURCE_DIR}/SDL2BridgeRuntime.h" "${FEX_THUNKGEN_HOST_ARGS_FILE}"
    VERBATIM)

  add_library(SDL2-host-64 SHARED libSDL2_Host.cpp SDL2BridgeRuntime.cpp "${_generated_interface}")
  set_target_properties(SDL2-host-64 PROPERTIES
    OUTPUT_NAME SDL2-host
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/HostLibs_64")
  target_compile_features(SDL2-host-64 PRIVATE cxx_std_20)
  target_compile_definitions(SDL2-host-64 PRIVATE ARCHITECTURE_wasm64=1)
  set_source_files_properties(SDL2BridgeRuntime.cpp PROPERTIES COMPILE_OPTIONS "-fno-exceptions;-fno-rtti")
  target_include_directories(SDL2-host-64 PRIVATE
    "${_generated_dir}"
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${FEX_SOURCE_ROOT}/ThunkLibs/include"
    "${FEX_WASM_JIT_SOURCE_ROOT}/Source"
    "${FEX_SOURCE_ROOT}/FEXCore/include"
    "${FEX_GENERATED_CONFIG_INCLUDE}")
  target_link_options(SDL2-host-64 PRIVATE
    "${FEX_WASM_HOST_THUNK_STUB}"
    "LINKER:--unresolved-symbols=report-all")
elseif (FEX_LIBSDL2_THUNK_SIDE STREQUAL "guest")
  set(_generated_interface "${_generated_dir}/thunkgen_guest_libSDL2.inl")
  add_custom_command(
    OUTPUT "${_generated_interface}"
    COMMAND "${FEX_HOST_THUNKGEN}"
      "${CMAKE_CURRENT_SOURCE_DIR}/libSDL2_interface.cpp" libSDL2 -guest "${_generated_interface}"
      "${FEX_X86_DEV_ROOTFS}" --
      -std=c++20 --target=x86_64-linux-gnu --sysroot "${FEX_X86_DEV_ROOTFS}"
      "-I${CMAKE_CURRENT_SOURCE_DIR}"
      "-isystem${FEX_SOURCE_ROOT}/ThunkLibs/include"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/libSDL2_interface.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/SDL2ThinABI.h" "${CMAKE_CURRENT_SOURCE_DIR}/SDL2BridgeRuntime.h"
    VERBATIM)

  add_library(SDL2-guest SHARED libSDL2_Guest.cpp "${_generated_interface}")
  target_compile_features(SDL2-guest PRIVATE cxx_std_20)
  target_compile_definitions(SDL2-guest PRIVATE GUEST_THUNK_LIBRARY)
  target_include_directories(SDL2-guest PRIVATE
    "${_generated_dir}"
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${FEX_SOURCE_ROOT}/ThunkLibs/include")
  target_link_options(SDL2-guest PRIVATE "LINKER:-soname,libSDL2-2.0.so.0")
  target_link_options(SDL2-guest PRIVATE
    "-Wl,--as-needed"
    "LINKER:--version-script,${CMAKE_CURRENT_SOURCE_DIR}/libSDL2-guest.map")
  set_property(TARGET SDL2-guest APPEND PROPERTY LINK_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/libSDL2-guest.map")
  set_target_properties(SDL2-guest PROPERTIES NO_SONAME ON)
else()
  message(FATAL_ERROR "FEX_LIBSDL2_THUNK_SIDE must be host or guest")
endif()
