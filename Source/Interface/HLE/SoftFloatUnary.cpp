// SPDX-License-Identifier: MIT
#include "FEXWasm/SoftFloatUnary.h"

#include "Interface/Core/Interpreter/Fallbacks/F80Fallbacks.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Utils/LogManager.h>

#include <array>
#include <bit>
#include <cstdint>
#include <type_traits>

namespace FEXCore::CPU {
namespace {
  using GuestVector = FEXCore::VectorRegType;
  using GuestFrame = FEXCore::Core::CpuStateFrame;

  static_assert(sizeof(WasmSoftFloatVector) == 16);
  static_assert(sizeof(GuestVector) == 16);
  static_assert(std::is_trivially_copyable_v<WasmSoftFloatVector>);
  static_assert(std::is_trivially_copyable_v<GuestVector>);
  static_assert(std::endian::native == std::endian::little, "The FEX x87 SoftFloat bridge requires the little-endian FEX guest vector "
                                                            "layout");

  void RequireValidFrame(GuestFrame* Frame) {
    if (Frame == nullptr) {
      ERROR_AND_DIE_FMT("FEXWasmSoftFloatUnary called without a CPU state frame");
    }
    if (Frame->Thread == nullptr) {
      ERROR_AND_DIE_FMT("FEXWasmSoftFloatUnary called without an active FEX thread");
    }
  }

  GuestVector ToGuestVector(WasmSoftFloatVector Value) {
    return std::bit_cast<GuestVector>(Value);
  }

  WasmSoftFloatVector ToWasmVector(GuestVector Value) {
    std::array<uint64_t, 2> Words = std::bit_cast<std::array<uint64_t, 2>>(Value);
    // The x87 scalar payload occupies the low 10 bytes (either extFloat80_t or
    // the packed-BCD payload from FBSTP). Clear the upper six padding bytes.
    Words[1] &= 0xffff;
    return std::bit_cast<WasmSoftFloatVector>(Words);
  }

  std::array<uint32_t, 4> ToWords(WasmSoftFloatVector Value) {
    return std::bit_cast<std::array<uint32_t, 4>>(Value);
  }

  bool IsX87Zero(WasmSoftFloatVector Value) {
    const auto Words = ToWords(Value);
    return Words[0] == 0 && Words[1] == 0 && (Words[2] & 0x7fff) == 0;
  }

  WasmSoftFloatVector FromWords(const std::array<uint32_t, 4>& Words) {
    return std::bit_cast<WasmSoftFloatVector>(Words);
  }

  double ToDouble(WasmSoftFloatVector Value) {
    const auto Words = ToWords(Value);
    const uint64_t Bits = uint64_t {Words[0]} | (uint64_t {Words[1]} << 32);
    return std::bit_cast<double>(Bits);
  }

  WasmSoftFloatVector FromDouble(double Value) {
    const uint64_t Bits = std::bit_cast<uint64_t>(Value);
    return FromWords({static_cast<uint32_t>(Bits), static_cast<uint32_t>(Bits >> 32), 0, 0});
  }

  [[noreturn]] void UnknownOperation(uint32_t Operation) {
    ERROR_AND_DIE_FMT("Unknown Wasm x87 unary operation {}", Operation);
  }
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY WasmSoftFloatVector FEXWasmSoftFloatUnary(GuestFrame* Frame, uint32_t Operation, WasmSoftFloatVector Value) {
  RequireValidFrame(Frame);
  const uint16_t FCW = Frame->State.FCW;
  const GuestVector Source = ToGuestVector(Value);
  GuestVector Result {};

  switch (static_cast<WasmSoftFloatUnaryOperation>(Operation)) {
  case WasmSoftFloatUnaryOperation::Sqrt: Result = OpHandlers<IR::OP_F80SQRT>::handle(FCW, Source, Frame); break;
  case WasmSoftFloatUnaryOperation::Round: Result = OpHandlers<IR::OP_F80ROUND>::handle(FCW, Source, Frame); break;
  case WasmSoftFloatUnaryOperation::XtractExponent: Result = OpHandlers<IR::OP_F80XTRACT_EXP>::handle(FCW, Source, Frame); break;
  case WasmSoftFloatUnaryOperation::XtractSignificand: Result = OpHandlers<IR::OP_F80XTRACT_SIG>::handle(FCW, Source, Frame); break;
  case WasmSoftFloatUnaryOperation::F2XM1: Result = OpHandlers<IR::OP_F80F2XM1>::handle(FCW, Source, Frame); break;
  case WasmSoftFloatUnaryOperation::Sin:
    // The generic sine fallback can lose the sign of an exact zero.
    if (IsX87Zero(Value)) {
      return ToWasmVector(Source);
    }
    Result = OpHandlers<IR::OP_F80SIN>::handle(FCW, Source, Frame);
    break;
  case WasmSoftFloatUnaryOperation::Cos: Result = OpHandlers<IR::OP_F80COS>::handle(FCW, Source, Frame); break;
  case WasmSoftFloatUnaryOperation::Tan: Result = OpHandlers<IR::OP_F80TAN>::handle(FCW, Source, Frame); break;
  case WasmSoftFloatUnaryOperation::BCDLoad: Result = OpHandlers<IR::OP_F80BCDLOAD>::handle(FCW, Source, Frame); break;
  case WasmSoftFloatUnaryOperation::BCDStore: Result = OpHandlers<IR::OP_F80BCDSTORE>::handle(FCW, Source, Frame); break;
  case WasmSoftFloatUnaryOperation::ReducedSin: return FromDouble(OpHandlers<IR::OP_F64SIN>::handle(ToDouble(Value), Frame));
  case WasmSoftFloatUnaryOperation::ReducedCos: return FromDouble(OpHandlers<IR::OP_F64COS>::handle(ToDouble(Value), Frame));
  case WasmSoftFloatUnaryOperation::ReducedTan: return FromDouble(OpHandlers<IR::OP_F64TAN>::handle(ToDouble(Value), Frame));
  case WasmSoftFloatUnaryOperation::ReducedF2XM1: return FromDouble(OpHandlers<IR::OP_F64F2XM1>::handle(ToDouble(Value), Frame));
  case WasmSoftFloatUnaryOperation::ReducedSinCos: {
    const VectorScalarF64Pair Pair = OpHandlers<IR::OP_F64SINCOS>::handle(ToDouble(Value), Frame);
    const std::array<uint64_t, 2> Words {std::bit_cast<uint64_t>(Pair.val[0]), std::bit_cast<uint64_t>(Pair.val[1])};
    return std::bit_cast<WasmSoftFloatVector>(Words);
  }
  default: UnknownOperation(Operation);
  }

  return ToWasmVector(Result);
}
} // namespace FEXCore::CPU
