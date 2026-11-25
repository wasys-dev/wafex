// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/X86Enums.h>

#include "X87Extract.h"

namespace FEXCore::CPU {

// The caller has flushed the x87 stack and checked for a prior pending
// exception. The operation can leave a new exception pending for a waiter.
inline void CommitX87Extract(FEXCore::Core::CPUState& State) noexcept {
  using namespace FEXCore::X86State;

  const unsigned Top = State.flags[X87FLAG_TOP_LOC] & 7u;
  const unsigned PushTop = (Top + 7u) & 7u;
  const unsigned TopTag = 1u << Top;
  const unsigned PushTag = 1u << PushTop;
  const bool Underflow = (State.AbridgedFTW & TopTag) == 0;
  const bool Overflow = !Underflow && (State.AbridgedFTW & PushTag) != 0;
  State.flags[X87FLAG_C1_LOC] = Overflow;

  X87ExtractResult Result;
  if (Underflow || Overflow) {
    // An empty source takes precedence over an occupied destination. Stack
    // faults also take precedence over any exception from the operand bits.
    constexpr X87ExtractValue Indefinite {0xc000000000000000ULL, 0xffff};
    Result = {Indefinite, Indefinite, 1};
    State.flags[X87FLAG_SF_LOC] = 1;
  } else {
    Result = EvaluateX87Extract({State.mm[Top][0], static_cast<uint16_t>(State.mm[Top][1])});
  }

  for (unsigned Bit = 0; Bit < 3; ++Bit) {
    if (Result.Raised & (1u << Bit)) {
      State.flags[X87FLAG_IE_LOC + Bit] = 1;
    }
  }
  if ((Result.Raised & ~State.FCW) != 0) {
    State.flags[X87FLAG_ES_LOC] = 1;
    State.flags[X87FLAG_B_LOC] = 1;
    return;
  }

  State.mm[Top][0] = Result.Exponent.Significand;
  State.mm[Top][1] = Result.Exponent.SignExponent;
  State.mm[PushTop][0] = Result.Significand.Significand;
  State.mm[PushTop][1] = Result.Significand.SignExponent;
  State.AbridgedFTW = static_cast<uint8_t>(State.AbridgedFTW | TopTag | PushTag);
  State.flags[X87FLAG_TOP_LOC] = static_cast<uint8_t>(PushTop);
}

} // namespace FEXCore::CPU
