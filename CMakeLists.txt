# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.16)
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
  project(wafex C CXX ASM)
  set(CMAKE_CXX_STANDARD 20)
  set(CMAKE_CXX_STANDARD_REQUIRED ON)
endif()

set(WAFEX_LOADED TRUE)
set(WASM64_BACKEND_LOADED TRUE)
if(NOT CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
  set(WAFEX_LOADED TRUE PARENT_SCOPE)
  set(WASM64_BACKEND_LOADED TRUE PARENT_SCOPE)
endif()

option(WAFEX_BUILD_FEX "Build embedded External/FEX runtime from top-level wafex" OFF)
option(WAFEX_BUILD_IR_PROBE "Build the native x86-to-Wasm IR probe tool" OFF)
option(FEX_BUILD_WASM_IR_PROBE "Legacy alias for WAFEX_BUILD_IR_PROBE" OFF)
set(_wafex_top_fex OFF)
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR AND (WAFEX_BUILD_FEX OR WAFEX_BUILD_IR_PROBE OR FEX_BUILD_WASM_IR_PROBE OR CMAKE_SYSTEM_PROCESSOR STREQUAL "wasm64"))
  set(_wafex_top_fex ON)
  if(CMAKE_SYSTEM_PROCESSOR STREQUAL "wasm64")
    set(ARCHITECTURE_wasm64 1)
  endif()
endif()

if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR AND NOT _wafex_top_fex)
  set(_wafex_default_standalone ON)
  set(_wafex_default_tests ON)
else()
  set(_wafex_default_standalone OFF)
  set(_wafex_default_tests OFF)
endif()
option(BUILD_TESTS "Build standalone host tests" ${_wafex_default_tests})
option(WAFEX_STANDALONE "Use the prototype FEXCore header subset" ${_wafex_default_standalone})
option(WAFEX_BUILD_LINUX_RUNTIME "Build the SDK-linked wasm64 Linux runtime" OFF)
option(WAFEX_SOFTWARE_MAPPINGS "Enable the experimental owned guest mapping backend" OFF)
option(WAFEX_EXPERIMENTAL_AVX "Expose the private split-AVX experiment to guest feature detection" OFF)
option(WAFEX_CODE_ARENA "Use the per-Worker generated code arena" OFF)
set(WAFEX_CODE_ARENA_IMPORT_MODULE "wasm_code_arena" CACHE STRING
  "Host Wasm import module name used by GeneratedCodeTransport")
set(_wafex_code_arena "${WAFEX_CODE_ARENA}")
option(WAFEX_SHARED_GUEST_VFORK "Enable the private shared guest vfork execution path" OFF)

if(DEFINED FEX_BINARY_DIR AND CMAKE_SYSTEM_PROCESSOR STREQUAL "wasm64")
  file(GENERATE
    OUTPUT "${FEX_BINARY_DIR}/wafex-runtime-artifacts.json"
    CONTENT "{\"schemaVersion\":1,\"coreType\":\"$<TARGET_PROPERTY:FEXCore,TYPE>\",\"coreArtifact\":\"$<TARGET_FILE:FEXCore>\"}\n")
endif()

if(TARGET cephes_128bit AND CMAKE_SYSTEM_PROCESSOR STREQUAL "wasm64")
  # Avoid LLVM Wasm64 -mtail-call clobbering indirect float128_t stack arguments in cephes_128bit wrappers.
  target_compile_options(cephes_128bit PRIVATE -mno-tail-call)
endif()
set(WAFEX_SDK_ROOT "" CACHE PATH "Root of sdk-dynamic-loader-wasm64")
set(WAFEX_MAX_MEMORY_PAGES "" CACHE STRING "Profile maximum shared memory64 pages")
set(WAFEX_BORROWED_FORK_MUSL_SOURCE "" CACHE PATH "Matching musl source tree for the private borrowed-fork TLS targets")
if("${WAFEX_SDK_ROOT}" STREQUAL "" AND DEFINED WASM64_SDK_ROOT AND NOT "${WASM64_SDK_ROOT}" STREQUAL "")
  set(WAFEX_SDK_ROOT "${WASM64_SDK_ROOT}" CACHE PATH "Root of sdk-dynamic-loader-wasm64" FORCE)
endif()
if(NOT "${WAFEX_SDK_ROOT}" STREQUAL "" AND NOT DEFINED WASM64_SDK_ROOT)
  set(WASM64_SDK_ROOT "${WAFEX_SDK_ROOT}" CACHE PATH "Root of sdk-dynamic-loader-wasm64")
endif()
if("${WAFEX_MAX_MEMORY_PAGES}" STREQUAL "" AND DEFINED WASM64_MAX_MEMORY_PAGES AND NOT "${WASM64_MAX_MEMORY_PAGES}" STREQUAL "")
  set(WAFEX_MAX_MEMORY_PAGES "${WASM64_MAX_MEMORY_PAGES}" CACHE STRING "Profile maximum shared memory64 pages" FORCE)
endif()
if(NOT "${WAFEX_MAX_MEMORY_PAGES}" STREQUAL "" AND NOT DEFINED WASM64_MAX_MEMORY_PAGES)
  set(WASM64_MAX_MEMORY_PAGES "${WAFEX_MAX_MEMORY_PAGES}" CACHE STRING "Maximum shared memory64 pages")
endif()
if(DEFINED WASM64_SOFTWARE_MAPPINGS)
  set(WAFEX_SOFTWARE_MAPPINGS "${WASM64_SOFTWARE_MAPPINGS}")
elseif(DEFINED WAFEX_SOFTWARE_MAPPINGS)
  set(WASM64_SOFTWARE_MAPPINGS "${WAFEX_SOFTWARE_MAPPINGS}")
endif()
if(DEFINED WASM64_FEXCORE_INCLUDE_DIRS AND NOT DEFINED WAFEX_FEXCORE_INCLUDE_DIRS)
  set(WAFEX_FEXCORE_INCLUDE_DIRS "${WASM64_FEXCORE_INCLUDE_DIRS}")
endif()
if(DEFINED WASM64_BACKEND_STANDALONE)
  set(WAFEX_STANDALONE "${WASM64_BACKEND_STANDALONE}")
endif()
set(WASM64_BACKEND_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}" CACHE PATH "WebAssembly JIT backend source directory")
set(FEX_INTERPRETER_OUTPUT_NAME "wafex" CACHE STRING "Output binary name for FEXInterpreter")
set(FEX_SERVER_OUTPUT_NAME "wafex-server" CACHE STRING "Output binary name for FEXServer")
set(_WAFEX_FEX_DIR "")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/External/FEX/FEXCore/include/FEXCore/Core/CoreState.h")
  set(_WAFEX_FEX_DIR "${CMAKE_CURRENT_SOURCE_DIR}/External/FEX")
elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../FEX-wasm/FEXCore/include/FEXCore/Core/CoreState.h")
  set(_WAFEX_FEX_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../FEX-wasm")
elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../FEX-wasm/FEXCore/include/FEXCore/Core/CoreState.h")
  set(_WAFEX_FEX_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../FEX-wasm")
endif()

if(NOT DEFINED WAFEX_FEXCORE_INCLUDE_DIRS)
  set(WAFEX_FEXCORE_INCLUDE_DIRS "" CACHE STRING "Real FEXCore include roots for embedded builds")
endif()
if(_wafex_top_fex AND NOT WAFEX_FEXCORE_INCLUDE_DIRS AND _WAFEX_FEX_DIR)
  set(WAFEX_FEXCORE_INCLUDE_DIRS
    "${_WAFEX_FEX_DIR}/FEXCore/Source"
    "${_WAFEX_FEX_DIR}/FEXCore/include"
    "${CMAKE_BINARY_DIR}/include")
endif()

function(wafex_profile_memory_bytes PagesVariable Output)
  set(Pages "${${PagesVariable}}")
  if(NOT Pages MATCHES "^[1-9][0-9]*$")
    message(FATAL_ERROR "${PagesVariable} must be a positive page count from the selected SDK profile")
  endif()
  # math(EXPR) uses signed 64-bit integers. Bound the product before
  # multiplying by the 64 KiB page size.
  if(Pages GREATER 140737488355327)
    message(FATAL_ERROR "${PagesVariable} exceeds the supported maximum of 9223372036854710272 bytes")
  endif()
  math(EXPR Bytes "${Pages} * 65536")
  set(${Output} "${Bytes}" PARENT_SCOPE)
endfunction()

# The private Wasm emitter has a unique include entry because FEX already owns
# the public CodeEmitter/Emitter.h path for its AArch64 emitter.
add_library(WafexCodeEmitter INTERFACE)
target_include_directories(WafexCodeEmitter INTERFACE
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/CodeEmitter/include>
)

# Generated JIT modules resolve these helpers from the final Wasm execution
# module. Keep their exports opt-in so tools that only compile or serve guest
# modules do not inherit execution-backend linker requirements.
add_library(WafexRuntimeExports INTERFACE)
target_compile_definitions(WafexRuntimeExports INTERFACE
  WAFEX_SOFTWARE_MAPPINGS=$<BOOL:${WAFEX_SOFTWARE_MAPPINGS}>)
if(TARGET softfloat_3e)
  # Preserve inexact information before rounding an SSE result to its format.
  target_compile_definitions(softfloat_3e PRIVATE SOFTFLOAT_ROUND_ODD=1)
endif()
if(ARCHITECTURE_wasm64)
  wafex_profile_memory_bytes(WAFEX_MAX_MEMORY_PAGES _wafex_max_memory_bytes)
  target_link_options(WafexRuntimeExports INTERFACE
    "-Wl,--max-memory=${_wafex_max_memory_bytes}"
    "-Wl,--undefined=WafexThunk"
    "-Wl,--export=WafexThunk"
    "-Wl,--undefined=Wasm64ReadThunkArguments"
    "-Wl,--export=Wasm64ReadThunkArguments"
    "-Wl,--undefined=Wasm64WriteThunkResult"
    "-Wl,--export=Wasm64WriteThunkResult"
    "-Wl,--undefined=Wasm64ValidateThunkResultRange"
    "-Wl,--export=Wasm64ValidateThunkResultRange"
    "-Wl,--undefined=Wasm64InvokeGuestCallbackPacket64"
    "-Wl,--export=Wasm64InvokeGuestCallbackPacket64"
    "-Wl,--undefined=WafexCPUID"
    "-Wl,--export=WafexCPUID"
    "-Wl,--undefined=WafexXGetBV"
    "-Wl,--export=WafexXGetBV"
    "-Wl,--undefined=WafexCycleCounter"
    "-Wl,--export=WafexCycleCounter"
    "-Wl,--undefined=WafexProcessorID"
    "-Wl,--export=WafexProcessorID"
    "-Wl,--undefined=WafexLoadSegmentDescriptor"
    "-Wl,--export=WafexLoadSegmentDescriptor"
    "-Wl,--undefined=WafexTelemetrySetValue"
    "-Wl,--export=WafexTelemetrySetValue"
    "-Wl,--undefined=WafexRandom"
    "-Wl,--export=WafexRandom"
    "-Wl,--undefined=WafexInvalidateCode"
    "-Wl,--export=WafexInvalidateCode"
    "-Wl,--undefined=WafexSoftFloatBinary"
    "-Wl,--export=WafexSoftFloatBinary"
    "-Wl,--undefined=WafexSoftFloatConvert"
    "-Wl,--export=WafexSoftFloatConvert"
    "-Wl,--undefined=WafexSoftFloatFromInteger"
    "-Wl,--export=WafexSoftFloatFromInteger"
    "-Wl,--undefined=WafexSoftFloatToInteger"
    "-Wl,--export=WafexSoftFloatToInteger"
    "-Wl,--undefined=WafexSoftFloatUnary"
    "-Wl,--export=WafexSoftFloatUnary"
    "-Wl,--undefined=WafexSoftFloatCompare"
    "-Wl,--export=WafexSoftFloatCompare"
    "-Wl,--undefined=WafexSSEFloat32"
    "-Wl,--export=WafexSSEFloat32"
    "-Wl,--undefined=WafexSSEFloat64"
    "-Wl,--export=WafexSSEFloat64"
    "-Wl,--undefined=WafexSSEFMA32"
    "-Wl,--export=WafexSSEFMA32"
    "-Wl,--undefined=WafexSSEFMA64"
    "-Wl,--export=WafexSSEFMA64"
    "-Wl,--undefined=WafexSSEHalfConvert"
    "-Wl,--export=WafexSSEHalfConvert"
    "-Wl,--undefined=WafexMemoryLoad"
    "-Wl,--export=WafexMemoryLoad"
    "-Wl,--undefined=WafexValidateCodeBytes"
    "-Wl,--export=WafexValidateCodeBytes"
    "-Wl,--undefined=WafexResolveTailTarget"
    "-Wl,--export=WafexResolveTailTarget"
    "-Wl,--undefined=WafexMemoryStore"
    "-Wl,--export=WafexMemoryStore"
    "-Wl,--undefined=WafexMemoryLoadVector"
    "-Wl,--export=WafexMemoryLoadVector"
    "-Wl,--undefined=WafexMemoryStoreVector"
    "-Wl,--export=WafexMemoryStoreVector"
    "-Wl,--undefined=WafexMemoryAtomic"
    "-Wl,--export=WafexMemoryAtomic"
    "-Wl,--undefined=WafexMemoryCAS128"
    "-Wl,--export=WafexMemoryCAS128"
    "-Wl,--undefined=WafexMemoryBulkSet"
    "-Wl,--export=WafexMemoryBulkSet"
    "-Wl,--undefined=WafexMemoryBulkCopy"
    "-Wl,--export=WafexMemoryBulkCopy"
  )
endif()

if(WAFEX_STANDALONE)
  target_include_directories(WafexCodeEmitter INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/unittests/Shims>
  )
  # Keep source compatibility for the private HostApp and emitter unit test.
  # Embedded builds already define FEX's real CodeEmitter target.
  if(NOT TARGET CodeEmitter)
    add_library(CodeEmitter ALIAS WafexCodeEmitter)
  endif()
elseif(WAFEX_FEXCORE_INCLUDE_DIRS)
  # Real FEXCore headers must win over standalone unit-test shims.
  target_include_directories(WafexCodeEmitter BEFORE INTERFACE
    ${WAFEX_FEXCORE_INCLUDE_DIRS}
  )
endif()

add_library(WafexCodeRuntime STATIC
  Source/Interface/Core/CodeManager.cpp
  Source/Interface/Core/Runtime/PersistentBlockCache.cpp
  Source/Interface/Utils/LinuxModuleTransport.cpp
  Source/Interface/Thunk/CallbackTrampoline.cpp
  Source/Interface/Thunk/CallbackRegistry.cpp
)
target_compile_features(WafexCodeRuntime PUBLIC cxx_std_20)
target_include_directories(WafexCodeRuntime
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/Source>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/CodeEmitter/include>
)
target_link_libraries(WafexCodeRuntime PUBLIC WafexCodeEmitter)
if(NOT WAFEX_STANDALONE AND TARGET fmt::fmt)
  target_link_libraries(WafexCodeRuntime PUBLIC fmt::fmt)
endif()
target_link_libraries(WafexCodeRuntime PRIVATE ${CMAKE_DL_LIBS})

if(ARCHITECTURE_wasm64 OR WAFEX_BUILD_LINUX_RUNTIME)
  target_sources(WafexCodeRuntime PRIVATE Source/Interface/Core/Runtime/UserPoll.cpp)
  target_link_options(WafexCodeRuntime INTERFACE
    "-Wl,--undefined=__wasm_user_poll_abi"
    "-Wl,--export=__tls_base"
    "-Wl,--export=__wasm_user_poll_abi"
  )
endif()

if(_wafex_code_arena)
  if(NOT ARCHITECTURE_wasm64)
    message(FATAL_ERROR "WAFEX_CODE_ARENA requires the wasm64 FEX target")
  endif()
  target_sources(WafexCodeRuntime PRIVATE Source/Interface/Utils/GeneratedCodeTransport.cpp)
  set_source_files_properties(Source/Interface/Utils/GeneratedCodeTransport.cpp
    PROPERTIES
      COMPILE_OPTIONS "-fexceptions"
      COMPILE_DEFINITIONS "WAFEX_CODE_ARENA_IMPORT_MODULE=\"${WAFEX_CODE_ARENA_IMPORT_MODULE}\"")
endif()

if(WAFEX_STANDALONE)
  target_include_directories(WafexCodeRuntime BEFORE PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/unittests/Shims>
  )
  target_sources(WafexCodeRuntime PRIVATE Source/Interface/Utils/LogSink.cpp)
elseif(WAFEX_FEXCORE_INCLUDE_DIRS)
  target_include_directories(WafexCodeRuntime BEFORE PUBLIC
    ${WAFEX_FEXCORE_INCLUDE_DIRS}
  )
  target_include_directories(WafexCodeRuntime AFTER PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  )
endif()

# Compile the Wasm lowering sources as part of their consuming FEX or probe
# target. Keeping them in an interface target shares one source list without
# creating a separate library that could hide compile definitions from FEX.
add_library(WafexIRCompiler INTERFACE)
target_sources(WafexIRCompiler INTERFACE
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/IRCompiler.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/ALUOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/AtomicOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/AtomicPairOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/BitOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/BitManipulationOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/FlagOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/ShiftFlagOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/ContextPairOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/MemoryOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/FlatSpanOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/GuestMemoryOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/CacheMemoryOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/UnalignedLoadOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/UnalignedStoreOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/ConditionalFlagOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorConditionalOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorPairwiseLongOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/CodeValidationOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/CodeInvalidationOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/CallbackOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/DispatchBudgetOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/MemoryPairOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/MoveOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorMoveOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorCompareOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorShuffleOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/IndexedVectorConstantOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorMinMaxOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorMultiplyOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorDotOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorReductionOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorShiftOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorUnaryOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorSaturatingOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorScalarShiftOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/ScalarFloatOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/ScalarFloatCompareOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorFloatCompareOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/IntegerFloatOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/ScalarIntegerFloatOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/X87FloatIntegerOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/IntegerFloatConversion.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/FloatIntegerOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorIntegerFloatOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorFloatConvertOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorHalfNarrowOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/FusedFloatOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/DivisionOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/GuestFaultOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/SingleStepOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/SSEExceptionOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/ForeignCallOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorNarrowOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorBitMaskOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorFloatOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorFloatSignOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorFloatReciprocalOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/ScalarFloatReciprocalOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/FloatConditionOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/SoftFloatOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/SoftFloatIntegerOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/SoftFloatUnaryOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/ReducedFloatOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorGatherOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/SoftFloatCompareOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/ChecksumOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/ChecksumCarrylessOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/AESCryptoOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/SHA1Ops.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/SHA256Ops.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/ScalarLogicalShiftOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorUnsignedCompareOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/ContextIndexedOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/ContextClearOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorMemoryElementOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorMemoryTransferOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/NonTemporalMemoryOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorBroadcastOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/AlignedMemoryOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorMaskedMemoryOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorFloatReductionOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorFloatRoundOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/RoundingStateOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/XStateValidationOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorWidenMultiplyOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorAverageOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorMultiplyHighOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorAbsoluteDifferenceOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorPairwiseOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorVariableShiftOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorNarrowShiftOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorRoundedNarrowOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/ScalarFloatMinMaxOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorFloatMinMaxOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorNonTemporalOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorIntegerInsertOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorFromGPROps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/ScalarFloatRoundOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorFloatIntegerOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorWidenOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorSignedWidenShiftOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorSaturatingShiftOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/VectorFloatWidenHighOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/SystemInfoOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/RngOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/ProcessorInfoOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/SegmentDescriptorOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/TelemetryOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/ScalarCompoundOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/SpillOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/StringOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/ScalarLoopOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/BranchOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/IR/Passes/BranchFoldingPass.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/IR/Passes/VectorNormalizationPass.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/IR/Passes/MemoryEffectsNormalizationPass.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/IR/Passes/X87ControlNormalizationPass.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/IR/Passes/Configuration.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/IR/Passes/ContextAccessNormalizationPass.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/IR/Passes/WasmGuestOptPass.cpp"
)
target_compile_features(WafexIRCompiler INTERFACE cxx_std_20)
target_include_directories(WafexIRCompiler INTERFACE
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/Source>
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/CodeEmitter/include>
)
if(WAFEX_FEXCORE_INCLUDE_DIRS)
  target_include_directories(WafexIRCompiler BEFORE INTERFACE
    ${WAFEX_FEXCORE_INCLUDE_DIRS}
  )
endif()
target_link_libraries(WafexIRCompiler INTERFACE WafexCodeEmitter)
if(NOT ARCHITECTURE_wasm64 AND NOT WAFEX_STANDALONE)
  # The native IR probe selects the same guest lowering capabilities as the
  # Wasm runtime. The Wasm consumer gets this source from its Linux runtime.
  target_sources(WafexIRCompiler INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Common/HostFeatures.cpp")
  target_compile_definitions(WafexIRCompiler INTERFACE
    WAFEX_EXPERIMENTAL_AVX=$<BOOL:${WAFEX_EXPERIMENTAL_AVX}>)
endif()

add_library(WafexBackendSources INTERFACE)
function(wafex_configure_runtime_sources Target)
  if(WAFEX_CODE_ARENA)
    # These three translation units share the WasmThreadRuntime layout.
    set_property(SOURCE
      "${CMAKE_CURRENT_SOURCE_DIR}/Interface/Core/Core.cpp"
      "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Interface/Context/ContextRuntime.cpp"
      "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Interface/Core/Dispatcher/Dispatcher.cpp"
      TARGET_DIRECTORY ${Target}
      APPEND PROPERTY COMPILE_DEFINITIONS
        WAFEX_CODE_ARENA=1 WAFEX_CODE_ARENA_SLOTS=32768)
  endif()
  set_source_files_properties(
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Interface/Core/Runtime/GuestAddressSpace.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Tools/LinuxEmulation/GuestProcMaps.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Tools/LinuxEmulation/GuestMappings.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Tools/LinuxEmulation/ELFImage.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Interface/Core/Runtime/GuestBacking.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Interface/Core/Runtime/SharedFileBacking.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Tools/LinuxEmulation/SharedFileCodeInvalidation.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Interface/Core/Runtime/SharedAnonymousBacking.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Tools/LinuxEmulation/FixedELFImage.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Tools/LinuxEmulation/FixedELFLoader.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Tools/LinuxEmulation/SoftwareMapAnonymous.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Tools/LinuxEmulation/GuestStackGrowth.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Tools/LinuxEmulation/SoftwareMapRemap.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Tools/LinuxEmulation/GuestAdvice.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Tools/LinuxEmulation/GuestProcessAdvice.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Tools/LinuxEmulation/SoftwareMapFile.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Tools/LinuxEmulation/GuestExec.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Tools/LinuxEmulation/GuestExecFilename.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Tools/LinuxEmulation/GuestInProcessExec.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Tools/LinuxEmulation/GuestFileAttributes.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Tools/LinuxEmulation/GuestNodeCreation.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Tools/LinuxEmulation/GuestLegacyMount.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Tools/LinuxEmulation/GuestStack.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Interface/Context/ContextRuntime.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Tools/LinuxEmulation/WasmThunks.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/Seccomp/SeccompEmulator.cpp"
    TARGET_DIRECTORY ${Target}
    PROPERTIES COMPILE_OPTIONS "-fexceptions"
  )
  set_property(SOURCE "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Common/HostFeatures.cpp"
    TARGET_DIRECTORY ${Target}
    APPEND PROPERTY COMPILE_DEFINITIONS "WAFEX_EXPERIMENTAL_AVX=$<BOOL:${WAFEX_EXPERIMENTAL_AVX}>")
endfunction()

function(wasm64_configure_runtime_sources Target)
  wafex_configure_runtime_sources(${Target})
endfunction()

function(wasm64_configure_host_thunk_provider PROVIDER_INPUT PROVIDER_DEPENDENCY IMPORT_STUB_TOOL DATA_IMPORTS OUT_STUB OUT_ALLOW OUT_TARGET)
  set(_script "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/scripts/prepare-thunk-provider.py")
  if(NOT EXISTS "${_script}")
    message(FATAL_ERROR "Missing wasm64 host thunk provider script: ${_script}")
  endif()

  set(_provider_material_dir "${CMAKE_CURRENT_BINARY_DIR}/wasm-runtime-provider")
  set(_provider_stub "${_provider_material_dir}/runtime-provider.stub")
  set(_provider_allow_file "${_provider_material_dir}/runtime-provider-data-imports.allow")
  set(_provider_prepare_args
    --import-stub-tool "${IMPORT_STUB_TOOL}"
    --provider "${PROVIDER_INPUT}"
    --stub-output "${_provider_stub}"
    --allow-output "${_provider_allow_file}")
  foreach(_symbol IN LISTS DATA_IMPORTS)
    list(APPEND _provider_prepare_args --data-import "${_symbol}")
  endforeach()

  add_custom_command(
    OUTPUT "${_provider_stub}" "${_provider_allow_file}"
    COMMAND "${Python3_EXECUTABLE}" "${_script}"
      ${_provider_prepare_args}
    DEPENDS
      ${PROVIDER_DEPENDENCY}
      "${_script}"
      "${IMPORT_STUB_TOOL}"
    VERBATIM)
  add_custom_target(wasm64_host_thunk_provider DEPENDS
    "${_provider_stub}" "${_provider_allow_file}")

  set(${OUT_STUB} "${_provider_stub}" PARENT_SCOPE)
  set(${OUT_ALLOW} "${_provider_allow_file}" PARENT_SCOPE)
  set(${OUT_TARGET} "wasm64_host_thunk_provider" PARENT_SCOPE)
endfunction()

add_library(Wasm64CodeEmitter ALIAS WafexCodeEmitter)
add_library(Wasm64CodeRuntime ALIAS WafexCodeRuntime)
if(TARGET WafexIRCompiler)
  add_library(Wasm64IRCompiler ALIAS WafexIRCompiler)
endif()
add_library(Wasm64BackendSources ALIAS WafexBackendSources)
add_library(Wasm64RuntimeExports ALIAS WafexRuntimeExports)
if(ARCHITECTURE_wasm64)
  target_sources(WafexBackendSources INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/OpcodeDispatcher/WasmGather.cpp"
  )
endif()
target_sources(WafexBackendSources INTERFACE
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Context/ContextRuntime.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/JIT.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/Dispatcher/Dispatcher.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/Dispatcher/Wasm64Stack.s"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/Dispatcher/Wasm64ThreadExit.s"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/WasmThunks.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/Helpers/CPUFeatures.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/Helpers/ProcessorInfo.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/Helpers/Random.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/Runtime/RuntimeImports.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/Runtime/GuestMemory.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestLegacyMmap.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/Runtime/GuestAddressSpace.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/Runtime/GuestBacking.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/Runtime/SharedFileBacking.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/Runtime/SharedAnonymousBacking.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/Helpers/InstructionFetch.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/Helpers/CodeValidation.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestAIO.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestNuma.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestSocket.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestSocketCall.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestPath.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestPathOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestWorkingDirectory.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestTime.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestSleep.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestFD.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestEpoll.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/ThunkArguments.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestRandom.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/Helpers/SoftFloat.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/Helpers/SSEFloat32.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/Helpers/SSEFloat64.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/Helpers/SSEFMA.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/Helpers/SSEHalf.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/Helpers/SoftFloatInteger.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/Helpers/SoftFloatUnary.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/Helpers/SoftFloatCompare.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/UserMemory.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/UserMemoryPartial.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/Runtime/GuestExecutionScope.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/ClassicBPF.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/Helpers/CodeInvalidation.cpp"
)
target_link_libraries(WafexBackendSources INTERFACE
  WafexIRCompiler
  WafexCodeRuntime
)
target_compile_definitions(WafexBackendSources INTERFACE
  WAFEX_SOFTWARE_MAPPINGS=$<BOOL:${WAFEX_SOFTWARE_MAPPINGS}>)
if(ARCHITECTURE_wasm64)
  target_compile_definitions(WafexBackendSources INTERFACE
    WAFEX_MAX_MEMORY_PAGES=${WAFEX_MAX_MEMORY_PAGES})
endif()
if(_wafex_code_arena)
  # V128 parameters and results must cross directly between Wasm modules.
  # Export the typed helpers for the private Worker to bind when publishing.
  set(_wafex_arena_helpers
    ResolveTailTarget ValidateCodeBytes MemoryLoad MemoryStore MemoryLoadVector
    MemoryStoreVector MemoryAtomic MemoryCAS128 SSEFloat32 SSEFloat64 SSEHalfConvert
    SSEFMA32 SSEFMA64 Thunk CPUID XGetBV CycleCounter ProcessorID
    LoadSegmentDescriptor TelemetrySetValue Random InvalidateCode SoftFloatBinary
    SoftFloatConvert SoftFloatFromInteger SoftFloatToInteger SoftFloatUnary SoftFloatCompare
  )
  foreach(_helper IN LISTS _wafex_arena_helpers)
    target_link_options(WafexCodeRuntime INTERFACE "-Wl,--export-if-defined=Wafex${_helper}")
  endforeach()
endif()

add_library(WafexLinuxRuntimeSources INTERFACE)
add_library(Wasm64LinuxRuntimeSources ALIAS WafexLinuxRuntimeSources)
add_library(WafexInterpreterSources INTERFACE)
add_library(Wasm64InterpreterSources ALIAS WafexInterpreterSources)
if(ARCHITECTURE_wasm64)
  target_sources(WafexInterpreterSources INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/Wasm64InterpreterSupport.cpp"
  )
endif()
target_compile_definitions(WafexLinuxRuntimeSources INTERFACE
  WAFEX_SOFTWARE_MAPPINGS=$<BOOL:${WAFEX_SOFTWARE_MAPPINGS}>)
if(WAFEX_SHARED_GUEST_VFORK)
  if(NOT ARCHITECTURE_wasm64 OR NOT CMAKE_SYSTEM_PROCESSOR STREQUAL "wasm64")
    message(FATAL_ERROR "WAFEX_SHARED_GUEST_VFORK requires the wasm64 FEX target")
  endif()
  if(NOT WAFEX_SOFTWARE_MAPPINGS)
    message(FATAL_ERROR "WAFEX_SHARED_GUEST_VFORK requires WAFEX_SOFTWARE_MAPPINGS")
  endif()
  if(NOT _wafex_code_arena)
    message(FATAL_ERROR "WAFEX_SHARED_GUEST_VFORK requires WAFEX_CODE_ARENA")
  endif()
  if(NOT WAFEX_BORROWED_FORK_MUSL_SOURCE)
    message(FATAL_ERROR "WAFEX_SHARED_GUEST_VFORK requires WAFEX_BORROWED_FORK_MUSL_SOURCE")
  endif()
  target_link_libraries(WafexLinuxRuntimeSources INTERFACE WafexBorrowedForkTLS)
  target_compile_definitions(WafexLinuxRuntimeSources INTERFACE WAFEX_SHARED_GUEST_VFORK=1)
  target_sources(WafexLinuxRuntimeSources INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/BorrowedExec.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/BorrowedExecSignals.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/BorrowedFaultExit.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/BorrowedSignalAction.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/BorrowedSignalMask.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/BorrowedTaskIdentity.cpp"
  )
endif()
if(ARCHITECTURE_wasm64)
  # The first byte beyond the selected host memory must remain inaccessible
  # after any successful memory.grow.
  target_compile_definitions(WafexLinuxRuntimeSources INTERFACE
    WAFEX_MAX_MEMORY_PAGES=${WAFEX_MAX_MEMORY_PAGES}
    WAFEX_HOST_FAULT_ADDRESS=${_wafex_max_memory_bytes}ULL)
  target_sources(WafexLinuxRuntimeSources INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/Wasm64ELFStack.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/Thunks.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/VDSO_Emulation.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/Seccomp/SeccompEmulator.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/SignalDelegator.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/SignalDelegator/GuestFramesManagement.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/ThreadManager.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/Utils/Threads.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/Syscalls.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/SyscallsSMCTracking.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/Syscalls/FD.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/Syscalls/FS.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/Syscalls/Info.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/Syscalls/Memory.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/Syscalls/NotImplemented.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/Syscalls/Passthrough.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/Syscalls/Signals.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/Syscalls/Thread.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/x32/EPoll.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/x32/FD.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/x32/FS.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/x32/IO.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/x32/Info.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/x32/IoctlEmulation.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/x32/Memory.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/x32/Msg.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/x32/Sched.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/x32/Semaphore.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/x32/Signals.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/x32/Socket.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/x32/Stubs.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/x32/Thread.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/x32/Time.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/x32/Timer.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/x64/EPoll.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/x64/FD.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/x64/Semaphore.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/x64/Signals.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/x64/Thread.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/LinuxSyscalls/x64/Time.cpp")
endif()
target_sources(WafexLinuxRuntimeSources INTERFACE
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Common/HostFeatures.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestIO.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestIOVector.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestProtection.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestAdvice.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestProcessAdvice.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/SignalTLS.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/SignalDelivery.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/SignalQueue.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/SignalFault.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestMappings.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/ELFImage.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestStack.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestVDSO.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/SignalControl.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/SignalHost.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/SignalStack.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/SignalFrame64.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/SignalXStateReturn.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/SignalFrame32.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestReadlink.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestStat.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestStatx.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestOpenAt2.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestProcMaps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestStatFS.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestDirectory.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestAccess.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestSelect.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestPoll.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestPselect.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestFileAttributes.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestFcntl.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestIoctl.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestSocketIoctl.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestSocketTimestampIoctl.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestLSM.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestBlockIoctl.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestFileExtents.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestResidency.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestMappingSync.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/SharedFileCodeInvalidation.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestFileReadSync.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestFileFlags.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestFileClone.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestTimerFD.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestIntervalTimer.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestPosixTimer.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestResource.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestWait.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestSystemInfo.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestLegacyUname.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestLegacyMount.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestUtimens.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestScheduler.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestAffinity.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestSignalWait.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestSignalAction32.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestSignalSend.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestGroups.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestSetgroups.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestCPUQuery.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestIdentity.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestCapabilities.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestSemaphore.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestFileTransfer.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestFilePosition.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestVMSplice.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestRecvMMsg.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestSysVMessage.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestMessageControl.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestQuota.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestSemaphoreControl.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestSharedMemoryControl.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestSharedMemoryMapping.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestFutex.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestThreadTID.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/WasmThreadPool.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestThreadArea.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestLDT.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestSegmentDescriptor.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/Runtime/GuestThreadSegments.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestTelemetry.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestRobustList.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestProcessMemory.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestMessageQueue.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestMessageQueueNotify.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestMessageQueueAttributes.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestFilesystemContext.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestSchedulerAttributes.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestInotify.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestFileHandle.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestKcmp.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestLandlock.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestMemoryLock.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestSyscallUserDispatch.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestMiscSyscalls.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestFanotify.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestMountQuery.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestMountOperations.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestKeys.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestBpf.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestCacheStat.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestPidfdSignal.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestWaitID.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestNetworkIoctl.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestInterfaceList.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestTerminalControl.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestProcessName.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestProcessQuery.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestAuxv.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestXattrAt.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestClockSetting.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestClockAdjustment.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestSyslog.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestMemfd.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestNodeCreation.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestLegacyFileTime.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestEpollWait.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestExec.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestExecFilename.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestInProcessExec.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestForkSyscall.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestFork.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestZygote.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestCloneArguments.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/FixedELFImage.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/AnonymousMapping.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/SoftwareMapAnonymous.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestStackGrowth.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/SoftwareMapLifecycle.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/SoftwareMapRemap.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/PrivateFileMapping.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/AuxiliaryFileMappingScope.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestAuxiliaryReadBacking.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/SharedMemoryAccess.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/SharedFileLeaseClient.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/SharedFileLeaseTransport.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/SoftwareMapFile.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/FixedELFLoader.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestSocketOptions.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestMessage.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestXAttr.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestXAttrWrite.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestPathAt.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestFileAllocation.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestFileMutation.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestAltStack.cpp"
)

if(WAFEX_BORROWED_FORK_MUSL_SOURCE)
  if(NOT CMAKE_SYSTEM_PROCESSOR STREQUAL "wasm64")
    message(FATAL_ERROR "WAFEX_BORROWED_FORK_MUSL_SOURCE requires the wasm64 toolchain")
  endif()

  set(_fex_borrowed_fork_musl_includes)
  foreach(_fex_musl_dir IN ITEMS arch/wasm32 arch/generic src/include src/internal)
    set(_fex_musl_include "${WAFEX_BORROWED_FORK_MUSL_SOURCE}/${_fex_musl_dir}")
    if(NOT IS_DIRECTORY "${_fex_musl_include}")
      message(FATAL_ERROR "WAFEX_BORROWED_FORK_MUSL_SOURCE is missing ${_fex_musl_dir}")
    endif()
    list(APPEND _fex_borrowed_fork_musl_includes "${_fex_musl_include}")
  endforeach()

  add_library(WafexBorrowedForkTLS STATIC EXCLUDE_FROM_ALL Source/Tools/LinuxEmulation/BorrowedForkTLS.c)
  target_compile_features(WafexBorrowedForkTLS PRIVATE c_std_11)
  target_include_directories(WafexBorrowedForkTLS
    PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/Source>
  )
  target_include_directories(WafexBorrowedForkTLS SYSTEM PRIVATE ${_fex_borrowed_fork_musl_includes})

  add_executable(WafexSharedVForkIsolatedTLS EXCLUDE_FROM_ALL test/fixtures/wasm-shared-vfork-isolated-tls.c)
  target_compile_features(WafexSharedVForkIsolatedTLS PRIVATE c_std_11)
  target_link_libraries(WafexSharedVForkIsolatedTLS PRIVATE WafexBorrowedForkTLS)
  set_target_properties(WafexSharedVForkIsolatedTLS PROPERTIES OUTPUT_NAME wasm-shared-vfork-isolated-tls SUFFIX .wasm)
endif()

if(WAFEX_BUILD_LINUX_RUNTIME)
  wafex_profile_memory_bytes(WAFEX_MAX_MEMORY_PAGES _wafex_runtime_max_memory_bytes)
  if(NOT WAFEX_SDK_ROOT)
    message(FATAL_ERROR "WAFEX_SDK_ROOT must point at sdk-dynamic-loader-wasm64")
  endif()

  add_executable(WafexLinuxRuntime
    Source/Tools/RuntimeChain/RuntimeChain.cpp
    Source/Interface/Core/Dispatcher/Wasm64Dispatch.s
  )
  target_compile_features(WafexLinuxRuntime PRIVATE cxx_std_20)
  set_target_properties(WafexLinuxRuntime PROPERTIES
    OUTPUT_NAME wafex_runtime
    SUFFIX .wasm
  )
  target_compile_definitions(WafexLinuxRuntime PRIVATE
    WAFEX_LINUX_RUNTIME_MAIN=1
    WAFEX_MAX_MEMORY_PAGES=${WAFEX_MAX_MEMORY_PAGES}
  )
  target_compile_options(WafexLinuxRuntime PRIVATE -mtail-call -mreference-types)
  target_link_options(WafexLinuxRuntime PRIVATE
    "-Wl,--max-memory=${_wafex_runtime_max_memory_bytes}"
    -Wl,--export=Wasm64Dispatch
    -Wl,--export=RuntimeChainCreate
    -Wl,--export=RuntimeChainRun
    -Wl,--export=RuntimeChainDestroy
    -Wl,--export-table
    -Wl,--export=__stack_pointer
  )
  target_link_libraries(WafexLinuxRuntime PRIVATE WafexCodeRuntime)
endif()

option(WAFEX_GUI_BRIDGE "Enable the display / GPU / audio / Wayland syscall bridge" OFF)
if(WAFEX_GUI_BRIDGE)
  target_sources(WafexCodeRuntime PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/LinuxEmulation/GuestDisplayGpuBridge.cpp"
  )
  target_include_directories(WafexCodeRuntime PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
  )
  target_compile_definitions(WafexCodeRuntime PUBLIC WAFEX_GUI_BRIDGE=1)
endif()

if(BUILD_TESTS AND WAFEX_STANDALONE)
  add_executable(HostApp Source/Tools/HostApp/main.cpp)
  target_link_libraries(HostApp PRIVATE WafexCodeEmitter)

  enable_testing()
  add_executable(TestEmitter unittests/TestEmitter.cpp)
  target_link_libraries(TestEmitter PRIVATE WafexCodeEmitter)
  add_test(NAME Emitter COMMAND TestEmitter)

  set(_FEX_CFB_WASM_DIR "${_WAFEX_FEX_DIR}")

  if(_FEX_CFB_WASM_DIR)
    add_executable(TestConditionalFlagBranch unittests/TestConditionalFlagBranch.cpp)
    target_include_directories(TestConditionalFlagBranch PRIVATE
      ${_FEX_CFB_WASM_DIR}/FEXCore/include
      ${_FEX_CFB_WASM_DIR}/External/fmt/include
      ${CMAKE_CURRENT_SOURCE_DIR}/Source
      ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(TestConditionalFlagBranch PRIVATE WafexCodeEmitter)
    add_test(NAME ConditionalFlagBranch COMMAND TestConditionalFlagBranch)
  endif()

  add_executable(TestGuestNumaIoctl
    unittests/TestGuestNumaIoctl.cpp
    Source/Tools/LinuxEmulation/GuestNuma.cpp
    Source/Tools/LinuxEmulation/GuestSocketIoctl.cpp)
  target_include_directories(TestGuestNumaIoctl PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/unittests/Shims)
  add_test(NAME GuestNumaIoctl COMMAND TestGuestNumaIoctl)

  add_executable(TestTailCache unittests/TestTailCache.cpp)
  target_include_directories(TestTailCache PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
  add_test(NAME TailCache COMMAND TestTailCache)

  add_executable(TestSnapshotDispatch
    unittests/TestSnapshotDispatch.cpp
    Source/Interface/Core/Dispatcher/SnapshotDispatch.c)
  target_include_directories(TestSnapshotDispatch PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source
    ${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core
    ${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/Runtime)
  add_test(NAME SnapshotDispatch COMMAND TestSnapshotDispatch)

  add_executable(TestPersistentBlockCache
    unittests/TestPersistentBlockCache.cpp
    Source/Interface/Core/Runtime/PersistentBlockCache.cpp)
  target_include_directories(TestPersistentBlockCache PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
  add_test(NAME PersistentBlockCache COMMAND TestPersistentBlockCache)

  add_executable(TestGuestPreIRCache unittests/TestGuestPreIRCache.cpp)
  target_include_directories(TestGuestPreIRCache PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
  add_test(NAME GuestPreIRCache COMMAND TestGuestPreIRCache)

  add_executable(TestGuestZygote
    unittests/TestGuestZygote.cpp
    Source/Tools/LinuxEmulation/GuestZygote.cpp)
  target_include_directories(TestGuestZygote PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
  target_link_libraries(TestGuestZygote PRIVATE pthread)
  add_test(NAME GuestZygote COMMAND TestGuestZygote)

  add_executable(TestGuestMemoryCache unittests/TestGuestMemoryCache.cpp)
  target_include_directories(TestGuestMemoryCache PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
  add_test(NAME GuestMemoryCache COMMAND TestGuestMemoryCache)

  add_executable(TestGuestKcmp
    unittests/TestGuestKcmp.cpp
    Source/Tools/LinuxEmulation/GuestKcmp.cpp)
  target_include_directories(TestGuestKcmp PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/unittests/Shims)
  add_test(NAME GuestKcmp COMMAND TestGuestKcmp)

  add_executable(TestGuestMemoryLock
    unittests/TestGuestMemoryLock.cpp
    Source/Interface/Core/Runtime/GuestAddressSpace.cpp
    Source/Interface/Core/Runtime/GuestBacking.cpp
    Source/Tools/LinuxEmulation/GuestMemoryLock.cpp
    Source/Interface/Core/Runtime/SharedAnonymousBacking.cpp
    Source/Interface/Core/Runtime/SharedFileBacking.cpp)
  target_include_directories(TestGuestMemoryLock PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/unittests/Shims)
  add_test(NAME GuestMemoryLock COMMAND TestGuestMemoryLock)

  add_executable(TestGuestSyscallUserDispatch
    unittests/TestGuestSyscallUserDispatch.cpp
    Source/Tools/LinuxEmulation/GuestSyscallUserDispatch.cpp)
  target_include_directories(TestGuestSyscallUserDispatch PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/unittests/Shims)
  add_test(NAME GuestSyscallUserDispatch COMMAND TestGuestSyscallUserDispatch)

  add_executable(TestBranchOpsSudGate unittests/TestBranchOpsSudGate.cpp)
  target_include_directories(TestBranchOpsSudGate PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source)
  add_test(NAME BranchOpsSudGate COMMAND TestBranchOpsSudGate)

  add_executable(TestSharedFileIpcSync
    unittests/TestSharedFileIpcSync.cpp
    Source/Tools/LinuxEmulation/AnonymousMapping.cpp
    Source/Interface/Core/Runtime/GuestAddressSpace.cpp
    Source/Interface/Core/Runtime/GuestBacking.cpp
    Source/Interface/Core/Runtime/SharedAnonymousBacking.cpp
    Source/Interface/Core/Runtime/SharedFileBacking.cpp)
  target_include_directories(TestSharedFileIpcSync PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/unittests/Shims)
  add_test(NAME SharedFileIpcSync COMMAND TestSharedFileIpcSync)

  add_executable(TestBorrowedPrivateFork
    unittests/TestBorrowedPrivateFork.cpp
    Source/Tools/LinuxEmulation/AnonymousMapping.cpp
    Source/Interface/Core/Runtime/GuestAddressSpace.cpp
    Source/Interface/Core/Runtime/GuestBacking.cpp
    Source/Interface/Core/Runtime/SharedAnonymousBacking.cpp
    Source/Interface/Core/Runtime/SharedFileBacking.cpp)
  target_include_directories(TestBorrowedPrivateFork PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/unittests/Shims)
  add_test(NAME BorrowedPrivateFork COMMAND TestBorrowedPrivateFork)

  add_executable(TestBranchFoldingAndZero unittests/TestBranchFoldingAndZero.cpp)
  target_include_directories(TestBranchFoldingAndZero PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source)
  add_test(NAME BranchFoldingAndZero COMMAND TestBranchFoldingAndZero)

  add_executable(TestGuestAddressSpaceLazyReserve
    unittests/TestGuestAddressSpaceLazyReserve.cpp
    Source/Tools/LinuxEmulation/AnonymousMapping.cpp
    Source/Interface/Core/Runtime/GuestAddressSpace.cpp
    Source/Interface/Core/Runtime/GuestBacking.cpp
    Source/Interface/Core/Runtime/SharedAnonymousBacking.cpp
    Source/Interface/Core/Runtime/SharedFileBacking.cpp)
  target_include_directories(TestGuestAddressSpaceLazyReserve PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/unittests/Shims)
  add_test(NAME GuestAddressSpaceLazyReserve COMMAND TestGuestAddressSpaceLazyReserve)

  add_executable(TestGuestELFProbeBounds unittests/TestGuestELFProbeBounds.cpp)
  target_include_directories(TestGuestELFProbeBounds PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source)
  add_test(NAME GuestELFProbeBounds COMMAND TestGuestELFProbeBounds)

  if(_WAFEX_FEX_DIR AND EXISTS "${_WAFEX_FEX_DIR}/FEXCore/include/FEXCore/Utils/TypeDefines.h")
    set(_FEX_ELF_TEST_CORE_INC "${_WAFEX_FEX_DIR}/FEXCore/include")
  else()
    set(_FEX_ELF_TEST_CORE_INC "${CMAKE_CURRENT_SOURCE_DIR}/unittests/Shims")
  endif()

  add_executable(TestFixedELFImage
    unittests/TestFixedELFImage.cpp
    Source/Tools/LinuxEmulation/FixedELFImage.cpp
    Source/Tools/LinuxEmulation/AnonymousMapping.cpp
    Source/Interface/Core/Runtime/GuestAddressSpace.cpp
    Source/Interface/Core/Runtime/GuestBacking.cpp
    Source/Interface/Core/Runtime/SharedAnonymousBacking.cpp
    Source/Interface/Core/Runtime/SharedFileBacking.cpp)
  target_include_directories(TestFixedELFImage PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${_FEX_ELF_TEST_CORE_INC})
  add_test(NAME FixedELFImage COMMAND TestFixedELFImage)

  add_executable(TestGuestMiscSyscalls
    unittests/TestGuestMiscSyscalls.cpp
    Source/Tools/LinuxEmulation/GuestMiscSyscalls.cpp)
  target_include_directories(TestGuestMiscSyscalls PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/unittests/Shims)
  add_test(NAME GuestMiscSyscalls COMMAND TestGuestMiscSyscalls)

  add_executable(TestGuestFD
    unittests/TestGuestFD.cpp
    Source/Tools/LinuxEmulation/GuestFD.cpp)
  target_include_directories(TestGuestFD PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/unittests/Shims)
  add_test(NAME GuestFD COMMAND TestGuestFD)

  add_executable(TestGuestSelect
    unittests/TestGuestSelect.cpp
    Source/Tools/LinuxEmulation/GuestSelect.cpp)
  target_include_directories(TestGuestSelect PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/unittests/Shims)
  add_test(NAME GuestSelect COMMAND TestGuestSelect)

  add_executable(TestGuestMessage
    unittests/TestGuestMessage.cpp
    Source/Tools/LinuxEmulation/GuestMessage.cpp
    Source/Tools/LinuxEmulation/GuestRecvMMsg.cpp)
  target_include_directories(TestGuestMessage PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/unittests/Shims)
  add_test(NAME GuestMessage COMMAND TestGuestMessage)

  add_executable(TestGuestIOBounce unittests/TestGuestIOBounce.cpp)
  target_include_directories(TestGuestIOBounce PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/unittests/Shims)
  add_test(NAME GuestIOBounce COMMAND TestGuestIOBounce)

  add_executable(TestFusedPackedSignZero unittests/TestFusedPackedSignZero.cpp)
  add_test(NAME FusedPackedSignZero COMMAND TestFusedPackedSignZero)

  add_executable(TestGuestSleep
    unittests/TestGuestSleep.cpp
    Source/Tools/LinuxEmulation/GuestSleep.cpp)
  target_include_directories(TestGuestSleep PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/unittests/Shims)
  add_test(NAME GuestSleep COMMAND TestGuestSleep)

  add_executable(TestGuestReadOnlyRange
    unittests/TestGuestReadOnlyRange.cpp
    Source/Tools/LinuxEmulation/AnonymousMapping.cpp
    Source/Interface/Core/Runtime/GuestAddressSpace.cpp
    Source/Interface/Core/Runtime/GuestBacking.cpp
    Source/Interface/Core/Runtime/SharedAnonymousBacking.cpp
    Source/Interface/Core/Runtime/SharedFileBacking.cpp)
  target_include_directories(TestGuestReadOnlyRange PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/unittests/Shims)
  add_test(NAME GuestReadOnlyRange COMMAND TestGuestReadOnlyRange)

  add_executable(TestDisplayBridgeABI unittests/TestDisplayBridgeABI.cpp)
  target_include_directories(TestDisplayBridgeABI PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
  add_test(NAME DisplayBridgeABI COMMAND TestDisplayBridgeABI)

  add_executable(TestSignalQueueDefer unittests/TestSignalQueueDefer.cpp)
  target_include_directories(TestSignalQueueDefer PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source)
  add_test(NAME SignalQueueDefer COMMAND TestSignalQueueDefer)

  add_executable(TestThunkHelpers unittests/TestThunkHelpers.cpp)
  target_include_directories(TestThunkHelpers PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source)
  add_test(NAME ThunkHelpers COMMAND TestThunkHelpers)

  add_executable(TestWasmThreadPool
    unittests/TestWasmThreadPool.cpp
    Source/Tools/LinuxEmulation/WasmThreadPool.cpp)
  target_include_directories(TestWasmThreadPool PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source)
  target_link_libraries(TestWasmThreadPool PRIVATE pthread)
  add_test(NAME WasmThreadPool COMMAND TestWasmThreadPool)

  add_executable(TestGuestAtomicAndZygoteExit unittests/TestGuestAtomicAndZygoteExit.cpp)
  target_include_directories(TestGuestAtomicAndZygoteExit PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source
    ${CMAKE_CURRENT_SOURCE_DIR}/unittests/Shims)
  add_test(NAME GuestAtomicAndZygoteExit COMMAND TestGuestAtomicAndZygoteExit)

  if(NOT ARCHITECTURE_wasm64 AND CMAKE_SIZEOF_VOID_P EQUAL 8)
    add_executable(TestGeneratedCodeEviction
      unittests/TestGeneratedCodeEviction.cpp
      Source/Interface/Utils/GeneratedCodeTransport.cpp)
    target_include_directories(TestGeneratedCodeEviction PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/Source
      ${CMAKE_CURRENT_SOURCE_DIR}/include
      ${CMAKE_CURRENT_SOURCE_DIR}/CodeEmitter/include
      ${CMAKE_CURRENT_SOURCE_DIR}/unittests/Shims)
    target_compile_definitions(TestGeneratedCodeEviction PRIVATE __wasm64__)
    target_compile_options(TestGeneratedCodeEviction PRIVATE -fexceptions -Wno-attributes)
    add_test(NAME GeneratedCodeEviction COMMAND TestGeneratedCodeEviction)
  endif()

  set(_WAFEX_DIR "${_WAFEX_FEX_DIR}")

  if(_WAFEX_DIR)
    add_executable(TestGuestSigSuspendMapping unittests/TestGuestSigSuspendMapping.cpp)
    target_include_directories(TestGuestSigSuspendMapping PRIVATE
      ${_WAFEX_DIR}/Source/Tools/LinuxEmulation
      ${_WAFEX_DIR}/FEXCore/include)
    add_test(NAME GuestSigSuspendMapping COMMAND TestGuestSigSuspendMapping)

    add_executable(TestX87Scale unittests/TestX87Scale.cpp)
    target_include_directories(TestX87Scale PRIVATE
      ${_WAFEX_DIR}/FEXCore/include
      ${_WAFEX_DIR}/External/fmt/include
      ${CMAKE_CURRENT_SOURCE_DIR}/Source
      ${CMAKE_CURRENT_SOURCE_DIR}/include)
    add_test(NAME X87Scale COMMAND TestX87Scale)

    add_executable(TestX87PremExtract unittests/TestX87PremExtract.cpp)
    target_include_directories(TestX87PremExtract PRIVATE
      ${_WAFEX_DIR}/FEXCore/include
      ${_WAFEX_DIR}/External/fmt/include
      ${CMAKE_CURRENT_SOURCE_DIR}/Source
      ${CMAKE_CURRENT_SOURCE_DIR}/include)
    add_test(NAME X87PremExtract COMMAND TestX87PremExtract)

    add_executable(TestX87Trig unittests/TestX87Trig.cpp)
    target_include_directories(TestX87Trig PRIVATE
      ${_WAFEX_DIR}/FEXCore/include
      ${_WAFEX_DIR}/External/fmt/include
      ${CMAKE_CURRENT_SOURCE_DIR}/Source
      ${CMAKE_CURRENT_SOURCE_DIR}/include)
    add_test(NAME X87Trig COMMAND TestX87Trig)

    add_executable(TestX87UnaryEdge unittests/TestX87UnaryEdge.cpp)
    target_include_directories(TestX87UnaryEdge PRIVATE
      ${_WAFEX_DIR}/FEXCore/include
      ${_WAFEX_DIR}/External/fmt/include
      ${CMAKE_CURRENT_SOURCE_DIR}/Source
      ${CMAKE_CURRENT_SOURCE_DIR}/include)
    add_test(NAME X87UnaryEdge COMMAND TestX87UnaryEdge)

    add_executable(TestX87BinaryEdge unittests/TestX87BinaryEdge.cpp)
    target_include_directories(TestX87BinaryEdge PRIVATE
      ${_WAFEX_DIR}/FEXCore/include
      ${_WAFEX_DIR}/External/fmt/include
      ${CMAKE_CURRENT_SOURCE_DIR}/Source
      ${CMAKE_CURRENT_SOURCE_DIR}/include)
    add_test(NAME X87BinaryEdge COMMAND TestX87BinaryEdge)

    add_executable(TestX87CompareSqrt unittests/TestX87CompareSqrt.cpp)
    target_include_directories(TestX87CompareSqrt PRIVATE
      ${_WAFEX_DIR}/FEXCore/include
      ${_WAFEX_DIR}/External/fmt/include
      ${CMAKE_CURRENT_SOURCE_DIR}/Source
      ${CMAKE_CURRENT_SOURCE_DIR}/include)
    add_test(NAME X87CompareSqrt COMMAND TestX87CompareSqrt)

    add_executable(TestX87IntegerEdge unittests/TestX87IntegerEdge.cpp)
    target_include_directories(TestX87IntegerEdge PRIVATE
      ${_WAFEX_DIR}/FEXCore/include
      ${_WAFEX_DIR}/External/fmt/include
      ${CMAKE_CURRENT_SOURCE_DIR}/Source
      ${CMAKE_CURRENT_SOURCE_DIR}/include)
    add_test(NAME X87IntegerEdge COMMAND TestX87IntegerEdge)

    add_executable(TestSIMDControl unittests/TestSIMDControl.cpp)
    target_include_directories(TestSIMDControl PRIVATE
      ${_WAFEX_DIR}/FEXCore/include
      ${_WAFEX_DIR}/External/fmt/include
      ${CMAKE_CURRENT_SOURCE_DIR}/Source
      ${CMAKE_CURRENT_SOURCE_DIR}/include)
    add_test(NAME SIMDControl COMMAND TestSIMDControl)

    add_executable(TestGuiBridgeSyscall
      unittests/TestGuiBridgeSyscall.cpp
      Source/Tools/LinuxEmulation/GuestDisplayGpuBridge.cpp)
    target_include_directories(TestGuiBridgeSyscall PRIVATE
      ${_WAFEX_DIR}/FEXCore/include
      ${_WAFEX_DIR}/External/fmt/include
      ${CMAKE_CURRENT_SOURCE_DIR}/Source
      ${CMAKE_CURRENT_SOURCE_DIR}/include)
    add_test(NAME GuiBridgeSyscall COMMAND TestGuiBridgeSyscall)
  endif()

  if(_WAFEX_DIR)
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/wine_seh_compat/FEXCore/Config/ConfigValues.inl"
      "OPT_BASE(bool, General, IS64BIT_MODE, Is64BitMode, false)\n"
      "OPT_BASE(bool, General, PROFILESTATS, ProfileStats, false)\n"
      "OPT_BASE(bool, General, INTERPRETER_INSTALLED, InterpreterInstalled, false)\n"
      "OPT_BASE(fextl::string, General, APP_FILENAME, AppFilename, \"\")\n"
      "OPT_BASE(fextl::string, General, ROOTFS, RootFS, \"\")\n"
      "OPT_BASE(fextl::string, General, THUNKGUESTLIBS, ThunkGuestLibs, \"\")\n"
      "OPT_BASE(fextl::string, General, THUNKCONFIG, ThunkConfig, \"\")\n"
      "OPT_BASE(fextl::string, General, APP_CONFIG_NAME, AppConfigName, \"\")\n"
      "OPT_BASE(uint64_t, General, SMCCHECKS, SMCChecks, 0)\n"
      "OPT_BASE(bool, General, NEEDSSECCOMP, NeedsSeccomp, false)\n"
      "OPT_BASE(bool, General, ENABLECODECACHINGWIP, EnableCodeCaching, false)\n"
      "OPT_BASE(bool, General, DISKCACHE, EnableDiskCache, false)\n"
      "#undef OPT_BASE\n")
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/wine_seh_compat/FEXCore/Config/ConfigOptions.inl" "")
    add_executable(TestWineSehContext
      unittests/TestWineSehContext.cpp
      Source/Tools/LinuxEmulation/SignalFrame64.cpp
      Source/Tools/LinuxEmulation/GuestThreadArea.cpp
      Source/Interface/Core/Runtime/GuestThreadSegments.cpp)
    target_include_directories(TestWineSehContext PRIVATE
      ${_WAFEX_DIR}/Source/Tools/LinuxEmulation
      ${_WAFEX_DIR}/Source
      ${_WAFEX_DIR}/FEXCore/include
      ${_WAFEX_DIR}/External/fmt/include
      ${_WAFEX_DIR}/External/unordered_dense/include
      ${CMAKE_CURRENT_BINARY_DIR}/wine_seh_compat
      ${CMAKE_CURRENT_SOURCE_DIR}/Source
      ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_options(TestWineSehContext PRIVATE
      $<$<CXX_COMPILER_ID:GNU>:-Wno-changes-meaning>
      -include x86intrin.h)
    add_test(NAME WineSehContext COMMAND TestWineSehContext)

    add_executable(TestWafexWoW64
      unittests/TestWafexWoW64.cpp
      Source/Interface/Core/Runtime/GuestThreadSegments.cpp)
    target_include_directories(TestWafexWoW64 PRIVATE
      ${_WAFEX_DIR}/Source/Tools/LinuxEmulation
      ${_WAFEX_DIR}/Source
      ${_WAFEX_DIR}/FEXCore/include
      ${_WAFEX_DIR}/External/fmt/include
      ${_WAFEX_DIR}/External/unordered_dense/include
      ${CMAKE_CURRENT_BINARY_DIR}/wine_seh_compat
      ${CMAKE_CURRENT_SOURCE_DIR}/Source
      ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_definitions(TestWafexWoW64 PRIVATE
      WAFEX_SOURCE_DIR="${_WAFEX_DIR}")
    target_compile_options(TestWafexWoW64 PRIVATE
      $<$<CXX_COMPILER_ID:GNU>:-Wno-changes-meaning>
      -include x86intrin.h)
    add_test(NAME WafexWoW64 COMMAND TestWafexWoW64)

    add_executable(TestGuestStatEmptyPath
      unittests/TestGuestStatEmptyPath.cpp
      Source/Tools/LinuxEmulation/GuestStat.cpp)
    target_include_directories(TestGuestStatEmptyPath PRIVATE
      ${_WAFEX_DIR}/FEXCore/include
      ${_WAFEX_DIR}/Source/Tools/LinuxEmulation
      ${_WAFEX_DIR}/Source
      ${_WAFEX_DIR}/External/fmt/include
      ${_WAFEX_DIR}/External/unordered_dense/include
      ${CMAKE_CURRENT_BINARY_DIR}/wine_seh_compat
      ${CMAKE_CURRENT_SOURCE_DIR}/Source
      ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_options(TestGuestStatEmptyPath PRIVATE
      $<$<CXX_COMPILER_ID:GNU>:-Wno-changes-meaning>
      -include x86intrin.h)
    target_compile_definitions(TestGuestStatEmptyPath PRIVATE ARCHITECTURE_x86_64=1)
    add_test(NAME GuestStatEmptyPath COMMAND TestGuestStatEmptyPath)
  endif()

  add_executable(TestSDL2ThunkBridge
    unittests/TestSDL2ThunkBridge.cpp
    ThunkLibs/libSDL2/SDL2BridgeRuntime.cpp)
  target_include_directories(TestSDL2ThunkBridge PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/ThunkLibs/libSDL2)
  add_test(NAME SDL2ThunkBridge COMMAND TestSDL2ThunkBridge)

  add_executable(TestGpuCommandRing
    unittests/TestGpuCommandRing.cpp
    ThunkLibs/libGL/GLBridgeRuntime.cpp
    ThunkLibs/libEGL/EGLBridgeRuntime.cpp)
  target_include_directories(TestGpuCommandRing PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/ThunkLibs/libGL
    ${CMAKE_CURRENT_SOURCE_DIR}/ThunkLibs/libEGL)
  add_test(NAME GpuCommandRing COMMAND TestGpuCommandRing)

  add_executable(TestVulkanThunkBridge
    unittests/TestVulkanThunkBridge.cpp
    ThunkLibs/libvulkan/VulkanBridgeRuntime.cpp)
  target_include_directories(TestVulkanThunkBridge PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/ThunkLibs/libvulkan)
  add_test(NAME VulkanThunkBridge COMMAND TestVulkanThunkBridge)

  add_executable(TestWaylandThunkBridge
    unittests/TestWaylandThunkBridge.cpp
    ThunkLibs/libwayland-client/WaylandBridgeRuntime.cpp)
  target_include_directories(TestWaylandThunkBridge PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/ThunkLibs/libwayland-client)
  add_test(NAME WaylandThunkBridge COMMAND TestWaylandThunkBridge)

  add_executable(TestX11ThunkBridge
    unittests/TestX11ThunkBridge.cpp
    ThunkLibs/libX11/X11BridgeRuntime.cpp
    ThunkLibs/libwayland-client/WaylandBridgeRuntime.cpp)
  target_include_directories(TestX11ThunkBridge PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/ThunkLibs/libX11
    ${CMAKE_CURRENT_SOURCE_DIR}/ThunkLibs/libwayland-client)
  add_test(NAME X11ThunkBridge COMMAND TestX11ThunkBridge)

  add_executable(TestAlsaThunkBridge
    unittests/TestAlsaThunkBridge.cpp
    ThunkLibs/libasound/AlsaBridgeRuntime.cpp)
  target_include_directories(TestAlsaThunkBridge PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/ThunkLibs/libasound)
  add_test(NAME AlsaThunkBridge COMMAND TestAlsaThunkBridge)

  add_executable(WafexNodeModuleDump Source/Tools/RuntimeChain/RuntimeChain.cpp)
  target_compile_definitions(WafexNodeModuleDump PRIVATE WAFEX_NODE_MODULE_DUMP=1)
  target_link_libraries(WafexNodeModuleDump PRIVATE WafexCodeRuntime)

  if(WAFEX_MAX_MEMORY_PAGES MATCHES "^[1-9][0-9]*$")
    find_program(WAFEX_NODE_EXECUTABLE node REQUIRED)
    set(WAFEX_NODE_MODULE_DIR "${CMAKE_CURRENT_BINARY_DIR}/node-runtime-modules")
    add_custom_target(WafexRuntimeNodeTest
      COMMAND ${CMAKE_COMMAND} -E make_directory "${WAFEX_NODE_MODULE_DIR}"
      COMMAND $<TARGET_FILE:WafexNodeModuleDump>
        "${WAFEX_NODE_MODULE_DIR}" "${WAFEX_MAX_MEMORY_PAGES}"
      COMMAND ${WAFEX_NODE_EXECUTABLE}
        "${CMAKE_CURRENT_SOURCE_DIR}/test/harness-runtime.mjs"
        "${WAFEX_NODE_MODULE_DIR}" "${WAFEX_MAX_MEMORY_PAGES}"
      DEPENDS WafexNodeModuleDump
      USES_TERMINAL
      VERBATIM
    )
  endif()
endif()

if(_wafex_top_fex)
  if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/External/FEX/CMakeLists.txt")
    message(FATAL_ERROR "External/FEX submodule is missing; run git submodule update --init External/FEX")
  endif()
  if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/IR/WasmIR.json")
    list(APPEND FEX_EXTRA_IR_JSON "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/IR/WasmIR.json")
    list(REMOVE_DUPLICATES FEX_EXTRA_IR_JSON)
    set(FEX_EXTRA_IR_JSON "${FEX_EXTRA_IR_JSON}" CACHE STRING "Extra IR JSON files" FORCE)
  endif()
  add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/External/FEX")
  if(TARGET FEXCore_object)
    target_compile_definitions(FEXCore_object PRIVATE WAFEX_WASM64_IR_BACKEND=1)
  endif()
  if(TARGET FEXCore)
    target_compile_definitions(FEXCore PRIVATE WAFEX_WASM64_IR_BACKEND=1)
  endif()
  if(NOT WAFEX_STANDALONE)
    if(NOT TARGET fmt::fmt)
      find_package(fmt QUIET)
    endif()
    if(TARGET fmt::fmt)
      target_link_libraries(WafexCodeRuntime PUBLIC fmt::fmt)
    endif()
  endif()
  if(WAFEX_BUILD_IR_PROBE OR FEX_BUILD_WASM_IR_PROBE)
    if(NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$" OR ARCHITECTURE_wasm64)
      message(FATAL_ERROR "WAFEX_BUILD_IR_PROBE requires a native x86_64 build")
    endif()
    add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/WasmIRProbe")

    find_package(Threads REQUIRED)

    add_library(WafexGuestIR STATIC
      Source/Interface/Core/CodeManager.cpp
      Source/Interface/Core/ColdFrontendReuseCache.cpp
      Source/Interface/Core/ColdFrontendReuseIRSnapshot.cpp
      Source/Interface/Core/GuestIRCompiler.cpp
      Source/Interface/Core/Interpreter/ColdIRPreRAExport.cpp
      Source/Interface/Core/Runtime/PersistentBlockCache.cpp
      Source/Interface/Core/Helpers/CPUFeatures.cpp
      Source/Interface/Core/Helpers/ProcessorInfo.cpp
      Source/Interface/Core/Helpers/Random.cpp
      Source/Interface/Core/Helpers/SoftFloat.cpp
      Source/Interface/Core/Helpers/SoftFloatUnary.cpp
      Source/Interface/Core/Helpers/SoftFloatInteger.cpp
      Source/Interface/Core/Helpers/SSEFloat32.cpp
      Source/Interface/Core/Helpers/SSEFloat64.cpp
      Source/Interface/Core/Helpers/SSEFMA.cpp
      Source/Interface/Core/Helpers/SSEHalf.cpp
    )
    target_include_directories(WafexGuestIR BEFORE PUBLIC
      "${_WAFEX_FEX_DIR}/Source"
      "${_WAFEX_FEX_DIR}/Source/Tools/CommonTools"
      "${_WAFEX_FEX_DIR}/FEXCore/Source"
      "${_WAFEX_FEX_DIR}/FEXCore/include"
      "${CMAKE_BINARY_DIR}/include"
      "${_WAFEX_FEX_DIR}/CodeEmitter"
      "${CMAKE_CURRENT_SOURCE_DIR}/Source"
      "${CMAKE_CURRENT_SOURCE_DIR}/CodeEmitter/include"
    )
    target_compile_definitions(WafexGuestIR PUBLIC
      ARCHITECTURE_x86_64=1 JIT_ARM64)
    target_compile_definitions(WafexGuestIR PRIVATE
      WAFEX_GUEST_IR_PROVIDE_STUBS=1)
    target_link_libraries(WafexGuestIR PUBLIC
      WafexIRCompiler
      FEXCore
      FEXCore_Base
      Common
      JemallocDummy
      CodeEmitter
      Threads::Threads
    )

    add_executable(TestGuestIR
      unittests/TestGuestIR.cpp
      Source/Interface/Core/Interpreter/ColdIR2BExport.cpp
      Source/Interface/Core/Interpreter/ColdIR2BExecute.c
    )
    target_include_directories(TestGuestIR PRIVATE
      "${_WAFEX_FEX_DIR}/Source/Tools/LinuxEmulation"
      "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/Dispatcher"
      "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/Interpreter"
      "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/Runtime")
    target_compile_definitions(TestGuestIR PRIVATE
      WAFEX_ENABLE_COLD_IR3=1
      WAFEX_EXPERIMENTAL_CIR_SIDECAR=1)
    target_link_libraries(TestGuestIR PRIVATE WafexGuestIR)

    add_executable(TestPreRAStageSplit unittests/TestPreRAStageSplit.cpp)
    target_link_libraries(TestPreRAStageSplit PRIVATE WafexGuestIR)
    add_test(NAME TestPreRAStageSplit COMMAND TestPreRAStageSplit)

    add_executable(TestPreRACir3E2E
      unittests/TestPreRACir3E2E.cpp
      Source/Interface/Core/Interpreter/ColdIR2BExport.cpp
      Source/Interface/Core/Interpreter/ColdIR2BExecute.c
    )
    target_include_directories(TestPreRACir3E2E PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/Interpreter")
    target_compile_definitions(TestPreRACir3E2E PRIVATE WAFEX_ENABLE_COLD_IR3=1)
    target_link_libraries(TestPreRACir3E2E PRIVATE WafexGuestIR)
    add_test(NAME TestPreRACir3E2E COMMAND TestPreRACir3E2E)

    option(WAFEX_BUILD_OPTIN_SCALAR_FP_TEST "Build opt-in TestScalarFpHelpersProd against production SSE/x87 helpers" OFF)
    if(WAFEX_BUILD_OPTIN_SCALAR_FP_TEST)
      add_executable(TestScalarFpHelpersProd unittests/TestScalarFpHelpersProd.cpp)
      target_link_libraries(TestScalarFpHelpersProd PRIVATE WafexGuestIR)
    endif()

    add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/GuestELFProbe")
  endif()
  if(TARGET cephes_128bit AND CMAKE_SYSTEM_PROCESSOR STREQUAL "wasm64")
    target_compile_options(cephes_128bit PRIVATE -mno-tail-call)
  endif()
  if(TARGET softfloat_3e)
    target_compile_definitions(softfloat_3e PRIVATE SOFTFLOAT_ROUND_ODD=1)
  endif()
  if(CMAKE_SYSTEM_PROCESSOR STREQUAL "wasm64" AND TARGET FEXCore)
    file(GENERATE
      OUTPUT "${CMAKE_BINARY_DIR}/wafex-runtime-artifacts.json"
      CONTENT "{\"schemaVersion\":1,\"coreType\":\"$<TARGET_PROPERTY:FEXCore,TYPE>\",\"coreArtifact\":\"$<TARGET_FILE:FEXCore>\"}\n")
  endif()
endif()
