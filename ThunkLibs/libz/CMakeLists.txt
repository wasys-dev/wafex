# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.14)
project(fex_libz_thunk LANGUAGES C CXX)

set(FEX_LIBZ_THUNK_SIDE "" CACHE STRING "Build side: host or guest")
set_property(CACHE FEX_LIBZ_THUNK_SIDE PROPERTY STRINGS host guest)

foreach(_required IN ITEMS FEX_SOURCE_ROOT FEX_WASM_JIT_SOURCE_ROOT FEX_X86_DEV_ROOTFS FEX_HOST_THUNKGEN FEX_ZLIB_SOURCE_ROOT)
  if (NOT DEFINED ${_required} OR "${${_required}}" STREQUAL "")
    message(FATAL_ERROR "Set ${_required} when configuring the libz thunk")
  endif()
endforeach()

foreach(_required_path IN ITEMS
    "${FEX_SOURCE_ROOT}/ThunkLibs/include/common/Host.h"
    "${FEX_SOURCE_ROOT}/ThunkLibs/include/common/Guest.h"
    "${FEX_WASM_JIT_SOURCE_ROOT}/scripts/prepare-thunk-provider.py"
    "${CMAKE_CURRENT_SOURCE_DIR}/ChecksumCombine.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/libz_interface.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/DeflateStream.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/CopyStream.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/InflateBackPackets.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/InflateBackStream.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/GzipStream.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/GzipStream.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/StreamRegistry.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/InflateStreamGuestTest.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/InflateStreamDictionaryGuestTest.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/DeflateParamsGuestTest.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/DeflateBoundGuestTest.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/DeflatePendingGuestTest.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/StreamCopyGuestTest.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/GzipStreamGuestTest.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/GzipCharGuestTest.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/GzipSeekGuestTest.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/GzipControlGuestTest.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/GzipErrorGuestTest.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/GzipErrnoGuestTest.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/GzipFlushGuestTest.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/GzipPutsGuestTest.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/GzipUngetGuestTest.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/GzipPrintfGuestTest.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/GzipConfigGuestTest.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/GzipGetsGuestTest.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/GzipCloseModeGuestTest.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/GzipRuntimeGuestTest.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/libz_guest.map"
    "${FEX_ZLIB_SOURCE_ROOT}/CMakeLists.txt"
    "${FEX_ZLIB_SOURCE_ROOT}/zlib.h")
  if (NOT EXISTS "${_required_path}")
    message(FATAL_ERROR "Required libz thunk input is missing: ${_required_path}")
  endif()
endforeach()

file(READ "${FEX_ZLIB_SOURCE_ROOT}/zlib.h" _zlib_header)
if (NOT _zlib_header MATCHES "#define ZLIB_VERSION \"1\\.3\\.1\"")
  message(FATAL_ERROR "The libz thunk requires the pinned zlib 1.3.1 source tree")
endif()

set(_generated_dir "${CMAKE_CURRENT_BINARY_DIR}/gen")
file(MAKE_DIRECTORY "${_generated_dir}")

# zlib's CMake project generates its target-specific zconf.h. The same header
# is added to thunkgen's include path so both generated ABIs see the same UAPI.
set(ZLIB_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SKIP_INSTALL_ALL ON CACHE BOOL "" FORCE)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
add_subdirectory("${FEX_ZLIB_SOURCE_ROOT}" "${CMAKE_CURRENT_BINARY_DIR}/zlib" EXCLUDE_FROM_ALL)

set(_zlib_include_args
  "-isystem${FEX_ZLIB_SOURCE_ROOT}"
  "-isystem${CMAKE_CURRENT_BINARY_DIR}/zlib")

