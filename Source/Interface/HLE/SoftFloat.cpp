// SPDX-License-Identifier: MIT
#include "FEXWasm/SoftFloat.h"

#include "Interface/Core/Interpreter/Fallbacks/F80Fallbacks.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Utils/LogManager.h>

#include <array>
#include <bit>
#include <cstdint>
#include <type_traits>

extern "C" {
float128_t cephes_f128_atan2l(float128_t y, float128_t x);
float128_t cephes_f128_log2l(float128_t x);
}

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

  void RequireValidFrame(GuestFrame* Frame, const char* Operation) {
    if (!Frame) {
      ERROR_AND_DIE_FMT("{} called without a CPU state frame", Operation);
    }
    if (!Frame->Thread) {
      ERROR_AND_DIE_FMT("{} called without an active FEX thread", Operation);
    }
  }

  GuestVector ToGuestVector(WasmSoftFloatVector Value) {
    return std::bit_cast<GuestVector>(Value);
  }

  WasmSoftFloatVector ToWasmVector(GuestVector Value) {
    std::array<uint64_t, 2> Words = std::bit_cast<std::array<uint64_t, 2>>(Value);
    // extFloat80_t occupies 10 bytes. The upper six bytes are vector padding,
    // not part of the value, and must not leak into the Wasm ABI.
    Words[1] &= 0xffff;
    return std::bit_cast<WasmSoftFloatVector>(Words);
  }

  std::array<uint32_t, 4> ToWords(WasmSoftFloatVector Value) {
    return std::bit_cast<std::array<uint32_t, 4>>(Value);
  }

  WasmSoftFloatVector FromWords(const std::array<uint32_t, 4>& Words) {
    return std::bit_cast<WasmSoftFloatVector>(Words);
  }

  bool IsUnsupportedExt80(WasmSoftFloatVector Value) {
    const auto Words = ToWords(Value);
    return (Words[2] & 0x7fff) != 0 && (Words[1] & 0x8000'0000u) == 0;
  }

  bool IsDenormalExt80(WasmSoftFloatVector Value) {
    const auto Words = ToWords(Value);
    return (Words[2] & 0x7fff) == 0 && (Words[0] | Words[1]) != 0;
  }

  bool IsZeroExt80(WasmSoftFloatVector Value) {
    const auto Words = ToWords(Value);
    return (Words[2] & 0x7fff) == 0 && (Words[0] | Words[1]) == 0;
  }

  bool IsInfExt80(WasmSoftFloatVector Value) {
    const auto Words = ToWords(Value);
    return (Words[2] & 0x7fff) == 0x7fff && Words[0] == 0 && Words[1] == 0x8000'0000u;
  }

  bool IsNaNExt80(WasmSoftFloatVector Value) {
    const auto Words = ToWords(Value);
    return (Words[2] & 0x7fff) == 0x7fff && ((Words[1] & 0x7fff'ffffu) | Words[0]) != 0;
  }

  uint8_t SignExt80(WasmSoftFloatVector Value) {
    return static_cast<uint8_t>((ToWords(Value)[2] >> 15) & 1u);
  }

  GuestVector IndefiniteExt80() {
    return X80SoftFloat(1, 0x7fff, UINT64_C(0xc000000000000000));
  }

  GuestVector EvalFyl2x(uint16_t FCW, WasmSoftFloatVector Left, WasmSoftFloatVector Right, GuestFrame* Frame) {
    if (IsUnsupportedExt80(Left) || IsUnsupportedExt80(Right)) {
      Frame->State.flags[FEXCore::X86State::X87FLAG_IE_LOC] = 1;
      return IndefiniteExt80();
    }
    if (IsNaNExt80(Left) || IsNaNExt80(Right)) {
      ScopedSoftFloatState State {FCW, Frame, true};
      return X80SoftFloat(extF80_add(&State.State, X80SoftFloat(ToGuestVector(Left)), X80SoftFloat(ToGuestVector(Right))));
    }
    const uint8_t XSign = SignExt80(Left);
    const uint8_t YSign = SignExt80(Right);
    if (IsZeroExt80(Left)) {
      if (IsZeroExt80(Right)) {
        Frame->State.flags[FEXCore::X86State::X87FLAG_IE_LOC] = 1;
        return IndefiniteExt80();
      }
      Frame->State.flags[FEXCore::X86State::X87FLAG_ZE_LOC] = 1;
      return X80SoftFloat(YSign ^ 1u, 0x7fff, UINT64_C(0x8000000000000000));
    }
    if (XSign != 0) {
      Frame->State.flags[FEXCore::X86State::X87FLAG_IE_LOC] = 1;
      return IndefiniteExt80();
    }
    if (IsInfExt80(Left)) {
      if (IsZeroExt80(Right)) {
        Frame->State.flags[FEXCore::X86State::X87FLAG_IE_LOC] = 1;
        return IndefiniteExt80();
      }
      return X80SoftFloat(YSign, 0x7fff, UINT64_C(0x8000000000000000));
    }
    const auto Words = ToWords(Left);
    const bool XIsOne = (Words[2] & 0x7fff) == 0x3fff && Words[0] == 0 && Words[1] == 0x8000'0000u;
    if (XIsOne && IsInfExt80(Right)) {
      Frame->State.flags[FEXCore::X86State::X87FLAG_IE_LOC] = 1;
      return IndefiniteExt80();
    }
    // Call cephes_f128_log2l directly (non-tail) to avoid Wasm64 -mtail-call
    // clobbering indirect float128_t stack arguments in Impl.cpp wrappers.
    ScopedSoftFloatState State {FCW, Frame, true};
    const X80SoftFloat X80Left {ToGuestVector(Left)};
    const X80SoftFloat X80Right {ToGuestVector(Right)};
    const float128_t Src1_d = X80Left.ToFMax(&State.State);
    const float128_t Src2_d = X80Right.ToFMax(&State.State);
    const float128_t Tmp = f128_mul(&State.State, Src2_d, cephes_f128_log2l(Src1_d));
    return X80SoftFloat(&State.State, Tmp);
  }

  GuestVector EvalFyl2xp1(uint16_t FCW, WasmSoftFloatVector Left, WasmSoftFloatVector Right, GuestFrame* Frame) {
    if (IsUnsupportedExt80(Left) || IsUnsupportedExt80(Right)) {
      Frame->State.flags[FEXCore::X86State::X87FLAG_IE_LOC] = 1;
      return IndefiniteExt80();
    }
    if (IsNaNExt80(Left) || IsNaNExt80(Right)) {
      ScopedSoftFloatState State {FCW, Frame, true};
      return X80SoftFloat(extF80_add(&State.State, X80SoftFloat(ToGuestVector(Left)), X80SoftFloat(ToGuestVector(Right))));
    }
    if (IsZeroExt80(Left)) {
      if (IsInfExt80(Right)) {
        Frame->State.flags[FEXCore::X86State::X87FLAG_IE_LOC] = 1;
        return IndefiniteExt80();
      }
      return X80SoftFloat(SignExt80(Left) ^ SignExt80(Right), 0, 0);
    }
    ScopedSoftFloatState State {FCW, Frame, true};
    const X80SoftFloat One {&State.State, 1.0};
    const X80SoftFloat Shifted = X80SoftFloat::FADD(&State.State, ToGuestVector(Left), One);
    const X80SoftFloat X80Right {ToGuestVector(Right)};
    const float128_t Src1_d = Shifted.ToFMax(&State.State);
    const float128_t Src2_d = X80Right.ToFMax(&State.State);
    const float128_t Tmp = f128_mul(&State.State, Src2_d, cephes_f128_log2l(Src1_d));
    return X80SoftFloat(&State.State, Tmp);
  }

  GuestVector EvalAtan(uint16_t FCW, WasmSoftFloatVector Left, WasmSoftFloatVector Right, GuestFrame* Frame) {
    if (IsUnsupportedExt80(Left) || IsUnsupportedExt80(Right)) {
      Frame->State.flags[FEXCore::X86State::X87FLAG_IE_LOC] = 1;
      return IndefiniteExt80();
    }
    if (IsNaNExt80(Left) || IsNaNExt80(Right)) {
      ScopedSoftFloatState State {FCW, Frame, true};
      return X80SoftFloat(extF80_add(&State.State, X80SoftFloat(ToGuestVector(Left)), X80SoftFloat(ToGuestVector(Right))));
    }
    if (IsZeroExt80(Left) && IsZeroExt80(Right)) {
      const uint8_t YSign = SignExt80(Left);
      if (SignExt80(Right) == 0) {
        return X80SoftFloat(YSign, 0, 0);
      }
      Frame->State.flags[FEXCore::X86State::X87FLAG_PE_LOC] = 1;
      return X80SoftFloat(YSign, 0x4000, UINT64_C(0xc90fdaa22168c235));
    }
    // Call cephes_f128_atan2l directly (non-tail) to avoid Wasm64 -mtail-call
    // clobbering indirect float128_t stack arguments in Impl.cpp wrappers.
    ScopedSoftFloatState State {FCW, Frame, true};
    const X80SoftFloat X80Left {ToGuestVector(Left)};
    const X80SoftFloat X80Right {ToGuestVector(Right)};
    const float128_t Src1_d = X80Left.ToFMax(&State.State);
    const float128_t Src2_d = X80Right.ToFMax(&State.State);
    const float128_t Tmp = cephes_f128_atan2l(Src1_d, Src2_d);
    return X80SoftFloat(&State.State, Tmp);
  }

  bool IsOrderedExt80(WasmSoftFloatVector Value) {
    const auto Words = ToWords(Value);
    const bool NaN = (Words[2] & 0x7fff) == 0x7fff && ((Words[1] & 0x7fff'ffffu) | Words[0]) != 0;
    return !NaN && !IsUnsupportedExt80(Value);
  }

  // FSCALE truncates ST(1) without reporting inexact. Once its magnitude
  // reaches 65536, the scale is outside the range of every finite ST(0).
  int TruncatedExt80Scale(const X80SoftFloat& Value) {
    constexpr int Bias = 0x3fff;
    const int Exponent = static_cast<int>(Value.Top.Exponent) - Bias;
    if (Exponent < 0) {
      return 0;
    }
    const int Magnitude = Exponent >= 16 ? 65536 : static_cast<int>(Value.Significand >> (63 - Exponent));
    return Value.Top.Sign ? -Magnitude : Magnitude;
  }

  GuestVector ScaleFiniteExt80(GuestFrame* Frame, X80SoftFloat Value, const X80SoftFloat& Scale) {
    constexpr uint64_t IntegerBit = uint64_t {1} << 63;
    constexpr int Bias = 0x3fff;
    constexpr int InfinityExponent = 0x7fff;
    if (Value.Significand == 0) {
      return Value;
    }

    int Exponent = Value.Top.Exponent;
    if (Exponent == 0) {
      const int Shift = std::countl_zero(Value.Significand);
      Value.Significand <<= Shift;
      Exponent = 1 - Shift;
    }
    Exponent += TruncatedExt80Scale(Scale);
    const auto Sign = Value.Top.Sign;
    if (Exponent > 0 && Exponent < InfinityExponent) {
      return X80SoftFloat(Sign, Exponent, Value.Significand);
    }

    // Both multiplication inputs are normal. SoftFloat then rounds the
    // scaled result once, including directed overflow and tiny results.
    X80SoftFloat Factor;
    if (Exponent >= InfinityExponent) {
      Value = X80SoftFloat(Sign, InfinityExponent - 1, IntegerBit);
      Factor = X80SoftFloat(0, Bias + 1, IntegerBit);
    } else if (Exponent <= -64) {
      Value = X80SoftFloat(Sign, 1, IntegerBit);
      Factor = X80SoftFloat(0, 1, IntegerBit);
    } else {
      Value = X80SoftFloat(Sign, Exponent + 64, Value.Significand);
      Factor = X80SoftFloat(0, Bias - 64, IntegerBit);
    }
    ScopedSoftFloatState State {Frame->State.FCW, Frame, true};
    return X80SoftFloat(extF80_mul(&State.State, Value, Factor));
  }

  GuestVector ScaleWithMaskedExceptions(GuestFrame* Frame, WasmSoftFloatVector Left, WasmSoftFloatVector Right) {
    constexpr uint64_t IntegerBit = uint64_t {1} << 63;
    constexpr uint16_t InfinityExponent = 0x7fff;
    const X80SoftFloat Value {ToGuestVector(Left)};
    const X80SoftFloat Scale {ToGuestVector(Right)};
    const bool ValueInfinity = Value.Top.Exponent == InfinityExponent && Value.Significand == IntegerBit;
    const bool ScaleInfinity = Scale.Top.Exponent == InfinityExponent && Scale.Significand == IntegerBit;
    const bool ValueZero = Value.Top.Exponent == 0 && Value.Significand == 0;

    if (IsUnsupportedExt80(Left) || IsUnsupportedExt80(Right) ||
        (ScaleInfinity && (Scale.Top.Sign ? ValueInfinity : ValueZero))) {
      Frame->State.flags[FEXCore::X86State::X87FLAG_IE_LOC] = 1;
      return X80SoftFloat(1, InfinityExponent, IntegerBit | (IntegerBit >> 1));
    }
    if ((Value.Top.Exponent == InfinityExponent && !ValueInfinity) ||
        (Scale.Top.Exponent == InfinityExponent && !ScaleInfinity)) {
      // Use SoftFloat's x87 NaN propagation on the original operands.
      ScopedSoftFloatState State {Frame->State.FCW, Frame, true};
      return X80SoftFloat(extF80_mul(&State.State, Value, Scale));
    }
    if (IsDenormalExt80(Left) || IsDenormalExt80(Right)) {
      Frame->State.flags[FEXCore::X86State::X87FLAG_DE_LOC] = 1;
    }
    if (ScaleInfinity) {
      return Scale.Top.Sign ? X80SoftFloat(Value.Top.Sign, 0, 0) :
                             X80SoftFloat(Value.Top.Sign, InfinityExponent, IntegerBit);
    }
    if (ValueInfinity) {
      return Value;
    }
    return ScaleFiniteExt80(Frame, Value, Scale);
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

  void RecordDenormalLoad(GuestFrame* Frame, uint16_t FCW) {
    Frame->State.flags[FEXCore::X86State::X87FLAG_DE_LOC] = 1;
    // FLD still pushes its converted value when DM is clear; a later waiting
    // instruction delivers the pending exception through the normal gate.
    if ((FCW & 2) == 0) {
      Frame->State.flags[FEXCore::X86State::X87FLAG_ES_LOC] = 1;
      Frame->State.flags[FEXCore::X86State::X87FLAG_B_LOC] = 1;
    }
  }

  [[noreturn]] void UnknownOperation(const char* Kind, uint32_t Operation) {
    ERROR_AND_DIE_FMT("Unknown Wasm {} operation {}", Kind, Operation);
  }
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY WasmSoftFloatVector FEXWasmSoftFloatBinary(FEXCore::Core::CpuStateFrame* Frame, uint32_t Operation,
                                                                             WasmSoftFloatVector Left, WasmSoftFloatVector Right) {
  RequireValidFrame(Frame, "FEXWasmSoftFloatBinary");
  const uint16_t FCW = Frame->State.FCW;
  const GuestVector LHS = ToGuestVector(Left);
  const GuestVector RHS = ToGuestVector(Right);
  GuestVector Result {};
  const auto BinaryOperation = static_cast<WasmSoftFloatBinary>(Operation);

  if ((BinaryOperation == WasmSoftFloatBinary::Add || BinaryOperation == WasmSoftFloatBinary::Subtract ||
       BinaryOperation == WasmSoftFloatBinary::Multiply || BinaryOperation == WasmSoftFloatBinary::Divide) &&
      (FCW & 1) != 0 && (IsUnsupportedExt80(Left) || IsUnsupportedExt80(Right))) {
    // Masked invalid on an unsupported x87 encoding returns the negative
    // indefinite for the basic arithmetic operations.
    Frame->State.flags[FEXCore::X86State::X87FLAG_IE_LOC] = 1;
    return FromWords({0, 0xc000'0000u, 0xffff, 0});
  }

  switch (BinaryOperation) {
  case WasmSoftFloatBinary::Add:
    Result = OpHandlers<IR::OP_F80ADD>::handle(FCW, LHS, RHS, Frame);
    break;
  case WasmSoftFloatBinary::Subtract: Result = OpHandlers<IR::OP_F80SUB>::handle(FCW, LHS, RHS, Frame); break;
  case WasmSoftFloatBinary::Multiply:
    Result = OpHandlers<IR::OP_F80MUL>::handle(FCW, LHS, RHS, Frame);
    break;
  case WasmSoftFloatBinary::Divide: Result = OpHandlers<IR::OP_F80DIV>::handle(FCW, LHS, RHS, Frame); break;
  case WasmSoftFloatBinary::Scale: {
    if ((FCW & 0x3f) == 0x3f) {
      Result = ScaleWithMaskedExceptions(Frame, Left, Right);
    } else {
      Result = OpHandlers<IR::OP_F80SCALE>::handle(FCW, LHS, RHS, Frame);
    }
    break;
  }
  case WasmSoftFloatBinary::Fyl2x: Result = EvalFyl2x(FCW, Left, Right, Frame); break;
  case WasmSoftFloatBinary::Fyl2xp1: Result = EvalFyl2xp1(FCW, Left, Right, Frame); break;
  case WasmSoftFloatBinary::Atan: Result = EvalAtan(FCW, Left, Right, Frame); break;
  case WasmSoftFloatBinary::Fprem: Result = OpHandlers<IR::OP_F80FPREM>::handle(FCW, LHS, RHS, Frame); break;
  case WasmSoftFloatBinary::Fprem1: Result = OpHandlers<IR::OP_F80FPREM1>::handle(FCW, LHS, RHS, Frame); break;
  case WasmSoftFloatBinary::ReducedAtan: return FromDouble(OpHandlers<IR::OP_F64ATAN>::handle(ToDouble(Left), ToDouble(Right), Frame));
  case WasmSoftFloatBinary::ReducedFprem: return FromDouble(OpHandlers<IR::OP_F64FPREM>::handle(ToDouble(Left), ToDouble(Right), Frame));
  case WasmSoftFloatBinary::ReducedFprem1: return FromDouble(OpHandlers<IR::OP_F64FPREM1>::handle(ToDouble(Left), ToDouble(Right), Frame));
  case WasmSoftFloatBinary::ReducedScale: return FromDouble(OpHandlers<IR::OP_F64SCALE>::handle(ToDouble(Left), ToDouble(Right), Frame));
  case WasmSoftFloatBinary::ReducedFyl2x: return FromDouble(OpHandlers<IR::OP_F64FYL2X>::handle(ToDouble(Left), ToDouble(Right), Frame));
  case WasmSoftFloatBinary::ReducedFyl2xp1:
    return FromDouble(OpHandlers<IR::OP_F64FYL2XP1>::handle(ToDouble(Left), ToDouble(Right), Frame));
  default: UnknownOperation("x87 binary", Operation);
  }

  // The four basic arithmetic operations raise masked DE for either denormal
  // operand when both inputs are ordered. Infinity still qualifies; NaNs and
  // unsupported encodings take precedence. FDIV consumes Left as numerator
  // and Right as denominator; a denormal numerator divided by zero reports
  // ZE without DE.
  const bool BasicArithmetic = BinaryOperation == WasmSoftFloatBinary::Add ||
                               BinaryOperation == WasmSoftFloatBinary::Subtract ||
                               BinaryOperation == WasmSoftFloatBinary::Multiply ||
                               BinaryOperation == WasmSoftFloatBinary::Divide;
  const bool DivideByZeroPrecedence = BinaryOperation == WasmSoftFloatBinary::Divide &&
                                      IsDenormalExt80(Left) && IsZeroExt80(Right);
  if (BasicArithmetic && (FCW & 2) != 0 && !DivideByZeroPrecedence &&
      (IsDenormalExt80(Left) || IsDenormalExt80(Right)) && IsOrderedExt80(Left) && IsOrderedExt80(Right)) {
    Frame->State.flags[FEXCore::X86State::X87FLAG_DE_LOC] = 1;
  }

  return ToWasmVector(Result);
}

extern "C" FEX_DEFAULT_VISIBILITY WasmSoftFloatVector FEXWasmSoftFloatConvert(FEXCore::Core::CpuStateFrame* Frame, uint32_t Operation,
                                                                              WasmSoftFloatVector Value) {
  RequireValidFrame(Frame, "FEXWasmSoftFloatConvert");
  const uint16_t FCW = Frame->State.FCW;

  const auto Conversion = static_cast<WasmSoftFloatConversion>(Operation);
  switch (Conversion) {
  case WasmSoftFloatConversion::FLDFromFloat32:
  case WasmSoftFloatConversion::FromFloat32: {
    const uint32_t InputBits = ToWords(Value)[0];
    const float Input = std::bit_cast<float>(InputBits);
    const GuestVector Result = OpHandlers<IR::OP_F80CVTTO>::handle4(FCW, Input, Frame);
    if (Conversion == WasmSoftFloatConversion::FLDFromFloat32 &&
        (InputBits & 0x7f800000u) == 0 && (InputBits & 0x007fffffu) != 0) {
      RecordDenormalLoad(Frame, FCW);
    }
    return ToWasmVector(Result);
  }
  case WasmSoftFloatConversion::FLDFromFloat64:
  case WasmSoftFloatConversion::FromFloat64: {
    const auto Words = ToWords(Value);
    const uint64_t InputBits = uint64_t {Words[0]} | (uint64_t {Words[1]} << 32);
    const double Input = std::bit_cast<double>(InputBits);
    const GuestVector Result = OpHandlers<IR::OP_F80CVTTO>::handle8(FCW, Input, Frame);
    if (Conversion == WasmSoftFloatConversion::FLDFromFloat64 &&
        (InputBits & UINT64_C(0x7ff0000000000000)) == 0 &&
        (InputBits & UINT64_C(0x000fffffffffffff)) != 0) {
      RecordDenormalLoad(Frame, FCW);
    }
    return ToWasmVector(Result);
  }
  case WasmSoftFloatConversion::ToFloat32: {
    const GuestVector Input = ToGuestVector(Value);
    const float Result = OpHandlers<IR::OP_F80CVT>::handle4(FCW, Input, Frame);
    return FromWords({std::bit_cast<uint32_t>(Result), 0, 0, 0});
  }
  case WasmSoftFloatConversion::ToFloat64: {
    const GuestVector Input = ToGuestVector(Value);
    const double Result = OpHandlers<IR::OP_F80CVT>::handle8(FCW, Input, Frame);
    const uint64_t ResultBits = std::bit_cast<uint64_t>(Result);
    return FromWords({static_cast<uint32_t>(ResultBits), static_cast<uint32_t>(ResultBits >> 32), 0, 0});
  }
  default: UnknownOperation("x87 conversion", Operation);
  }
}
} // namespace FEXCore::CPU
