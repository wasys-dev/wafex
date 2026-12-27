// SPDX-License-Identifier: MIT
#include "Interface/Core/Helpers/SoftFloatUnary.h"
#include "X87Examine.h"
#include "X87CompareSqrtState.h"
#include "X87ExtractState.h"
#include "X87IntegerEdgeState.h"
#include "X87IntegerStoreState.h"
#include "X87PremExtractState.h"
#include "X87RemainderState.h"
#include "X87BinaryUnmaskedScale.h"
#include "X87TrigState.h"
#include "X87UnaryEdgeState.h"

#include "Interface/Core/Interpreter/Fallbacks/F80Fallbacks.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Utils/LogManager.h>

#include <array>
#include <bit>
#include <cstdint>
#include <signal.h>
#include <type_traits>

extern "C" {
float128_t cephes_f128_exp2l(float128_t x);
float128_t cephes_f128_sinl(float128_t x);
float128_t cephes_f128_cosl(float128_t x);
float128_t cephes_f128_tanl(float128_t x);
}

namespace FEXCore::CPU {
namespace {
  using GuestVector = FEXCore::VectorRegType;
  using GuestFrame = FEXCore::Core::CpuStateFrame;

  static_assert(sizeof(WasmSoftFloatVector) == 16);
  static_assert(sizeof(GuestVector) == 16);
  static_assert(softfloat_flag_inexact == 1 && softfloat_flag_underflow == 2 && softfloat_flag_overflow == 4 &&
                softfloat_flag_infinite == 8 && softfloat_flag_invalid == 16,
                "X87UnaryEdge::SignalSoftFloatUnmasked assumes SoftFloat-3e exception flag bit positions");
  static_assert(std::is_trivially_copyable_v<WasmSoftFloatVector>);
  static_assert(std::is_trivially_copyable_v<GuestVector>);
  static_assert(std::endian::native == std::endian::little, "The FEX x87 SoftFloat bridge requires the little-endian FEX guest vector "
                                                            "layout");