if (FEX_LIBZ_THUNK_SIDE STREQUAL "host")
  foreach(_required IN ITEMS
      FEX_WASM64_SDK_ROOT FEX_WASM_MAX_MEMORY_PAGES FEX_GENERATED_CONFIG_INCLUDE
      FEX_THUNKGEN_HOST_ARGS_FILE FEX_WASM_HOST_THUNK_STUB)
    if (NOT DEFINED ${_required} OR "${${_required}}" STREQUAL "")
      message(FATAL_ERROR "Set ${_required} for the wasm64 libz host thunk")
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

  set(_generated_interface "${_generated_dir}/thunkgen_host_libz.inl")
  add_custom_command(
    OUTPUT "${_generated_interface}"
    COMMAND "${FEX_HOST_THUNKGEN}"
      "${CMAKE_CURRENT_SOURCE_DIR}/libz_interface.cpp" libz -host "${_generated_interface}"
      "${FEX_X86_DEV_ROOTFS}" --wasm-errno-abi-v1
      "--host-clang-args-file=${FEX_THUNKGEN_HOST_ARGS_FILE}" -- -std=c++20
      -DARCHITECTURE_wasm64=1 "-isystem${FEX_SOURCE_ROOT}/ThunkLibs/include"
      ${_zlib_include_args}
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/libz_interface.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/ChecksumCombine.h"
            "${FEX_THUNKGEN_HOST_ARGS_FILE}"
    VERBATIM)

  add_library(z-host-64 SHARED libz_Host.cpp GuestAllocator.cpp "${_generated_interface}")
  set_target_properties(z-host-64 PROPERTIES
    OUTPUT_NAME z-host
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/HostLibs_64")
  target_compile_features(z-host-64 PRIVATE cxx_std_20)
  target_compile_definitions(z-host-64 PRIVATE ARCHITECTURE_wasm64=1)
  target_compile_options(z-host-64 PRIVATE -fwrapv -fno-builtin)
  target_include_directories(z-host-64 PRIVATE
    "${_generated_dir}"
    "${FEX_SOURCE_ROOT}/ThunkLibs/include"
    "${FEX_WASM_JIT_SOURCE_ROOT}/Source"
    "${FEX_SOURCE_ROOT}/FEXCore/include"
    "${FEX_GENERATED_CONFIG_INCLUDE}"
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  set_target_properties(zlibstatic PROPERTIES C_VISIBILITY_PRESET hidden)
  target_link_libraries(z-host-64 PRIVATE zlibstatic dl)
  target_link_options(z-host-64 PRIVATE
    "${FEX_WASM_HOST_THUNK_STUB}"
    "LINKER:--unresolved-symbols=report-all")

  # Compile the engine separately as a focused SDK check. The host DSO also
  # includes it locally with its internal entry points kept non-exported.
  foreach(_stream_engine IN ITEMS Inflate Deflate Copy Gzip)
    string(TOLOWER "${_stream_engine}" _stream_engine_lower)
    add_library(z-${_stream_engine_lower}-stream-engine-obj OBJECT "${_stream_engine}Stream.cpp")
    set_target_properties(z-${_stream_engine_lower}-stream-engine-obj PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_compile_features(z-${_stream_engine_lower}-stream-engine-obj PRIVATE cxx_std_20)
    target_compile_definitions(z-${_stream_engine_lower}-stream-engine-obj PRIVATE ARCHITECTURE_wasm64=1)
    target_compile_options(z-${_stream_engine_lower}-stream-engine-obj PRIVATE -fwrapv -fno-builtin)
    target_include_directories(z-${_stream_engine_lower}-stream-engine-obj PRIVATE
      "${FEX_SOURCE_ROOT}/ThunkLibs/include"
      "${FEX_WASM_JIT_SOURCE_ROOT}/Source"
      "${FEX_SOURCE_ROOT}/FEXCore/include"
      "${FEX_GENERATED_CONFIG_INCLUDE}"
      "${FEX_ZLIB_SOURCE_ROOT}"
      "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  endforeach()
elseif (FEX_LIBZ_THUNK_SIDE STREQUAL "guest")
  if (NOT CMAKE_SYSROOT OR NOT IS_DIRECTORY "${CMAKE_SYSROOT}")
    message(FATAL_ERROR "Guest libz thunk requires CMAKE_SYSROOT to match FEX_X86_DEV_ROOTFS")
  endif()
  get_filename_component(_guest_compiler_sysroot "${CMAKE_SYSROOT}" REALPATH)
  get_filename_component(_guest_generator_sysroot "${FEX_X86_DEV_ROOTFS}" REALPATH)
  if (NOT _guest_compiler_sysroot STREQUAL _guest_generator_sysroot)
    message(FATAL_ERROR "Guest compiler sysroot and thunkgen sysroot must name the same guest rootfs")
  endif()

  set(_generated_interface "${_generated_dir}/thunkgen_guest_libz.inl")
  add_custom_command(
    OUTPUT "${_generated_interface}"
    COMMAND "${FEX_HOST_THUNKGEN}"
      "${CMAKE_CURRENT_SOURCE_DIR}/libz_interface.cpp" libz -guest "${_generated_interface}"
      "${FEX_X86_DEV_ROOTFS}" --wasm-errno-abi-v1 --
      -std=c++20 --target=x86_64-linux-gnu --sysroot "${FEX_X86_DEV_ROOTFS}"
      "-isystem${FEX_SOURCE_ROOT}/ThunkLibs/include" ${_zlib_include_args}
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/libz_interface.cpp"
            "${CMAKE_CURRENT_SOURCE_DIR}/ChecksumCombine.h"
    VERBATIM)

  add_library(z-guest SHARED libz_Guest.cpp "${_generated_interface}")
  set_target_properties(z-guest PROPERTIES OUTPUT_NAME z-guest NO_SONAME ON)
  target_compile_features(z-guest PRIVATE cxx_std_20)
  target_compile_definitions(z-guest PRIVATE GUEST_THUNK_LIBRARY)
  target_compile_options(z-guest PRIVATE -fwrapv)
  target_include_directories(z-guest PRIVATE
    "${_generated_dir}"
    "${FEX_SOURCE_ROOT}/ThunkLibs/include"
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_options(z-guest PRIVATE
    "LINKER:-soname,libz.so.1"
    "LINKER:--version-script,${CMAKE_CURRENT_SOURCE_DIR}/libz_guest.map")
  set_property(TARGET z-guest APPEND PROPERTY LINK_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/libz_guest.map")

  add_executable(libz-symbol-version-base-consumer SymbolVersionBaseGuestTest.cpp)
  target_compile_features(libz-symbol-version-base-consumer PRIVATE cxx_std_20)
  target_compile_options(libz-symbol-version-base-consumer PRIVATE -fno-builtin)
  target_include_directories(libz-symbol-version-base-consumer PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-symbol-version-base-consumer PRIVATE z-guest)
  set_target_properties(libz-symbol-version-base-consumer PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_library(z-symbol-version-intermediate SHARED SymbolVersionIntermediate.cpp)
  target_compile_features(z-symbol-version-intermediate PRIVATE cxx_std_20)
  target_compile_options(z-symbol-version-intermediate PRIVATE -fno-builtin)
  target_include_directories(z-symbol-version-intermediate PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(z-symbol-version-intermediate PRIVATE z-guest)
  target_link_options(z-symbol-version-intermediate PRIVATE "LINKER:-z,defs")

  add_executable(libz-inflate-stream-consumer InflateStreamGuestTest.cpp)
  target_compile_features(libz-inflate-stream-consumer PRIVATE cxx_std_20)
  target_compile_options(libz-inflate-stream-consumer PRIVATE -fno-builtin)
  target_include_directories(libz-inflate-stream-consumer PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-inflate-stream-consumer PRIVATE z-guest)
  set_target_properties(libz-inflate-stream-consumer PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-dictionary-stream-consumer InflateStreamDictionaryGuestTest.cpp)
  target_compile_features(libz-dictionary-stream-consumer PRIVATE cxx_std_20)
  target_compile_options(libz-dictionary-stream-consumer PRIVATE -fno-builtin)
  target_include_directories(libz-dictionary-stream-consumer PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-dictionary-stream-consumer PRIVATE z-guest)
  set_target_properties(libz-dictionary-stream-consumer PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-deflate-params-consumer DeflateParamsGuestTest.cpp)
  target_compile_features(libz-deflate-params-consumer PRIVATE cxx_std_20)
  target_compile_options(libz-deflate-params-consumer PRIVATE -fno-builtin)
  target_include_directories(libz-deflate-params-consumer PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-deflate-params-consumer PRIVATE z-guest)
  set_target_properties(libz-deflate-params-consumer PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-deflate-params-native-reference DeflateParamsGuestTest.cpp)
  target_compile_features(libz-deflate-params-native-reference PRIVATE cxx_std_20)
  target_compile_options(libz-deflate-params-native-reference PRIVATE -fno-builtin)
  target_include_directories(libz-deflate-params-native-reference PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-deflate-params-native-reference PRIVATE zlibstatic)
  set_target_properties(libz-deflate-params-native-reference PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-deflate-bound-consumer DeflateBoundGuestTest.cpp)
  target_compile_features(libz-deflate-bound-consumer PRIVATE cxx_std_20)
  target_compile_options(libz-deflate-bound-consumer PRIVATE -fno-builtin)
  target_include_directories(libz-deflate-bound-consumer PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-deflate-bound-consumer PRIVATE z-guest)
  set_target_properties(libz-deflate-bound-consumer PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-deflate-bound-native-reference DeflateBoundGuestTest.cpp)
  target_compile_features(libz-deflate-bound-native-reference PRIVATE cxx_std_20)
  target_compile_options(libz-deflate-bound-native-reference PRIVATE -fno-builtin)
  target_include_directories(libz-deflate-bound-native-reference PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-deflate-bound-native-reference PRIVATE zlibstatic)
  set_target_properties(libz-deflate-bound-native-reference PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-deflate-pending-consumer DeflatePendingGuestTest.cpp)
  target_compile_features(libz-deflate-pending-consumer PRIVATE cxx_std_20)
  target_compile_options(libz-deflate-pending-consumer PRIVATE -fno-builtin)
  target_include_directories(libz-deflate-pending-consumer PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-deflate-pending-consumer PRIVATE z-guest)
  set_target_properties(libz-deflate-pending-consumer PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-deflate-pending-native-reference DeflatePendingGuestTest.cpp)
  target_compile_features(libz-deflate-pending-native-reference PRIVATE cxx_std_20)
  target_compile_options(libz-deflate-pending-native-reference PRIVATE -fno-builtin)
  target_include_directories(libz-deflate-pending-native-reference PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-deflate-pending-native-reference PRIVATE zlibstatic)
  set_target_properties(libz-deflate-pending-native-reference PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-copy-stream-consumer StreamCopyGuestTest.cpp)
  target_compile_features(libz-copy-stream-consumer PRIVATE cxx_std_20)
  target_compile_definitions(libz-copy-stream-consumer PRIVATE FEXWASM_LIBZ_COPY_GUEST=1)
  target_compile_options(libz-copy-stream-consumer PRIVATE -fno-builtin)
  target_include_directories(libz-copy-stream-consumer PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-copy-stream-consumer PRIVATE z-guest)
  set_target_properties(libz-copy-stream-consumer PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-copy-stream-native-reference StreamCopyGuestTest.cpp)
  target_compile_features(libz-copy-stream-native-reference PRIVATE cxx_std_20)
  target_compile_options(libz-copy-stream-native-reference PRIVATE -fno-builtin)
  target_include_directories(libz-copy-stream-native-reference PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-copy-stream-native-reference PRIVATE zlibstatic)
  set_target_properties(libz-copy-stream-native-reference PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-gzip-stream-consumer GzipStreamGuestTest.cpp)
  target_compile_features(libz-gzip-stream-consumer PRIVATE cxx_std_20)
  target_compile_definitions(libz-gzip-stream-consumer PRIVATE FEXWASM_GZIP_GUEST_TEST=1)
  target_compile_options(libz-gzip-stream-consumer PRIVATE -fno-builtin)
  target_include_directories(libz-gzip-stream-consumer PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-gzip-stream-consumer PRIVATE z-guest)
  set_target_properties(libz-gzip-stream-consumer PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-gzip-stream-native-reference GzipStreamGuestTest.cpp)
  target_compile_features(libz-gzip-stream-native-reference PRIVATE cxx_std_20)
  target_compile_options(libz-gzip-stream-native-reference PRIVATE -fno-builtin)
  target_include_directories(libz-gzip-stream-native-reference PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-gzip-stream-native-reference PRIVATE zlibstatic)
  set_target_properties(libz-gzip-stream-native-reference PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-gzip-char-consumer GzipCharGuestTest.cpp)
  target_compile_features(libz-gzip-char-consumer PRIVATE cxx_std_20)
  target_compile_definitions(libz-gzip-char-consumer PRIVATE FEXWASM_GZIP_GUEST_TEST=1)
  target_compile_options(libz-gzip-char-consumer PRIVATE -fno-builtin)
  target_include_directories(libz-gzip-char-consumer PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-gzip-char-consumer PRIVATE z-guest)
  set_target_properties(libz-gzip-char-consumer PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-gzip-char-native-reference GzipCharGuestTest.cpp)
  target_compile_features(libz-gzip-char-native-reference PRIVATE cxx_std_20)
  target_compile_options(libz-gzip-char-native-reference PRIVATE -fno-builtin)
  target_include_directories(libz-gzip-char-native-reference PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-gzip-char-native-reference PRIVATE zlibstatic)
  set_target_properties(libz-gzip-char-native-reference PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-gzip-seek-consumer GzipSeekGuestTest.cpp)
  target_compile_features(libz-gzip-seek-consumer PRIVATE cxx_std_20)
  target_compile_definitions(libz-gzip-seek-consumer PRIVATE FEXWASM_GZIP_GUEST_TEST=1)
  target_compile_options(libz-gzip-seek-consumer PRIVATE -fno-builtin)
  target_include_directories(libz-gzip-seek-consumer PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-gzip-seek-consumer PRIVATE z-guest)
  set_target_properties(libz-gzip-seek-consumer PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-gzip-seek-native-reference GzipSeekGuestTest.cpp)
  target_compile_features(libz-gzip-seek-native-reference PRIVATE cxx_std_20)
  target_compile_options(libz-gzip-seek-native-reference PRIVATE -fno-builtin)
  target_include_directories(libz-gzip-seek-native-reference PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-gzip-seek-native-reference PRIVATE zlibstatic)
  set_target_properties(libz-gzip-seek-native-reference PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-gzip-control-consumer GzipControlGuestTest.cpp)
  target_compile_features(libz-gzip-control-consumer PRIVATE cxx_std_20)
  target_compile_definitions(libz-gzip-control-consumer PRIVATE FEXWASM_GZIP_GUEST_TEST=1)
  target_compile_options(libz-gzip-control-consumer PRIVATE -fno-builtin)
  target_include_directories(libz-gzip-control-consumer PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-gzip-control-consumer PRIVATE z-guest)
  set_target_properties(libz-gzip-control-consumer PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-gzip-control-native-reference GzipControlGuestTest.cpp)
  target_compile_features(libz-gzip-control-native-reference PRIVATE cxx_std_20)
  target_compile_options(libz-gzip-control-native-reference PRIVATE -fno-builtin)
  target_include_directories(libz-gzip-control-native-reference PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-gzip-control-native-reference PRIVATE zlibstatic)
  set_target_properties(libz-gzip-control-native-reference PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-gzip-error-consumer GzipErrorGuestTest.cpp)
  target_compile_features(libz-gzip-error-consumer PRIVATE cxx_std_20)
  target_compile_options(libz-gzip-error-consumer PRIVATE -fno-builtin)
  target_include_directories(libz-gzip-error-consumer PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-gzip-error-consumer PRIVATE z-guest)
  set_target_properties(libz-gzip-error-consumer PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-gzip-error-native-reference GzipErrorGuestTest.cpp)
  target_compile_features(libz-gzip-error-native-reference PRIVATE cxx_std_20)
  target_compile_options(libz-gzip-error-native-reference PRIVATE -fno-builtin)
  target_include_directories(libz-gzip-error-native-reference PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-gzip-error-native-reference PRIVATE zlibstatic)
  set_target_properties(libz-gzip-error-native-reference PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-gzip-errno-consumer GzipErrnoGuestTest.cpp)
  target_compile_features(libz-gzip-errno-consumer PRIVATE cxx_std_20)
  target_compile_options(libz-gzip-errno-consumer PRIVATE -fno-builtin)
  target_include_directories(libz-gzip-errno-consumer PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-gzip-errno-consumer PRIVATE z-guest)
  set_target_properties(libz-gzip-errno-consumer PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-gzip-errno-native-reference GzipErrnoGuestTest.cpp)
  target_compile_features(libz-gzip-errno-native-reference PRIVATE cxx_std_20)
  target_compile_options(libz-gzip-errno-native-reference PRIVATE -fno-builtin)
  target_include_directories(libz-gzip-errno-native-reference PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-gzip-errno-native-reference PRIVATE zlibstatic)
  set_target_properties(libz-gzip-errno-native-reference PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-gzip-flush-consumer GzipFlushGuestTest.cpp)
  target_compile_features(libz-gzip-flush-consumer PRIVATE cxx_std_20)
  target_compile_options(libz-gzip-flush-consumer PRIVATE -fno-builtin)
  target_include_directories(libz-gzip-flush-consumer PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-gzip-flush-consumer PRIVATE z-guest)
  set_target_properties(libz-gzip-flush-consumer PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-gzip-flush-native-reference GzipFlushGuestTest.cpp)
  target_compile_features(libz-gzip-flush-native-reference PRIVATE cxx_std_20)
  target_compile_options(libz-gzip-flush-native-reference PRIVATE -fno-builtin)
  target_include_directories(libz-gzip-flush-native-reference PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-gzip-flush-native-reference PRIVATE zlibstatic)
  set_target_properties(libz-gzip-flush-native-reference PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-gzip-puts-consumer GzipPutsGuestTest.cpp)
  target_compile_features(libz-gzip-puts-consumer PRIVATE cxx_std_20)
  target_compile_options(libz-gzip-puts-consumer PRIVATE -fno-builtin)
  target_include_directories(libz-gzip-puts-consumer PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-gzip-puts-consumer PRIVATE z-guest)
  set_target_properties(libz-gzip-puts-consumer PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-gzip-puts-native-reference GzipPutsGuestTest.cpp)
  target_compile_features(libz-gzip-puts-native-reference PRIVATE cxx_std_20)
  target_compile_options(libz-gzip-puts-native-reference PRIVATE -fno-builtin)
  target_include_directories(libz-gzip-puts-native-reference PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-gzip-puts-native-reference PRIVATE zlibstatic)
  set_target_properties(libz-gzip-puts-native-reference PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-gzip-ungetc-consumer GzipUngetGuestTest.cpp)
  target_compile_features(libz-gzip-ungetc-consumer PRIVATE cxx_std_20)
  target_compile_options(libz-gzip-ungetc-consumer PRIVATE -fno-builtin)
  target_include_directories(libz-gzip-ungetc-consumer PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-gzip-ungetc-consumer PRIVATE z-guest)
  set_target_properties(libz-gzip-ungetc-consumer PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-gzip-ungetc-native-reference GzipUngetGuestTest.cpp)
  target_compile_features(libz-gzip-ungetc-native-reference PRIVATE cxx_std_20)
  target_compile_options(libz-gzip-ungetc-native-reference PRIVATE -fno-builtin)
  target_include_directories(libz-gzip-ungetc-native-reference PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-gzip-ungetc-native-reference PRIVATE zlibstatic)
  set_target_properties(libz-gzip-ungetc-native-reference PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-gzip-printf-consumer GzipPrintfGuestTest.cpp)
  target_compile_features(libz-gzip-printf-consumer PRIVATE cxx_std_20)
  target_compile_definitions(libz-gzip-printf-consumer PRIVATE FEXWASM_GZIP_GUEST_TEST=1)
  target_compile_options(libz-gzip-printf-consumer PRIVATE -fno-builtin)
  target_include_directories(libz-gzip-printf-consumer PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-gzip-printf-consumer PRIVATE z-guest)
  set_target_properties(libz-gzip-printf-consumer PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-gzip-printf-native-reference GzipPrintfGuestTest.cpp)
  target_compile_features(libz-gzip-printf-native-reference PRIVATE cxx_std_20)
  target_compile_options(libz-gzip-printf-native-reference PRIVATE -fno-builtin)
  target_include_directories(libz-gzip-printf-native-reference PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-gzip-printf-native-reference PRIVATE zlibstatic)
  set_target_properties(libz-gzip-printf-native-reference PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-gzip-config-consumer GzipConfigGuestTest.cpp)
  target_compile_features(libz-gzip-config-consumer PRIVATE cxx_std_20)
  target_compile_definitions(libz-gzip-config-consumer PRIVATE FEXWASM_GZIP_GUEST_TEST=1)
  target_compile_options(libz-gzip-config-consumer PRIVATE -fno-builtin)
  target_include_directories(libz-gzip-config-consumer PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-gzip-config-consumer PRIVATE z-guest)
  set_target_properties(libz-gzip-config-consumer PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-gzip-config-native-reference GzipConfigGuestTest.cpp)
  target_compile_features(libz-gzip-config-native-reference PRIVATE cxx_std_20)
  target_compile_options(libz-gzip-config-native-reference PRIVATE -fno-builtin)
  target_include_directories(libz-gzip-config-native-reference PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-gzip-config-native-reference PRIVATE zlibstatic)
  set_target_properties(libz-gzip-config-native-reference PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-gzip-gets-consumer GzipGetsGuestTest.cpp)
  target_compile_features(libz-gzip-gets-consumer PRIVATE cxx_std_20)
  target_compile_definitions(libz-gzip-gets-consumer PRIVATE FEXWASM_GZIP_GUEST_TEST=1)
  target_compile_options(libz-gzip-gets-consumer PRIVATE -fno-builtin)
  target_include_directories(libz-gzip-gets-consumer PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-gzip-gets-consumer PRIVATE z-guest)
  set_target_properties(libz-gzip-gets-consumer PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-gzip-gets-native-reference GzipGetsGuestTest.cpp)
  target_compile_features(libz-gzip-gets-native-reference PRIVATE cxx_std_20)
  target_compile_options(libz-gzip-gets-native-reference PRIVATE -fno-builtin)
  target_include_directories(libz-gzip-gets-native-reference PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-gzip-gets-native-reference PRIVATE zlibstatic)
  set_target_properties(libz-gzip-gets-native-reference PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-gzip-close-mode-consumer GzipCloseModeGuestTest.cpp)
  target_compile_features(libz-gzip-close-mode-consumer PRIVATE cxx_std_20)
  target_compile_definitions(libz-gzip-close-mode-consumer PRIVATE FEXWASM_GZIP_GUEST_TEST=1)
  target_compile_options(libz-gzip-close-mode-consumer PRIVATE -fno-builtin)
  target_include_directories(libz-gzip-close-mode-consumer PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-gzip-close-mode-consumer PRIVATE z-guest)
  set_target_properties(libz-gzip-close-mode-consumer PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-gzip-close-mode-native-reference GzipCloseModeGuestTest.cpp)
  target_compile_features(libz-gzip-close-mode-native-reference PRIVATE cxx_std_20)
  target_compile_options(libz-gzip-close-mode-native-reference PRIVATE -fno-builtin)
  target_include_directories(libz-gzip-close-mode-native-reference PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-gzip-close-mode-native-reference PRIVATE zlibstatic)
  set_target_properties(libz-gzip-close-mode-native-reference PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-gzip-runtime-consumer GzipRuntimeGuestTest.cpp)
  target_compile_features(libz-gzip-runtime-consumer PRIVATE cxx_std_20)
  target_compile_definitions(libz-gzip-runtime-consumer PRIVATE FEXWASM_GZIP_GUEST_TEST=1)
  target_compile_options(libz-gzip-runtime-consumer PRIVATE -fno-builtin)
  target_include_directories(libz-gzip-runtime-consumer PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-gzip-runtime-consumer PRIVATE z-guest)
  set_target_properties(libz-gzip-runtime-consumer PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

  add_executable(libz-gzip-runtime-native-reference GzipRuntimeGuestTest.cpp)
  target_compile_features(libz-gzip-runtime-native-reference PRIVATE cxx_std_20)
  target_compile_options(libz-gzip-runtime-native-reference PRIVATE -fno-builtin)
  target_include_directories(libz-gzip-runtime-native-reference PRIVATE
    "${FEX_ZLIB_SOURCE_ROOT}"
    "${CMAKE_CURRENT_BINARY_DIR}/zlib")
  target_link_libraries(libz-gzip-runtime-native-reference PRIVATE zlibstatic)
  set_target_properties(libz-gzip-runtime-native-reference PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
else()
  message(FATAL_ERROR "FEX_LIBZ_THUNK_SIDE must be host or guest")
endif()
