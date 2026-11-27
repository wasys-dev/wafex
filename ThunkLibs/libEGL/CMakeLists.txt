# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.14)
project(fex_libegl_thunk LANGUAGES CXX)

add_library(fex_egl_bridge STATIC
  EGLBridgeRuntime.cpp)
target_compile_features(fex_egl_bridge PUBLIC cxx_std_20)
target_include_directories(fex_egl_bridge PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${CMAKE_CURRENT_SOURCE_DIR}/../libGL"
  "${CMAKE_CURRENT_SOURCE_DIR}/../../include")
