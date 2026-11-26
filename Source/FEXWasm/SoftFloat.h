// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>

#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEXCore::CPU {
using WasmSoftFloatVector = uint32_t __attribute__((vector_size(16)));

enum class WasmSoftFloatBinary : uint32_t {
  Add,
  Subtract,
  Multiply,
  Divide,
  Scale,
  Fyl2x,
  Fyl2xp1,
  Atan,
  Fprem,
  Fprem1,
  ReducedAtan = 10,
  ReducedFprem,
  ReducedFprem1,
  ReducedScale,
  ReducedFyl2x,
  ReducedFyl2xp1,
};

enum class WasmSoftFloatConversion : uint32_t {
  FromFloat32,
  FromFloat64,
  ToFloat32,
  ToFloat64,
  // FLD memory conversion commits a push even for an unmasked denormal.
  // Keep generic widening (arithmetic/restore/conversion uses) independent.
  FLDFromFloat32,
  FLDFromFloat64,
};
} // namespace FEXCore::CPU

extern "C" FEX_DEFAULT_VISIBILITY FEXCore::CPU::WasmSoftFloatVector FEXWasmSoftFloatBinary(
  FEXCore::Core::CpuStateFrame* Frame, uint32_t Operation, FEXCore::CPU::WasmSoftFloatVector Left, FEXCore::CPU::WasmSoftFloatVector Right);

extern "C" FEX_DEFAULT_VISIBILITY FEXCore::CPU::WasmSoftFloatVector
FEXWasmSoftFloatConvert(FEXCore::Core::CpuStateFrame* Frame, uint32_t Operation, FEXCore::CPU::WasmSoftFloatVector Value);
