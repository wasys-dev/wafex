// SPDX-License-Identifier: MIT
#include "Interface/Core/Helpers/SoftFloatCompare.h"
#include "X87CompareSqrtState.h"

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
    ERROR_AND_DIE_FMT("WafexSoftFloatCompare called without a CPU state frame");
  }
}

GuestVector ToGuestVector(WasmVector Value) {
  return std::bit_cast<GuestVector>(Value);
}

WasmVector CanonicalizePseudoDenormalForNumericCompare(WasmVector Value) {
  const uint64_t Significand = uint64_t {Value[0]} | (uint64_t {Value[1]} << 32);
  Value[2] = FEXCore::CPU::X87CompareSqrt::CanonicalizePseudoDenormalSignExp(Significand, static_cast<uint16_t>(Value[2]));
  return Value;
}
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY uint64_t
WafexSoftFloatCompare(GuestFrame* Frame, uint32_t Quiet, WasmVector Left, WasmVector Right) {
  RequireValidFrame(Frame);

  const uint16_t FCW = Frame->State.FCW;
  // Intel & AMD SDM: FCOM/FUCOM/FTST/FCOMI/FUCOMI always clear C1 to 0.
  Frame->State.flags[FEXCore::X86State::X87FLAG_C1_LOC] = 0;
  constexpr uint64_t Unordered = uint64_t{1} << FEXCore::IR::FCMP_FLAG_UNORDERED;
  const uint64_t LeftSig = uint64_t {Left[0]} | (uint64_t {Left[1]} << 32);
  const uint64_t RightSig = uint64_t {Right[0]} | (uint64_t {Right[1]} << 32);
  const auto LeftClass = FEXCore::CPU::X87CompareSqrt::ClassifyExt80Operand(LeftSig, static_cast<uint16_t>(Left[2]));
  const auto RightClass = FEXCore::CPU::X87CompareSqrt::ClassifyExt80Operand(RightSig, static_cast<uint16_t>(Right[2]));

  bool PreUnordered = false;
  if (FEXCore::CPU::X87CompareSqrt::CheckComparePreconditions(Frame, FCW, Quiet != 0, LeftClass, RightClass, PreUnordered)) {
    return Unordered;
  }

  const auto NumericLeft = CanonicalizePseudoDenormalForNumericCompare(Left);
  const auto NumericRight = CanonicalizePseudoDenormalForNumericCompare(Right);
  const auto Result = FEXCore::CPU::OpHandlers<FEXCore::IR::OP_F80CMP>::handle(
    FCW, ToGuestVector(NumericLeft), ToGuestVector(NumericRight), Frame);
  FEXCore::CPU::X87CompareSqrt::RecordCompareDenormalIfOrdered(Frame, FCW, (Result & Unordered) != 0, LeftClass, RightClass);
  return Result;
}
