# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.14)
project(fex_libx11_thunk LANGUAGES CXX)

add_library(fex_x11_bridge STATIC
  X11BridgeRuntime.cpp)
target_compile_features(fex_x11_bridge PUBLIC cxx_std_20)
target_include_directories(fex_x11_bridge PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${CMAKE_CURRENT_SOURCE_DIR}/../libwayland-client"
  "${CMAKE_CURRENT_SOURCE_DIR}/../../include")
