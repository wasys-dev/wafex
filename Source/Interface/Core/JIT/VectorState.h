// SPDX-License-Identifier: MIT
#pragma once

#include <CodeEmitter/Wasm/Emitter.h>

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Utils/LogManager.h>

#include "Interface/IR/IR.h"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace FEXCore::CPU::Wasm64 {
inline constexpr uint32_t XMMRegisterCount = 16;
inline constexpr uint32_t VectorRegisterBytes = 16;

static_assert(sizeof(((FEXCore::Core::CPUState*)nullptr)->xmm.sse.data[0]) == VectorRegisterBytes);
static_assert(sizeof(((FEXCore::Core::CpuStateFrame*)nullptr)->Pointers.NamedVectorConstants[0]) == VectorRegisterBytes);

inline void ValidateVectorLocalRange(uint32_t FirstFixedVectorLocal) {
  if (FirstFixedVectorLocal > std::numeric_limits<uint32_t>::max() - (XMMRegisterCount - 1)) {
    ERROR_AND_DIE_FMT("Wasm64 fixed vector local range overflows");
  }
}

inline void EmitRestoreVectorRegisters(CodeEmitter::FunctionEmitter& Function, uint32_t FrameParam,
                                       uint32_t FirstFixedVectorLocal, uint32_t XMMMask = 0xFFFFu) {
  uint32_t Bits = XMMMask & ((uint32_t {1} << XMMRegisterCount) - 1u);
  if (Bits == 0u) {
    return;
  }
  ValidateVectorLocalRange(FirstFixedVectorLocal);
  constexpr uint64_t XMMOffset = offsetof(FEXCore::Core::CpuStateFrame, State.xmm.sse.data);
  while (Bits != 0u) {
    const uint32_t Register = static_cast<uint32_t>(std::countr_zero(Bits));
    Bits &= Bits - 1u;
    Function.LocalGet(FrameParam);
    const uint64_t Offset = XMMOffset + Register * VectorRegisterBytes;
    if (!Function.V128Load(Offset, 4)) {
      ERROR_AND_DIE_FMT("Wasm64 could not encode XMM{} restore", Register);
    }
    Function.LocalSet(FirstFixedVectorLocal + Register);
  }
}

inline void EmitMaterializeVectorRegisters(CodeEmitter::FunctionEmitter& Function, uint32_t FrameParam,
                                           uint32_t FirstFixedVectorLocal, uint32_t XMMMask = 0xFFFFu) {
  uint32_t Bits = XMMMask & ((uint32_t {1} << XMMRegisterCount) - 1u);
  if (Bits == 0u) {
    return;
  }
  ValidateVectorLocalRange(FirstFixedVectorLocal);
  constexpr uint64_t XMMOffset = offsetof(FEXCore::Core::CpuStateFrame, State.xmm.sse.data);
  while (Bits != 0u) {
    const uint32_t Register = static_cast<uint32_t>(std::countr_zero(Bits));
    Bits &= Bits - 1u;
    Function.LocalGet(FrameParam);
    Function.LocalGet(FirstFixedVectorLocal + Register);
    const uint64_t Offset = XMMOffset + Register * VectorRegisterBytes;
    if (!Function.V128Store(Offset, 4)) {
      ERROR_AND_DIE_FMT("Wasm64 could not encode XMM{} materialization", Register);
    }
  }
}

} // namespace FEXCore::CPU::Wasm64
