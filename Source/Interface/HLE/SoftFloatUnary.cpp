// SPDX-License-Identifier: MIT
#include "FEXWasm/SoftFloatUnary.h"
#include "X87Examine.h"
#include "X87ExtractState.h"
#include "X87IntegerStoreState.h"
#include "X87RemainderState.h"

#include "Interface/Core/Interpreter/Fallbacks/F80Fallbacks.h"

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Utils/LogManager.h>

#include <array>
#include <bit>
#include <cstdint>
#include <signal.h>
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

  GuestVector RoundX87ToInteger(uint16_t FCW, GuestVector Source, GuestFrame* Frame) {
    FEXCORE_PROFILE_INSTANT_INCREMENT(Frame->Thread, AccumulatedFloatFallbackCount, 1);
    ScopedSoftFloatState State {FCW, Frame, true};
    // FRNDINT records #P when it changes a finite operand.
    return X80SoftFloat(extF80_roundToInt(&State.State, X80SoftFloat {Source}, State.State.roundingMode, true));
  }

  void RecordPendingX87Exception(GuestFrame* Frame) {
    using namespace FEXCore::X86State;
    Frame->State.flags[X87FLAG_ES_LOC] = 1;
    Frame->State.flags[X87FLAG_B_LOC] = 1;
  }

  GuestVector SqrtX87(uint16_t FCW, WasmSoftFloatVector Value, GuestVector Source, GuestFrame* Frame) {
    using namespace FEXCore::X86State;
    FEXCORE_PROFILE_INSTANT_INCREMENT(Frame->Thread, AccumulatedFloatFallbackCount, 1);
    const auto Words = ToWords(Value);
    const uint16_t SignExponent = static_cast<uint16_t>(Words[2]);
    const uint16_t Exponent = SignExponent & 0x7fff;
    const bool Negative = (SignExponent & 0x8000) != 0;
    const bool HasIntegerBit = (Words[1] & 0x80000000) != 0;
    const bool HasSignificand = Words[0] != 0 || Words[1] != 0;

    // extF80_sqrt normalizes unsupported encodings before operating on them.
    // x87 instead raises invalid for an exponent-nonzero encoding with no
    // explicit integer bit; the masked case returns the invalid-operation indefinite.
    if (Exponent != 0 && !HasIntegerBit) {
      Frame->State.flags[X87FLAG_IE_LOC] = 1;
      if ((FCW & 0x0001) != 0) {
        return X80SoftFloat(1, 0x7fff, UINT64_C(0xc000000000000000));
      }
      RecordPendingX87Exception(Frame);
      return Source;
    }

    if (!Negative && Exponent == 0 && HasSignificand) {
      Frame->State.flags[X87FLAG_DE_LOC] = 1;
      if ((FCW & 0x0002) == 0) {
        // Report #D before rounding can produce a result or raise #P.
        RecordPendingX87Exception(Frame);
        return Source;
      }
    }

    ScopedSoftFloatState State {FCW, Frame};
    const GuestVector Result = X80SoftFloat::FSQRT(&State.State, X80SoftFloat {Source});
    const bool Invalid = (State.State.exceptionFlags & softfloat_flag_invalid) != 0;
    const bool Inexact = (State.State.exceptionFlags & softfloat_flag_inexact) != 0;
    if (Invalid && (FCW & 0x0001) == 0) {
      RecordPendingX87Exception(Frame);
      return Source;
    }
    if (Inexact && (FCW & 0x0020) == 0) {
      RecordPendingX87Exception(Frame);
    }
    return Result;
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
    const X80SoftFloat Input {Source};
    constexpr uint16_t SmallExponentLimit = 0x3fff + SmallF2XM1Exponent;
    const bool HasIntegerBit = (Input.Significand >> 63) != 0;
    if (Input.Top.Exponent >= SmallExponentLimit || HasIntegerBit != (Input.Top.Exponent != 0)) {
      return OpHandlers<IR::OP_F80F2XM1>::handle(FCW, Source, Frame);
    }

    FEXCORE_PROFILE_INSTANT_INCREMENT(Frame->Thread, AccumulatedFloatFallbackCount, 1);
    if (Input.Significand == 0) {
      return Source; // Preserve the sign of an exact zero.
    }

    ScopedSoftFloatState Output {FCW, Frame, true};
    softfloat_state Working = Output.State;
    Working.roundingMode = softfloat_round_near_even;
    const float128_t Extended = extF80_to_f128(&Working, Input);
    const float128_t Result = SmallF2XM1(Working, Extended);
    Output.State.exceptionFlags |= Working.exceptionFlags;
    return X80SoftFloat(f128_to_extF80(&Output.State, Result));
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

    FEXCORE_PROFILE_INSTANT_INCREMENT(Frame->Thread, AccumulatedFloatFallbackCount, 1);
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

  [[noreturn]] void UnknownOperation(uint32_t Operation) {
    ERROR_AND_DIE_FMT("Unknown Wasm x87 unary operation {}", Operation);
  }
} // namespace

extern "C" FEX_DEFAULT_VISIBILITY WasmSoftFloatVector FEXWasmSoftFloatUnary(GuestFrame* Frame, uint32_t Operation, WasmSoftFloatVector Value) {
  RequireValidFrame(Frame);
  const uint16_t FCW = Frame->State.FCW;
  const GuestVector Source = ToGuestVector(Value);
  GuestVector Result {};

  const auto Kind = static_cast<WasmSoftFloatUnaryOperation>(Operation);
  switch (Kind) {
  case WasmSoftFloatUnaryOperation::Sqrt: Result = SqrtX87(FCW, Value, Source, Frame); break;
  case WasmSoftFloatUnaryOperation::Round: Result = RoundX87ToInteger(FCW, Source, Frame); break;
  case WasmSoftFloatUnaryOperation::XtractExponent: Result = OpHandlers<IR::OP_F80XTRACT_EXP>::handle(FCW, Source, Frame); break;
  case WasmSoftFloatUnaryOperation::XtractSignificand: Result = OpHandlers<IR::OP_F80XTRACT_SIG>::handle(FCW, Source, Frame); break;
  case WasmSoftFloatUnaryOperation::F2XM1: Result = F2XM1(FCW, Source, Frame); break;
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
  default: UnknownOperation(Operation);
  }

  return ToWasmVector(Result);
}
} // namespace FEXCore::CPU
