# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.14)
project(fex_libm_thunk LANGUAGES CXX)

set(FEX_LIBM_THUNK_SIDE "" CACHE STRING "Build side: host or guest")
set_property(CACHE FEX_LIBM_THUNK_SIDE PROPERTY STRINGS host guest)

foreach(_required IN ITEMS FEX_SOURCE_ROOT FEX_WASM_JIT_SOURCE_ROOT FEX_X86_DEV_ROOTFS FEX_HOST_THUNKGEN)
  if (NOT DEFINED ${_required} OR "${${_required}}" STREQUAL "")
    message(FATAL_ERROR "Set ${_required} when configuring the libm thunk")
  endif()
endforeach()

foreach(_required_path IN ITEMS
    "${FEX_SOURCE_ROOT}/ThunkLibs/include/common/Host.h"
    "${FEX_SOURCE_ROOT}/ThunkLibs/include/common/Guest.h"
    "${FEX_WASM_JIT_SOURCE_ROOT}/scripts/prepare-thunk-provider.py"
    "${CMAKE_CURRENT_SOURCE_DIR}/libm_interface.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/licenses/musl-COPYRIGHT")
  if (NOT EXISTS "${_required_path}")
    message(FATAL_ERROR "Required libm thunk input is missing: ${_required_path}")
  endif()
endforeach()

set(_generated_dir "${CMAKE_CURRENT_BINARY_DIR}/gen")
file(MAKE_DIRECTORY "${_generated_dir}")
set(_license_dir "${CMAKE_CURRENT_BINARY_DIR}/licenses")
file(MAKE_DIRECTORY "${_license_dir}")
configure_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/licenses/musl-COPYRIGHT"
  "${_license_dir}/musl-COPYRIGHT"
  COPYONLY)
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/licenses/musl-COPYRIGHT"
  DESTINATION "share/licenses/fex-thunk-libm")

if (FEX_LIBM_THUNK_SIDE STREQUAL "host")
  foreach(_required IN ITEMS
      FEX_WASM64_SDK_ROOT FEX_WASM_MAX_MEMORY_PAGES FEX_GENERATED_CONFIG_INCLUDE
      FEX_THUNKGEN_HOST_ARGS_FILE FEX_WASM_HOST_THUNK_STUB)
    if (NOT DEFINED ${_required} OR "${${_required}}" STREQUAL "")
      message(FATAL_ERROR "Set ${_required} for the wasm64 libm host thunk")
    endif()
  endforeach()
  foreach(_required_path IN ITEMS
      "${FEX_GENERATED_CONFIG_INCLUDE}"
      "${FEX_SOURCE_ROOT}/FEXCore/include"
      "${FEX_WASM_JIT_SOURCE_ROOT}/Source"
      "${FEX_THUNKGEN_HOST_ARGS_FILE}"
      "${FEX_WASM_HOST_THUNK_STUB}")
    if (NOT EXISTS "${_required_path}")
      message(FATAL_ERROR "Required wasm64 host thunk input is missing: ${_required_path}")
    endif()
  endforeach()

  set(_generated_interface "${_generated_dir}/thunkgen_host_libm.inl")
  add_custom_command(
    OUTPUT "${_generated_interface}"
    COMMAND "${FEX_HOST_THUNKGEN}"
      "${CMAKE_CURRENT_SOURCE_DIR}/libm_interface.cpp" libm -host "${_generated_interface}"
      "${FEX_X86_DEV_ROOTFS}" --wasm-errno-abi-v1
      "--host-clang-args-file=${FEX_THUNKGEN_HOST_ARGS_FILE}" -- -std=c++20
      -DARCHITECTURE_wasm64=1 "-isystem${FEX_SOURCE_ROOT}/ThunkLibs/include"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/libm_interface.cpp" "${FEX_THUNKGEN_HOST_ARGS_FILE}"
    VERBATIM)

  add_library(m-host-64 SHARED libm_Host.cpp "${_generated_interface}")
  set_target_properties(m-host-64 PROPERTIES
    OUTPUT_NAME m-host
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/HostLibs_64")
  target_compile_features(m-host-64 PRIVATE cxx_std_20)
  target_compile_definitions(m-host-64 PRIVATE ARCHITECTURE_wasm64=1)
  target_compile_options(m-host-64 PRIVATE -fwrapv -fno-builtin)
  target_include_directories(m-host-64 PRIVATE
    "${_generated_dir}"
    "${FEX_SOURCE_ROOT}/ThunkLibs/include"
    "${FEX_WASM_JIT_SOURCE_ROOT}/Source"
    "${FEX_SOURCE_ROOT}/FEXCore/include"
    "${FEX_GENERATED_CONFIG_INCLUDE}")
  target_link_libraries(m-host-64 PRIVATE dl)
  target_link_options(m-host-64 PRIVATE
    "${FEX_WASM_HOST_THUNK_STUB}"
    "LINKER:--unresolved-symbols=report-all")
elseif (FEX_LIBM_THUNK_SIDE STREQUAL "guest")
  if (NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/libm-guest.map")
    message(FATAL_ERROR "Guest libm thunk requires libm-guest.map for the x86 ELF ABI")
  endif()
  if (NOT CMAKE_SYSROOT OR NOT IS_DIRECTORY "${CMAKE_SYSROOT}")
    message(FATAL_ERROR "Guest libm thunk requires CMAKE_SYSROOT to match FEX_X86_DEV_ROOTFS")
  endif()
  get_filename_component(_guest_compiler_sysroot "${CMAKE_SYSROOT}" REALPATH)
  get_filename_component(_guest_generator_sysroot "${FEX_X86_DEV_ROOTFS}" REALPATH)
  if (NOT _guest_compiler_sysroot STREQUAL _guest_generator_sysroot)
    message(FATAL_ERROR "Guest compiler sysroot and thunkgen sysroot must name the same guest rootfs")
  endif()

  set(_generated_interface "${_generated_dir}/thunkgen_guest_libm.inl")
  add_custom_command(
    OUTPUT "${_generated_interface}"
    COMMAND "${FEX_HOST_THUNKGEN}"
      "${CMAKE_CURRENT_SOURCE_DIR}/libm_interface.cpp" libm -guest "${_generated_interface}"
      "${FEX_X86_DEV_ROOTFS}" --wasm-errno-abi-v1 --
      -std=c++20 --target=x86_64-linux-gnu --sysroot "${FEX_X86_DEV_ROOTFS}"
      "-isystem${FEX_SOURCE_ROOT}/ThunkLibs/include"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/libm_interface.cpp"
    VERBATIM)

  add_library(m-guest SHARED libm_Guest.cpp GuestFenv.cpp "${_generated_interface}")
  target_compile_features(m-guest PRIVATE cxx_std_20)
  target_compile_definitions(m-guest PRIVATE GUEST_THUNK_LIBRARY)
  target_compile_options(m-guest PRIVATE -fwrapv -msse2 -mfpmath=sse)
  target_include_directories(m-guest PRIVATE "${_generated_dir}" "${FEX_SOURCE_ROOT}/ThunkLibs/include")
  target_link_options(m-guest PRIVATE "LINKER:-soname,libm.so.6")
  target_link_options(m-guest PRIVATE
    "LINKER:--version-script,${CMAKE_CURRENT_SOURCE_DIR}/libm-guest.map")
  set_property(TARGET m-guest APPEND PROPERTY LINK_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/libm-guest.map")
  set_target_properties(m-guest PROPERTIES NO_SONAME ON)
else()
  message(FATAL_ERROR "FEX_LIBM_THUNK_SIDE must be host or guest")
endif()
