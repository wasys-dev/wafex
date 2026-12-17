// SPDX-License-Identifier: MIT
#include "Interface/Core/Helpers/X87UnaryEdgeState.h"

#include <cassert>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>

namespace {
using FEXCore::CPU::X87UnaryEdge::CheckUnaryOperandPreconditions;
using FEXCore::CPU::X87UnaryEdge::IntegerBit;
using FEXCore::CPU::X87UnaryEdge::SignalSoftFloatUnmasked;
using FEXCore::CPU::X87UnaryEdge::SignalUnmaskedX87Flags;
using namespace FEXCore::X86State;

void ResetFlags(FEXCore::Core::CpuStateFrame& Frame) {
  for (unsigned i = X87FLAG_IE_LOC; i <= X87FLAG_B_LOC; ++i) {
    Frame.State.flags[i] = 0;
  }
}
} // namespace

int main() {
  FEXCore::Core::CpuStateFrame Frame {};

  // 1. Unsupported encoding -> IE; ES/B only when IM (bit 0) is unmasked.
  ResetFlags(Frame);
  bool Unsupported = false;
  assert(CheckUnaryOperandPreconditions(&Frame, 0x037F, 0x3fff, 1, Unsupported));
  assert(Unsupported && Frame.State.flags[X87FLAG_IE_LOC] == 1 && Frame.State.flags[X87FLAG_ES_LOC] == 0);

  ResetFlags(Frame);
  assert(CheckUnaryOperandPreconditions(&Frame, 0x037E, 0x3fff, 1, Unsupported));
  assert(Unsupported && Frame.State.flags[X87FLAG_IE_LOC] == 1);
  assert(Frame.State.flags[X87FLAG_ES_LOC] == 1 && Frame.State.flags[X87FLAG_B_LOC] == 1);

  // 2. Denormal operand -> DE; aborts & sets ES/B only when DM (bit 1) is unmasked.
  ResetFlags(Frame);
  assert(!CheckUnaryOperandPreconditions(&Frame, 0x037F, 0, 1, Unsupported));
  assert(!Unsupported && Frame.State.flags[X87FLAG_DE_LOC] == 1 && Frame.State.flags[X87FLAG_ES_LOC] == 0);

  ResetFlags(Frame);
  assert(CheckUnaryOperandPreconditions(&Frame, 0x037D, 0, 1, Unsupported));
  assert(!Unsupported && Frame.State.flags[X87FLAG_DE_LOC] == 1);
  assert(Frame.State.flags[X87FLAG_ES_LOC] == 1 && Frame.State.flags[X87FLAG_B_LOC] == 1);

  // 3. Normal operand -> no precondition flags.
  ResetFlags(Frame);
  assert(!CheckUnaryOperandPreconditions(&Frame, 0x0340, 0x3fff, IntegerBit, Unsupported));
  assert(!Unsupported && Frame.State.flags[X87FLAG_IE_LOC] == 0 && Frame.State.flags[X87FLAG_DE_LOC] == 0);

  // 4. SignalSoftFloatUnmasked maps SoftFloat-3e bits (1=inexact, 2=underflow,
  // 4=overflow, 8=infinite, 16=invalid) to x87 FCW mask bits (IM..PM).
  ResetFlags(Frame);
  assert(!SignalSoftFloatUnmasked(&Frame, 0x037F, 1)); // Masked PE
  assert(Frame.State.flags[X87FLAG_ES_LOC] == 0);

  ResetFlags(Frame);
  assert(SignalSoftFloatUnmasked(&Frame, 0x035F, 1)); // Unmasked PM + inexact=1
  assert(Frame.State.flags[X87FLAG_ES_LOC] == 1 && Frame.State.flags[X87FLAG_B_LOC] == 1);

  ResetFlags(Frame);
  assert(SignalSoftFloatUnmasked(&Frame, 0x036F, 2)); // Unmasked UM + underflow=2
  assert(Frame.State.flags[X87FLAG_ES_LOC] == 1 && Frame.State.flags[X87FLAG_B_LOC] == 1);

  ResetFlags(Frame);
  assert(SignalSoftFloatUnmasked(&Frame, 0x0377, 4)); // Unmasked OM + overflow=4
  assert(Frame.State.flags[X87FLAG_ES_LOC] == 1 && Frame.State.flags[X87FLAG_B_LOC] == 1);

  ResetFlags(Frame);
  assert(SignalSoftFloatUnmasked(&Frame, 0x037B, 8)); // Unmasked ZM + infinite=8
  assert(Frame.State.flags[X87FLAG_ES_LOC] == 1 && Frame.State.flags[X87FLAG_B_LOC] == 1);

  // Cross-mask non-interference: IM unmasked (PM masked) must NOT trigger on inexact=1,
  // while invalid=16 MUST trigger.
  ResetFlags(Frame);
  assert(!SignalSoftFloatUnmasked(&Frame, 0x037E, 1));
  assert(Frame.State.flags[X87FLAG_ES_LOC] == 0);
  assert(SignalSoftFloatUnmasked(&Frame, 0x037E, 16));
  assert(Frame.State.flags[X87FLAG_ES_LOC] == 1 && Frame.State.flags[X87FLAG_B_LOC] == 1);

  ResetFlags(Frame);
  Frame.State.flags[X87FLAG_ZE_LOC] = 1;
  assert(SignalUnmaskedX87Flags(&Frame, 0x037B)); // Unmasked ZM
  assert(Frame.State.flags[X87FLAG_ES_LOC] == 1 && Frame.State.flags[X87FLAG_B_LOC] == 1);

  // 5. Pseudo-denormal (Exponent == 0, IntegerBit != 0) raises DE (not Unsupported); -0.0 / +Inf / QNaN do not trip preconditions.
  ResetFlags(Frame);
  assert(!CheckUnaryOperandPreconditions(&Frame, 0x037F, 0, IntegerBit, Unsupported));
  assert(!Unsupported && Frame.State.flags[X87FLAG_DE_LOC] == 1 && Frame.State.flags[X87FLAG_IE_LOC] == 0);

  ResetFlags(Frame);
  assert(CheckUnaryOperandPreconditions(&Frame, 0x037D, 0, IntegerBit, Unsupported));
  assert(!Unsupported && Frame.State.flags[X87FLAG_DE_LOC] == 1 && Frame.State.flags[X87FLAG_ES_LOC] == 1);

  ResetFlags(Frame);
  assert(!CheckUnaryOperandPreconditions(&Frame, 0x0340, 0x8000, 0, Unsupported)); // -0.0
  assert(!CheckUnaryOperandPreconditions(&Frame, 0x0340, 0x7fff, IntegerBit, Unsupported)); // +Inf
  assert(!CheckUnaryOperandPreconditions(&Frame, 0x0340, 0x7fff, IntegerBit | (uint64_t {1} << 62), Unsupported)); // QNaN
  assert(Frame.State.flags[X87FLAG_IE_LOC] == 0 && Frame.State.flags[X87FLAG_DE_LOC] == 0);

  // 6. SignalSoftFloatUnmasked(0) with all exceptions unmasked (FCW=0x0340) does not set ES/B;
  //    SignalUnmaskedX87Flags with all exceptions masked (FCW=0x037F) returns false even when all 6 flags are set.
  ResetFlags(Frame);
  assert(!SignalSoftFloatUnmasked(&Frame, 0x0340, 0));
  assert(Frame.State.flags[X87FLAG_ES_LOC] == 0 && Frame.State.flags[X87FLAG_B_LOC] == 0);

  for (unsigned FlagLoc : {X87FLAG_IE_LOC, X87FLAG_DE_LOC, X87FLAG_ZE_LOC, X87FLAG_OE_LOC, X87FLAG_UE_LOC, X87FLAG_PE_LOC}) {
    Frame.State.flags[FlagLoc] = 1;
  }
  assert(!SignalUnmaskedX87Flags(&Frame, 0x037F));
  assert(Frame.State.flags[X87FLAG_ES_LOC] == 0 && Frame.State.flags[X87FLAG_B_LOC] == 0);

  // 7. Verify SoftFloat.cpp and SoftFloatUnary.cpp invariants.
  {
    const auto RepoRoot = std::filesystem::path(__FILE__).parent_path().parent_path();
    const auto ReadText = [&](const char* RelPath) {
      std::ifstream In(RepoRoot / RelPath);
      assert(In.is_open());
      return std::string((std::istreambuf_iterator<char>(In)), std::istreambuf_iterator<char>());
    };

    const std::string SfSrc = ReadText("Source/Interface/Core/Helpers/SoftFloat.cpp");
    assert(SfSrc.find("X87Scale::RecordX87Flag(Frame, FCW, X87FLAG_PE_LOC, 0x0020)") != std::string::npos);

    const std::string SfUnarySrc = ReadText("Source/Interface/Core/Helpers/SoftFloatUnary.cpp");
    assert(SfUnarySrc.find("(Input.Significand >> 63) != 0 && Exp >= (0x3fff + 63) && Exp < 0x7fff") != std::string::npos);
  }

  return 0;
}
