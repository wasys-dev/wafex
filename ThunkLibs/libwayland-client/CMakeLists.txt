# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.14)
project(fex_libwayland_client_thunk LANGUAGES CXX)

if(NOT FEX_LIBWAYLAND_CLIENT_THUNK_SIDE)
  add_library(fex_wayland_bridge STATIC
    WaylandBridgeRuntime.cpp)
  target_compile_features(fex_wayland_bridge PUBLIC cxx_std_20)
  target_include_directories(fex_wayland_bridge PUBLIC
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
    message(FATAL_ERROR "Set ${_required} when configuring the libwayland-client thunk")
  endif()
endforeach()

set(_common_includes
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${CMAKE_CURRENT_SOURCE_DIR}/../../include"
  "${FEX_WASM_JIT_SOURCE_ROOT}/Source"
  "${FEX_SOURCE_ROOT}/ThunkLibs/include")

foreach(_required_path IN ITEMS
    "${FEX_HOST_THUNKGEN}"
    "${CMAKE_CURRENT_SOURCE_DIR}/libwayland-client_interface.cpp")
  if(NOT EXISTS "${_required_path}")
    message(FATAL_ERROR "Required libwayland-client thunk input is missing: ${_required_path}")
  endif()
endforeach()

set(_generated_dir "${CMAKE_CURRENT_BINARY_DIR}/generated-libwayland-client-${FEX_LIBWAYLAND_CLIENT_THUNK_SIDE}")
file(MAKE_DIRECTORY "${_generated_dir}")

if(FEX_LIBWAYLAND_CLIENT_THUNK_SIDE STREQUAL "host")
  foreach(_required IN ITEMS
      FEX_THUNKGEN_HOST_ARGS_FILE
      FEX_WASM_HOST_THUNK_STUB
      FEX_GENERATED_CONFIG_INCLUDE
      FEX_WASM64_SDK_ROOT)
    if(NOT ${_required})
      message(FATAL_ERROR "Set ${_required} for the wasm64 libwayland-client host thunk")
    endif()
  endforeach()

  set(_generated_interface "${_generated_dir}/thunkgen_host_libwayland-client.inl")
  add_custom_command(
    OUTPUT "${_generated_interface}"
    COMMAND "${FEX_HOST_THUNKGEN}"
      "${CMAKE_CURRENT_SOURCE_DIR}/libwayland-client_interface.cpp" libwayland-client -host "${_generated_interface}"
      "${FEX_X86_DEV_ROOTFS}"
      "--host-clang-args-file=${FEX_THUNKGEN_HOST_ARGS_FILE}" -- -std=c++20
      -DARCHITECTURE_wasm64=1
      "-I${CMAKE_CURRENT_SOURCE_DIR}"
      "-I${CMAKE_CURRENT_SOURCE_DIR}/../../include"
      "-isystem${FEX_SOURCE_ROOT}/ThunkLibs/include"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/libwayland-client_interface.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/WaylandThinABI.h"
      "${CMAKE_CURRENT_SOURCE_DIR}/WaylandBridgeRuntime.h"
      "${FEX_THUNKGEN_HOST_ARGS_FILE}"
    VERBATIM
    COMMENT "Generating wasm64 host thunk interface for libwayland-client")

  add_library(Wayland-client-host-64 SHARED
    libwayland-client_Host.cpp
    WaylandBridgeRuntime.cpp
    "${_generated_interface}")
  target_compile_features(Wayland-client-host-64 PRIVATE cxx_std_20)
  target_compile_definitions(Wayland-client-host-64 PRIVATE ARCHITECTURE_wasm64=1)
  set_source_files_properties(WaylandBridgeRuntime.cpp PROPERTIES COMPILE_OPTIONS "-fno-exceptions;-fno-rtti")
  target_include_directories(Wayland-client-host-64 PRIVATE
    ${_common_includes}
    "${_generated_dir}"
    "${FEX_GENERATED_CONFIG_INCLUDE}"
    "${FEX_SOURCE_ROOT}/Source"
    "${FEX_SOURCE_ROOT}/FEXCore/include"
    "${FEX_SOURCE_ROOT}/External/fmt/include")
  set_target_properties(Wayland-client-host-64 PROPERTIES
    OUTPUT_NAME wayland-client-host
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/HostLibs_64")
  target_link_options(Wayland-client-host-64 PRIVATE
    "${FEX_WASM_HOST_THUNK_STUB}"
    "LINKER:--unresolved-symbols=report-all")
elseif(FEX_LIBWAYLAND_CLIENT_THUNK_SIDE STREQUAL "guest")
  set(_generated_interface "${_generated_dir}/thunkgen_guest_libwayland-client.inl")
  add_custom_command(
    OUTPUT "${_generated_interface}"
    COMMAND "${FEX_HOST_THUNKGEN}"
      "${CMAKE_CURRENT_SOURCE_DIR}/libwayland-client_interface.cpp" libwayland-client -guest "${_generated_interface}"
      "${FEX_X86_DEV_ROOTFS}" --
      -std=c++20 --target=x86_64-linux-gnu --sysroot "${FEX_X86_DEV_ROOTFS}"
      "-I${CMAKE_CURRENT_SOURCE_DIR}"
      "-I${CMAKE_CURRENT_SOURCE_DIR}/../../include"
      "-isystem${FEX_SOURCE_ROOT}/ThunkLibs/include"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/libwayland-client_interface.cpp"
      "${CMAKE_CURRENT_SOURCE_DIR}/WaylandThinABI.h"
      "${CMAKE_CURRENT_SOURCE_DIR}/WaylandBridgeRuntime.h"
    VERBATIM
    COMMENT "Generating x86-64 guest thunk interface for libwayland-client")

  add_library(wayland-client-guest SHARED
    libwayland-client_Guest.cpp
    "${_generated_interface}")
  target_compile_features(wayland-client-guest PRIVATE cxx_std_20)
  target_compile_definitions(wayland-client-guest PRIVATE GUEST_THUNK_LIBRARY)
  target_compile_options(wayland-client-guest PRIVATE -fno-exceptions -fno-rtti)
  target_include_directories(wayland-client-guest PRIVATE
    ${_common_includes}
    "${_generated_dir}")
  set_target_properties(wayland-client-guest PROPERTIES
    OUTPUT_NAME wayland-client
    NO_SONAME ON)
  target_link_options(wayland-client-guest PRIVATE
    -Wl,--as-needed
    "LINKER:-soname,libwayland-client.so.0"
    "LINKER:--version-script,${CMAKE_CURRENT_SOURCE_DIR}/libwayland-client-guest.map")
  set_property(TARGET wayland-client-guest APPEND PROPERTY LINK_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/libwayland-client-guest.map")

  add_library(wayland-egl-guest SHARED
    libwayland-egl_Guest.cpp)
  target_compile_features(wayland-egl-guest PRIVATE cxx_std_20)
  target_compile_options(wayland-egl-guest PRIVATE -fno-exceptions -fno-rtti)
  set_target_properties(wayland-egl-guest PROPERTIES
    OUTPUT_NAME wayland-egl
    NO_SONAME ON)
  target_link_options(wayland-egl-guest PRIVATE
    -Wl,--as-needed
    "LINKER:-soname,libwayland-egl.so.1"
    "LINKER:--version-script,${CMAKE_CURRENT_SOURCE_DIR}/libwayland-egl-guest.map")
  set_property(TARGET wayland-egl-guest APPEND PROPERTY LINK_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/libwayland-egl-guest.map")

  add_library(libdecor-0-guest SHARED
    libdecor-0_Guest.cpp)
  target_compile_features(libdecor-0-guest PRIVATE cxx_std_20)
  target_compile_options(libdecor-0-guest PRIVATE -fno-exceptions -fno-rtti)
  target_link_libraries(libdecor-0-guest PRIVATE wayland-client-guest)
  set_target_properties(libdecor-0-guest PROPERTIES
    OUTPUT_NAME decor-0
    NO_SONAME ON)
  target_link_options(libdecor-0-guest PRIVATE
    -Wl,--as-needed
    "LINKER:-soname,libdecor-0.so.0"
    "LINKER:--version-script,${CMAKE_CURRENT_SOURCE_DIR}/libdecor-0-guest.map")
  set_property(TARGET libdecor-0-guest APPEND PROPERTY LINK_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/libdecor-0-guest.map")
else()
  message(FATAL_ERROR "Unsupported FEX_LIBWAYLAND_CLIENT_THUNK_SIDE: ${FEX_LIBWAYLAND_CLIENT_THUNK_SIDE}")
endif()
