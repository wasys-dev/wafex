// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/X86Enums.h>

#include "Interface/Core/Runtime/GuestMemory.h"
#include "X87IntegerStore.h"

namespace FEXCore::CPU {

// The caller has materialized architectural x87 state and checked for any
// prior pending exception. A true return reports an immediate guest memory
// fault; a newly raised x87 exception is deferred to the next waiter.
inline bool CommitX87IntegerStore(FEXCore::Core::CpuStateFrame* Frame, uint64_t Address,
                                  X87IntegerStoreSize Size, bool Truncate, bool Pop) {
  using namespace FEXCore::X86State;
  constexpr uint16_t Invalid = X87ExtractDetail::Invalid;
  constexpr uint16_t Precision = 0x20;
  auto& State = Frame->State;
  const unsigned Top = State.flags[X87FLAG_TOP_LOC] & 7u;
  const unsigned TopTag = 1u << Top;
  const bool Underflow = (State.AbridgedFTW & TopTag) == 0;
  const unsigned Width = static_cast<unsigned>(Size);
  const X87IntegerStoreResult Result = Underflow
    ? X87IntegerStoreResult {uint64_t{1} << (Width - 1), Invalid, false}
    : EvaluateX87IntegerStore({State.mm[Top][0], static_cast<uint16_t>(State.mm[Top][1])}, Size, State.FCW, Truncate);
  const bool Unmasked = (Result.Raised & ~State.FCW) != 0;
  const bool SuppressStore = Unmasked && (Result.Raised & Invalid) != 0;

  // A destination fault takes precedence over a newly raised x87 exception.
  // Even when invalid suppresses the write, check the full writable span.
  if (!AccessWasmGuestIntegerStore(Address, Result.Bits, Frame, Width / 8, !SuppressStore)) {
    return true;
  }

  State.flags[X87FLAG_C1_LOC] = Result.C1;
  if (Underflow) {
    State.flags[X87FLAG_SF_LOC] = 1;
  }
  if (Result.Raised & Invalid) {
    State.flags[X87FLAG_IE_LOC] = 1;
  }
  if (Result.Raised & Precision) {
    State.flags[X87FLAG_PE_LOC] = 1;
  }
  if (Unmasked) {
    State.flags[X87FLAG_ES_LOC] = 1;
    State.flags[X87FLAG_B_LOC] = 1;
  }
  // Unmasked precision still writes the rounded result and performs the pop.
  if (Pop && !SuppressStore) {
    State.AbridgedFTW = static_cast<uint8_t>(State.AbridgedFTW & ~TopTag);
    State.flags[X87FLAG_TOP_LOC] = static_cast<uint8_t>((Top + 1u) & 7u);
  }
  return false;
}

} // namespace FEXCore::CPU
