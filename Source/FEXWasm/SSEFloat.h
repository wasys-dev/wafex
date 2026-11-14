// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Utils/CompilerDefs.h>
#include <cstdint>

namespace FEXCore::Core {
struct CpuStateFrame;
}

namespace FEXCore::CPU {
enum class WasmSSEOperation : uint32_t {
  Add,
  Subtract,
  Multiply,
  Divide,
  SquareRoot,
};

// Low lane holds the result bits. High lane holds this operation's MXCSR
// exception bits independently of any previously sticky status.
using WasmSSEResult = uint64_t __attribute__((vector_size(16)));
}

extern "C" FEX_DEFAULT_VISIBILITY FEXCore::CPU::WasmSSEResult FEXWasmSSEFloat32(
  FEXCore::Core::CpuStateFrame* Frame, uint32_t Operation, uint64_t LeftBits, uint64_t RightBits);
extern "C" FEX_DEFAULT_VISIBILITY FEXCore::CPU::WasmSSEResult FEXWasmSSEFloat64(
  FEXCore::Core::CpuStateFrame* Frame, uint32_t Operation, uint64_t LeftBits, uint64_t RightBits);
