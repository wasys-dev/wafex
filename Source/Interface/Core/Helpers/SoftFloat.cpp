// SPDX-License-Identifier: MIT
#include "Interface/Core/Helpers/SoftFloat.h"
#include "X87BinaryEdgeState.h"
#include "X87BinaryUnmaskedScale.h"
#include "X87IntegerEdgeState.h"
#include "X87PremExtractState.h"
#include "X87ScaleState.h"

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

  X87ExtractValue ToExtractValue(WasmSoftFloatVector Value) {
    const auto Words = ToWords(Value);
    return {uint64_t {Words[0]} | (uint64_t {Words[1]} << 32), static_cast<uint16_t>(Words[2])};
  }

  GuestVector FromExtractValue(const X87ExtractValue& Value) {
    return X80SoftFloat(static_cast<uint16_t>(Value.SignExponent >> 15), Value.SignExponent & 0x7fffu, Value.Significand);
  }

  X80SoftFloat NormalizePseudoDenormExt80(WasmSoftFloatVector Value) {
    // Intel x87 pseudo-denormals (exp == 0, integer bit == 1) evaluate as
    // normal exp == 1 after recording #DE; SoftFloat-3e extF80_to_f128 expects
    // exp == 0 inputs to have bit 63 == 0.
    X80SoftFloat X80 {ToGuestVector(Value)};
    if (X80.Top.Exponent == 0 && (X80.Significand >> 63) != 0) {
      X80.Top.Exponent = 1;
    }
    return X80;
  }

  bool CompareF128RoundAway(const float128_t& Exact, const X80SoftFloat& Rounded, const softfloat_state& BaseState,
                            bool& OutExactMatch) {
    OutExactMatch = false;
    if (Rounded.Top.Exponent == 0x7fff && (Rounded.Significand & UINT64_C(0x7fffffffffffffff)) != 0) {
      return false;
    }
    softfloat_state CmpState {};
    CmpState.detectTininess = BaseState.detectTininess;
    float128_t AbsExact = Exact;
    AbsExact.v[1] &= UINT64_C(0x7fffffffffffffff);
    float128_t AbsRounded = extF80_to_f128(&CmpState, Rounded);
    AbsRounded.v[1] &= UINT64_C(0x7fffffffffffffff);
    OutExactMatch = AbsExact.v[0] == AbsRounded.v[0] && AbsExact.v[1] == AbsRounded.v[1];
    return f128_lt(&CmpState, AbsExact, AbsRounded);
  }

  bool IsUnmaskedOeUeTrap(uint16_t FCW, uint8_t Flags, bool Trapped) {
    return Trapped && (((Flags & softfloat_flag_overflow) != 0 && (FCW & 0x0008u) == 0) ||
                       ((Flags & softfloat_flag_underflow) != 0 && (FCW & 0x0010u) == 0));
  }

  GuestVector EvalFyl2x(uint16_t FCW, WasmSoftFloatVector Left, WasmSoftFloatVector Right, GuestFrame* Frame) {
    using namespace FEXCore::X86State;
    Frame->State.flags[X87FLAG_C1_LOC] = 0;
    if (IsUnsupportedExt80(Left) || IsUnsupportedExt80(Right)) {
      X87Scale::RecordX87Flag(Frame, FCW, X87FLAG_IE_LOC, 0x0001);
      return IndefiniteExt80();
    }
    if (IsNaNExt80(Left) || IsNaNExt80(Right)) {
      ScopedSoftFloatState State {FCW, Frame, true};
      const GuestVector Result = X80SoftFloat(extF80_add(&State.State, X80SoftFloat(ToGuestVector(Left)), X80SoftFloat(ToGuestVector(Right))));
      X87UnaryEdge::SignalSoftFloatUnmasked(Frame, FCW, State.State.exceptionFlags);
      return Result;
    }
    const uint8_t XSign = SignExt80(Left);
    const uint8_t YSign = SignExt80(Right);
    if (IsZeroExt80(Left)) {
      if (IsZeroExt80(Right)) {
        X87Scale::RecordX87Flag(Frame, FCW, X87FLAG_IE_LOC, 0x0001);
        return IndefiniteExt80();
      }
      if (!IsInfExt80(Right)) {
        X87Scale::RecordX87Flag(Frame, FCW, X87FLAG_ZE_LOC, 0x0004);
      }
      return X80SoftFloat(YSign ^ 1u, 0x7fff, UINT64_C(0x8000000000000000));
    }
    if (XSign != 0) {
      X87Scale::RecordX87Flag(Frame, FCW, X87FLAG_IE_LOC, 0x0001);
      return IndefiniteExt80();
    }
    if (IsInfExt80(Left)) {
      if (IsZeroExt80(Right)) {
        X87Scale::RecordX87Flag(Frame, FCW, X87FLAG_IE_LOC, 0x0001);
        return IndefiniteExt80();
      }
      if (IsDenormalExt80(Right)) {
        X87Scale::RecordX87Flag(Frame, FCW, X87FLAG_DE_LOC, 0x0002);
      }
      return X80SoftFloat(YSign, 0x7fff, UINT64_C(0x8000000000000000));
    }
    const auto Words = ToWords(Left);
    const bool XIsOne = (Words[2] & 0x7fff) == 0x3fff && Words[0] == 0 && Words[1] == 0x8000'0000u;
    if (XIsOne && IsInfExt80(Right)) {
      X87Scale::RecordX87Flag(Frame, FCW, X87FLAG_IE_LOC, 0x0001);
      return IndefiniteExt80();
    }
    if (IsDenormalExt80(Left) || IsDenormalExt80(Right)) {
      X87Scale::RecordX87Flag(Frame, FCW, X87FLAG_DE_LOC, 0x0002);
    }
    // Call cephes_f128_log2l directly (non-tail) to avoid Wasm64 -mtail-call
    // clobbering indirect float128_t stack arguments in Impl.cpp wrappers.
    ScopedSoftFloatState State {FCW, Frame, true};
    const X80SoftFloat X80Left = NormalizePseudoDenormExt80(Left);
    const X80SoftFloat X80Right = NormalizePseudoDenormExt80(Right);
    const float128_t Src1_d = X80Left.ToFMax(&State.State);
    const float128_t Src2_d = X80Right.ToFMax(&State.State);
    const float128_t Tmp = f128_mul(&State.State, Src2_d, cephes_f128_log2l(Src1_d));
    if (!XIsOne && !IsZeroExt80(Right)) {
      // Intel x87 hardware raises PE on every finite FYL2X with x != 1.0 and y != 0.0,
      // including exact power-of-two results such as log2(2^-16382) = -16382.
      State.State.exceptionFlags |= softfloat_flag_inexact;
    }
    X80SoftFloat ResultX80(&State.State, Tmp);
    bool ExactMatch = false;
    bool RoundedUp = CompareF128RoundAway(Tmp, ResultX80, State.State, ExactMatch);
    // Intel x87 FYL2X evaluates log2(2^k) for k < 0 with a negative infinitesimal bias
    // (k - eps), so exact products y * k round away from zero on RN/RD(neg)/RU(pos) (C1=1)
    // and step 1 ULP toward zero on RTZ/RU(neg)/RD(pos) (C1=0).
    const bool IsNegPow2 = X80Left.Top.Exponent > 0 && X80Left.Top.Exponent < 0x3fffu &&
                           X80Left.Significand == UINT64_C(0x8000000000000000);
    if (ExactMatch && IsNegPow2 && !IsZeroExt80(Right) &&
        ResultX80.Top.Exponent > 0 && ResultX80.Top.Exponent < 0x7fffu) {
      const uint16_t RC = static_cast<uint16_t>((FCW >> 10) & 3u);
      const bool Neg = ResultX80.Top.Sign != 0;
      const bool RoundAway = RC == 0 || (RC == 1 && Neg) || (RC == 2 && !Neg);
      RoundedUp = RoundAway;
      if (!RoundAway) {
        if (ResultX80.Significand == UINT64_C(0x8000000000000000)) {
          if (ResultX80.Top.Exponent > 1) {
            --ResultX80.Top.Exponent;
            ResultX80.Significand = UINT64_C(0xffffffffffffffff);
          }
        } else {
          --ResultX80.Significand;
        }
      }
    }
    const uint8_t Flags = X87UnaryEdge::WithUnmaskedSubnormalUnderflow(
      FCW, State.State.exceptionFlags, ResultX80.Top.Exponent, ResultX80.Significand);
    const bool Trapped = X87UnaryEdge::SignalSoftFloatUnmasked(Frame, FCW, Flags);
    Frame->State.flags[X87FLAG_C1_LOC] = (!IsUnmaskedOeUeTrap(FCW, Flags, Trapped) && RoundedUp) ? 1 : 0;
    return GuestVector(ResultX80);
  }

  GuestVector EvalFyl2xp1(uint16_t FCW, WasmSoftFloatVector Left, WasmSoftFloatVector Right, GuestFrame* Frame) {
    using namespace FEXCore::X86State;
    Frame->State.flags[X87FLAG_C1_LOC] = 0;
    if (IsUnsupportedExt80(Left) || IsUnsupportedExt80(Right)) {
      X87Scale::RecordX87Flag(Frame, FCW, X87FLAG_IE_LOC, 0x0001);
      return IndefiniteExt80();
    }
    if (IsNaNExt80(Left) || IsNaNExt80(Right)) {
      ScopedSoftFloatState State {FCW, Frame, true};
      const GuestVector Result = X80SoftFloat(extF80_add(&State.State, X80SoftFloat(ToGuestVector(Left)), X80SoftFloat(ToGuestVector(Right))));
      X87UnaryEdge::SignalSoftFloatUnmasked(Frame, FCW, State.State.exceptionFlags);
      return Result;
    }
    if (IsZeroExt80(Left)) {
      if (IsInfExt80(Right)) {
        X87Scale::RecordX87Flag(Frame, FCW, X87FLAG_IE_LOC, 0x0001);
        return IndefiniteExt80();
      }
      if (IsDenormalExt80(Right)) {
        X87Scale::RecordX87Flag(Frame, FCW, X87FLAG_DE_LOC, 0x0002);
      }
      return X80SoftFloat(SignExt80(Left) ^ SignExt80(Right), 0, 0);
    }
    if (IsInfExt80(Left)) {
      if (SignExt80(Left) != 0) {
        X87Scale::RecordX87Flag(Frame, FCW, X87FLAG_IE_LOC, 0x0001);
        return IndefiniteExt80();
      }
      if (IsZeroExt80(Right)) {
        X87Scale::RecordX87Flag(Frame, FCW, X87FLAG_IE_LOC, 0x0001);
        return IndefiniteExt80();
      }
      if (IsDenormalExt80(Right)) {
        X87Scale::RecordX87Flag(Frame, FCW, X87FLAG_DE_LOC, 0x0002);
      }
      return X80SoftFloat(SignExt80(Right), 0x7fff, UINT64_C(0x8000000000000000));
    }
    const auto LeftWords = ToWords(Left);
    const bool XIsNegOne = LeftWords[2] == 0xbfffu && LeftWords[0] == 0 && LeftWords[1] == 0x8000'0000u;
    if (XIsNegOne) {
      if (IsZeroExt80(Right)) {
        X87Scale::RecordX87Flag(Frame, FCW, X87FLAG_IE_LOC, 0x0001);
        return IndefiniteExt80();
      }
      if (IsDenormalExt80(Right)) {
        X87Scale::RecordX87Flag(Frame, FCW, X87FLAG_DE_LOC, 0x0002);
      }
      if (!IsInfExt80(Right)) {
        X87Scale::RecordX87Flag(Frame, FCW, X87FLAG_ZE_LOC, 0x0004);
      }
      return X80SoftFloat(SignExt80(Right) ^ 1u, 0x7fff, UINT64_C(0x8000000000000000));
    }
    // Check x < -1.0 (Sign=1 and |x| > 1.0) so log2(1 + x) raises IE + ES/B.
    const uint16_t LeftExp = static_cast<uint16_t>(LeftWords[2] & 0x7fffu);
    if (SignExt80(Left) != 0 &&
        (LeftExp > 0x3fffu || (LeftExp == 0x3fffu && (LeftWords[0] != 0 || LeftWords[1] > 0x8000'0000u)))) {
      X87Scale::RecordX87Flag(Frame, FCW, X87FLAG_IE_LOC, 0x0001);
      return IndefiniteExt80();
    }
    if (IsDenormalExt80(Left) || IsDenormalExt80(Right)) {
      X87Scale::RecordX87Flag(Frame, FCW, X87FLAG_DE_LOC, 0x0002);
    }
    ScopedSoftFloatState State {FCW, Frame, true};
    softfloat_state Working = State.State;
    Working.roundingMode = softfloat_round_near_even;
    const X80SoftFloat X80Left = NormalizePseudoDenormExt80(Left);
    const X80SoftFloat X80Right = NormalizePseudoDenormExt80(Right);
    const float128_t Src1_d = X80Left.ToFMax(&Working);
    const float128_t Src2_d = X80Right.ToFMax(&Working);
    float128_t Tmp {};
    constexpr uint16_t SmallFyl2xp1Exponent = 0x3fffu - 24u;
    if (LeftExp < SmallFyl2xp1Exponent) {
      constexpr float128_t Log2e {{0xe1777d0ffda0d23aULL, 0x3fff71547652b82fULL}};
      constexpr float128_t One {{0x0ULL, 0x3fff000000000000ULL}};
      constexpr float128_t NegHalf {{0x0ULL, 0xbffe000000000000ULL}};
      constexpr float128_t Third {{0x5555555555555555ULL, 0x3ffd555555555555ULL}};
      constexpr float128_t NegQuarter {{0x0ULL, 0xbffd000000000000ULL}};
      constexpr float128_t Fifth {{0x999999999999999aULL, 0x3ffc999999999999ULL}};
      float128_t Poly = Fifth;
      Poly = f128_add(&Working, f128_mul(&Working, Src1_d, Poly), NegQuarter);
      Poly = f128_add(&Working, f128_mul(&Working, Src1_d, Poly), Third);
      Poly = f128_add(&Working, f128_mul(&Working, Src1_d, Poly), NegHalf);
      Poly = f128_add(&Working, f128_mul(&Working, Src1_d, Poly), One);
      const float128_t Scaled = f128_mul(&Working, Src2_d, Src1_d);
      Tmp = f128_mul(&Working, f128_mul(&Working, Scaled, Poly), Log2e);
      if (!IsZeroExt80(Right)) {
        State.State.exceptionFlags |= softfloat_flag_inexact;
      }
    } else {
      constexpr float128_t One {{0x0ULL, 0x3fff000000000000ULL}};
      const float128_t Shifted = f128_add(&Working, One, Src1_d);
      Tmp = f128_mul(&Working, Src2_d, cephes_f128_log2l(Shifted));
      State.State.exceptionFlags |= Working.exceptionFlags;
    }
    const X80SoftFloat ResultX80(&State.State, Tmp);
    bool ExactMatch = false;
    const bool RoundedUp = CompareF128RoundAway(Tmp, ResultX80, State.State, ExactMatch);
    const uint8_t Flags = X87UnaryEdge::WithUnmaskedSubnormalUnderflow(
      FCW, State.State.exceptionFlags, ResultX80.Top.Exponent, ResultX80.Significand);
    const bool Trapped = X87UnaryEdge::SignalSoftFloatUnmasked(Frame, FCW, Flags);
    Frame->State.flags[X87FLAG_C1_LOC] = (!IsUnmaskedOeUeTrap(FCW, Flags, Trapped) && RoundedUp) ? 1 : 0;
    return GuestVector(ResultX80);
  }

  GuestVector EvalAtan(uint16_t FCW, WasmSoftFloatVector Left, WasmSoftFloatVector Right, GuestFrame* Frame) {
    using namespace FEXCore::X86State;
    if (IsUnsupportedExt80(Left) || IsUnsupportedExt80(Right)) {
      X87Scale::RecordX87Flag(Frame, FCW, X87FLAG_IE_LOC, 0x0001);
      return IndefiniteExt80();
    }
    if (IsNaNExt80(Left) || IsNaNExt80(Right)) {
      ScopedSoftFloatState State {FCW, Frame, true};
      const GuestVector Result = X80SoftFloat(extF80_add(&State.State, X80SoftFloat(ToGuestVector(Left)), X80SoftFloat(ToGuestVector(Right))));
      X87UnaryEdge::SignalSoftFloatUnmasked(Frame, FCW, State.State.exceptionFlags);
      return Result;
    }
    if (IsDenormalExt80(Left) || IsDenormalExt80(Right)) {
      X87Scale::RecordX87Flag(Frame, FCW, X87FLAG_DE_LOC, 0x0002);
    }
    const uint8_t YSign = SignExt80(Left);
    const uint8_t XSign = SignExt80(Right);
    const bool YZero = IsZeroExt80(Left);
    const bool XZero = IsZeroExt80(Right);
    const bool YInf = IsInfExt80(Left);
    const bool XInf = IsInfExt80(Right);
    const uint16_t RC = static_cast<uint16_t>((FCW >> 10) & 3u);
    const bool RoundAway = RC == 0 || (RC == 1 && YSign != 0) || (RC == 2 && YSign == 0);
    auto RecordPE = [&]() {
      Frame->State.flags[X87FLAG_C1_LOC] = RoundAway ? 1 : 0;
      X87Scale::RecordX87Flag(Frame, FCW, X87FLAG_PE_LOC, 0x0020);
    };
    const uint64_t PiSig = RoundAway ? UINT64_C(0xc90fdaa22168c235) : UINT64_C(0xc90fdaa22168c234);
    const uint64_t ThreePi4Sig = RoundAway ? UINT64_C(0x96cbe3f9990e91a8) : UINT64_C(0x96cbe3f9990e91a7);
    if (YZero) {
      if (XSign == 0) {
        return X80SoftFloat(YSign, 0, 0);
      }
      RecordPE();
      return X80SoftFloat(YSign, 0x4000, PiSig);
    }
    if (YInf) {
      RecordPE();
      if (XInf) {
        return XSign == 0 ? X80SoftFloat(YSign, 0x3ffe, PiSig) : X80SoftFloat(YSign, 0x4000, ThreePi4Sig);
      }
      return X80SoftFloat(YSign, 0x3fff, PiSig);
    }
    if (XInf) {
      if (XSign == 0) {
        return X80SoftFloat(YSign, 0, 0);
      }
      RecordPE();
      return X80SoftFloat(YSign, 0x4000, PiSig);
    }
    if (XZero) {
      RecordPE();
      return X80SoftFloat(YSign, 0x3fff, PiSig);
    }
    // Call cephes_f128_atan2l directly (non-tail) to avoid Wasm64 -mtail-call
    // clobbering indirect float128_t stack arguments in Impl.cpp wrappers.
    ScopedSoftFloatState State {FCW, Frame, true};
    const X80SoftFloat X80Left = NormalizePseudoDenormExt80(Left);
    const X80SoftFloat X80Right = NormalizePseudoDenormExt80(Right);
    const float128_t Src1_d = X80Left.ToFMax(&State.State);
    const float128_t Src2_d = X80Right.ToFMax(&State.State);
    const float128_t Tmp = cephes_f128_atan2l(Src1_d, Src2_d);
    // Intel x87 hardware raises PE on every finite nonzero FPATAN evaluation,
    // even when atan(y/x) rounds to y itself for tiny y (e.g. y = 2^-16382, x = 1).
    State.State.exceptionFlags |= softfloat_flag_inexact;
    const X80SoftFloat ResultX80(&State.State, Tmp);
    const GuestVector Result = ResultX80;
    X87UnaryEdge::SignalSoftFloatUnmasked(
      Frame, FCW, X87UnaryEdge::WithUnmaskedSubnormalUnderflow(
                    FCW, State.State.exceptionFlags, ResultX80.Top.Exponent, ResultX80.Significand));
    return Result;
  }

  bool IsOrderedExt80(WasmSoftFloatVector Value) {
    const auto Words = ToWords(Value);
    const bool NaN = (Words[2] & 0x7fff) == 0x7fff && ((Words[1] & 0x7fff'ffffu) | Words[0]) != 0;
    return !NaN && !IsUnsupportedExt80(Value);
  }

  GuestVector ScaleExt80Unified(GuestFrame* Frame, uint16_t FCW, WasmSoftFloatVector Left, WasmSoftFloatVector Right) {
    using namespace FEXCore::X86State;
    Frame->State.flags[X87FLAG_C1_LOC] = 0;
    const X80SoftFloat RawValue {ToGuestVector(Left)};
    const X80SoftFloat RawScale {ToGuestVector(Right)};
    const X87Scale::Ext80Value Value {RawValue.Top.Sign, RawValue.Top.Exponent, RawValue.Significand};
    const X87Scale::Ext80Value Scale {RawScale.Top.Sign, RawScale.Top.Exponent, RawScale.Significand};
    const auto Mul = [&](uint16_t ControlWord, const X87Scale::Ext80Value& L, const X87Scale::Ext80Value& R) {
      ScopedSoftFloatState State {ControlWord, Frame, true};
      const X80SoftFloat LeftX80(L.Sign, L.Exponent, L.Significand);
      const X80SoftFloat RightX80(R.Sign, R.Exponent, R.Significand);
      const X80SoftFloat Res(extF80_mul(&State.State, LeftX80, RightX80));
      const uint8_t Flags = X87UnaryEdge::WithUnmaskedSubnormalUnderflow(
        ControlWord, State.State.exceptionFlags, Res.Top.Exponent, Res.Significand);
      X87UnaryEdge::SignalSoftFloatUnmasked(Frame, ControlWord, Flags);
      if ((Flags & softfloat_flag_inexact) != 0) {
        if (Res.Top.Exponent == 0x7fffu && (Flags & softfloat_flag_overflow) != 0) {
          Frame->State.flags[X87FLAG_C1_LOC] = 1;
        } else if (Res.Top.Exponent < 0x7fffu) {
          softfloat_state TruncState = State.State;
          TruncState.roundingMode = softfloat_round_minMag;
          TruncState.exceptionFlags = 0;
          const X80SoftFloat TruncRes(extF80_mul(&TruncState, LeftX80, RightX80));
          const bool RoundedUp = Res.Top.Exponent > TruncRes.Top.Exponent ||
                                 (Res.Top.Exponent == TruncRes.Top.Exponent && Res.Significand > TruncRes.Significand);
          Frame->State.flags[X87FLAG_C1_LOC] = RoundedUp ? 1 : 0;
        }
      }
      return X87Scale::Ext80Value {Res.Top.Sign, Res.Top.Exponent, Res.Significand};
    };
    const X87Scale::Ext80Value Out = X87Scale::ScaleExt80(Frame, FCW, Value, Scale, Mul);
    return X80SoftFloat(Out.Sign, Out.Exponent, Out.Significand);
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

extern "C" FEX_DEFAULT_VISIBILITY WasmSoftFloatVector WafexSoftFloatBinary(FEXCore::Core::CpuStateFrame* Frame, uint32_t Operation,
                                                                             WasmSoftFloatVector Left, WasmSoftFloatVector Right) {
  RequireValidFrame(Frame, "WafexSoftFloatBinary");
  const uint16_t FCW = Frame->State.FCW;
  const GuestVector LHS = ToGuestVector(Left);
  const GuestVector RHS = ToGuestVector(Right);
  GuestVector Result {};
  const auto BinaryOperation = static_cast<WasmSoftFloatBinary>(Operation);

  const bool BasicArithmetic = BinaryOperation == WasmSoftFloatBinary::Add ||
                               BinaryOperation == WasmSoftFloatBinary::Subtract ||
                               BinaryOperation == WasmSoftFloatBinary::Multiply ||
                               BinaryOperation == WasmSoftFloatBinary::Divide;
  if (BasicArithmetic) {
    using namespace FEXCore::X86State;
    Frame->State.flags[X87FLAG_C1_LOC] = 0;
    const bool DivideByZeroPrecedence =
      BinaryOperation == WasmSoftFloatBinary::Divide && IsDenormalExt80(Left) && IsZeroExt80(Right);
    bool ReturnIndefinite = false;
    if (X87BinaryEdge::CheckBinaryArithmeticPreconditions(
          Frame, FCW, IsUnsupportedExt80(Left), IsUnsupportedExt80(Right), IsDenormalExt80(Left),
          IsDenormalExt80(Right), IsOrderedExt80(Left), IsOrderedExt80(Right), DivideByZeroPrecedence,
          ReturnIndefinite)) {
      return ReturnIndefinite ? FromWords({0, 0xc000'0000u, 0xffff, 0}) : Left;
    }

    if (Frame->Thread) {
      FEXCORE_PROFILE_INSTANT_INCREMENT(Frame->Thread, AccumulatedFloatFallbackCount, 1);
    }
    const auto EvalBasic = [&](softfloat_state& EvalState, const X80SoftFloat& L, const X80SoftFloat& R) -> X80SoftFloat {
      switch (BinaryOperation) {
      case WasmSoftFloatBinary::Add: return X80SoftFloat(X80SoftFloat::FADD(&EvalState, L, R));
      case WasmSoftFloatBinary::Subtract: return X80SoftFloat(X80SoftFloat::FSUB(&EvalState, L, R));
      case WasmSoftFloatBinary::Multiply: return X80SoftFloat(X80SoftFloat::FMUL(&EvalState, L, R));
      case WasmSoftFloatBinary::Divide: return X80SoftFloat(X80SoftFloat::FDIV(&EvalState, L, R));
      default: UnknownOperation("x87 binary", Operation);
      }
    };
    const uint8_t OpKind = BinaryOperation == WasmSoftFloatBinary::Add ? 0u
                         : BinaryOperation == WasmSoftFloatBinary::Subtract ? 1u
                         : BinaryOperation == WasmSoftFloatBinary::Multiply ? 2u : 3u;

    ScopedSoftFloatState State {FCW, Frame};
    const X80SoftFloat X80Left {LHS};
    const X80SoftFloat X80Right {RHS};
    const X80SoftFloat ResultX80 = EvalBasic(State.State, X80Left, X80Right);
    const auto Flags = X87UnaryEdge::WithUnmaskedSubnormalUnderflow(
      FCW, State.State.exceptionFlags, ResultX80.Top.Exponent, ResultX80.Significand);
    if (((Flags & softfloat_flag_invalid) != 0 && (FCW & 0x0001) == 0) ||
        ((Flags & softfloat_flag_infinite) != 0 && (FCW & 0x0004) == 0)) {
      X87UnaryEdge::SignalSoftFloatUnmasked(Frame, FCW, Flags);
      return Left;
    }

    const bool UnmaskedOe = (Flags & softfloat_flag_overflow) != 0 && (FCW & 0x0008u) == 0;
    const bool UnmaskedUe = (Flags & softfloat_flag_underflow) != 0 && (FCW & 0x0010u) == 0;
    if (UnmaskedOe || UnmaskedUe) {
      softfloat_state BaseState = State.State;
      // Clear pre-rescale flags before ScopedSoftFloatState exits so an exact
      // exponent-adjusted overflow/underflow does not spuriously set sticky PE.
      State.State.exceptionFlags = 0;
      const auto Plan = X87BinaryUnmasked::BuildRescalePlan(
        OpKind,
        {X80Left.Top.Sign, X80Left.Top.Exponent, X80Left.Significand},
        {X80Right.Top.Sign, X80Right.Top.Exponent, X80Right.Significand},
        {ResultX80.Top.Sign, ResultX80.Top.Exponent, ResultX80.Significand},
        UnmaskedOe);
      if (Plan.Mode == X87BinaryUnmasked::RescaleMode::ReevaluateOperands) {
        const X80SoftFloat ScaledLeft(Plan.Left.Sign, Plan.Left.Exponent, Plan.Left.Significand);
        const X80SoftFloat ScaledRight(Plan.Right.Sign, Plan.Right.Exponent, Plan.Right.Significand);
        softfloat_state RescaleState = BaseState;
        RescaleState.exceptionFlags = 0;
        const X80SoftFloat ScaledResult = EvalBasic(RescaleState, ScaledLeft, ScaledRight);
        const uint8_t ScaledInexact = RescaleState.exceptionFlags & softfloat_flag_inexact;
        const uint8_t EffectiveFlags = static_cast<uint8_t>((Flags & ~softfloat_flag_inexact) | ScaledInexact);
        X87UnaryEdge::SignalSoftFloatUnmasked(Frame, FCW, EffectiveFlags);
        if (ScaledInexact != 0 && ScaledResult.Top.Exponent < 0x7fffu) {
          softfloat_state TruncState = BaseState;
          TruncState.roundingMode = softfloat_round_minMag;
          TruncState.exceptionFlags = 0;
          const X80SoftFloat TruncResult = EvalBasic(TruncState, ScaledLeft, ScaledRight);
          const bool RoundedUp = ScaledResult.Top.Exponent > TruncResult.Top.Exponent ||
                                 (ScaledResult.Top.Exponent == TruncResult.Top.Exponent && ScaledResult.Significand > TruncResult.Significand);
          Frame->State.flags[X87FLAG_C1_LOC] = RoundedUp ? 1 : 0;
        }
        return ToWasmVector(ScaledResult);
      }
      if (Plan.Mode == X87BinaryUnmasked::RescaleMode::ExactResultShift) {
        const X80SoftFloat Shifted(Plan.ExactResult.Sign, Plan.ExactResult.Exponent, Plan.ExactResult.Significand);
        const uint8_t EffectiveFlags = static_cast<uint8_t>(Flags & ~softfloat_flag_inexact);
        X87UnaryEdge::SignalSoftFloatUnmasked(Frame, FCW, EffectiveFlags);
        return ToWasmVector(Shifted);
      }
      X87UnaryEdge::SignalSoftFloatUnmasked(Frame, FCW, Flags);
      return ToWasmVector(ResultX80);
    }

    X87UnaryEdge::SignalSoftFloatUnmasked(Frame, FCW, Flags);
    if ((Flags & softfloat_flag_inexact) != 0) {
      if (ResultX80.Top.Exponent == 0x7fffu && (Flags & softfloat_flag_overflow) != 0) {
        Frame->State.flags[X87FLAG_C1_LOC] = 1;
      } else if (ResultX80.Top.Exponent < 0x7fffu) {
        softfloat_state TruncState = State.State;
        TruncState.roundingMode = softfloat_round_minMag;
        TruncState.exceptionFlags = 0;
        const X80SoftFloat TruncResult = EvalBasic(TruncState, X80Left, X80Right);
        const bool RoundedUp = ResultX80.Top.Exponent > TruncResult.Top.Exponent ||
                               (ResultX80.Top.Exponent == TruncResult.Top.Exponent && ResultX80.Significand > TruncResult.Significand);
        Frame->State.flags[X87FLAG_C1_LOC] = RoundedUp ? 1 : 0;
      }
    }
    return ToWasmVector(ResultX80);
  }

  switch (BinaryOperation) {
  case WasmSoftFloatBinary::Scale:
    Result = ScaleExt80Unified(Frame, FCW, Left, Right);
    break;
  case WasmSoftFloatBinary::Fyl2x: Result = EvalFyl2x(FCW, Left, Right, Frame); break;
  case WasmSoftFloatBinary::Fyl2xp1: Result = EvalFyl2xp1(FCW, Left, Right, Frame); break;
  case WasmSoftFloatBinary::Atan: Result = EvalAtan(FCW, Left, Right, Frame); break;
  case WasmSoftFloatBinary::Fprem:
  case WasmSoftFloatBinary::Fprem1:
    Result = FromExtractValue(EvalX87RemainderValue(Frame->State, FCW, ToExtractValue(Left), ToExtractValue(Right),
                                                    BinaryOperation == WasmSoftFloatBinary::Fprem1));
    break;
  case WasmSoftFloatBinary::ReducedAtan: return FromDouble(OpHandlers<IR::OP_F64ATAN>::handle(ToDouble(Left), ToDouble(Right), Frame));
  case WasmSoftFloatBinary::ReducedFprem: return FromDouble(OpHandlers<IR::OP_F64FPREM>::handle(ToDouble(Left), ToDouble(Right), Frame));
  case WasmSoftFloatBinary::ReducedFprem1: return FromDouble(OpHandlers<IR::OP_F64FPREM1>::handle(ToDouble(Left), ToDouble(Right), Frame));
  case WasmSoftFloatBinary::ReducedScale: return FromDouble(OpHandlers<IR::OP_F64SCALE>::handle(ToDouble(Left), ToDouble(Right), Frame));
  case WasmSoftFloatBinary::ReducedFyl2x: return FromDouble(OpHandlers<IR::OP_F64FYL2X>::handle(ToDouble(Left), ToDouble(Right), Frame));
  case WasmSoftFloatBinary::ReducedFyl2xp1:
    return FromDouble(OpHandlers<IR::OP_F64FYL2XP1>::handle(ToDouble(Left), ToDouble(Right), Frame));
  default: UnknownOperation("x87 binary", Operation);
  }

  return ToWasmVector(Result);
}

extern "C" FEX_DEFAULT_VISIBILITY WasmSoftFloatVector WafexSoftFloatConvert(FEXCore::Core::CpuStateFrame* Frame, uint32_t Operation,
                                                                              WasmSoftFloatVector Value) {
  RequireValidFrame(Frame, "WafexSoftFloatConvert");
  const uint16_t FCW = Frame->State.FCW;

  const auto Conversion = static_cast<WasmSoftFloatConversion>(Operation);
  switch (Conversion) {
  case WasmSoftFloatConversion::FLDFromFloat32:
  case WasmSoftFloatConversion::FromFloat32: {
    const uint32_t InputBits = ToWords(Value)[0];
    const float Input = std::bit_cast<float>(InputBits);
    const GuestVector Result = OpHandlers<IR::OP_F80CVTTO>::handle4(FCW, Input, Frame);
    X87IntegerEdge::RecordFloatLoadSNaN(Frame, FCW, X87IntegerEdge::IsFloat32SNaN(InputBits));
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
    X87IntegerEdge::RecordFloatLoadSNaN(Frame, FCW, X87IntegerEdge::IsFloat64SNaN(InputBits));
    if (Conversion == WasmSoftFloatConversion::FLDFromFloat64 &&
        (InputBits & UINT64_C(0x7ff0000000000000)) == 0 &&
        (InputBits & UINT64_C(0x000fffffffffffff)) != 0) {
      RecordDenormalLoad(Frame, FCW);
    }
    return ToWasmVector(Result);
  }
  case WasmSoftFloatConversion::ToFloat32: {
    const auto Words = ToWords(Value);
    const uint64_t Significand = uint64_t {Words[0]} | (uint64_t {Words[1]} << 32);
    if (X87IntegerEdge::CheckUnsupportedExt80Store(Frame, FCW, Significand, static_cast<uint16_t>(Words[2]))) {
      return FromWords({0xffc00000u, 0, 0, 0});
    }
    if (Frame->Thread) {
      FEXCORE_PROFILE_INSTANT_INCREMENT(Frame->Thread, AccumulatedFloatFallbackCount, 1);
    }
    ScopedSoftFloatState State {FCW, Frame};
    const float Result = X80SoftFloat(ToGuestVector(Value)).ToF32(&State.State);
    X87UnaryEdge::SignalSoftFloatUnmasked(Frame, FCW, State.State.exceptionFlags);
    return FromWords({std::bit_cast<uint32_t>(Result), 0, 0, 0});
  }
  case WasmSoftFloatConversion::ToFloat64: {
    const auto Words = ToWords(Value);
    const uint64_t Significand = uint64_t {Words[0]} | (uint64_t {Words[1]} << 32);
    if (X87IntegerEdge::CheckUnsupportedExt80Store(Frame, FCW, Significand, static_cast<uint16_t>(Words[2]))) {
      return FromWords({0, 0xfff80000u, 0, 0});
    }
    if (Frame->Thread) {
      FEXCORE_PROFILE_INSTANT_INCREMENT(Frame->Thread, AccumulatedFloatFallbackCount, 1);
    }
    ScopedSoftFloatState State {FCW, Frame};
    const double Result = X80SoftFloat(ToGuestVector(Value)).ToF64(&State.State);
    X87UnaryEdge::SignalSoftFloatUnmasked(Frame, FCW, State.State.exceptionFlags);
    const uint64_t ResultBits = std::bit_cast<uint64_t>(Result);
    return FromWords({static_cast<uint32_t>(ResultBits), static_cast<uint32_t>(ResultBits >> 32), 0, 0});
  }
  default: UnknownOperation("x87 conversion", Operation);
  }
}
} // namespace FEXCore::CPU
