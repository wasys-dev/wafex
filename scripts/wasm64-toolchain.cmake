# SPDX-License-Identifier: MIT
# Minimal CMake toolchain for the profile-pinned sdk-dynamic-loader-wasm64.

if(NOT FEX_WASM64_SDK_ROOT)
  message(FATAL_ERROR "Set FEX_WASM64_SDK_ROOT to sdk-dynamic-loader-wasm64")
endif()

set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR wasm64)
set(CMAKE_EXECUTABLE_SUFFIX ".wasm")

set(_sdk_bin "${FEX_WASM64_SDK_ROOT}/bin")
set(_sdk_materials "${FEX_WASM64_SDK_ROOT}/share/linux-wasm-dynamic-sdk/build-materials")
set(_sdk_llvm_bin "${_sdk_materials}/compiler/bin")

set(CMAKE_C_COMPILER "${_sdk_bin}/wasm-linux-dlopen-cc")
set(CMAKE_CXX_COMPILER "${_sdk_bin}/wasm-linux-dlopen-c++")
set(CMAKE_ASM_COMPILER "${_sdk_bin}/wasm-linux-dlopen-cc")
set(CMAKE_AR "${_sdk_llvm_bin}/llvm-ar")
set(CMAKE_RANLIB "${_sdk_llvm_bin}/llvm-ranlib")
set(CMAKE_NM "${_sdk_llvm_bin}/llvm-nm")
set(CMAKE_LINKER "${_sdk_llvm_bin}/wasm-ld")

# Configure and feature probes must not try to execute or link a host binary.
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
foreach(_fex_try_compile_variable IN ITEMS FEX_WASM64_SDK_ROOT FEX_WASM64_MAX_MEMORY_PAGES)
  list(FIND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES "${_fex_try_compile_variable}" _fex_try_compile_index)
  if(_fex_try_compile_index EQUAL -1)
    list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES "${_fex_try_compile_variable}")
  endif()
endforeach()
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
set(CMAKE_SKIP_RPATH TRUE)
