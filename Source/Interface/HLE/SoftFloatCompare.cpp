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

enum class Ext80CompareClass { Ordered, Denormal, QuietNaN, SignalingNaN, Unsupported };

Ext80CompareClass ClassifyExt80CompareOperand(WasmVector Value) {
  const uint32_t Exponent = Value[2] & 0x7fffu;
  const uint32_t Low = Value[0];
  const uint32_t High = Value[1];
  if (Exponent == 0) {
    // An exponent-zero value with the integer bit set is a pseudo-denormal.
    return (High | Low) != 0 ? Ext80CompareClass::Denormal : Ext80CompareClass::Ordered;
  }
  constexpr uint32_t IntegerBit = 0x8000'0000u;
  if ((High & IntegerBit) == 0) {
    return Ext80CompareClass::Unsupported;
  }
  if (Exponent == 0x7fffu && (High != IntegerBit || Low != 0)) {
    constexpr uint32_t QuietBit = 0x4000'0000u;
    return (High & QuietBit) != 0 ? Ext80CompareClass::QuietNaN : Ext80CompareClass::SignalingNaN;
  }
  return Ext80CompareClass::Ordered;
}

WasmVector CanonicalizePseudoDenormalForNumericCompare(WasmVector Value) {
  constexpr uint32_t ExponentMask = 0x7fffu;
  constexpr uint32_t IntegerBit = 0x8000'0000u;
  if ((Value[2] & ExponentMask) == 0 && (Value[1] & IntegerBit) != 0) {
    // x87 treats exponent-zero encodings with the integer bit set like the
    // corresponding exponent-one normal value. Keep the original operand for
    // exception classification, and canonicalize only the numeric compare.
    Value[2] = (Value[2] & 0xffff'8000u) | 1u;
  }
  return Value;
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY uint64_t
FEXWasmSoftFloatCompare(GuestFrame* Frame, uint32_t Quiet, WasmVector Left, WasmVector Right) {
  RequireValidFrame(Frame);

  const uint16_t FCW = Frame->State.FCW;
  constexpr uint64_t Unordered = uint64_t{1} << FEXCore::IR::FCMP_FLAG_UNORDERED;
  const auto LeftClass = ClassifyExt80CompareOperand(Left);
  const auto RightClass = ClassifyExt80CompareOperand(Right);
  const bool Unsupported = LeftClass == Ext80CompareClass::Unsupported || RightClass == Ext80CompareClass::Unsupported;
  const bool Signaling = LeftClass == Ext80CompareClass::SignalingNaN || RightClass == Ext80CompareClass::SignalingNaN;
  const bool QuietNaN = LeftClass == Ext80CompareClass::QuietNaN || RightClass == Ext80CompareClass::QuietNaN;
  if (Quiet != 0 && QuietNaN && !Signaling && !Unsupported) {
    // Quiet x87 stack compares report unordered qNaNs without changing sticky state.
    return Unordered;
  }
  if (Unsupported || Signaling || (Quiet == 0 && QuietNaN)) {
    // SoftFloat can order unnormal encodings as numbers. Record IE for
    // unsupported encodings, sNaN, and signaling compares on qNaN, plus ES/B
    // when invalid is unmasked, and report unordered.
    Frame->State.flags[FEXCore::X86State::X87FLAG_IE_LOC] = 1;
    if ((FCW & 1) == 0) {
      Frame->State.flags[FEXCore::X86State::X87FLAG_ES_LOC] = 1;
      Frame->State.flags[FEXCore::X86State::X87FLAG_B_LOC] = 1;
    }
    return Unordered;
  }

  const auto NumericLeft = CanonicalizePseudoDenormalForNumericCompare(Left);
  const auto NumericRight = CanonicalizePseudoDenormalForNumericCompare(Right);
  const auto Result = FEXCore::CPU::OpHandlers<FEXCore::IR::OP_F80CMP>::handle(
    FCW, ToGuestVector(NumericLeft), ToGuestVector(NumericRight), Frame);
  // SoftFloat does not report DE. Record it when both operands are ordered,
  // and set ES/B when denormal-operand is unmasked.
  if (!Unsupported && (Result & Unordered) == 0 &&
      !QuietNaN && !Signaling &&
      (LeftClass == Ext80CompareClass::Denormal || RightClass == Ext80CompareClass::Denormal)) {
    Frame->State.flags[FEXCore::X86State::X87FLAG_DE_LOC] = 1;
    if ((FCW & 2) == 0) {
      Frame->State.flags[FEXCore::X86State::X87FLAG_ES_LOC] = 1;
      Frame->State.flags[FEXCore::X86State::X87FLAG_B_LOC] = 1;
    }
  }
  return Result;
}
