// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/X86Enums.h>

#include "X87Extract.h"
#include "X87RemainderState.h"

namespace FEXCore::CPU {

// Records raised x87 exception flags (IE/DE/ZE) and signals ES/B when any
// raised exception is unmasked in FCW. Returns true if unmasked.
inline bool RecordX87PremExtractFlags(FEXCore::Core::CPUState& State, uint16_t FCW, uint16_t Raised) noexcept {
  using namespace FEXCore::X86State;
  for (unsigned Bit = 0; Bit < 5; ++Bit) {
    if ((Raised & (1u << Bit)) != 0) {
      State.flags[X87FLAG_IE_LOC + Bit] = 1;
    }
  }
  if ((Raised & ~FCW) != 0) {
    State.flags[X87FLAG_ES_LOC] = 1;
    State.flags[X87FLAG_B_LOC] = 1;
    return true;
  }
  return false;
}

// Evaluates FXTRACT exponent or significand for register/IR paths with full
// edge-case handling (denormals, +/-0, +/-Inf, NaN, unsupported, unmasked ES/B).
inline X87ExtractValue EvalX87ExtractValue(FEXCore::Core::CPUState& State, uint16_t FCW, X87ExtractValue Input,
                                           bool ReturnExponent) noexcept {
  State.flags[FEXCore::X86State::X87FLAG_C1_LOC] = 0;
  const X87ExtractResult Result = EvaluateX87Extract(Input);
  RecordX87PremExtractFlags(State, FCW, Result.Raised);
  return ReturnExponent ? Result.Exponent : Result.Significand;
}

// Evaluates FPREM (Nearest=false) or FPREM1 (Nearest=true) for register/IR
// paths with full C0/C1/C2/C3 quotient/partial flags and IE/DE/ES/B signaling.
inline X87ExtractValue EvalX87RemainderValue(FEXCore::Core::CPUState& State, uint16_t FCW, X87ExtractValue Dividend,
                                             X87ExtractValue Divisor, bool Nearest) noexcept {
  using namespace FEXCore::X86State;
  using namespace X87RemainderStateDetail;

  constexpr X87ExtractValue Indefinite {IntegerBit | QuietBit, SignBit | MaxExponent};
  X87ExtractValue Value = Indefinite;
  uint16_t Raised = 0;
  uint8_t Quotient = 0;
  bool CompletedFinite = false;
  bool Partial = false;

  State.flags[X87FLAG_C1_LOC] = 0;
  State.flags[X87FLAG_C2_LOC] = 0;

  if (Unsupported(Dividend) || Unsupported(Divisor)) {
    Raised = Invalid;
  } else if (NaN(Dividend) || NaN(Divisor)) {
    Value = SelectNaN(Dividend, Divisor);
    Value.Significand |= QuietBit;
    if (Signaling(Dividend) || Signaling(Divisor)) {
      Raised = Invalid;
    }
  } else if (Infinity(Dividend) || Zero(Divisor)) {
    Raised = Invalid;
  } else {
    if (Infinity(Divisor) || Zero(Dividend)) {
      if (X87RemainderDetail::IsDenormal(Dividend) || X87RemainderDetail::IsDenormal(Divisor)) {
        Raised = Denormal;
      }
      Value = Dividend;
      if ((Value.SignExponent & MaxExponent) == 0 && (Value.Significand & IntegerBit) != 0) {
        Value.SignExponent |= 1;
      }
    } else {
      const auto Result = EvaluateFiniteX87Remainder(Dividend, Divisor, Nearest);
      Value = Result.Value;
      Quotient = Result.QuotientLow;
      Partial = Result.Partial;
      if (Result.OperandDenormal) {
        Raised |= Denormal;
      }
      constexpr uint16_t Underflow = 0x10;
      if (!Partial && (Value.SignExponent & MaxExponent) == 0 && Value.Significand != 0 &&
          (FCW & Underflow) == 0) {
        Raised |= Underflow;
      }
    }
    CompletedFinite = true;
  }

  constexpr uint16_t Underflow = 0x10;
  const uint16_t Unmasked = static_cast<uint16_t>(Raised & ~FCW);
  const bool Signaled = RecordX87PremExtractFlags(State, FCW, Raised);
  if (CompletedFinite && (!Signaled || Unmasked == Underflow)) {
    State.flags[X87FLAG_C2_LOC] = Partial;
    State.flags[X87FLAG_C0_LOC] = Partial ? 0 : (Quotient >> 2) & 1u;
    State.flags[X87FLAG_C3_LOC] = Partial ? 0 : (Quotient >> 1) & 1u;
    State.flags[X87FLAG_C1_LOC] = Partial ? 0 : Quotient & 1u;
  }
  return Value;
}

} // namespace FEXCore::CPU
