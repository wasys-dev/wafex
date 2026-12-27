// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/X86Enums.h>

#include "X87Remainder.h"

namespace FEXCore::CPU {
namespace X87RemainderStateDetail {
using namespace X87ExtractDetail;

constexpr bool Unsupported(X87ExtractValue Value) noexcept {
  return (Value.SignExponent & MaxExponent) != 0 && (Value.Significand & IntegerBit) == 0;
}
constexpr bool NaN(X87ExtractValue Value) noexcept {
  return (Value.SignExponent & MaxExponent) == MaxExponent && Value.Significand != IntegerBit;
}
constexpr bool Infinity(X87ExtractValue Value) noexcept {
  return (Value.SignExponent & MaxExponent) == MaxExponent && Value.Significand == IntegerBit;
}
constexpr bool Zero(X87ExtractValue Value) noexcept {
  return (Value.SignExponent & MaxExponent) == 0 && Value.Significand == 0;
}
constexpr bool Signaling(X87ExtractValue Value) noexcept {
  return NaN(Value) && (Value.Significand & QuietBit) == 0;
}
constexpr X87ExtractValue SelectNaN(X87ExtractValue Left, X87ExtractValue Right) noexcept {
  if (!NaN(Left)) return Right;
  if (!NaN(Right)) return Left;
  if (Signaling(Left) != Signaling(Right)) return Signaling(Left) ? Right : Left;
  if (Left.Significand != Right.Significand) return Left.Significand > Right.Significand ? Left : Right;
  return Left.SignExponent < Right.SignExponent ? Left : Right;
}
} // namespace X87RemainderStateDetail

// Stack state is materialized and prior pending exceptions have already passed
// the waiting-instruction gate. Only ST0 may commit; ST1 and TOP never change.
inline void CommitX87Remainder(FEXCore::Core::CPUState& State, bool Nearest) noexcept {
  using namespace FEXCore::X86State;
  using namespace X87RemainderStateDetail;
  const unsigned Top = State.flags[X87FLAG_TOP_LOC] & 7u;
  const unsigned DivisorSlot = (Top + 1u) & 7u;
  const bool Empty = (State.AbridgedFTW & (1u << Top)) == 0 ||
                     (State.AbridgedFTW & (1u << DivisorSlot)) == 0;
  X87ExtractValue Dividend {}, Divisor {};
  if (!Empty) {
    Dividend = {State.mm[Top][0], static_cast<uint16_t>(State.mm[Top][1])};
    Divisor = {State.mm[DivisorSlot][0], static_cast<uint16_t>(State.mm[DivisorSlot][1])};
  }
  constexpr uint16_t Underflow = 0x10;
  constexpr X87ExtractValue Indefinite {IntegerBit | QuietBit, SignBit | MaxExponent};
  X87ExtractValue Value = Indefinite;
  uint16_t Raised = 0;
  uint8_t Quotient = 0;
  bool CompletedFinite = false;
  bool Partial = false;
  State.flags[X87FLAG_C1_LOC] = 0;
  State.flags[X87FLAG_C2_LOC] = 0;

  if (Empty) {
    Raised = Invalid;
    State.flags[X87FLAG_SF_LOC] = 1;
  } else if (Unsupported(Dividend) || Unsupported(Divisor)) {
    Raised = Invalid;
  } else if (NaN(Dividend) || NaN(Divisor)) {
    Value = SelectNaN(Dividend, Divisor);
    Value.Significand |= QuietBit;
    if (Signaling(Dividend) || Signaling(Divisor)) Raised = Invalid;
  } else if (Infinity(Dividend) || Zero(Divisor)) {
    Raised = Invalid;
  } else {
    if (Infinity(Divisor) || Zero(Dividend)) {
      if (X87RemainderDetail::IsDenormal(Dividend) || X87RemainderDetail::IsDenormal(Divisor)) Raised = Denormal;
      Value = Dividend;
      // Pseudo-denormals have the minimum normal value after computation.
      if ((Value.SignExponent & MaxExponent) == 0 && (Value.Significand & IntegerBit)) Value.SignExponent |= 1;
    } else {
      const auto Result = EvaluateFiniteX87Remainder(Dividend, Divisor, Nearest);
      Value = Result.Value;
      Quotient = Result.QuotientLow;
      Partial = Result.Partial;
      if (Result.OperandDenormal) Raised |= Denormal;
      // FPREM/FPREM1 are exact: masked UM=1 keeps UE=0, while unmasked UM=0
      // raises UE (+ ES/B) on a completed nonzero subnormal remainder.
      if (!Partial && (Value.SignExponent & MaxExponent) == 0 && Value.Significand != 0 &&
          (State.FCW & Underflow) == 0) {
        Raised |= Underflow;
      }
    }
    CompletedFinite = true;
  }

  if (Raised & Invalid) State.flags[X87FLAG_IE_LOC] = 1;
  if (Raised & Denormal) State.flags[X87FLAG_DE_LOC] = 1;
  if (Raised & Underflow) State.flags[X87FLAG_UE_LOC] = 1;
  const uint16_t Unmasked = static_cast<uint16_t>(Raised & ~State.FCW);
  if (CompletedFinite && (Unmasked == 0 || Unmasked == Underflow)) {
    // Only C2 is defined for partial reduction; its quotient bits are not
    // valid. Completed reductions publish the three low quotient bits.
    State.flags[X87FLAG_C2_LOC] = Partial;
    State.flags[X87FLAG_C0_LOC] = Partial ? 0 : (Quotient >> 2) & 1u;
    State.flags[X87FLAG_C3_LOC] = Partial ? 0 : (Quotient >> 1) & 1u;
    State.flags[X87FLAG_C1_LOC] = Partial ? 0 : Quotient & 1u;
  }
  if (Unmasked != 0) {
    State.flags[X87FLAG_ES_LOC] = 1;
    State.flags[X87FLAG_B_LOC] = 1;
    return;
  }
  State.mm[Top][0] = Value.Significand;
  State.mm[Top][1] = Value.SignExponent;
  State.AbridgedFTW = static_cast<uint8_t>(State.AbridgedFTW | (1u << Top));
}
} // namespace FEXCore::CPU
