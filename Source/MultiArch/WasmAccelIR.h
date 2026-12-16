// SPDX-License-Identifier: MIT
#pragma once

#include "GuestArch.h"
#include "WasmJitCommon.h"

#include <CodeEmitter/Wasm/Emitter.h>

#include <cstdint>
#include <functional>

namespace Wafex::MultiArch {

enum class WasmAccelCmpCond : uint8_t {
  Eq,
  Ne,
  LtS,
  LeS,
  GtS,
  GeS,
  LtU,
  LeU,
  GtU,
  GeU,
};

enum class WasmAccelBitOp : uint8_t {
  Clz,
  Ctz,
  Popcnt,
  Rotr,
  Rotl,
};

// Emit Wasm comparison consuming top two i64 values on stack, producing i32 (0/1).
// When Is64 == false and Cond is signed, caller must sign-extend 32-bit operands to i64.
void EmitWasmCompare(CodeEmitter::FunctionEmitter& FE, WasmAccelCmpCond Cond, bool Is64);

// Branchless compare-select lowered directly to Wasm `select`.
void EmitWasmFusedCmpSelect(CodeEmitter::FunctionEmitter& FE,
                            WasmAccelCmpCond Cond,
                            bool Is64,
                            const std::function<void()>& LoadLhs,
                            const std::function<void()>& LoadRhs,
                            const std::function<void()>& LoadTrue,
                            const std::function<void()>& LoadFalse);

// Native Wasm bitwise instruction (consumes 1 or 2 operands on stack; leaves result on stack).
void EmitWasmNativeBitOp(CodeEmitter::FunctionEmitter& FE, WasmAccelBitOp Op, bool Is64);

// Bulk-memory copy loop lowering using Wasm `memory.copy`.
// Advances DstReg += ByteLen, SrcReg += ByteLen, and sets CountReg = 0.
void EmitWasmBulkMemCopy(CodeEmitter::FunctionEmitter& FE,
                         GuestGPRCache& Cache,
                         uint32_t DstReg,
                         uint32_t SrcReg,
                         uint32_t CountReg,
                         uint32_t ElemBytes,
                         uint64_t BaseVAddr,
                         uint32_t TempByteLenLocal);

// Bulk-memory fill loop lowering using Wasm `memory.fill`.
// If ByteValReg == UINT32_MAX, fills with 0; otherwise fills with low byte of ByteValReg.
// Advances DstReg += ByteLen and sets CountReg = 0.
void EmitWasmBulkMemFill(CodeEmitter::FunctionEmitter& FE,
                         GuestGPRCache& Cache,
                         uint32_t DstReg,
                         uint32_t ByteValReg,
                         uint32_t CountReg,
                         uint32_t ElemBytes,
                         uint64_t BaseVAddr,
                         uint32_t TempByteLenLocal);

// Unified state-backed fast inline syscall path for ARM64, ARM32, RISC-V 64, and RISC-V 32.
// Expects NrReg loaded into kTemp0 (and Caller must flush/store SyscallArgs on slow path,
// OR use the callback EmitSlowArgsAndInvoke).
void EmitWasmFastInlineSyscall(CodeEmitter::FunctionEmitter& FE,
                               GuestGPRCache& Cache,
                               GuestArch Arch,
                               uint32_t NrReg,
                               uint32_t RetReg,
                               uint64_t NextPC,
                               const std::function<void()>& EmitSlowPath);

} // namespace Wafex::MultiArch
