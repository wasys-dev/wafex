# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.16)
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
  project(wafex C CXX ASM)
  set(CMAKE_CXX_STANDARD 20)
  set(CMAKE_CXX_STANDARD_REQUIRED ON)
endif()

set(WAFEX_LOADED TRUE)
if(NOT CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
  set(WAFEX_LOADED TRUE PARENT_SCOPE)
endif()

option(WAFEX_BUILD_FEX "Build embedded External/FEX runtime from top-level wafex" OFF)
option(FEX_BUILD_WASM_IR_PROBE "Build the native x86-to-Wasm IR probe tool" OFF)
set(_wafex_top_fex OFF)
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR AND (WAFEX_BUILD_FEX OR FEX_BUILD_WASM_IR_PROBE OR CMAKE_SYSTEM_PROCESSOR STREQUAL "wasm64"))
  set(_wafex_top_fex ON)
  if(CMAKE_SYSTEM_PROCESSOR STREQUAL "wasm64")
    set(ARCHITECTURE_wasm64 1)
  endif()
endif()

if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR AND NOT _wafex_top_fex)
  set(_fex_wasm_default_standalone ON)
  set(_fex_wasm_default_tests ON)
else()
  set(_fex_wasm_default_standalone OFF)
  set(_fex_wasm_default_tests OFF)
endif()
option(BUILD_TESTS "Build standalone host tests" ${_fex_wasm_default_tests})
option(FEX_WASM_STANDALONE "Use the prototype FEXCore header subset" ${_fex_wasm_default_standalone})
option(FEX_WASM_BUILD_LINUX_RUNTIME "Build the SDK-linked wasm64 Linux runtime" OFF)
option(FEX_WASM_SOFTWARE_MAPPINGS "Enable the experimental owned guest mapping backend" OFF)
option(FEX_WASM_EXPERIMENTAL_AVX "Expose the private split-AVX experiment to guest feature detection" OFF)
option(WAFEX_CODE_ARENA "Use the per-Worker generated code arena" OFF)
set(WAFEX_CODE_ARENA_IMPORT_MODULE "wasm_code_arena_v1" CACHE STRING
  "Host Wasm import module name used by GeneratedCodeTransport (wasm_code_arena_v1 or fex_jit_v1)")
option(FEX_WASM_PRIVATE_CODE_ARENA "Legacy alias for WAFEX_CODE_ARENA" OFF)
set(_wafex_code_arena OFF)
if(WAFEX_CODE_ARENA OR FEX_WASM_PRIVATE_CODE_ARENA)
  set(_wafex_code_arena ON)
endif()
option(FEX_WASM_SHARED_GUEST_VFORK "Enable the private shared guest vfork execution path" OFF)

if(DEFINED FEX_BINARY_DIR AND CMAKE_SYSTEM_PROCESSOR STREQUAL "wasm64")
  file(GENERATE
    OUTPUT "${FEX_BINARY_DIR}/fex-wasm-runtime-artifacts.json"
    CONTENT "{\"schemaVersion\":1,\"coreType\":\"$<TARGET_PROPERTY:FEXCore,TYPE>\",\"coreArtifact\":\"$<TARGET_FILE:FEXCore>\"}\n")
endif()

if(TARGET cephes_128bit AND CMAKE_SYSTEM_PROCESSOR STREQUAL "wasm64")
  # Avoid LLVM Wasm64 -mtail-call clobbering indirect float128_t stack arguments in cephes_128bit wrappers.
  target_compile_options(cephes_128bit PRIVATE -mno-tail-call)
endif()
set(FEX_WASM64_SDK_ROOT "" CACHE PATH "Root of sdk-dynamic-loader-wasm64")
set(FEX_WASM64_MAX_MEMORY_PAGES "" CACHE STRING "Profile maximum shared memory64 pages")
set(FEX_WASM_BORROWED_FORK_MUSL_SOURCE "" CACHE PATH "Matching musl source tree for the private borrowed-fork TLS targets")
set(_WAFEX_FEX_DIR "")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/External/FEX/FEXCore/include/FEXCore/Core/CoreState.h")
  set(_WAFEX_FEX_DIR "${CMAKE_CURRENT_SOURCE_DIR}/External/FEX")
elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../FEX-wasm/FEXCore/include/FEXCore/Core/CoreState.h")
  set(_WAFEX_FEX_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../FEX-wasm")
elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../FEX-wasm/FEXCore/include/FEXCore/Core/CoreState.h")
  set(_WAFEX_FEX_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../FEX-wasm")
endif()

if(NOT DEFINED FEX_WASM_FEXCORE_INCLUDE_DIRS)
  set(FEX_WASM_FEXCORE_INCLUDE_DIRS "" CACHE STRING "Real FEXCore include roots for embedded builds")
endif()
if(_wafex_top_fex AND NOT FEX_WASM_FEXCORE_INCLUDE_DIRS AND _WAFEX_FEX_DIR)
  set(FEX_WASM_FEXCORE_INCLUDE_DIRS
    "${_WAFEX_FEX_DIR}/FEXCore/Source"
    "${_WAFEX_FEX_DIR}/FEXCore/include"
    "${CMAKE_BINARY_DIR}/include")
endif()

function(fex_wasm_profile_memory_bytes PagesVariable Output)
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
add_library(FEXWasmCodeEmitter INTERFACE)
target_include_directories(FEXWasmCodeEmitter INTERFACE
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/CodeEmitter/include>
)

# Generated JIT modules resolve these helpers from the final Wasm execution
# module. Keep their exports opt-in so tools that only compile or serve guest
# modules do not inherit execution-backend linker requirements.
add_library(FEXWasmRuntimeExports INTERFACE)
target_compile_definitions(FEXWasmRuntimeExports INTERFACE
  FEX_WASM_SOFTWARE_MAPPINGS=$<BOOL:${FEX_WASM_SOFTWARE_MAPPINGS}>)
if(TARGET softfloat_3e)
  # Preserve inexact information before rounding an SSE result to its format.
  target_compile_definitions(softfloat_3e PRIVATE SOFTFLOAT_ROUND_ODD=1)
endif()
if(ARCHITECTURE_wasm64)
  fex_wasm_profile_memory_bytes(FEX_WASM_MAX_MEMORY_PAGES _fex_wasm_max_memory_bytes)
  target_link_options(FEXWasmRuntimeExports INTERFACE
    "-Wl,--max-memory=${_fex_wasm_max_memory_bytes}"
    "-Wl,--undefined=FEXWasmThunk"
    "-Wl,--export=FEXWasmThunk"
    "-Wl,--undefined=FEXWasmReadThunkArguments"
    "-Wl,--export=FEXWasmReadThunkArguments"
    "-Wl,--undefined=FEXWasmWriteThunkResult"
    "-Wl,--export=FEXWasmWriteThunkResult"
    "-Wl,--undefined=FEXWasmValidateThunkResultRange"
    "-Wl,--export=FEXWasmValidateThunkResultRange"
    "-Wl,--undefined=FEXWasmInvokeGuestCallbackPacket64"
    "-Wl,--export=FEXWasmInvokeGuestCallbackPacket64"
    "-Wl,--undefined=FEXWasmCPUID"
    "-Wl,--export=FEXWasmCPUID"
    "-Wl,--undefined=FEXWasmXGetBV"
    "-Wl,--export=FEXWasmXGetBV"
    "-Wl,--undefined=FEXWasmCycleCounter"
    "-Wl,--export=FEXWasmCycleCounter"
    "-Wl,--undefined=FEXWasmProcessorID"
    "-Wl,--export=FEXWasmProcessorID"
    "-Wl,--undefined=FEXWasmLoadSegmentDescriptor"
    "-Wl,--export=FEXWasmLoadSegmentDescriptor"
    "-Wl,--undefined=FEXWasmTelemetrySetValue"
    "-Wl,--export=FEXWasmTelemetrySetValue"
    "-Wl,--undefined=FEXWasmRandom"
    "-Wl,--export=FEXWasmRandom"
    "-Wl,--undefined=FEXWasmInvalidateCode"
    "-Wl,--export=FEXWasmInvalidateCode"
    "-Wl,--undefined=FEXWasmSoftFloatBinary"
    "-Wl,--export=FEXWasmSoftFloatBinary"
    "-Wl,--undefined=FEXWasmSoftFloatConvert"
    "-Wl,--export=FEXWasmSoftFloatConvert"
    "-Wl,--undefined=FEXWasmSoftFloatFromInteger"
    "-Wl,--export=FEXWasmSoftFloatFromInteger"
    "-Wl,--undefined=FEXWasmSoftFloatToInteger"
    "-Wl,--export=FEXWasmSoftFloatToInteger"
    "-Wl,--undefined=FEXWasmSoftFloatUnary"
    "-Wl,--export=FEXWasmSoftFloatUnary"
    "-Wl,--undefined=FEXWasmSoftFloatCompare"
    "-Wl,--export=FEXWasmSoftFloatCompare"
    "-Wl,--undefined=FEXWasmSSEFloat32"
    "-Wl,--export=FEXWasmSSEFloat32"
    "-Wl,--undefined=FEXWasmSSEFloat64"
    "-Wl,--export=FEXWasmSSEFloat64"
    "-Wl,--undefined=FEXWasmSSEFMA32"
    "-Wl,--export=FEXWasmSSEFMA32"
    "-Wl,--undefined=FEXWasmSSEFMA64"
    "-Wl,--export=FEXWasmSSEFMA64"
    "-Wl,--undefined=FEXWasmSSEHalfConvert"
    "-Wl,--export=FEXWasmSSEHalfConvert"
    "-Wl,--undefined=FEXWasmMemoryLoad"
    "-Wl,--export=FEXWasmMemoryLoad"
    "-Wl,--undefined=FEXWasmValidateCodeBytes"
    "-Wl,--export=FEXWasmValidateCodeBytes"
    "-Wl,--undefined=FEXWasmResolveTailTarget"
    "-Wl,--export=FEXWasmResolveTailTarget"
    "-Wl,--undefined=FEXWasmMemoryStore"
    "-Wl,--export=FEXWasmMemoryStore"
    "-Wl,--undefined=FEXWasmMemoryLoadVector"
    "-Wl,--export=FEXWasmMemoryLoadVector"
    "-Wl,--undefined=FEXWasmMemoryStoreVector"
    "-Wl,--export=FEXWasmMemoryStoreVector"
    "-Wl,--undefined=FEXWasmMemoryAtomic"
    "-Wl,--export=FEXWasmMemoryAtomic"
    "-Wl,--undefined=FEXWasmMemoryCAS128"
    "-Wl,--export=FEXWasmMemoryCAS128"
    "-Wl,--undefined=FEXWasmMemoryBulkSet"
    "-Wl,--export=FEXWasmMemoryBulkSet"
    "-Wl,--undefined=FEXWasmMemoryBulkCopy"
    "-Wl,--export=FEXWasmMemoryBulkCopy"
  )
endif()

if(FEX_WASM_STANDALONE)
  target_include_directories(FEXWasmCodeEmitter INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  )
  # Keep source compatibility for the private HostApp and emitter unit test.
  # Embedded builds already define FEX's real CodeEmitter target.
  if(NOT TARGET CodeEmitter)
    add_library(CodeEmitter ALIAS FEXWasmCodeEmitter)
  endif()
elseif(FEX_WASM_FEXCORE_INCLUDE_DIRS)
  # Real FEXCore headers must win over the prototype-only include/FEXCore
  # subset when this directory is added as a subproject.
  target_include_directories(FEXWasmCodeEmitter BEFORE INTERFACE
    ${FEX_WASM_FEXCORE_INCLUDE_DIRS}
  )
endif()

add_library(FEXWasmCodeRuntime STATIC
  Source/Interface/Core/CodeManager.cpp
  Source/Interface/Utils/LinuxModuleTransport.cpp
  Source/Interface/Thunk/CallbackTrampoline.cpp
  Source/Interface/Thunk/CallbackRegistry.cpp
)
target_compile_features(FEXWasmCodeRuntime PUBLIC cxx_std_20)
target_include_directories(FEXWasmCodeRuntime
  PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/Source>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/CodeEmitter/include>
)
target_link_libraries(FEXWasmCodeRuntime PUBLIC FEXWasmCodeEmitter)
if(NOT FEX_WASM_STANDALONE AND TARGET fmt::fmt)
  target_link_libraries(FEXWasmCodeRuntime PUBLIC fmt::fmt)
endif()
target_link_libraries(FEXWasmCodeRuntime PRIVATE ${CMAKE_DL_LIBS})

if(ARCHITECTURE_wasm64 OR FEX_WASM_BUILD_LINUX_RUNTIME)
  target_sources(FEXWasmCodeRuntime PRIVATE Source/Interface/HLE/UserPoll.cpp)
  target_link_options(FEXWasmCodeRuntime INTERFACE
    "-Wl,--undefined=__wasm_user_poll_abi"
    "-Wl,--export=__tls_base"
    "-Wl,--export=__wasm_user_poll_abi"
  )
endif()

if(_wafex_code_arena)
  if(NOT ARCHITECTURE_wasm64)
    message(FATAL_ERROR "WAFEX_CODE_ARENA / FEX_WASM_PRIVATE_CODE_ARENA requires the wasm64 FEX target")
  endif()
  target_sources(FEXWasmCodeRuntime PRIVATE Source/Interface/Utils/GeneratedCodeTransport.cpp)
  set_source_files_properties(Source/Interface/Utils/GeneratedCodeTransport.cpp
    PROPERTIES
      COMPILE_OPTIONS "-fexceptions"
      COMPILE_DEFINITIONS "WAFEX_CODE_ARENA_IMPORT_MODULE=\"${WAFEX_CODE_ARENA_IMPORT_MODULE}\"")
endif()

if(FEX_WASM_STANDALONE)
  target_include_directories(FEXWasmCodeRuntime BEFORE PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  )
  target_sources(FEXWasmCodeRuntime PRIVATE Source/Interface/Utils/LogSink.cpp)
elseif(FEX_WASM_FEXCORE_INCLUDE_DIRS)
  target_include_directories(FEXWasmCodeRuntime BEFORE PUBLIC
    ${FEX_WASM_FEXCORE_INCLUDE_DIRS}
  )
  target_include_directories(FEXWasmCodeRuntime AFTER PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  )
endif()

# Compile the Wasm lowering sources as part of their consuming FEX or probe
# target. Keeping them in an interface target shares one source list without
# creating a separate library that could hide compile definitions from FEX.
add_library(FEXWasmIRCompiler INTERFACE)
target_sources(FEXWasmIRCompiler INTERFACE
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
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/IR/Passes/BranchFolding.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/IR/Passes/VectorNormalization.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/IR/Passes/MemoryEffectsNormalization.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/IR/Passes/X87ControlNormalization.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/IR/Passes/Configuration.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/IR/Passes/ContextAccessNormalization.cpp"
)
target_compile_features(FEXWasmIRCompiler INTERFACE cxx_std_20)
target_include_directories(FEXWasmIRCompiler INTERFACE
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/Source>
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/CodeEmitter/include>
)
if(FEX_WASM_FEXCORE_INCLUDE_DIRS)
  target_include_directories(FEXWasmIRCompiler BEFORE INTERFACE
    ${FEX_WASM_FEXCORE_INCLUDE_DIRS}
  )
endif()
target_link_libraries(FEXWasmIRCompiler INTERFACE FEXWasmCodeEmitter)
if(NOT ARCHITECTURE_wasm64 AND NOT FEX_WASM_STANDALONE)
  # The native IR probe selects the same guest lowering capabilities as the
  # Wasm runtime. The Wasm consumer gets this source from its Linux runtime.
  target_sources(FEXWasmIRCompiler INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Common/HostFeatures.cpp")
  target_compile_definitions(FEXWasmIRCompiler INTERFACE
    FEX_WASM_EXPERIMENTAL_AVX=$<BOOL:${FEX_WASM_EXPERIMENTAL_AVX}>)
endif()

add_library(FEXWasmBackendSources INTERFACE)
function(fex_wasm_configure_runtime_sources Target)
  if(WAFEX_CODE_ARENA OR FEX_WASM_PRIVATE_CODE_ARENA)
    # These three translation units share the WasmThreadRuntime layout.
    set_property(SOURCE
      "${CMAKE_CURRENT_SOURCE_DIR}/Interface/Core/Core.cpp"
      "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Interface/Context/ContextRuntime.cpp"
      "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Interface/Core/Dispatcher/Dispatcher.cpp"
      TARGET_DIRECTORY ${Target}
      APPEND PROPERTY COMPILE_DEFINITIONS
        FEX_WASM_PRIVATE_CODE_ARENA=1 FEX_WASM_PRIVATE_CODE_ARENA_SLOTS=32768)
  endif()
  set_source_files_properties(
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Interface/HLE/GuestAddressSpace.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Interface/HLE/GuestProcMaps.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Interface/HLE/GuestMappings.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Interface/HLE/ELFImage.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Interface/HLE/GuestBacking.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Interface/HLE/SharedFileBacking.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Interface/HLE/SharedFileCodeInvalidation.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Interface/HLE/SharedAnonymousBacking.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Interface/HLE/FixedELFImage.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Interface/HLE/FixedELFLoader.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Interface/HLE/SoftwareMapAnonymous.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Interface/HLE/GuestStackGrowth.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Interface/HLE/SoftwareMapRemap.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Interface/HLE/GuestAdvice.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Interface/HLE/GuestProcessAdvice.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Interface/HLE/SoftwareMapFile.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Interface/HLE/GuestExec.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Interface/HLE/GuestExecFilename.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Interface/HLE/GuestInProcessExec.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Interface/HLE/GuestFileAttributes.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Interface/HLE/GuestNodeCreation.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Interface/HLE/GuestLegacyMount.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Interface/HLE/GuestStack.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Interface/Context/ContextRuntime.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Interface/HLE/WasmThunks.cpp"
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Interface/HLE/LinuxSyscalls/Seccomp/SeccompEmulator.cpp"
    TARGET_DIRECTORY ${Target}
    PROPERTIES COMPILE_OPTIONS "-fexceptions"
  )
  set_property(SOURCE "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/Source/Common/HostFeatures.cpp"
    TARGET_DIRECTORY ${Target}
    APPEND PROPERTY COMPILE_DEFINITIONS "FEX_WASM_EXPERIMENTAL_AVX=$<BOOL:${FEX_WASM_EXPERIMENTAL_AVX}>")
endfunction()
if(ARCHITECTURE_wasm64)
  target_sources(FEXWasmBackendSources INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/OpcodeDispatcher/WasmGather.cpp"
  )
endif()
target_sources(FEXWasmBackendSources INTERFACE
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Context/ContextRuntime.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/JIT/JIT.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/Dispatcher/Dispatcher.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/Dispatcher/Wasm64Stack.s"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/Core/Dispatcher/Wasm64ThreadExit.s"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/WasmThunks.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/CPUFeatures.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/ProcessorInfo.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/Random.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/RuntimeImports.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestMemory.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestLegacyMmap.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestAddressSpace.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestBacking.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/SharedFileBacking.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/SharedAnonymousBacking.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/InstructionFetch.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/CodeValidation.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestAIO.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestNuma.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestSocket.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestSocketCall.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestPath.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestPathOps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestWorkingDirectory.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestTime.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestSleep.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestFD.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestEpoll.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/ThunkArguments.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestRandom.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/SoftFloat.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/SSEFloat32.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/SSEFloat64.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/SSEFMA.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/SSEHalf.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/SoftFloatInteger.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/SoftFloatUnary.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/SoftFloatCompare.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/UserMemory.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/UserMemoryPartial.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestExecutionScope.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/ClassicBPF.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/CodeInvalidation.cpp"
)
target_link_libraries(FEXWasmBackendSources INTERFACE
  FEXWasmIRCompiler
  FEXWasmCodeRuntime
)
target_compile_definitions(FEXWasmBackendSources INTERFACE
  FEX_WASM_SOFTWARE_MAPPINGS=$<BOOL:${FEX_WASM_SOFTWARE_MAPPINGS}>)
if(_wafex_code_arena)
  # V128 parameters and results must cross directly between Wasm modules.
  # Export the typed helpers for the private Worker to bind when publishing.
  set(_fex_wasm_arena_helpers
    ResolveTailTarget ValidateCodeBytes MemoryLoad MemoryStore MemoryLoadVector
    MemoryStoreVector MemoryAtomic MemoryCAS128 SSEFloat32 SSEFloat64 SSEHalfConvert
    SSEFMA32 SSEFMA64 Thunk CPUID XGetBV CycleCounter ProcessorID
    LoadSegmentDescriptor TelemetrySetValue Random InvalidateCode SoftFloatBinary
    SoftFloatConvert SoftFloatFromInteger SoftFloatToInteger SoftFloatUnary SoftFloatCompare
  )
  foreach(_helper IN LISTS _fex_wasm_arena_helpers)
    target_link_options(FEXWasmCodeRuntime INTERFACE "-Wl,--export-if-defined=FEXWasm${_helper}")
  endforeach()
endif()

add_library(FEXWasmLinuxRuntimeSources INTERFACE)
target_compile_definitions(FEXWasmLinuxRuntimeSources INTERFACE
  FEX_WASM_SOFTWARE_MAPPINGS=$<BOOL:${FEX_WASM_SOFTWARE_MAPPINGS}>)
if(FEX_WASM_SHARED_GUEST_VFORK)
  if(NOT ARCHITECTURE_wasm64 OR NOT CMAKE_SYSTEM_PROCESSOR STREQUAL "wasm64")
    message(FATAL_ERROR "FEX_WASM_SHARED_GUEST_VFORK requires the wasm64 FEX target")
  endif()
  if(NOT FEX_WASM_SOFTWARE_MAPPINGS)
    message(FATAL_ERROR "FEX_WASM_SHARED_GUEST_VFORK requires FEX_WASM_SOFTWARE_MAPPINGS")
  endif()
  if(NOT _wafex_code_arena)
    message(FATAL_ERROR "FEX_WASM_SHARED_GUEST_VFORK requires WAFEX_CODE_ARENA / FEX_WASM_PRIVATE_CODE_ARENA")
  endif()
  if(NOT FEX_WASM_BORROWED_FORK_MUSL_SOURCE)
    message(FATAL_ERROR "FEX_WASM_SHARED_GUEST_VFORK requires FEX_WASM_BORROWED_FORK_MUSL_SOURCE")
  endif()
  target_link_libraries(FEXWasmLinuxRuntimeSources INTERFACE FEXWasmBorrowedForkTLS)
  target_compile_definitions(FEXWasmLinuxRuntimeSources INTERFACE FEX_WASM_SHARED_GUEST_VFORK=1)
  target_sources(FEXWasmLinuxRuntimeSources INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/BorrowedExec.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/BorrowedExecSignals.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/BorrowedFaultExit.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/BorrowedSignalAction.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/BorrowedSignalMask.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/BorrowedTaskIdentity.cpp"
  )
endif()
if(ARCHITECTURE_wasm64)
  # The first byte beyond the selected host memory must remain inaccessible
  # after any successful memory.grow.
  target_compile_definitions(FEXWasmLinuxRuntimeSources INTERFACE
    FEX_WASM_HOST_FAULT_ADDRESS=${_fex_wasm_max_memory_bytes}ULL)
  target_sources(FEXWasmLinuxRuntimeSources INTERFACE
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/Thunks.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/VDSO_Emulation.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/Seccomp/SeccompEmulator.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/SignalDelegator.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/SignalDelegator/GuestFramesManagement.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/ThreadManager.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/Utils/Threads.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/Syscalls.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/SyscallsSMCTracking.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/Syscalls/FD.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/Syscalls/FS.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/Syscalls/Info.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/Syscalls/Memory.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/Syscalls/NotImplemented.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/Syscalls/Passthrough.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/Syscalls/Signals.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/Syscalls/Thread.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/x32/EPoll.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/x32/FD.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/x32/FS.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/x32/IO.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/x32/Info.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/x32/IoctlEmulation.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/x32/Memory.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/x32/Msg.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/x32/Sched.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/x32/Semaphore.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/x32/Signals.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/x32/Socket.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/x32/Stubs.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/x32/Thread.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/x32/Time.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/x32/Timer.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/x64/EPoll.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/x64/FD.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/x64/Semaphore.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/x64/Signals.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/x64/Thread.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/LinuxSyscalls/x64/Time.cpp")
endif()
target_sources(FEXWasmLinuxRuntimeSources INTERFACE
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Common/HostFeatures.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestIO.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestIOVector.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestProtection.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestAdvice.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestProcessAdvice.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/SignalTLS.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/SignalDelivery.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/SignalQueue.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/SignalFault.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestMappings.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/ELFImage.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestStack.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestVDSO.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/SignalControl.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/SignalHost.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/SignalStack.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/SignalFrame64.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/SignalXStateReturn.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/SignalFrame32.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestReadlink.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestStat.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestStatx.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestOpenAt2.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestProcMaps.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestStatFS.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestDirectory.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestAccess.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestSelect.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestPoll.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestPselect.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestFileAttributes.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestFcntl.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestIoctl.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestSocketIoctl.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestSocketTimestampIoctl.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestLSM.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestBlockIoctl.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestFileExtents.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestResidency.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestMappingSync.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/SharedFileCodeInvalidation.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestFileReadSync.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestFileFlags.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestFileClone.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestTimerFD.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestIntervalTimer.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestPosixTimer.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestResource.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestWait.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestSystemInfo.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestLegacyUname.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestLegacyMount.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestUtimens.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestScheduler.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestAffinity.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestSignalWait.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestSignalAction32.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestSignalSend.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestGroups.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestSetgroups.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestCPUQuery.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestIdentity.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestCapabilities.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestSemaphore.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestFileTransfer.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestFilePosition.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestVMSplice.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestRecvMMsg.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestSysVMessage.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestMessageControl.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestQuota.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestSemaphoreControl.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestSharedMemoryControl.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestSharedMemoryMapping.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestFutex.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestThreadTID.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/WasmThreadPool.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestThreadArea.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestLDT.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestSegmentDescriptor.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestThreadSegments.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestTelemetry.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestRobustList.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestProcessMemory.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestMessageQueue.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestMessageQueueNotify.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestMessageQueueAttributes.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestFilesystemContext.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestSchedulerAttributes.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestInotify.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestFileHandle.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestKcmp.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestLandlock.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestMemoryLock.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestSyscallUserDispatch.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestMiscSyscalls.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestFanotify.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestMountQuery.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestMountOperations.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestKeys.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestBpf.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestCacheStat.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestPidfdSignal.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestWaitID.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestNetworkIoctl.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestInterfaceList.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestTerminalControl.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestProcessName.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestProcessQuery.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestAuxv.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestXattrAt.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestClockSetting.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestClockAdjustment.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestSyslog.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestMemfd.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestNodeCreation.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestLegacyFileTime.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestEpollWait.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestExec.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestExecFilename.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestInProcessExec.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestForkSyscall.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestFork.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestCloneArguments.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/FixedELFImage.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/AnonymousMapping.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/SoftwareMapAnonymous.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestStackGrowth.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/SoftwareMapLifecycle.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/SoftwareMapRemap.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/PrivateFileMapping.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/AuxiliaryFileMappingScope.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestAuxiliaryReadBacking.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/SharedMemoryAccess.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/SharedFileLeaseClient.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/SharedFileLeaseTransport.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/SoftwareMapFile.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/FixedELFLoader.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestSocketOptions.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestMessage.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestXAttr.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestXAttrWrite.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestPathAt.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestFileAllocation.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestFileMutation.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestAltStack.cpp"
)

if(FEX_WASM_BORROWED_FORK_MUSL_SOURCE)
  if(NOT CMAKE_SYSTEM_PROCESSOR STREQUAL "wasm64")
    message(FATAL_ERROR "FEX_WASM_BORROWED_FORK_MUSL_SOURCE requires the wasm64 toolchain")
  endif()

  set(_fex_borrowed_fork_musl_includes)
  foreach(_fex_musl_dir IN ITEMS arch/wasm32 arch/generic src/include src/internal)
    set(_fex_musl_include "${FEX_WASM_BORROWED_FORK_MUSL_SOURCE}/${_fex_musl_dir}")
    if(NOT IS_DIRECTORY "${_fex_musl_include}")
      message(FATAL_ERROR "FEX_WASM_BORROWED_FORK_MUSL_SOURCE is missing ${_fex_musl_dir}")
    endif()
    list(APPEND _fex_borrowed_fork_musl_includes "${_fex_musl_include}")
  endforeach()

  add_library(FEXWasmBorrowedForkTLS STATIC EXCLUDE_FROM_ALL Source/Interface/HLE/BorrowedForkTLS.c)
  target_compile_features(FEXWasmBorrowedForkTLS PRIVATE c_std_11)
  target_include_directories(FEXWasmBorrowedForkTLS
    PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/Source>
  )
  target_include_directories(FEXWasmBorrowedForkTLS SYSTEM PRIVATE ${_fex_borrowed_fork_musl_includes})

  add_executable(FEXWasmSharedVForkIsolatedTLS EXCLUDE_FROM_ALL test/fixtures/wasm-shared-vfork-isolated-tls.c)
  target_compile_features(FEXWasmSharedVForkIsolatedTLS PRIVATE c_std_11)
  target_link_libraries(FEXWasmSharedVForkIsolatedTLS PRIVATE FEXWasmBorrowedForkTLS)
  set_target_properties(FEXWasmSharedVForkIsolatedTLS PROPERTIES OUTPUT_NAME wasm-shared-vfork-isolated-tls SUFFIX .wasm)
endif()

if(FEX_WASM_BUILD_LINUX_RUNTIME)
  fex_wasm_profile_memory_bytes(FEX_WASM64_MAX_MEMORY_PAGES _fex_wasm_runtime_max_memory_bytes)
  if(NOT FEX_WASM64_SDK_ROOT)
    message(FATAL_ERROR "FEX_WASM64_SDK_ROOT must point at sdk-dynamic-loader-wasm64")
  endif()

  add_executable(FEXWasmLinuxRuntime
    Source/Tools/RuntimeChain/RuntimeChain.cpp
    Source/Interface/Core/Dispatcher/Wasm64Dispatch.s
  )
  target_compile_features(FEXWasmLinuxRuntime PRIVATE cxx_std_20)
  set_target_properties(FEXWasmLinuxRuntime PROPERTIES
    OUTPUT_NAME fexwasm64_runtime
    SUFFIX .wasm
  )
  target_compile_definitions(FEXWasmLinuxRuntime PRIVATE
    FEX_WASM_LINUX_RUNTIME_MAIN=1
    FEX_WASM64_MAX_MEMORY_PAGES=${FEX_WASM64_MAX_MEMORY_PAGES}
  )
  target_compile_options(FEXWasmLinuxRuntime PRIVATE -mtail-call -mreference-types)
  target_link_options(FEXWasmLinuxRuntime PRIVATE
    "-Wl,--max-memory=${_fex_wasm_runtime_max_memory_bytes}"
    -Wl,--export=Wasm64Dispatch
    -Wl,--export=RuntimeChainCreate
    -Wl,--export=RuntimeChainRun
    -Wl,--export=RuntimeChainDestroy
    -Wl,--export-table
    -Wl,--export=__stack_pointer
  )
  target_link_libraries(FEXWasmLinuxRuntime PRIVATE FEXWasmCodeRuntime)
endif()

option(WAFEX_GUI_BRIDGE "Enable the display / GPU / audio / Wayland syscall bridge" OFF)
option(FEX_WASM_PRIVATE_GUI_BRIDGE "Legacy alias for WAFEX_GUI_BRIDGE" OFF)
if(WAFEX_GUI_BRIDGE OR FEX_WASM_PRIVATE_GUI_BRIDGE)
  target_sources(FEXWasmCodeRuntime PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/Source/Interface/HLE/GuestDisplayGpuBridge.cpp"
  )
  target_include_directories(FEXWasmCodeRuntime PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
  )
  target_compile_definitions(FEXWasmCodeRuntime PUBLIC FEX_WASM_PRIVATE_GUI_BRIDGE=1)
endif()

if(BUILD_TESTS AND FEX_WASM_STANDALONE)
  add_executable(HostApp Source/Tools/HostApp/main.cpp)
  target_link_libraries(HostApp PRIVATE FEXWasmCodeEmitter)

  enable_testing()
  add_executable(TestEmitter unittests/TestEmitter.cpp)
  target_link_libraries(TestEmitter PRIVATE FEXWasmCodeEmitter)
  add_test(NAME Emitter COMMAND TestEmitter)

  set(_FEX_CFB_WASM_DIR "${_WAFEX_FEX_DIR}")

  if(_FEX_CFB_WASM_DIR)
    add_executable(TestConditionalFlagBranch unittests/TestConditionalFlagBranch.cpp)
    target_include_directories(TestConditionalFlagBranch PRIVATE
      ${_FEX_CFB_WASM_DIR}/FEXCore/include
      ${_FEX_CFB_WASM_DIR}/External/fmt/include
      ${CMAKE_CURRENT_SOURCE_DIR}/Source
      ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_link_libraries(TestConditionalFlagBranch PRIVATE FEXWasmCodeEmitter)
    add_test(NAME ConditionalFlagBranch COMMAND TestConditionalFlagBranch)
  endif()

  add_executable(TestGuestNumaIoctl
    unittests/TestGuestNumaIoctl.cpp
    Source/Interface/HLE/GuestNuma.cpp
    Source/Interface/HLE/GuestSocketIoctl.cpp)
  target_include_directories(TestGuestNumaIoctl PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
  add_test(NAME GuestNumaIoctl COMMAND TestGuestNumaIoctl)

  add_executable(TestTailCache unittests/TestTailCache.cpp)
  target_include_directories(TestTailCache PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
  add_test(NAME TailCache COMMAND TestTailCache)

  add_executable(TestGuestMemoryCache unittests/TestGuestMemoryCache.cpp)
  target_include_directories(TestGuestMemoryCache PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/Source)
  add_test(NAME GuestMemoryCache COMMAND TestGuestMemoryCache)

  add_executable(TestGuestKcmp
    unittests/TestGuestKcmp.cpp
    Source/Interface/HLE/GuestKcmp.cpp)
  target_include_directories(TestGuestKcmp PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
  add_test(NAME GuestKcmp COMMAND TestGuestKcmp)

  add_executable(TestGuestMemoryLock
    unittests/TestGuestMemoryLock.cpp
    Source/Interface/HLE/GuestAddressSpace.cpp
    Source/Interface/HLE/GuestBacking.cpp
    Source/Interface/HLE/GuestMemoryLock.cpp
    Source/Interface/HLE/SharedAnonymousBacking.cpp
    Source/Interface/HLE/SharedFileBacking.cpp)
  target_include_directories(TestGuestMemoryLock PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
  add_test(NAME GuestMemoryLock COMMAND TestGuestMemoryLock)

  add_executable(TestGuestSyscallUserDispatch
    unittests/TestGuestSyscallUserDispatch.cpp
    Source/Interface/HLE/GuestSyscallUserDispatch.cpp)
  target_include_directories(TestGuestSyscallUserDispatch PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
  add_test(NAME GuestSyscallUserDispatch COMMAND TestGuestSyscallUserDispatch)

  add_executable(TestSharedFileIpcSync
    unittests/TestSharedFileIpcSync.cpp
    Source/Interface/HLE/AnonymousMapping.cpp
    Source/Interface/HLE/GuestAddressSpace.cpp
    Source/Interface/HLE/GuestBacking.cpp
    Source/Interface/HLE/SharedAnonymousBacking.cpp
    Source/Interface/HLE/SharedFileBacking.cpp)
  target_include_directories(TestSharedFileIpcSync PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
  add_test(NAME SharedFileIpcSync COMMAND TestSharedFileIpcSync)

  add_executable(TestBorrowedPrivateFork
    unittests/TestBorrowedPrivateFork.cpp
    Source/Interface/HLE/AnonymousMapping.cpp
    Source/Interface/HLE/GuestAddressSpace.cpp
    Source/Interface/HLE/GuestBacking.cpp
    Source/Interface/HLE/SharedAnonymousBacking.cpp
    Source/Interface/HLE/SharedFileBacking.cpp)
  target_include_directories(TestBorrowedPrivateFork PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
  add_test(NAME BorrowedPrivateFork COMMAND TestBorrowedPrivateFork)

  add_executable(TestGuestAddressSpaceLazyReserve
    unittests/TestGuestAddressSpaceLazyReserve.cpp
    Source/Interface/HLE/AnonymousMapping.cpp
    Source/Interface/HLE/GuestAddressSpace.cpp
    Source/Interface/HLE/GuestBacking.cpp
    Source/Interface/HLE/SharedAnonymousBacking.cpp
    Source/Interface/HLE/SharedFileBacking.cpp)
  target_include_directories(TestGuestAddressSpaceLazyReserve PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
  add_test(NAME GuestAddressSpaceLazyReserve COMMAND TestGuestAddressSpaceLazyReserve)

  if(_WAFEX_FEX_DIR AND EXISTS "${_WAFEX_FEX_DIR}/FEXCore/include/FEXCore/Utils/TypeDefines.h")
    set(_FEX_ELF_TEST_CORE_INC "${_WAFEX_FEX_DIR}/FEXCore/include")
  else()
    set(_FEX_ELF_TEST_CORE_INC "${CMAKE_CURRENT_SOURCE_DIR}/include")
  endif()

  add_executable(TestFixedELFImage
    unittests/TestFixedELFImage.cpp
    Source/Interface/HLE/FixedELFImage.cpp
    Source/Interface/HLE/AnonymousMapping.cpp
    Source/Interface/HLE/GuestAddressSpace.cpp
    Source/Interface/HLE/GuestBacking.cpp
    Source/Interface/HLE/SharedAnonymousBacking.cpp
    Source/Interface/HLE/SharedFileBacking.cpp)
  target_include_directories(TestFixedELFImage PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${_FEX_ELF_TEST_CORE_INC})
  add_test(NAME FixedELFImage COMMAND TestFixedELFImage)

  add_executable(TestGuestMiscSyscalls
    unittests/TestGuestMiscSyscalls.cpp
    Source/Interface/HLE/GuestMiscSyscalls.cpp)
  target_include_directories(TestGuestMiscSyscalls PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
  add_test(NAME GuestMiscSyscalls COMMAND TestGuestMiscSyscalls)

  add_executable(TestGuestFD
    unittests/TestGuestFD.cpp
    Source/Interface/HLE/GuestFD.cpp)
  target_include_directories(TestGuestFD PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
  add_test(NAME GuestFD COMMAND TestGuestFD)

  add_executable(TestGuestSelect
    unittests/TestGuestSelect.cpp
    Source/Interface/HLE/GuestSelect.cpp)
  target_include_directories(TestGuestSelect PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
  add_test(NAME GuestSelect COMMAND TestGuestSelect)

  add_executable(TestGuestMessage
    unittests/TestGuestMessage.cpp
    Source/Interface/HLE/GuestMessage.cpp
    Source/Interface/HLE/GuestRecvMMsg.cpp)
  target_include_directories(TestGuestMessage PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
  add_test(NAME GuestMessage COMMAND TestGuestMessage)

  add_executable(TestGuestIOBounce unittests/TestGuestIOBounce.cpp)
  target_include_directories(TestGuestIOBounce PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
  add_test(NAME GuestIOBounce COMMAND TestGuestIOBounce)

  add_executable(TestGuestSleep
    unittests/TestGuestSleep.cpp
    Source/Interface/HLE/GuestSleep.cpp)
  target_include_directories(TestGuestSleep PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
  add_test(NAME GuestSleep COMMAND TestGuestSleep)

  add_executable(TestDisplayBridgeABI unittests/TestDisplayBridgeABI.cpp)
  target_include_directories(TestDisplayBridgeABI PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
  add_test(NAME DisplayBridgeABI COMMAND TestDisplayBridgeABI)

  add_executable(TestSignalQueueDefer unittests/TestSignalQueueDefer.cpp)
  target_include_directories(TestSignalQueueDefer PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source)
  add_test(NAME SignalQueueDefer COMMAND TestSignalQueueDefer)

  add_executable(TestWasmThreadPool
    unittests/TestWasmThreadPool.cpp
    Source/Interface/HLE/WasmThreadPool.cpp)
  target_include_directories(TestWasmThreadPool PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/Source)
  target_link_libraries(TestWasmThreadPool PRIVATE pthread)
  add_test(NAME WasmThreadPool COMMAND TestWasmThreadPool)

  set(_FEX_WASM_DIR "${_WAFEX_FEX_DIR}")

  if(_FEX_WASM_DIR)
    add_executable(TestX87Scale unittests/TestX87Scale.cpp)
    target_include_directories(TestX87Scale PRIVATE
      ${_FEX_WASM_DIR}/FEXCore/include
      ${_FEX_WASM_DIR}/External/fmt/include
      ${CMAKE_CURRENT_SOURCE_DIR}/Source
      ${CMAKE_CURRENT_SOURCE_DIR}/include)
    add_test(NAME X87Scale COMMAND TestX87Scale)

    add_executable(TestX87PremExtract unittests/TestX87PremExtract.cpp)
    target_include_directories(TestX87PremExtract PRIVATE
      ${_FEX_WASM_DIR}/FEXCore/include
      ${_FEX_WASM_DIR}/External/fmt/include
      ${CMAKE_CURRENT_SOURCE_DIR}/Source
      ${CMAKE_CURRENT_SOURCE_DIR}/include)
    add_test(NAME X87PremExtract COMMAND TestX87PremExtract)

    add_executable(TestX87Trig unittests/TestX87Trig.cpp)
    target_include_directories(TestX87Trig PRIVATE
      ${_FEX_WASM_DIR}/FEXCore/include
      ${_FEX_WASM_DIR}/External/fmt/include
      ${CMAKE_CURRENT_SOURCE_DIR}/Source
      ${CMAKE_CURRENT_SOURCE_DIR}/include)
    add_test(NAME X87Trig COMMAND TestX87Trig)

    add_executable(TestX87UnaryEdge unittests/TestX87UnaryEdge.cpp)
    target_include_directories(TestX87UnaryEdge PRIVATE
      ${_FEX_WASM_DIR}/FEXCore/include
      ${_FEX_WASM_DIR}/External/fmt/include
      ${CMAKE_CURRENT_SOURCE_DIR}/Source
      ${CMAKE_CURRENT_SOURCE_DIR}/include)
    add_test(NAME X87UnaryEdge COMMAND TestX87UnaryEdge)

    add_executable(TestX87BinaryEdge unittests/TestX87BinaryEdge.cpp)
    target_include_directories(TestX87BinaryEdge PRIVATE
      ${_FEX_WASM_DIR}/FEXCore/include
      ${_FEX_WASM_DIR}/External/fmt/include
      ${CMAKE_CURRENT_SOURCE_DIR}/Source
      ${CMAKE_CURRENT_SOURCE_DIR}/include)
    add_test(NAME X87BinaryEdge COMMAND TestX87BinaryEdge)

    add_executable(TestX87CompareSqrt unittests/TestX87CompareSqrt.cpp)
    target_include_directories(TestX87CompareSqrt PRIVATE
      ${_FEX_WASM_DIR}/FEXCore/include
      ${_FEX_WASM_DIR}/External/fmt/include
      ${CMAKE_CURRENT_SOURCE_DIR}/Source
      ${CMAKE_CURRENT_SOURCE_DIR}/include)
    add_test(NAME X87CompareSqrt COMMAND TestX87CompareSqrt)

    add_executable(TestX87IntegerEdge unittests/TestX87IntegerEdge.cpp)
    target_include_directories(TestX87IntegerEdge PRIVATE
      ${_FEX_WASM_DIR}/FEXCore/include
      ${_FEX_WASM_DIR}/External/fmt/include
      ${CMAKE_CURRENT_SOURCE_DIR}/Source
      ${CMAKE_CURRENT_SOURCE_DIR}/include)
    add_test(NAME X87IntegerEdge COMMAND TestX87IntegerEdge)

    add_executable(TestSIMDControl unittests/TestSIMDControl.cpp)
    target_include_directories(TestSIMDControl PRIVATE
      ${_FEX_WASM_DIR}/FEXCore/include
      ${_FEX_WASM_DIR}/External/fmt/include
      ${CMAKE_CURRENT_SOURCE_DIR}/Source
      ${CMAKE_CURRENT_SOURCE_DIR}/include)
    add_test(NAME SIMDControl COMMAND TestSIMDControl)

    add_executable(TestGuiBridgeSyscall
      unittests/TestGuiBridgeSyscall.cpp
      Source/Interface/HLE/GuestDisplayGpuBridge.cpp)
    target_include_directories(TestGuiBridgeSyscall PRIVATE
      ${_FEX_WASM_DIR}/FEXCore/include
      ${_FEX_WASM_DIR}/External/fmt/include
      ${CMAKE_CURRENT_SOURCE_DIR}/Source
      ${CMAKE_CURRENT_SOURCE_DIR}/include)
    add_test(NAME GuiBridgeSyscall COMMAND TestGuiBridgeSyscall)
  endif()

  if(_FEX_WASM_DIR)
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
      "#undef OPT_BASE\n")
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/wine_seh_compat/FEXCore/Config/ConfigOptions.inl" "")
    add_executable(TestWineSehContext
      unittests/TestWineSehContext.cpp
      Source/Interface/HLE/SignalFrame64.cpp
      Source/Interface/HLE/GuestThreadArea.cpp
      Source/Interface/HLE/GuestThreadSegments.cpp)
    target_include_directories(TestWineSehContext PRIVATE
      ${_FEX_WASM_DIR}/Source/Tools/LinuxEmulation
      ${_FEX_WASM_DIR}/Source
      ${_FEX_WASM_DIR}/FEXCore/include
      ${_FEX_WASM_DIR}/External/fmt/include
      ${_FEX_WASM_DIR}/External/unordered_dense/include
      ${CMAKE_CURRENT_BINARY_DIR}/wine_seh_compat
      ${CMAKE_CURRENT_SOURCE_DIR}/Source
      ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_options(TestWineSehContext PRIVATE
      $<$<CXX_COMPILER_ID:GNU>:-Wno-changes-meaning>
      -include x86intrin.h)
    add_test(NAME WineSehContext COMMAND TestWineSehContext)

    add_executable(TestWasm64WoW64
      unittests/TestWasm64WoW64.cpp
      Source/Interface/HLE/GuestThreadSegments.cpp)
    target_include_directories(TestWasm64WoW64 PRIVATE
      ${_FEX_WASM_DIR}/Source/Tools/LinuxEmulation
      ${_FEX_WASM_DIR}/Source
      ${_FEX_WASM_DIR}/FEXCore/include
      ${_FEX_WASM_DIR}/External/fmt/include
      ${_FEX_WASM_DIR}/External/unordered_dense/include
      ${CMAKE_CURRENT_BINARY_DIR}/wine_seh_compat
      ${CMAKE_CURRENT_SOURCE_DIR}/Source
      ${CMAKE_CURRENT_SOURCE_DIR}/include)
    target_compile_definitions(TestWasm64WoW64 PRIVATE
      FEX_WASM_SOURCE_DIR="${_FEX_WASM_DIR}")
    target_compile_options(TestWasm64WoW64 PRIVATE
      $<$<CXX_COMPILER_ID:GNU>:-Wno-changes-meaning>
      -include x86intrin.h)
    add_test(NAME Wasm64WoW64 COMMAND TestWasm64WoW64)

    add_executable(TestGuestStatEmptyPath
      unittests/TestGuestStatEmptyPath.cpp
      Source/Interface/HLE/GuestStat.cpp)
    target_include_directories(TestGuestStatEmptyPath PRIVATE
      ${_FEX_WASM_DIR}/FEXCore/include
      ${_FEX_WASM_DIR}/Source/Tools/LinuxEmulation
      ${_FEX_WASM_DIR}/Source
      ${_FEX_WASM_DIR}/External/fmt/include
      ${_FEX_WASM_DIR}/External/unordered_dense/include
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

  add_executable(FEXWasmNodeModuleDump Source/Tools/RuntimeChain/RuntimeChain.cpp)
  target_compile_definitions(FEXWasmNodeModuleDump PRIVATE FEX_WASM_NODE_MODULE_DUMP=1)
  target_link_libraries(FEXWasmNodeModuleDump PRIVATE FEXWasmCodeRuntime)

  if(FEX_WASM64_MAX_MEMORY_PAGES MATCHES "^[1-9][0-9]*$")
    find_program(FEX_WASM_NODE_EXECUTABLE node REQUIRED)
    set(FEX_WASM_NODE_MODULE_DIR "${CMAKE_CURRENT_BINARY_DIR}/node-runtime-modules")
    add_custom_target(FEXWasmRuntimeNodeTest
      COMMAND ${CMAKE_COMMAND} -E make_directory "${FEX_WASM_NODE_MODULE_DIR}"
      COMMAND $<TARGET_FILE:FEXWasmNodeModuleDump>
        "${FEX_WASM_NODE_MODULE_DIR}" "${FEX_WASM64_MAX_MEMORY_PAGES}"
      COMMAND ${FEX_WASM_NODE_EXECUTABLE}
        "${CMAKE_CURRENT_SOURCE_DIR}/test/harness_runtime.mjs"
        "${FEX_WASM_NODE_MODULE_DIR}" "${FEX_WASM64_MAX_MEMORY_PAGES}"
      DEPENDS FEXWasmNodeModuleDump
      USES_TERMINAL
      VERBATIM
    )
  endif()
endif()

if(_wafex_top_fex)
  if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/External/FEX/CMakeLists.txt")
    message(FATAL_ERROR "External/FEX submodule is missing; run git submodule update --init External/FEX")
  endif()
  add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/External/FEX")
  if(NOT FEX_WASM_STANDALONE)
    if(NOT TARGET fmt::fmt)
      find_package(fmt QUIET)
    endif()
    if(TARGET fmt::fmt)
      target_link_libraries(FEXWasmCodeRuntime PUBLIC fmt::fmt)
    endif()
  endif()
  if(FEX_BUILD_WASM_IR_PROBE)
    if(NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$" OR ARCHITECTURE_wasm64)
      message(FATAL_ERROR "FEX_BUILD_WASM_IR_PROBE requires a native x86_64 build")
    endif()
    add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/Source/Tools/WasmIRProbe")
  endif()
  if(TARGET cephes_128bit AND CMAKE_SYSTEM_PROCESSOR STREQUAL "wasm64")
    target_compile_options(cephes_128bit PRIVATE -mno-tail-call)
  endif()
  if(TARGET softfloat_3e)
    target_compile_definitions(softfloat_3e PRIVATE SOFTFLOAT_ROUND_ODD=1)
  endif()
  if(CMAKE_SYSTEM_PROCESSOR STREQUAL "wasm64" AND TARGET FEXCore)
    file(GENERATE
      OUTPUT "${CMAKE_BINARY_DIR}/fex-wasm-runtime-artifacts.json"
      CONTENT "{\"schemaVersion\":1,\"coreType\":\"$<TARGET_PROPERTY:FEXCore,TYPE>\",\"coreArtifact\":\"$<TARGET_FILE:FEXCore>\"}\n")
  endif()
endif()
