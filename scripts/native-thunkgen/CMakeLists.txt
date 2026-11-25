# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.14)
project(FEXBundledLLVMThunkgen LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/Bin")

find_package(LLVM REQUIRED CONFIG PATHS "${LLVM_DIR}" NO_DEFAULT_PATH)
find_package(Clang REQUIRED CONFIG PATHS "${Clang_DIR}" NO_DEFAULT_PATH)
if(TARGET LLVM OR LLVM_LINK_LLVM_DYLIB)
  message(FATAL_ERROR "This parser package requires a separate LLVM library")
endif()
if(NOT TARGET clang-cpp)
  message(FATAL_ERROR "This parser package does not import clang-cpp")
endif()
get_target_property(clang_cpp_imported clang-cpp IMPORTED)
get_target_property(clang_cpp_type clang-cpp TYPE)
if(NOT clang_cpp_imported OR NOT clang_cpp_type STREQUAL "SHARED_LIBRARY")
  message(FATAL_ERROR "This parser package does not import clang-cpp as a shared library")
endif()

set(FMT_INSTALL OFF)
add_subdirectory("${FEX_NATIVE_THUNKGEN_FEX_SOURCE}/External/fmt" fex-fmt)

find_package(OpenSSL REQUIRED COMPONENTS Crypto)
add_subdirectory("${FEX_NATIVE_THUNKGEN_FEX_SOURCE}/ThunkLibs/Generator" generator)
set_property(TARGET thunkgen APPEND PROPERTY BUILD_RPATH "$<TARGET_FILE_DIR:OpenSSL::Crypto>")
target_link_options(thunkgen PRIVATE "LINKER:-rpath-link,${FEX_NATIVE_PARSER_LINK_PATH}")
file(GENERATE OUTPUT "${CMAKE_BINARY_DIR}/native-parser-inputs.txt"
  CONTENT "$<TARGET_FILE:clang-cpp>\n$<TARGET_FILE:OpenSSL::Crypto>\n")
