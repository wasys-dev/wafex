// SPDX-License-Identifier: MIT
#include "FEXWasm/SoftFloatCompare.h"

#include "Interface/Core/Interpreter/Fallbacks/F80Fallbacks.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Utils/LogManager.h>

#include <bit>
#include <cstdint>
#include <type_traits>

namespace {
using GuestVector = FEXCore::VectorRegType;
using GuestFrame = FEXCore::Core::CpuStateFrame;
using WasmVector = FEXCore::CPU::WasmSoftFloatVector;

static_assert(sizeof(GuestVector) == sizeof(WasmVector));
static_assert(std::is_trivially_copyable_v<GuestVector>);
static_assert(std::is_trivially_copyable_v<WasmVector>);

void RequireValidFrame(GuestFrame* Frame) {
  if (Frame == nullptr) {
    ERROR_AND_DIE_FMT("FEXWasmSoftFloatCompare called without a CPU state frame");
  }
  if (Frame->Thread == nullptr) {
    ERROR_AND_DIE_FMT("FEXWasmSoftFloatCompare called without an active FEX thread");
  }
}

GuestVector ToGuestVector(WasmVector Value) {
  return std::bit_cast<GuestVector>(Value);
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY uint64_t
FEXWasmSoftFloatCompare(GuestFrame* Frame, WasmVector Left, WasmVector Right) {
  RequireValidFrame(Frame);

  // Reuse the interpreter fallback so unordered, x87 exception, and sticky IE
  // behavior remain the same as native FEX. The result is the IR FCMP bitset.
  return FEXCore::CPU::OpHandlers<FEXCore::IR::OP_F80CMP>::handle(
    Frame->State.FCW, ToGuestVector(Left), ToGuestVector(Right), Frame);
}
