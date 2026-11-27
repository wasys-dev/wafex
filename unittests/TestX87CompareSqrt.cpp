// SPDX-License-Identifier: MIT
#include "Interface/HLE/X87CompareSqrtState.h"

#include <cassert>
#include <cstdint>

namespace {
using namespace FEXCore::CPU::X87CompareSqrt;
using FEXCore::CPU::X87UnaryEdge::IntegerBit;
using FEXCore::CPU::X87UnaryEdge::MaxExponent;
using FEXCore::CPU::X87UnaryEdge::SignBit;
using namespace FEXCore::X86State;

void ResetFlags(FEXCore::Core::CpuStateFrame& Frame) {
  for (unsigned i = X87FLAG_IE_LOC; i <= X87FLAG_B_LOC; ++i) {
    Frame.State.flags[i] = 0;
  }
}

void TestSqrt() {
  FEXCore::Core::CpuStateFrame Frame {};
  bool ReturnIndefinite = false;

  // 1. Negative denormal -> IE (NOT DE!); masked IM returns Indefinite, unmasked sets ES/B and preserves Source.
  ResetFlags(Frame);
  assert(CheckSqrtPreconditions(&Frame, 0x037F, 1, SignBit, ReturnIndefinite));
  assert(ReturnIndefinite && Frame.State.flags[X87FLAG_IE_LOC] == 1 && Frame.State.flags[X87FLAG_DE_LOC] == 0);
  assert(Frame.State.flags[X87FLAG_ES_LOC] == 0);

  ResetFlags(Frame);
  assert(CheckSqrtPreconditions(&Frame, 0x037E, 1, SignBit, ReturnIndefinite));
  assert(!ReturnIndefinite && Frame.State.flags[X87FLAG_IE_LOC] == 1 && Frame.State.flags[X87FLAG_DE_LOC] == 0);
  assert(Frame.State.flags[X87FLAG_ES_LOC] == 1 && Frame.State.flags[X87FLAG_B_LOC] == 1);

  // 2. Positive denormal -> DE; masked DM continues (returns false), unmasked DM aborts with ES/B.
  ResetFlags(Frame);
  assert(!CheckSqrtPreconditions(&Frame, 0x037F, 1, 0, ReturnIndefinite));
  assert(Frame.State.flags[X87FLAG_DE_LOC] == 1 && Frame.State.flags[X87FLAG_IE_LOC] == 0 && Frame.State.flags[X87FLAG_ES_LOC] == 0);

  ResetFlags(Frame);
  assert(CheckSqrtPreconditions(&Frame, 0x037D, 1, 0, ReturnIndefinite));
  assert(!ReturnIndefinite && Frame.State.flags[X87FLAG_DE_LOC] == 1);
  assert(Frame.State.flags[X87FLAG_ES_LOC] == 1 && Frame.State.flags[X87FLAG_B_LOC] == 1);

  // 3. Unsupported encoding -> IE; masked returns Indefinite, unmasked sets ES/B.
  ResetFlags(Frame);
  assert(CheckSqrtPreconditions(&Frame, 0x037E, 1, 0x3fff, ReturnIndefinite));
  assert(!ReturnIndefinite && Frame.State.flags[X87FLAG_IE_LOC] == 1);
  assert(Frame.State.flags[X87FLAG_ES_LOC] == 1 && Frame.State.flags[X87FLAG_B_LOC] == 1);

  // 4. Post-FSQRT unmasked PM (inexact=1 vs PM=32) sets ES/B, does not reject result.
  ResetFlags(Frame);
  assert(!HandleSqrtPostExceptions(&Frame, 0x035F, 1));
  assert(Frame.State.flags[X87FLAG_ES_LOC] == 1 && Frame.State.flags[X87FLAG_B_LOC] == 1);

  // Post-FSQRT unmasked IM (invalid=16 vs IM=1) rejects result (returns true).
  ResetFlags(Frame);
  assert(HandleSqrtPostExceptions(&Frame, 0x037E, 16));
  assert(Frame.State.flags[X87FLAG_ES_LOC] == 1 && Frame.State.flags[X87FLAG_B_LOC] == 1);
}

void TestCompare() {
  FEXCore::Core::CpuStateFrame Frame {};
  bool Unordered = false;

  // 1. Classification & pseudo-denormal canonicalization.
  assert(ClassifyExt80Operand(0, 0) == Ext80CompareClass::Ordered);
  assert(ClassifyExt80Operand(1, 0) == Ext80CompareClass::Denormal);
  assert(ClassifyExt80Operand(IntegerBit, 0) == Ext80CompareClass::Denormal);
  assert(ClassifyExt80Operand(1, 0x3fff) == Ext80CompareClass::Unsupported);
  assert(ClassifyExt80Operand(IntegerBit | 1, MaxExponent) == Ext80CompareClass::SignalingNaN);
  assert(ClassifyExt80Operand(IntegerBit | QuietBit, MaxExponent) == Ext80CompareClass::QuietNaN);
  assert(CanonicalizePseudoDenormalSignExp(IntegerBit, SignBit) == (SignBit | 1u));
  assert(CanonicalizePseudoDenormalSignExp(1, SignBit) == SignBit);

  // 2. FUCOM (Quiet=true) with QNaN -> unordered, no IE.
  ResetFlags(Frame);
  assert(CheckComparePreconditions(&Frame, 0x037E, true, Ext80CompareClass::QuietNaN, Ext80CompareClass::Ordered, Unordered));
  assert(Unordered && Frame.State.flags[X87FLAG_IE_LOC] == 0 && Frame.State.flags[X87FLAG_ES_LOC] == 0);

  // 3. FCOM (Quiet=false) with QNaN -> IE + ES/B when unmasked.
  ResetFlags(Frame);
  assert(CheckComparePreconditions(&Frame, 0x037E, false, Ext80CompareClass::QuietNaN, Ext80CompareClass::Ordered, Unordered));
  assert(Unordered && Frame.State.flags[X87FLAG_IE_LOC] == 1 && Frame.State.flags[X87FLAG_ES_LOC] == 1 &&
         Frame.State.flags[X87FLAG_B_LOC] == 1);

  // 4. FUCOM with SNaN or Unsupported -> IE + ES/B when unmasked.
  ResetFlags(Frame);
  assert(CheckComparePreconditions(&Frame, 0x037E, true, Ext80CompareClass::Unsupported, Ext80CompareClass::Ordered, Unordered));
  assert(Unordered && Frame.State.flags[X87FLAG_IE_LOC] == 1 && Frame.State.flags[X87FLAG_ES_LOC] == 1);

  // 5. Ordered denormal -> DE + ES/B when DM unmasked; unordered skips DE.
  ResetFlags(Frame);
  RecordCompareDenormalIfOrdered(&Frame, 0x037D, false, Ext80CompareClass::Denormal, Ext80CompareClass::Ordered);
  assert(Frame.State.flags[X87FLAG_DE_LOC] == 1 && Frame.State.flags[X87FLAG_ES_LOC] == 1 && Frame.State.flags[X87FLAG_B_LOC] == 1);

  ResetFlags(Frame);
  RecordCompareDenormalIfOrdered(&Frame, 0x037D, true, Ext80CompareClass::Denormal, Ext80CompareClass::QuietNaN);
  assert(Frame.State.flags[X87FLAG_DE_LOC] == 0 && Frame.State.flags[X87FLAG_ES_LOC] == 0);
}
} // namespace

int main() {
  TestSqrt();
  TestCompare();
  return 0;
}