  void RequireValidFrame(GuestFrame* Frame) {
    if (Frame == nullptr) {
      ERROR_AND_DIE_FMT("WafexSoftFloatUnary called without a CPU state frame");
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

  GuestVector RoundX87ToInteger(uint16_t FCW, GuestVector Source, GuestFrame* Frame) {
    if (Frame->Thread) { FEXCORE_PROFILE_INSTANT_INCREMENT(Frame->Thread, AccumulatedFloatFallbackCount, 1); }
    Frame->State.flags[FEXCore::X86State::X87FLAG_C1_LOC] = 0;
    const X80SoftFloat Input {Source};
    bool Unsupported = false;
    if (X87UnaryEdge::CheckUnaryOperandPreconditions(Frame, FCW, Input.Top.Exponent, Input.Significand, Unsupported)) {
      if (Unsupported && (FCW & 0x0001) != 0) {
        return X80SoftFloat(1, 0x7fff, UINT64_C(0xc000000000000000));
      }
      return Source;
    }
    X80SoftFloat NormInput = Input;
    if (NormInput.Top.Exponent == 0 && (NormInput.Significand >> 63) != 0) {
      NormInput.Top.Exponent = 1;
    }
    ScopedSoftFloatState State {FCW, Frame, true};
    // FRNDINT records #P when it changes a finite operand and C1=1 when |result| > |input|.
    const X80SoftFloat Rounded(extF80_roundToInt(&State.State, NormInput, State.State.roundingMode, true));
    const GuestVector Result = Rounded;
    const bool Inexact = (State.State.exceptionFlags & softfloat_flag_inexact) != 0;
    const uint16_t InExp = NormInput.Top.Exponent & 0x7fffu;
    const uint16_t ResExp = Rounded.Top.Exponent & 0x7fffu;
    const bool RoundedUp = Inexact && ResExp < 0x7fffu && InExp < 0x7fffu &&
      (ResExp > InExp || (ResExp == InExp && Rounded.Significand > NormInput.Significand));
    Frame->State.flags[FEXCore::X86State::X87FLAG_C1_LOC] = RoundedUp ? 1 : 0;
    if (X87UnaryEdge::SignalSoftFloatUnmasked(Frame, FCW, State.State.exceptionFlags) &&
        (State.State.exceptionFlags & softfloat_flag_invalid) != 0 && (FCW & 0x0001) == 0) {
      return Source;
    }
    return Result;
  }

  void RecordPendingX87Exception(GuestFrame* Frame) {
    using namespace FEXCore::X86State;
    Frame->State.flags[X87FLAG_ES_LOC] = 1;
    Frame->State.flags[X87FLAG_B_LOC] = 1;
  }

  GuestVector SqrtX87(uint16_t FCW, WasmSoftFloatVector Value, GuestVector Source, GuestFrame* Frame) {
    if (Frame->Thread) { FEXCORE_PROFILE_INSTANT_INCREMENT(Frame->Thread, AccumulatedFloatFallbackCount, 1); }
    Frame->State.flags[FEXCore::X86State::X87FLAG_C1_LOC] = 0;
    const auto Words = ToWords(Value);
    const uint64_t Significand = uint64_t {Words[0]} | (uint64_t {Words[1]} << 32);
    const uint16_t SignExponent = static_cast<uint16_t>(Words[2]);

    bool ReturnIndefinite = false;
    if (X87CompareSqrt::CheckSqrtPreconditions(Frame, FCW, Significand, SignExponent, ReturnIndefinite)) {
      return ReturnIndefinite ? GuestVector(X80SoftFloat(1, 0x7fff, UINT64_C(0xc000000000000000))) : Source;
    }

    X80SoftFloat NormInput {Source};
    if (NormInput.Top.Exponent == 0 && (NormInput.Significand >> 63) != 0) {
      NormInput.Top.Exponent = 1;
    }
    ScopedSoftFloatState State {FCW, Frame};
    const X80SoftFloat Res(X80SoftFloat::FSQRT(&State.State, NormInput));
    if (X87CompareSqrt::HandleSqrtPostExceptions(Frame, FCW, State.State.exceptionFlags)) {
      return Source;
    }
    if ((State.State.exceptionFlags & softfloat_flag_inexact) != 0 && Res.Top.Exponent < 0x7fffu) {
      softfloat_state TruncState = State.State;
      TruncState.roundingMode = softfloat_round_minMag;
      TruncState.exceptionFlags = 0;
      const X80SoftFloat TruncRes(X80SoftFloat::FSQRT(&TruncState, NormInput));
      const bool RoundedUp = Res.Top.Exponent > TruncRes.Top.Exponent ||
                             (Res.Top.Exponent == TruncRes.Top.Exponent && Res.Significand > TruncRes.Significand);
      Frame->State.flags[FEXCore::X86State::X87FLAG_C1_LOC] = RoundedUp ? 1 : 0;
    }
    return Res;
  }

  X80SoftFloat NormalizePseudoDenormExt80(X80SoftFloat Input) {
    // Intel x87 pseudo-denormals (exp == 0, integer bit == 1) evaluate as
    // normal exp == 1 after recording #DE; SoftFloat-3e extF80_to_f128 expects
    // exp == 0 inputs to have bit 63 == 0.
    if (Input.Top.Exponent == 0 && (Input.Significand >> 63) != 0) {
      Input.Top.Exponent = 1;
    }
    return Input;
  }

  bool DidF128RoundAway(const float128_t& Exact, const X80SoftFloat& Rounded, const softfloat_state& BaseState) {
    if (Rounded.Top.Exponent == 0x7fff && (Rounded.Significand & UINT64_C(0x7fffffffffffffff)) != 0) {
      return false;
    }
    softfloat_state CmpState {};
    CmpState.detectTininess = BaseState.detectTininess;
    float128_t AbsExact = Exact;
    AbsExact.v[1] &= UINT64_C(0x7fffffffffffffff);
    float128_t AbsRounded = extF80_to_f128(&CmpState, Rounded);
    AbsRounded.v[1] &= UINT64_C(0x7fffffffffffffff);
    return f128_lt(&CmpState, AbsExact, AbsRounded);
  }

  bool IsUnmaskedOeUeTrap(uint16_t FCW, uint8_t Flags, bool Trapped) {
    return Trapped && (((Flags & softfloat_flag_overflow) != 0 && (FCW & 0x0008u) == 0) ||
                       ((Flags & softfloat_flag_underflow) != 0 && (FCW & 0x0010u) == 0));
  }

  constexpr int SmallF2XM1Exponent = -24;
  float128_t SmallF2XM1(softfloat_state& State, float128_t Input) {
    // Binary128 words are stored low first. For t = x * ln(2) and |x| < 2^-24,
    // the degree-five expm1 series has relative truncation error below 2^-128.
    constexpr float128_t Ln2 {{0xf35793c7673007e6ULL, 0x3ffe62e42fefa39eULL}};
    constexpr std::array<float128_t, 4> Coefficients {{
      {{0x5555555555555555ULL, 0x3ffa555555555555ULL}}, // 1/24
      {{0x5555555555555555ULL, 0x3ffc555555555555ULL}}, // 1/6
      {{0, 0x3ffe000000000000ULL}}, // 1/2
      {{0, 0x3fff000000000000ULL}}, // 1
    }};
    const float128_t T = f128_mul(&State, Input, Ln2);
    float128_t Polynomial {{0x1111111111111111ULL, 0x3ff8111111111111ULL}}; // 1/120
    for (const auto& Coefficient : Coefficients) {
      Polynomial = f128_add(&State, f128_mul(&State, T, Polynomial), Coefficient);
    }
    return f128_mul(&State, T, Polynomial);
  }

  GuestVector F2XM1(uint16_t FCW, GuestVector Source, GuestFrame* Frame) {
    Frame->State.flags[FEXCore::X86State::X87FLAG_C1_LOC] = 0;
    const X80SoftFloat Input {Source};
    const uint16_t Exponent = Input.Top.Exponent;
    const bool Sign = Input.Top.Sign != 0;

    if (Exponent == 0 && Input.Significand == 0) {
      return Source; // Preserve the sign of an exact zero.
    }

    bool Unsupported = false;
    if (X87UnaryEdge::CheckUnaryOperandPreconditions(Frame, FCW, Exponent, Input.Significand, Unsupported)) {
      if (Unsupported && (FCW & 0x0001) != 0) {
        return X80SoftFloat(1, 0x7fff, UINT64_C(0xc000000000000000));
      }
      return Source;
    }

    if (Exponent == 0x7fff) {
      if ((Input.Significand & UINT64_C(0x7fffffffffffffff)) != 0) {
        ScopedSoftFloatState State {FCW, Frame, true};
        const GuestVector NaNResult = X80SoftFloat(extF80_add(&State.State, Input, Input));
        if (X87UnaryEdge::SignalSoftFloatUnmasked(Frame, FCW, State.State.exceptionFlags) &&
            (State.State.exceptionFlags & softfloat_flag_invalid) != 0 && (FCW & 0x0001) == 0) {
          return Source;
        }
        return NaNResult;
      }
      // +Inf -> +Inf, -Inf -> -1.0
      return Sign ? GuestVector(X80SoftFloat(1, 0x3fff, 0x8000000000000000ULL)) : Source;
    }

    if (Frame->Thread) { FEXCORE_PROFILE_INSTANT_INCREMENT(Frame->Thread, AccumulatedFloatFallbackCount, 1); }
    if (Exponent == 0x3fff && Input.Significand == 0x8000000000000000ULL) {
      // Exact +/- 1.0 -> +1.0 or -0.5; Intel x87 hardware raises PE (and traps when PM=0).
      Frame->State.flags[FEXCore::X86State::X87FLAG_C1_LOC] = 0;
      X87UnaryEdge::SignalSoftFloatUnmasked(Frame, FCW, softfloat_flag_inexact);
      return Sign ? X80SoftFloat(1, 0x3ffe, 0x8000000000000000ULL) : X80SoftFloat(0, 0x3fff, 0x8000000000000000ULL);
    }

    ScopedSoftFloatState Output {FCW, Frame, true};
    softfloat_state Working = Output.State;
    Working.roundingMode = softfloat_round_near_even;
    const float128_t Extended = extF80_to_f128(&Working, NormalizePseudoDenormExt80(Input));

    if (Exponent > 0x3fff || (Exponent == 0x3fff && Input.Significand != 0x8000000000000000ULL)) {
      constexpr float128_t One {{0x0ULL, 0x3fff000000000000ULL}};
      const float128_t Exp2 = cephes_f128_exp2l(Extended);
      const float128_t OutOfRange = f128_sub(&Working, Exp2, One);
      Working.exceptionFlags |= softfloat_flag_inexact;
      Output.State.exceptionFlags |= Working.exceptionFlags;
      const GuestVector OutResult = X80SoftFloat(f128_to_extF80(&Output.State, OutOfRange));
      X87UnaryEdge::SignalSoftFloatUnmasked(Frame, FCW, Output.State.exceptionFlags);
      return OutResult;
    }

    constexpr uint16_t SmallExponentLimit = 0x3fff + SmallF2XM1Exponent;
    float128_t Result {};
    if (Exponent < SmallExponentLimit) {
      Result = SmallF2XM1(Working, Extended);
      // Avoid leaking intermediate series-term underflow (e.g. T * 1/120);
      // final f128_to_extF80 + WithUnmaskedSubnormalUnderflow determine UE.
      Working.exceptionFlags = softfloat_flag_inexact;
    } else {
      constexpr float128_t Ln2 {{0xf35793c7673007e6ULL, 0x3ffe62e42fefa39eULL}};
      constexpr float128_t One {{0x0ULL, 0x3fff000000000000ULL}};
      constexpr float128_t Half {{0x0ULL, 0x3ffe000000000000ULL}};
      constexpr float128_t Two {{0x0ULL, 0x4000000000000000ULL}};

      int Mode = 0;
      float128_t Reduced = Extended;
      if (f128_lt(&Working, Half, Extended)) {
        Reduced = f128_sub(&Working, Extended, One);
        Mode = 1;
      } else if (f128_lt(&Working, Extended, f128_sub(&Working, {{0, 0}}, Half))) {
        Reduced = f128_add(&Working, Extended, One);
        Mode = -1;
      }

      const float128_t T = f128_mul(&Working, Reduced, Ln2);
      float128_t Acc = One;
      for (uint32_t k = 24; k >= 2; --k) {
        const unsigned Shift = static_cast<unsigned>(__builtin_clzll(static_cast<uint64_t>(k)));
        const X80SoftFloat KX80(0, static_cast<uint16_t>(0x3fff + (63 - Shift)), static_cast<uint64_t>(k) << Shift);
        const float128_t KVal = extF80_to_f128(&Working, KX80);
        const float128_t Term = f128_div(&Working, T, KVal);
        Acc = f128_add(&Working, One, f128_mul(&Working, Term, Acc));
      }
      Result = f128_mul(&Working, T, Acc);
      if (Mode > 0) {
        Result = f128_add(&Working, f128_mul(&Working, Two, Result), One);
      } else if (Mode < 0) {
        Result = f128_sub(&Working, f128_mul(&Working, Half, Result), Half);
      }
      Working.exceptionFlags |= softfloat_flag_inexact;
    }

    Output.State.exceptionFlags |= Working.exceptionFlags;
    const X80SoftFloat OutX80(f128_to_extF80(&Output.State, Result));
    const bool RoundedUp = DidF128RoundAway(Result, OutX80, Output.State);
    const uint8_t Flags = X87UnaryEdge::WithUnmaskedSubnormalUnderflow(
      FCW, Output.State.exceptionFlags, OutX80.Top.Exponent, OutX80.Significand);
    const bool Trapped = X87UnaryEdge::SignalSoftFloatUnmasked(Frame, FCW, Flags);
    Frame->State.flags[FEXCore::X86State::X87FLAG_C1_LOC] = (!IsUnmaskedOeUeTrap(FCW, Flags, Trapped) && RoundedUp) ? 1 : 0;
    return GuestVector(OutX80);
  }

  WasmSoftFloatVector FromWords(const std::array<uint32_t, 4>& Words) {
    return std::bit_cast<WasmSoftFloatVector>(Words);
  }

  uint8_t PendingX87SignalCode(const FEXCore::Core::CPUState& State) {
    using namespace FEXCore::X86State;
    if (!State.flags[X87FLAG_ES_LOC]) {
      return 0;
    }
    unsigned Unmasked = 0;
    for (unsigned Bit = 0; Bit < 6; ++Bit) {
      if (State.flags[X87FLAG_IE_LOC + Bit]) {
        Unmasked |= 1u << Bit;
      }
    }
    Unmasked &= ~static_cast<unsigned>(State.FCW);
    // Linux/x86 reports denormal and underflow through the same signal code.
    constexpr std::array<unsigned, 5> Priority {0x01, 0x04, 0x08, 0x12, 0x20};
    constexpr std::array<uint8_t, 5> Codes {FPE_FLTINV, FPE_FLTDIV, FPE_FLTOVF, FPE_FLTUND, FPE_FLTRES};
    for (unsigned Index = 0; Index < Codes.size(); ++Index) {
      if (Unmasked & Priority[Index]) {
        return Codes[Index];
      }
    }
    return 0;
  }

  void ExamineX87Stack(FEXCore::Core::CPUState& State, bool Reduced) {
    using namespace FEXCore::X86State;
    const unsigned Top = State.flags[X87FLAG_TOP_LOC] & 7u;
    const bool Occupied = (State.AbridgedFTW & (1u << Top)) != 0;
    const auto& Slot = State.mm[Top];
    const auto Result = Reduced ? EvaluateX87ExamineBinary64(Slot[0], Occupied)
                                : EvaluateX87Examine({Slot[0], static_cast<uint16_t>(Slot[1])}, Occupied);
    State.flags[X87FLAG_C0_LOC] = Result.Class & 1;
    State.flags[X87FLAG_C1_LOC] = Result.Negative;
    State.flags[X87FLAG_C2_LOC] = (Result.Class >> 1) & 1;
    State.flags[X87FLAG_C3_LOC] = (Result.Class >> 2) & 1;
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

  double ReducedF2XM1(double Input, GuestFrame* Frame) {
    const uint64_t Bits = std::bit_cast<uint64_t>(Input);
    const uint64_t Magnitude = Bits & UINT64_C(0x7fffffffffffffff);
    constexpr uint64_t SmallLimit = uint64_t {0x3ff + SmallF2XM1Exponent} << 52;
    if (Magnitude >= SmallLimit) {
      return OpHandlers<IR::OP_F64F2XM1>::handle(Input, Frame);
    }

    if (Frame->Thread) { FEXCORE_PROFILE_INSTANT_INCREMENT(Frame->Thread, AccumulatedFloatFallbackCount, 1); }
    if (Magnitude == 0) {
      return Input;
    }

    // Reduced precision uses binary64 RNE without forwarding x87 exceptions.
    softfloat_state State {};
    State.detectTininess = softfloat_tininess_afterRounding;
    State.roundingMode = softfloat_round_near_even;
    const float128_t Extended = extF80_to_f128(&State, f64_to_extF80(&State, float64_t {.v = Bits}));
    const float64_t Result = f128_to_f64(&State, SmallF2XM1(State, Extended));
    return std::bit_cast<double>(Result.v);
  }

  void WriteSlotExt80(FEXCore::Core::CPUState& State, unsigned Slot, const X80SoftFloat& Value) {
    State.mm[Slot][0] = Value.Significand;
    State.mm[Slot][1] = Value.Top.Exponent | (static_cast<uint64_t>(Value.Top.Sign) << 15);
    State.AbridgedFTW |= static_cast<uint8_t>(1u << Slot);
  }

  X80SoftFloat ReadSlotExt80(const FEXCore::Core::CPUState& State, unsigned Slot) {
    const uint16_t SignExp = static_cast<uint16_t>(State.mm[Slot][1]);
    return X80SoftFloat((SignExp >> 15) & 1u, SignExp & 0x7fffu, State.mm[Slot][0]);
  }

  bool IsUnsupportedSlot(const X80SoftFloat& Value) {
    return Value.Top.Exponent != 0 && (Value.Significand >> 63) == 0;
  }

  bool IsDenormalSlot(const X80SoftFloat& Value) {
    return Value.Top.Exponent == 0 && Value.Significand != 0;
  }

  bool IsZeroSlot(const X80SoftFloat& Value) {
    return Value.Top.Exponent == 0 && Value.Significand == 0;
  }

  bool IsOrderedSlot(const X80SoftFloat& Value) {
    const bool NaN = Value.Top.Exponent == 0x7fffu && (Value.Significand & UINT64_C(0x7fffffffffffffff)) != 0;
    return !NaN && !IsUnsupportedSlot(Value);
  }

  void CommitX87SqrtStack(GuestFrame* Frame) {
    using namespace FEXCore::X86State;
    auto& State = Frame->State;
    const uint16_t FCW = State.FCW;
    const unsigned Top = State.flags[X87FLAG_TOP_LOC] & 7u;
    State.flags[X87FLAG_C1_LOC] = 0;

    if ((State.AbridgedFTW & (1u << Top)) == 0) {
      State.flags[X87FLAG_SF_LOC] = 1;
      State.flags[X87FLAG_IE_LOC] = 1;
      if ((FCW & 0x0001) == 0) {
        RecordPendingX87Exception(Frame);
      }
      WriteSlotExt80(State, Top, X80SoftFloat(1, 0x7fff, UINT64_C(0xc000000000000000)));
      return;
    }

    const X80SoftFloat Source = ReadSlotExt80(State, Top);
    const bool HasIntegerBit = (Source.Significand >> 63) != 0;
    const bool HasSignificand = Source.Significand != 0;
    const bool Negative = Source.Top.Sign != 0;
    const uint16_t Exponent = Source.Top.Exponent;

    if (Exponent != 0 && !HasIntegerBit) {
      State.flags[X87FLAG_IE_LOC] = 1;
      if ((FCW & 0x0001) == 0) {
        RecordPendingX87Exception(Frame);
        return;
      }
      WriteSlotExt80(State, Top, X80SoftFloat(1, 0x7fff, UINT64_C(0xc000000000000000)));
      return;
    }

    if (!Negative && Exponent == 0 && HasSignificand) {
      State.flags[X87FLAG_DE_LOC] = 1;
      if ((FCW & 0x0002) == 0) {
        RecordPendingX87Exception(Frame);
        return;
      }
    }

    ScopedSoftFloatState SoftState {FCW, Frame};
    const X80SoftFloat Result = X80SoftFloat::FSQRT(&SoftState.State, Source);
    X87UnaryEdge::SignalSoftFloatUnmasked(Frame, FCW, SoftState.State.exceptionFlags);
    const bool Invalid = (SoftState.State.exceptionFlags & softfloat_flag_invalid) != 0;
    const bool Inexact = (SoftState.State.exceptionFlags & softfloat_flag_inexact) != 0;
    if (Invalid && (FCW & 0x0001) == 0) {
      return;
    }
    if (Inexact && Result.Top.Exponent < 0x7fff && Exponent < 0x7fff && HasSignificand && !Negative) {
      uint64_t SrcSig = Source.Significand;
      int SrcExp = static_cast<int>(Exponent);
      if (SrcExp == 0) {
        const int Shift = std::countl_zero(SrcSig);
        SrcSig <<= Shift;
        SrcExp = 1 - Shift;
      }
      const unsigned OddExp = static_cast<unsigned>(SrcExp - 0x3fff) & 1u;
      const __uint128_t ResSq = static_cast<__uint128_t>(Result.Significand) * Result.Significand;
      const __uint128_t SrcScaled = (static_cast<__uint128_t>(SrcSig) << 63) << OddExp;
      State.flags[X87FLAG_C1_LOC] = ResSq > SrcScaled ? 1 : 0;
    }
    WriteSlotExt80(State, Top, Result);
  }

  X80SoftFloat EvalSoftFloatBinary(softfloat_state& State, uint8_t OpKind, const X80SoftFloat& Left, const X80SoftFloat& Right) {
    switch (OpKind) {
    case 0: return X80SoftFloat(extF80_add(&State, Left, Right));
    case 1: return X80SoftFloat(extF80_sub(&State, Left, Right));
    case 2: return X80SoftFloat(extF80_mul(&State, Left, Right));
    case 3: return X80SoftFloat(extF80_div(&State, Left, Right));
    default: ERROR_AND_DIE_FMT("Unknown Wasm x87 binary stack operation {}", OpKind);
    }
  }

  // Bit-exact hardware fast path for x87 register-stack binary ops when RN +
  // all 6 x87 exceptions masked and PC is 24-bit (float) or 53-bit (double).
  // Uses exact wider double arithmetic for PC=24 and error-free TwoSum/Dekker
  // transforms for PC=53 so result bits, sticky PE, and C1 round-up match
  // SoftFloat-3e bit-for-bit.
  bool TryFastCommitX87BinaryStack(FEXCore::Core::CPUState& State, uint16_t FCW, uint8_t OpKind,
                                   unsigned DstSlot, const X80SoftFloat& Left, const X80SoftFloat& Right) noexcept {
    using namespace FEXCore::X86State;
    if ((FCW & 0x0C3Fu) != 0x003Fu) {
      return false;
    }
    const unsigned PC = (FCW >> 8) & 3u;
    if (PC != 0u && PC != 2u) {
      return false;
    }
    const uint16_t ExpA = Left.Top.Exponent;
    const uint16_t ExpB = Right.Top.Exponent;
    const uint64_t SigA = Left.Significand;
    const uint64_t SigB = Right.Significand;
    if (OpKind == 3 && ExpB == 0) {
      return false; // zero/denormal divisor
    }

    auto DekkerSplit = [](double x, double& hi, double& lo) noexcept {
      // Exact 27+26-bit Veltkamp split for |x| < 2^500 (guaranteed by Exp range).
      constexpr double Split = 134217729.0; // 2^27 + 1
      const double c = Split * x;
      hi = c - (c - x);
      lo = x - hi;
    };

    if (PC == 0u) {
      // 24-bit single precision (Direct3D9 default).
      auto TryToF32 = [](uint16_t Exp, uint64_t Sig, uint16_t Sign, float& Out) noexcept -> bool {
        if (Exp == 0) {
          if (Sig != 0) return false;
          Out = std::bit_cast<float>(static_cast<uint32_t>(Sign) << 31);
          return true;
        }
        if ((Sig & UINT64_C(0x800000FFFFFFFFFF)) != UINT64_C(0x8000000000000000)) {
          return false;
        }
        if (Exp < 16323 || Exp > 16443) { // [2^-60, 2^60] -> no overflow/underflow
          return false;
        }
        const uint32_t Bits = (static_cast<uint32_t>(Sign) << 31) |
                              (static_cast<uint32_t>(Exp - 16256) << 23) |
                              static_cast<uint32_t>((Sig >> 40) & 0x7FFFFFu);
        Out = std::bit_cast<float>(Bits);
        return true;
      };
      float a = 0.0f, b = 0.0f;
      if (!TryToF32(ExpA, SigA, Left.Top.Sign, a) || !TryToF32(ExpB, SigB, Right.Top.Sign, b)) {
        return false;
      }
      const double da = static_cast<double>(a);
      const double db = static_cast<double>(b);
      float rf = 0.0f;
      bool Inexact = false;
      bool RoundedUp = false;
      switch (OpKind) {
      case 0:
      case 1: {
        const double rhs = (OpKind == 0) ? db : -db;
        const double ex = da + rhs;
        const double v = ex - da;
        const double err = (da - (ex - v)) + (rhs - v);
        rf = static_cast<float>(ex);
        const double rd = static_cast<double>(rf);
        // Exact sum is ex + err (non-overlapping in binary64).
        const double delta = (ex - rd) + err;
        Inexact = (delta != 0.0);
        if (Inexact) RoundedUp = (rd > 0.0) ? (delta < 0.0) : (delta > 0.0);
        break;
      }
      case 2: {
        const double ex = da * db;
        rf = static_cast<float>(ex);
        const double rd = static_cast<double>(rf);
        Inexact = (rd != ex);
        if (Inexact) RoundedUp = (rd > 0.0) ? (rd > ex) : (rd < ex);
        break;
      }
      case 3: {
        rf = a / b;
        const double prod = static_cast<double>(rf) * db;
        Inexact = (prod != da);
        if (Inexact) {
          const double absProd = prod < 0.0 ? -prod : prod;
          const double absDa = da < 0.0 ? -da : da;
          RoundedUp = (absProd > absDa);
        }
        break;
      }
      default: return false;
      }
      const uint32_t ResBits = std::bit_cast<uint32_t>(rf);
      const uint32_t ResExp = (ResBits >> 23) & 0xFFu;
      const uint32_t ResFrac = ResBits & 0x7FFFFFu;
      const uint16_t ResSign = static_cast<uint16_t>(ResBits >> 31);
      if (ResExp == 0) {
        if (ResFrac != 0) return false; // subnormal fallback
        WriteSlotExt80(State, DstSlot, X80SoftFloat(ResSign, 0, 0));
      } else if (ResExp == 0xFFu) {
        return false;
      } else {
        WriteSlotExt80(State, DstSlot, X80SoftFloat(ResSign, static_cast<uint16_t>(ResExp + 16256),
                                                    UINT64_C(0x8000000000000000) | (static_cast<uint64_t>(ResFrac) << 40)));
      }
      if (Inexact) {
        State.flags[X87FLAG_PE_LOC] = 1;
        State.flags[X87FLAG_C1_LOC] = RoundedUp ? 1 : 0;
      }
      return true;
    }

    // PC == 2: 53-bit double precision (Windows MSVCRT default).
    auto TryToF64 = [](uint16_t Exp, uint64_t Sig, uint16_t Sign, double& Out) noexcept -> bool {
      if (Exp == 0) {
        if (Sig != 0) return false;
        Out = std::bit_cast<double>(static_cast<uint64_t>(Sign) << 63);
        return true;
      }
      if ((Sig & UINT64_C(0x80000000000007FF)) != UINT64_C(0x8000000000000000)) {
        return false;
      }
      if (Exp < 15983 || Exp > 16783) { // [2^-400, 2^400] -> safe for TwoSum/Dekker
        return false;
      }
      const uint64_t Bits = (static_cast<uint64_t>(Sign) << 63) |
                            (static_cast<uint64_t>(Exp - 15360) << 52) |
                            ((Sig >> 11) & UINT64_C(0x000FFFFFFFFFFFFF));
      Out = std::bit_cast<double>(Bits);
      return true;
    };
    double a = 0.0, b = 0.0;
    if (!TryToF64(ExpA, SigA, Left.Top.Sign, a) || !TryToF64(ExpB, SigB, Right.Top.Sign, b)) {
      return false;
    }
    double r = 0.0;
    bool Inexact = false;
    bool RoundedUp = false;
    switch (OpKind) {
    case 0: {
      r = a + b;
      const double v = r - a;
      const double err = (a - (r - v)) + (b - v);
      Inexact = (err != 0.0);
      if (Inexact) RoundedUp = (r > 0.0) ? (err < 0.0) : (err > 0.0);
      break;
    }
    case 1: {
      const double nb = -b;
      r = a + nb;
      const double v = r - a;
      const double err = (a - (r - v)) + (nb - v);
      Inexact = (err != 0.0);
      if (Inexact) RoundedUp = (r > 0.0) ? (err < 0.0) : (err > 0.0);
      break;
    }
    case 2: {
      r = a * b;
      double ah, al, bh, bl;
      DekkerSplit(a, ah, al);
      DekkerSplit(b, bh, bl);
      const double err = (((ah * bh - r) + ah * bl) + al * bh) + al * bl;
      Inexact = (err != 0.0);
      if (Inexact) RoundedUp = (r > 0.0) ? (err < 0.0) : (err > 0.0);
      break;
    }
    case 3: {
      r = a / b;
      const double p = r * b;
      double rh, rl, bh, bl;
      DekkerSplit(r, rh, rl);
      DekkerSplit(b, bh, bl);
      const double perr = (((rh * bh - p) + rh * bl) + rl * bh) + rl * bl;
      // Exact remainder rem = a - (p + perr) = (a - p) - perr.
      const double diff = (a - p) - perr;
      Inexact = (diff != 0.0);
      if (Inexact) {
        // |r| rounded up iff |r * b| > |a|, i.e. sign(diff) != sign(a) when a != 0.
        RoundedUp = (a > 0.0) ? (diff < 0.0) : (diff > 0.0);
      }
      break;
    }
    default: return false;
    }
    const uint64_t ResBits = std::bit_cast<uint64_t>(r);
    const uint64_t ResExp = (ResBits >> 52) & 0x7FFu;
    const uint64_t ResFrac = ResBits & UINT64_C(0x000FFFFFFFFFFFFF);
    const uint16_t ResSign = static_cast<uint16_t>(ResBits >> 63);
    if (ResExp == 0) {
      if (ResFrac != 0) return false;
      WriteSlotExt80(State, DstSlot, X80SoftFloat(ResSign, 0, 0));
    } else if (ResExp == 0x7FFu) {
      return false;
    } else {
      WriteSlotExt80(State, DstSlot, X80SoftFloat(ResSign, static_cast<uint16_t>(ResExp + 15360),
                                                  UINT64_C(0x8000000000000000) | (ResFrac << 11)));
    }
    if (Inexact) {
      State.flags[X87FLAG_PE_LOC] = 1;
      State.flags[X87FLAG_C1_LOC] = RoundedUp ? 1 : 0;
    }
    return true;
  }

  void CommitX87BinaryStack(GuestFrame* Frame, uint64_t Packed) {
    using namespace FEXCore::X86State;
    auto& State = Frame->State;
    const uint16_t FCW = State.FCW;
    const uint8_t OpKind = static_cast<uint8_t>(Packed & 0xff);
    const uint8_t DstOffset = static_cast<uint8_t>((Packed >> 8) & 0xff);
    const uint8_t Src1Offset = static_cast<uint8_t>((Packed >> 16) & 0xff);
    const uint8_t Src2Offset = static_cast<uint8_t>((Packed >> 24) & 0xff);
    const bool Pop = ((Packed >> 32) & 0xff) != 0;

    const unsigned Top = State.flags[X87FLAG_TOP_LOC] & 7u;
    const unsigned DstSlot = (Top + DstOffset) & 7u;
    const unsigned Src1Slot = (Top + Src1Offset) & 7u;
    const unsigned Src2Slot = (Top + Src2Offset) & 7u;
    State.flags[X87FLAG_C1_LOC] = 0;

    const auto PopIfRequested = [&]() {
      if (Pop) {
        State.AbridgedFTW &= static_cast<uint8_t>(~(1u << Top));
        State.flags[X87FLAG_TOP_LOC] = static_cast<uint8_t>((Top + 1u) & 7u);
      }
    };

    if (const auto TagCheck = X87BinaryUnmasked::CheckBinaryStackEmptyTag(State.AbridgedFTW, Src1Slot, Src2Slot, FCW);
        TagCheck.Underflow) {
      State.flags[X87FLAG_SF_LOC] = 1;
      State.flags[X87FLAG_IE_LOC] = 1;
      State.flags[X87FLAG_C1_LOC] = TagCheck.C1 ? 1 : 0;
      if (TagCheck.UnmaskedInvalid) {
        RecordPendingX87Exception(Frame);
        return;
      }
      if (TagCheck.WriteIndefinite) {
        WriteSlotExt80(State, DstSlot, X80SoftFloat(1, 0x7fff, UINT64_C(0xc000000000000000)));
      }
      if (TagCheck.Pop) {
        PopIfRequested();
      }
      return;
    }

    const X80SoftFloat Left = ReadSlotExt80(State, Src1Slot);
    const X80SoftFloat Right = ReadSlotExt80(State, Src2Slot);
    if (TryFastCommitX87BinaryStack(State, FCW, OpKind, DstSlot, Left, Right)) {
      PopIfRequested();
      return;
    }
    if (IsUnsupportedSlot(Left) || IsUnsupportedSlot(Right)) {
      State.flags[X87FLAG_IE_LOC] = 1;
      if ((FCW & 0x0001) == 0) {
        RecordPendingX87Exception(Frame);
        return;
      }
      WriteSlotExt80(State, DstSlot, X80SoftFloat(1, 0x7fff, UINT64_C(0xc000000000000000)));
      PopIfRequested();
      return;
    }

    const bool DivideByZero = OpKind == 3 && IsDenormalSlot(Left) && IsZeroSlot(Right);
    if (!DivideByZero && (IsDenormalSlot(Left) || IsDenormalSlot(Right)) && IsOrderedSlot(Left) && IsOrderedSlot(Right)) {
      State.flags[X87FLAG_DE_LOC] = 1;
      if ((FCW & 0x0002) == 0) {
        RecordPendingX87Exception(Frame);
        return;
      }
    }

    ScopedSoftFloatState SoftState {FCW, Frame};
    X80SoftFloat Result = EvalSoftFloatBinary(SoftState.State, OpKind, Left, Right);
    const auto Flags = X87UnaryEdge::WithUnmaskedSubnormalUnderflow(
      FCW, SoftState.State.exceptionFlags, Result.Top.Exponent, Result.Significand);
    if (((Flags & softfloat_flag_invalid) != 0 && (FCW & 0x0001) == 0) ||
        ((Flags & softfloat_flag_infinite) != 0 && (FCW & 0x0004) == 0)) {
      X87UnaryEdge::SignalSoftFloatUnmasked(Frame, FCW, Flags);
      return;
    }

    const bool UnmaskedOe = (Flags & softfloat_flag_overflow) != 0 && (FCW & 0x0008u) == 0;
    const bool UnmaskedUe = (Flags & softfloat_flag_underflow) != 0 && (FCW & 0x0010u) == 0;
    if (UnmaskedOe || UnmaskedUe) {
      // Clear pre-rescale flags before ScopedSoftFloatState exits so an exact
      // exponent-adjusted overflow/underflow does not spuriously set sticky PE.
      SoftState.State.exceptionFlags = 0;
      const auto Plan = X87BinaryUnmasked::BuildRescalePlan(
        OpKind,
        {Left.Top.Sign, Left.Top.Exponent, Left.Significand},
        {Right.Top.Sign, Right.Top.Exponent, Right.Significand},
        {Result.Top.Sign, Result.Top.Exponent, Result.Significand},
        UnmaskedOe);
      if (Plan.Mode == X87BinaryUnmasked::RescaleMode::ReevaluateOperands) {
        const X80SoftFloat ScaledLeft(Plan.Left.Sign, Plan.Left.Exponent, Plan.Left.Significand);
        const X80SoftFloat ScaledRight(Plan.Right.Sign, Plan.Right.Exponent, Plan.Right.Significand);
        softfloat_state RescaleState = SoftFloatStateFromFCW(FCW);
        RescaleState.exceptionFlags = 0;
        const X80SoftFloat ScaledResult = EvalSoftFloatBinary(RescaleState, OpKind, ScaledLeft, ScaledRight);
        const uint8_t ScaledInexact = RescaleState.exceptionFlags & softfloat_flag_inexact;
        const uint8_t EffectiveFlags = static_cast<uint8_t>((Flags & ~softfloat_flag_inexact) | ScaledInexact);
        X87UnaryEdge::SignalSoftFloatUnmasked(Frame, FCW, EffectiveFlags);
        if (ScaledInexact != 0 && ScaledResult.Top.Exponent < 0x7fff) {
          softfloat_state TruncState = SoftFloatStateFromFCW(FCW);
          TruncState.roundingMode = softfloat_round_minMag;
          TruncState.exceptionFlags = 0;
          const X80SoftFloat TruncResult = EvalSoftFloatBinary(TruncState, OpKind, ScaledLeft, ScaledRight);
          const bool RoundedUp = ScaledResult.Top.Exponent > TruncResult.Top.Exponent ||
                                 (ScaledResult.Top.Exponent == TruncResult.Top.Exponent && ScaledResult.Significand > TruncResult.Significand);
          State.flags[X87FLAG_C1_LOC] = RoundedUp ? 1 : 0;
        }
        WriteSlotExt80(State, DstSlot, ScaledResult);
        PopIfRequested();
        return;
      }
      if (Plan.Mode == X87BinaryUnmasked::RescaleMode::ExactResultShift) {
        const X80SoftFloat Shifted(Plan.ExactResult.Sign, Plan.ExactResult.Exponent, Plan.ExactResult.Significand);
        const uint8_t EffectiveFlags = static_cast<uint8_t>(Flags & ~softfloat_flag_inexact);
        X87UnaryEdge::SignalSoftFloatUnmasked(Frame, FCW, EffectiveFlags);
        WriteSlotExt80(State, DstSlot, Shifted);
        PopIfRequested();
        return;
      }
      X87UnaryEdge::SignalSoftFloatUnmasked(Frame, FCW, Flags);
      WriteSlotExt80(State, DstSlot, Result);
      PopIfRequested();
      return;
    }

    X87UnaryEdge::SignalSoftFloatUnmasked(Frame, FCW, Flags);
    if ((Flags & softfloat_flag_inexact) != 0) {
      if (Result.Top.Exponent == 0x7fff && (Flags & softfloat_flag_overflow) != 0) {
        State.flags[X87FLAG_C1_LOC] = 1;
      } else if (Result.Top.Exponent < 0x7fff) {
        softfloat_state TruncState = SoftFloatStateFromFCW(FCW);
        TruncState.roundingMode = softfloat_round_minMag;
        const X80SoftFloat TruncResult = EvalSoftFloatBinary(TruncState, OpKind, Left, Right);
        const bool RoundedUp = Result.Top.Exponent > TruncResult.Top.Exponent ||
                               (Result.Top.Exponent == TruncResult.Top.Exponent && Result.Significand > TruncResult.Significand);
        State.flags[X87FLAG_C1_LOC] = RoundedUp ? 1 : 0;
      }
    }

    WriteSlotExt80(State, DstSlot, Result);
    PopIfRequested();
  }

  X80SoftFloat TrigOneExt80() {
    return X80SoftFloat(0, 0x3fff, UINT64_C(0x8000000000000000));
  }

  X80SoftFloat TrigIndefiniteExt80() {
    return X80SoftFloat(1, 0x7fff, UINT64_C(0xc000000000000000));
  }

  // Kind: 0=Sin, 1=Cos, 2=Tan, 3=SinCos. Returns false if an unmasked exception was raised.
  bool EvalX87TrigValue(uint16_t FCW, const X80SoftFloat& Input, uint8_t Kind, GuestFrame* Frame, bool CheckExceptions,
                        X80SoftFloat& OutPrimary, X80SoftFloat& OutSecondary) {
    using namespace FEXCore::X86State;
    auto& State = Frame->State;
    State.flags[X87FLAG_C1_LOC] = 0;
    const uint16_t Exp = Input.Top.Exponent;
    const bool HasIntegerBit = (Input.Significand >> 63) != 0;

    if (Exp != 0 && !HasIntegerBit) {
      State.flags[X87FLAG_IE_LOC] = 1;
      if (CheckExceptions && (FCW & 0x0001) == 0) {
        RecordPendingX87Exception(Frame);
        return false;
      }
      OutPrimary = TrigIndefiniteExt80();
      OutSecondary = Kind == 2 ? TrigOneExt80() : TrigIndefiniteExt80();
      return true;
    }

    if (Exp == 0x7fff) {
      if ((Input.Significand & UINT64_C(0x7fffffffffffffff)) != 0) {
        ScopedSoftFloatState SoftState {FCW, Frame, true};
        const X80SoftFloat QuietNaN(extF80_add(&SoftState.State, Input, Input));
        if (CheckExceptions &&
            X87UnaryEdge::SignalSoftFloatUnmasked(Frame, FCW, SoftState.State.exceptionFlags) &&
            (SoftState.State.exceptionFlags & softfloat_flag_invalid) != 0 && (FCW & 0x0001) == 0) {
          return false;
        }
        OutPrimary = QuietNaN;
        OutSecondary = Kind == 2 ? TrigOneExt80() : QuietNaN;
        return true;
      }
      State.flags[X87FLAG_IE_LOC] = 1;
      if (CheckExceptions && (FCW & 0x0001) == 0) {
        RecordPendingX87Exception(Frame);
        return false;
      }
      OutPrimary = TrigIndefiniteExt80();
      OutSecondary = Kind == 2 ? TrigOneExt80() : TrigIndefiniteExt80();
      return true;
    }

    if (Exp == 0 && Input.Significand == 0) {
      if (Kind == 1) {
        OutPrimary = TrigOneExt80();
      } else {
        OutPrimary = Input; // Preserve +/-0 for sin/tan/sincos.
        OutSecondary = TrigOneExt80();
      }
      return true;
    }

    if (Exp == 0) {
      State.flags[X87FLAG_DE_LOC] = 1;
      if (CheckExceptions && (FCW & 0x0002) == 0) {
        RecordPendingX87Exception(Frame);
        return false;
      }
    }

    ScopedSoftFloatState SoftState {FCW, Frame, true};
    softfloat_state Working = SoftState.State;
    Working.roundingMode = softfloat_round_near_even;
    const float128_t Extended = extF80_to_f128(&Working, NormalizePseudoDenormExt80(Input));
    float128_t C1Source {};
    if (Kind == 0) {
      C1Source = cephes_f128_sinl(Extended);
      OutPrimary = X80SoftFloat(f128_to_extF80(&SoftState.State, C1Source));
    } else if (Kind == 1) {
      C1Source = cephes_f128_cosl(Extended);
      OutPrimary = X80SoftFloat(f128_to_extF80(&SoftState.State, C1Source));
    } else if (Kind == 2) {
      C1Source = cephes_f128_tanl(Extended);
      OutPrimary = X80SoftFloat(f128_to_extF80(&SoftState.State, C1Source));
      OutSecondary = TrigOneExt80();
    } else {
      OutPrimary = X80SoftFloat(f128_to_extF80(&SoftState.State, cephes_f128_sinl(Extended)));
      // Intel FSINCOS sets C1 from the final ST(0) result (cos), not sin.
      C1Source = cephes_f128_cosl(Extended);
      OutSecondary = X80SoftFloat(f128_to_extF80(&SoftState.State, C1Source));
    }
    const bool RoundedUp = DidF128RoundAway(C1Source, Kind == 3 ? OutSecondary : OutPrimary, SoftState.State);
    SoftState.State.exceptionFlags |= softfloat_flag_inexact;
    if (Kind != 1 && OutPrimary.Top.Exponent == 0 && OutPrimary.Significand != 0) {
      // For tiny nonzero x, sin(x)/tan(x) are strictly tiny and inexact even when
      // cephes_f128_sinl/tanl underflow the cubic term in binary128.
      SoftState.State.exceptionFlags |= softfloat_flag_underflow;
    }
    bool UnmaskedOeUe = false;
    if (CheckExceptions) {
      const bool Trapped = X87UnaryEdge::SignalSoftFloatUnmasked(Frame, FCW, SoftState.State.exceptionFlags);
      UnmaskedOeUe = IsUnmaskedOeUeTrap(FCW, SoftState.State.exceptionFlags, Trapped);
    }
    State.flags[X87FLAG_C1_LOC] = (!UnmaskedOeUe && RoundedUp) ? 1 : 0;
    return true;
  }

  void CommitX87TrigStack(GuestFrame* Frame, uint8_t Kind) {
    auto Eval = [&](uint16_t FCW, const X87Trig::Ext80Value& In, uint8_t K,
                    X87Trig::Ext80Value& Out1, X87Trig::Ext80Value& Out2) -> bool {
      X80SoftFloat Primary;
      X80SoftFloat Secondary;
      if (!EvalX87TrigValue(FCW, X80SoftFloat(In.Sign, In.Exponent, In.Significand), K, Frame, true, Primary, Secondary)) {
        return false;
      }
      Out1 = {Primary.Top.Sign, Primary.Top.Exponent, Primary.Significand};
      Out2 = {Secondary.Top.Sign, Secondary.Top.Exponent, Secondary.Significand};
      return true;
    };
    auto Fault = [](GuestFrame* F) { RecordPendingX87Exception(F); };
    X87Trig::CommitX87TrigStack(Frame, Kind, Eval, Fault);
  }

  [[noreturn]] void UnknownOperation(uint32_t Operation) {
    ERROR_AND_DIE_FMT("Unknown Wasm x87 unary operation {}", Operation);
  }
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY WasmSoftFloatVector WafexSoftFloatUnary(GuestFrame* Frame, uint32_t Operation, WasmSoftFloatVector Value) {
  RequireValidFrame(Frame);
  const uint16_t FCW = Frame->State.FCW;
  const GuestVector Source = ToGuestVector(Value);
  GuestVector Result {};

  const auto Kind = static_cast<WasmSoftFloatUnaryOperation>(Operation);
  switch (Kind) {
  case WasmSoftFloatUnaryOperation::Sqrt: Result = SqrtX87(FCW, Value, Source, Frame); break;
  case WasmSoftFloatUnaryOperation::Round: Result = RoundX87ToInteger(FCW, Source, Frame); break;
  case WasmSoftFloatUnaryOperation::XtractExponent:
  case WasmSoftFloatUnaryOperation::XtractSignificand: {
    const auto Words = ToWords(Value);
    const X87ExtractValue Input {
      uint64_t {Words[0]} | (uint64_t {Words[1]} << 32),
      static_cast<uint16_t>(Words[2]),
    };
    const X87ExtractValue Out =
      EvalX87ExtractValue(Frame->State, FCW, Input, Kind == WasmSoftFloatUnaryOperation::XtractExponent);
    Result = X80SoftFloat(static_cast<uint16_t>(Out.SignExponent >> 15), Out.SignExponent & 0x7fffu, Out.Significand);
    break;
  }
  case WasmSoftFloatUnaryOperation::F2XM1: Result = F2XM1(FCW, Source, Frame); break;
  case WasmSoftFloatUnaryOperation::Sin:
  case WasmSoftFloatUnaryOperation::Cos:
  case WasmSoftFloatUnaryOperation::Tan: {
    const X80SoftFloat Input {Source};
    const uint16_t Exp = Input.Top.Exponent;
    if ((Input.Significand >> 63) != 0 && Exp >= (0x3fff + 63) && Exp < 0x7fff) {
      Frame->State.flags[FEXCore::X86State::X87FLAG_C2_LOC] = 1;
      return ToWasmVector(Source);
    }
    Frame->State.flags[FEXCore::X86State::X87FLAG_C2_LOC] = 0;
    const uint8_t TrigKind = Kind == WasmSoftFloatUnaryOperation::Sin ? 0 :
                             Kind == WasmSoftFloatUnaryOperation::Cos ? 1 : 2;
    X80SoftFloat Primary;
    X80SoftFloat Unused;
    EvalX87TrigValue(FCW, Input, TrigKind, Frame, true, Primary, Unused);
    Result = Primary;
    break;
  }
  case WasmSoftFloatUnaryOperation::BCDLoad:
    Frame->State.flags[FEXCore::X86State::X87FLAG_C1_LOC] = 0;
    Result = OpHandlers<IR::OP_F80BCDLOAD>::handle(FCW, Source, Frame);
    break;
  case WasmSoftFloatUnaryOperation::BCDStore: {
    const auto Words = ToWords(Value);
    const uint64_t Significand = uint64_t {Words[0]} | (uint64_t {Words[1]} << 32);
    if (X87IntegerEdge::CheckUnsupportedExt80Store(Frame, FCW, Significand, static_cast<uint16_t>(Words[2]))) {
      return FromWords({0, 0xc000'0000u, 0xffff, 0});
    }
    if (Frame->Thread) { FEXCORE_PROFILE_INSTANT_INCREMENT(Frame->Thread, AccumulatedFloatFallbackCount, 1); }
    Frame->State.flags[FEXCore::X86State::X87FLAG_C1_LOC] = 0;
    X80SoftFloat Src1 = Source;
    const X80SoftFloat Original = Src1;
    ScopedSoftFloatState State {FCW, Frame};
    const bool Negative = Src1.Top.Sign;
    // Call extF80_roundToInt with exact=true so PE and C1 reflect rounding
    // (X80SoftFloat::FRNDINT passes exact=false and suppresses softfloat_flag_inexact).
    Src1 = X80SoftFloat(extF80_roundToInt(&State.State, Src1, State.State.roundingMode, true));
    const bool Inexact = (State.State.exceptionFlags & softfloat_flag_inexact) != 0;
    const uint16_t InExp = Original.Top.Exponent & 0x7fffu;
    const uint16_t ResExp = Src1.Top.Exponent & 0x7fffu;
    const bool RoundedUp = Inexact && ResExp < 0x7fffu && InExp < 0x7fffu &&
      (ResExp > InExp || (ResExp == InExp && Src1.Significand > Original.Significand));
    Src1.Top.Sign = 0;
    uint64_t Tmp = Src1.ToI64(&State.State);
    constexpr uint64_t MaxPackedBCD = 999'999'999'999'999'999ULL;
    if (Tmp > MaxPackedBCD || (State.State.exceptionFlags & softfloat_flag_invalid) != 0) {
      // Out-of-range / NaN / Inf raises #IA and suppresses #PE (C1 stays 0).
      State.State.exceptionFlags = softfloat_flag_invalid;
      X87UnaryEdge::SignalSoftFloatUnmasked(Frame, FCW, State.State.exceptionFlags);
      return FromWords({0, 0xc000'0000u, 0xffff, 0});
    }
    Frame->State.flags[FEXCore::X86State::X87FLAG_C1_LOC] = RoundedUp ? 1 : 0;
    X87UnaryEdge::SignalSoftFloatUnmasked(Frame, FCW, State.State.exceptionFlags);
    std::array<uint8_t, 16> BCD {};
    for (size_t i = 0; i < 9 && Tmp != 0; ++i) {
      const uint8_t Digit = static_cast<uint8_t>(Tmp % 100);
      Tmp /= 100;
      BCD[i] = static_cast<uint8_t>(((Digit / 10) << 4) | (Digit % 10));
    }
    BCD[9] = Negative ? 0x80 : 0;
    return std::bit_cast<WasmSoftFloatVector>(BCD);
  }
  case WasmSoftFloatUnaryOperation::ReducedSin: return FromDouble(OpHandlers<IR::OP_F64SIN>::handle(ToDouble(Value), Frame));
  case WasmSoftFloatUnaryOperation::ReducedCos: return FromDouble(OpHandlers<IR::OP_F64COS>::handle(ToDouble(Value), Frame));
  case WasmSoftFloatUnaryOperation::ReducedTan: return FromDouble(OpHandlers<IR::OP_F64TAN>::handle(ToDouble(Value), Frame));
  case WasmSoftFloatUnaryOperation::ReducedF2XM1: return FromDouble(ReducedF2XM1(ToDouble(Value), Frame));
  case WasmSoftFloatUnaryOperation::ReducedSinCos: {
    const VectorScalarF64Pair Pair = OpHandlers<IR::OP_F64SINCOS>::handle(ToDouble(Value), Frame);
    const std::array<uint64_t, 2> Words {std::bit_cast<uint64_t>(Pair.val[0]), std::bit_cast<uint64_t>(Pair.val[1])};
    return std::bit_cast<WasmSoftFloatVector>(Words);
  }
  case WasmSoftFloatUnaryOperation::WaitStack:
    if (const uint8_t Code = PendingX87SignalCode(Frame->State)) {
      Frame->SynchronousFaultData = {
        .FaultToTopAndGeneratedException = true,
        .Signal = SIGFPE,
        .TrapNo = FEXCore::X86State::X86_TRAPNO_MF,
        .si_code = Code,
        .err_code = 0,
      };
      // Lane zero is the dispatcher's request to deliver the recorded fault.
      return FromWords({1, 0, 0, 0});
    }
    return {};
  case WasmSoftFloatUnaryOperation::XtractStack:
    CommitX87Extract(Frame->State);
    return {};
  case WasmSoftFloatUnaryOperation::RemainderStack:
  case WasmSoftFloatUnaryOperation::RemainderNearestStack:
    CommitX87Remainder(Frame->State, Kind == WasmSoftFloatUnaryOperation::RemainderNearestStack);
    return {};
  case WasmSoftFloatUnaryOperation::IntegerStore: {
    const auto Words = std::bit_cast<std::array<uint64_t, 2>>(Value);
    const auto Width = static_cast<X87IntegerStoreSize>(Words[1] & 0xff);
    const bool Fault = CommitX87IntegerStore(Frame, Words[0], Width, (Words[1] & 0x100) != 0, (Words[1] & 0x200) != 0);
    return FromWords({Fault, 0, 0, 0});
  }
  case WasmSoftFloatUnaryOperation::ExamineStack:
  case WasmSoftFloatUnaryOperation::ExamineReducedStack:
    ExamineX87Stack(Frame->State, Kind == WasmSoftFloatUnaryOperation::ExamineReducedStack);
    return {};
  case WasmSoftFloatUnaryOperation::SqrtStack:
    CommitX87SqrtStack(Frame);
    return {};
  case WasmSoftFloatUnaryOperation::BinaryStack: {
    const auto Words = std::bit_cast<std::array<uint64_t, 2>>(Value);
    CommitX87BinaryStack(Frame, Words[0]);
    return {};
  }
  case WasmSoftFloatUnaryOperation::TrigStack: {
    const auto Words = std::bit_cast<std::array<uint64_t, 2>>(Value);
    CommitX87TrigStack(Frame, static_cast<uint8_t>(Words[0] & 0xff));
    return {};
  }
  default: UnknownOperation(Operation);
  }

  return ToWasmVector(Result);
}
} // namespace FEXCore::CPU
