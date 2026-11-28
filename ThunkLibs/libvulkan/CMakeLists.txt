# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.14)
project(fex_libvulkan_thunk LANGUAGES CXX)

set(FEX_LIBVULKAN_THUNK_SIDE "" CACHE STRING "Build side: host or guest")
set_property(CACHE FEX_LIBVULKAN_THUNK_SIDE PROPERTY STRINGS "" host guest)

if (FEX_LIBVULKAN_THUNK_SIDE STREQUAL "host")
  set(_generated_dir "${CMAKE_CURRENT_BINARY_DIR}/gen")
  file(MAKE_DIRECTORY "${_generated_dir}")
  set(_generated_interface "${_generated_dir}/thunkgen_host_libvulkan.inl")
  add_custom_command(
    OUTPUT "${_generated_interface}"
    COMMAND "${FEX_HOST_THUNKGEN}"
      "${CMAKE_CURRENT_SOURCE_DIR}/libvulkan_interface.cpp" libvulkan -host "${_generated_interface}"
      "${FEX_X86_DEV_ROOTFS}"
      "--host-clang-args-file=${FEX_THUNKGEN_HOST_ARGS_FILE}" -- -std=c++20
      -DARCHITECTURE_wasm64=1
      "-I${CMAKE_CURRENT_SOURCE_DIR}"
      "-I${CMAKE_CURRENT_SOURCE_DIR}/../../include"
      "-isystem${FEX_SOURCE_ROOT}/ThunkLibs/include"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/libvulkan_interface.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/VulkanBridgeABI.h" "${FEX_THUNKGEN_HOST_ARGS_FILE}"
    VERBATIM)

  add_library(vulkan-host-64 SHARED libvulkan_Host.cpp VulkanBridgeRuntime.cpp "${_generated_interface}")
  set_target_properties(vulkan-host-64 PROPERTIES
    OUTPUT_NAME vulkan-host
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/HostLibs_64")
  target_compile_features(vulkan-host-64 PRIVATE cxx_std_20)
  target_compile_definitions(vulkan-host-64 PRIVATE ARCHITECTURE_wasm64=1)
  set_source_files_properties(VulkanBridgeRuntime.cpp PROPERTIES COMPILE_OPTIONS "-fno-exceptions;-fno-rtti")
  target_include_directories(vulkan-host-64 PRIVATE
    "${_generated_dir}"
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../include"
    "${FEX_SOURCE_ROOT}/ThunkLibs/include"
    "${FEX_WASM_JIT_SOURCE_ROOT}/Source"
    "${FEX_SOURCE_ROOT}/FEXCore/include"
    "${FEX_GENERATED_CONFIG_INCLUDE}")
  target_link_options(vulkan-host-64 PRIVATE
    "${FEX_WASM_HOST_THUNK_STUB}"
    "LINKER:--unresolved-symbols=report-all")
elseif (FEX_LIBVULKAN_THUNK_SIDE STREQUAL "guest")
  set(_generated_dir "${CMAKE_CURRENT_BINARY_DIR}/gen")
  file(MAKE_DIRECTORY "${_generated_dir}")
  set(_generated_interface "${_generated_dir}/thunkgen_guest_libvulkan.inl")
  add_custom_command(
    OUTPUT "${_generated_interface}"
    COMMAND "${FEX_HOST_THUNKGEN}"
      "${CMAKE_CURRENT_SOURCE_DIR}/libvulkan_interface.cpp" libvulkan -guest "${_generated_interface}"
      "${FEX_X86_DEV_ROOTFS}" --
      -std=c++20 --target=x86_64-linux-gnu --sysroot "${FEX_X86_DEV_ROOTFS}"
      "-I${CMAKE_CURRENT_SOURCE_DIR}"
      "-I${CMAKE_CURRENT_SOURCE_DIR}/../../include"
      "-isystem${FEX_SOURCE_ROOT}/ThunkLibs/include"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/libvulkan_interface.cpp" "${CMAKE_CURRENT_SOURCE_DIR}/VulkanBridgeABI.h"
    VERBATIM)

  add_library(vulkan-guest SHARED libvulkan_Guest.cpp "${_generated_interface}")
  target_compile_features(vulkan-guest PRIVATE cxx_std_20)
  target_compile_options(vulkan-guest PRIVATE -fno-exceptions -fno-rtti)
  target_compile_definitions(vulkan-guest PRIVATE GUEST_THUNK_LIBRARY)
  target_include_directories(vulkan-guest PRIVATE
    "${_generated_dir}"
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../include"
    "${FEX_SOURCE_ROOT}/ThunkLibs/include")
  target_link_options(vulkan-guest PRIVATE "LINKER:--as-needed" "LINKER:-soname,libvulkan.so.1")
  target_link_options(vulkan-guest PRIVATE
    "LINKER:--version-script,${CMAKE_CURRENT_SOURCE_DIR}/libvulkan-guest.map")
  set_property(TARGET vulkan-guest APPEND PROPERTY LINK_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/libvulkan-guest.map")
  set_target_properties(vulkan-guest PROPERTIES NO_SONAME ON)
else()
  add_library(fex_vulkan_bridge STATIC
    VulkanBridgeRuntime.cpp)
  target_compile_features(fex_vulkan_bridge PUBLIC cxx_std_20)
  target_include_directories(fex_vulkan_bridge PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../include")
endif()
