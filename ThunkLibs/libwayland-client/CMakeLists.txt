# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.14)
project(fex_libwayland_client_thunk LANGUAGES CXX)

add_library(fex_wayland_bridge STATIC
  WaylandBridgeRuntime.cpp)
target_compile_features(fex_wayland_bridge PUBLIC cxx_std_20)
target_include_directories(fex_wayland_bridge PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${CMAKE_CURRENT_SOURCE_DIR}/../../include")
