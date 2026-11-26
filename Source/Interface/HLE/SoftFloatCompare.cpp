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

enum class Ext80CompareClass { Ordered, Denormal, Unordered };

Ext80CompareClass ClassifyExt80CompareOperand(WasmVector Value) {
  const uint32_t Exponent = Value[2] & 0x7fffu;
  const uint32_t Low = Value[0];
  const uint32_t High = Value[1];
  if (Exponent == 0) {
    // An exponent-zero value with the integer bit set is a pseudo-denormal.
    return (High | Low) != 0 ? Ext80CompareClass::Denormal : Ext80CompareClass::Ordered;
  }
  constexpr uint32_t IntegerBit = 0x8000'0000u;
  if ((High & IntegerBit) == 0 || (Exponent == 0x7fffu && (High != IntegerBit || Low != 0))) {
    return Ext80CompareClass::Unordered;
  }
  return Ext80CompareClass::Ordered;
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY uint64_t
FEXWasmSoftFloatCompare(GuestFrame* Frame, WasmVector Left, WasmVector Right) {
  RequireValidFrame(Frame);

  const uint16_t FCW = Frame->State.FCW;
  const auto Result = FEXCore::CPU::OpHandlers<FEXCore::IR::OP_F80CMP>::handle(FCW, ToGuestVector(Left), ToGuestVector(Right), Frame);
  // SoftFloat does not report DE. A masked x87 comparison records it only
  // when both operands are ordered. Leave result and other flags untouched.
  constexpr uint64_t Unordered = uint64_t{1} << FEXCore::IR::FCMP_FLAG_UNORDERED;
  if ((FCW & 2) != 0 && (Result & Unordered) == 0) {
    const auto LeftClass = ClassifyExt80CompareOperand(Left);
    const auto RightClass = ClassifyExt80CompareOperand(Right);
    if (LeftClass != Ext80CompareClass::Unordered && RightClass != Ext80CompareClass::Unordered &&
        (LeftClass == Ext80CompareClass::Denormal || RightClass == Ext80CompareClass::Denormal)) {
      Frame->State.flags[FEXCore::X86State::X87FLAG_DE_LOC] = 1;
    }
  }
  return Result;
}
