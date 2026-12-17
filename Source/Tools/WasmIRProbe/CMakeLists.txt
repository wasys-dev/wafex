# SPDX-License-Identifier: MIT
set(_WAFEX_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../..")
if(NOT TARGET WafexIRCompiler)
  message(FATAL_ERROR "WasmIRProbe requires WafexIRCompiler")
endif()
if(NOT TARGET FEXCore)
  message(FATAL_ERROR "WasmIRProbe requires FEXCore")
endif()

find_package(Threads REQUIRED)

add_executable(WasmIRProbe main.cpp)
target_sources(WasmIRProbe PRIVATE
  "${_WAFEX_ROOT}/Source/Tools/LinuxEmulation/CPUFeatures.cpp"
  "${_WAFEX_ROOT}/Source/Tools/LinuxEmulation/ProcessorInfo.cpp"
  "${_WAFEX_ROOT}/Source/Tools/LinuxEmulation/Random.cpp"
  "${_WAFEX_ROOT}/Source/Tools/LinuxEmulation/SoftFloat.cpp"
  "${_WAFEX_ROOT}/Source/Tools/LinuxEmulation/SoftFloatUnary.cpp"
  "${_WAFEX_ROOT}/Source/Tools/LinuxEmulation/SoftFloatInteger.cpp"
  "${_WAFEX_ROOT}/Source/Tools/LinuxEmulation/SSEFloat32.cpp"
  "${_WAFEX_ROOT}/Source/Tools/LinuxEmulation/SSEFloat64.cpp"
  "${_WAFEX_ROOT}/Source/Tools/LinuxEmulation/SSEFMA.cpp"
  "${_WAFEX_ROOT}/Source/Tools/LinuxEmulation/SSEHalf.cpp")

target_include_directories(WasmIRProbe BEFORE PRIVATE
  "${_WAFEX_FEX_DIR}/Source"
  "${_WAFEX_FEX_DIR}/Source/Tools/CommonTools"
  "${_WAFEX_FEX_DIR}/FEXCore/Source"
  "${_WAFEX_FEX_DIR}/FEXCore/include"
  "${CMAKE_BINARY_DIR}/include"
  "${_WAFEX_FEX_DIR}/CodeEmitter"
  "${_WAFEX_ROOT}/Source"
  "${_WAFEX_ROOT}/CodeEmitter/include")

# Share FEXCore's assertion configuration: PassManager's layout depends on it.
# The Wasm lowering's Require guards remain active in release builds.
target_compile_definitions(WasmIRProbe PRIVATE ARCHITECTURE_x86_64=1 JIT_ARM64)

target_link_libraries(WasmIRProbe PRIVATE
  WafexIRCompiler
  FEXCore
  FEXCore_Base
  Common
  JemallocDummy
  CodeEmitter
  Threads::Threads)

set_target_properties(WasmIRProbe PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/Bin")
