// SPDX-License-Identifier: MIT
#include "Interface/Core/Helpers/X87ExtractState.h"
#include "Interface/Core/Helpers/X87PremExtractState.h"

#include <cassert>
#include <cstdint>

namespace {
using FEXCore::CPU::CommitX87Extract;
using FEXCore::CPU::CommitX87Remainder;
using FEXCore::CPU::EvalX87ExtractValue;
using FEXCore::CPU::EvalX87RemainderValue;
using FEXCore::CPU::X87ExtractValue;
using namespace FEXCore::X86State;

constexpr uint64_t IntegerBit = uint64_t {1} << 63;
constexpr uint64_t QuietBit = uint64_t {1} << 62;
constexpr uint16_t MaxExponent = 0x7fff;
constexpr uint16_t SignBit = 0x8000;
constexpr uint16_t Bias = 0x3fff;

void ResetState(FEXCore::Core::CPUState& State, uint16_t FCW = 0x037f) {
  for (auto& Flag : State.flags) {
    Flag = 0;
  }
  for (auto& Reg : State.mm) {
    Reg[0] = 0;
    Reg[1] = 0;
  }
  State.FCW = FCW;
  State.flags[X87FLAG_TOP_LOC] = 7;
  State.AbridgedFTW = 0x80; // ST(0) = slot 7 occupied
}

void SetSlot(FEXCore::Core::CPUState& State, unsigned Offset, X87ExtractValue Val) {
  const unsigned Top = State.flags[X87FLAG_TOP_LOC] & 7u;
  const unsigned Slot = (Top + Offset) & 7u;
  State.mm[Slot][0] = Val.Significand;
  State.mm[Slot][1] = Val.SignExponent;
  State.AbridgedFTW |= static_cast<uint8_t>(1u << Slot);
}

X87ExtractValue GetSlot(const FEXCore::Core::CPUState& State, unsigned Offset) {
  const unsigned Top = State.flags[X87FLAG_TOP_LOC] & 7u;
  const unsigned Slot = (Top + Offset) & 7u;
  return {State.mm[Slot][0], static_cast<uint16_t>(State.mm[Slot][1])};
}

void TestExtract() {
  FEXCore::Core::CPUState State {};

  // 1. +0.0 -> ST(0)=+0.0, ST(1)=-Inf, ZE=1, ES/B when ZM unmasked (FCW=0x037B).
  ResetState(State, 0x037B);
  SetSlot(State, 0, {0, 0});
  CommitX87Extract(State);
  assert(State.flags[X87FLAG_ZE_LOC] == 1);
  assert(State.flags[X87FLAG_ES_LOC] == 1);
  assert(State.flags[X87FLAG_B_LOC] == 1);
  assert((State.flags[X87FLAG_TOP_LOC] & 7u) == 7); // Unmasked: stack not modified

  // Masked +0.0 and -0.0
  ResetState(State, 0x037F);
  SetSlot(State, 0, {0, SignBit});
  CommitX87Extract(State);
  assert(State.flags[X87FLAG_ZE_LOC] == 1 && State.flags[X87FLAG_ES_LOC] == 0);
  assert((State.flags[X87FLAG_TOP_LOC] & 7u) == 6);
  assert(GetSlot(State, 0).Significand == 0 && GetSlot(State, 0).SignExponent == SignBit);
  assert(GetSlot(State, 1).Significand == IntegerBit && GetSlot(State, 1).SignExponent == (SignBit | MaxExponent));

  // 2. +/-Inf -> ST(0)=+/-Inf, ST(1)=+Inf, no exception.
  ResetState(State, 0x0340);
  SetSlot(State, 0, {IntegerBit, SignBit | MaxExponent});
  CommitX87Extract(State);
  assert(State.flags[X87FLAG_IE_LOC] == 0 && State.flags[X87FLAG_ZE_LOC] == 0 && State.flags[X87FLAG_ES_LOC] == 0);
  assert(GetSlot(State, 0).Significand == IntegerBit && GetSlot(State, 0).SignExponent == (SignBit | MaxExponent));
  assert(GetSlot(State, 1).Significand == IntegerBit && GetSlot(State, 1).SignExponent == MaxExponent);

  // 3. Denormal input -> DE, normalized mantissa in [1, 2), negative true unbiased exponent.
  ResetState(State, 0x037F);
  SetSlot(State, 0, {1, 0}); // 2^-16445
  CommitX87Extract(State);
  assert(State.flags[X87FLAG_DE_LOC] == 1 && State.flags[X87FLAG_ES_LOC] == 0);
  assert(GetSlot(State, 0).Significand == IntegerBit && GetSlot(State, 0).SignExponent == Bias);
  // Exponent = -16445 = -(0x403d) -> 0x403d = 0b0100_0000_0011_1101 << 49, exp = Bias + 14 = 0x400d
  assert((GetSlot(State, 1).SignExponent & SignBit) != 0);
  assert((GetSlot(State, 1).SignExponent & MaxExponent) == (Bias + 14));
  assert(GetSlot(State, 1).Significand == (uint64_t {16445} << 49));

  // Denormal with unmasked DM (FCW=0x037D) -> DE + ES + B.
  ResetState(State, 0x037D);
  auto ExpVal = EvalX87ExtractValue(State, State.FCW, {1, 0}, true);
  assert(State.flags[X87FLAG_DE_LOC] == 1 && State.flags[X87FLAG_ES_LOC] == 1 && State.flags[X87FLAG_B_LOC] == 1);
  assert((ExpVal.SignExponent & SignBit) != 0);

  // 4. Unsupported encoding -> IE + ES/B when unmasked.
  ResetState(State, 0x037E);
  auto Unsup = EvalX87ExtractValue(State, State.FCW, {1, Bias}, false);
  assert(State.flags[X87FLAG_IE_LOC] == 1 && State.flags[X87FLAG_ES_LOC] == 1 && State.flags[X87FLAG_B_LOC] == 1);
  assert(Unsup.SignExponent == (SignBit | MaxExponent) && Unsup.Significand == (IntegerBit | QuietBit));
}

void TestRemainder() {
  FEXCore::Core::CPUState State {};

  // 1. FPREM: 7.0 / 2.0 -> rem = 1.0, Q = 3 -> Q2=0, Q1=1, Q0=1 -> C0=0, C3=1, C1=1, C2=0.
  ResetState(State, 0x0340);
  const X87ExtractValue Seven {uint64_t {7} << 61, Bias + 2};
  const X87ExtractValue Two {IntegerBit, Bias + 1};
  auto Rem1 = EvalX87RemainderValue(State, State.FCW, Seven, Two, false);
  assert(Rem1.SignExponent == Bias && Rem1.Significand == IntegerBit);
  assert(State.flags[X87FLAG_C2_LOC] == 0);
  assert(State.flags[X87FLAG_C0_LOC] == 0);
  assert(State.flags[X87FLAG_C3_LOC] == 1);
  assert(State.flags[X87FLAG_C1_LOC] == 1);

  // 2. FPREM1: 7.0 / 2.0 -> rem = -1.0, Q = 4 -> Q2=1, Q1=0, Q0=0 -> C0=1, C3=0, C1=0, C2=0.
  ResetState(State, 0x0340);
  auto Rem2 = EvalX87RemainderValue(State, State.FCW, Seven, Two, true);
  assert(Rem2.SignExponent == (SignBit | Bias) && Rem2.Significand == IntegerBit);
  assert(State.flags[X87FLAG_C2_LOC] == 0);
  assert(State.flags[X87FLAG_C0_LOC] == 1);
  assert(State.flags[X87FLAG_C3_LOC] == 0);
  assert(State.flags[X87FLAG_C1_LOC] == 0);

  // 3. Partial reduction: |exp1 - exp2| >= 64 -> C2 = 1.
  ResetState(State, 0x0340);
  const X87ExtractValue Big {IntegerBit, Bias + 70};
  const X87ExtractValue One {IntegerBit, Bias};
  auto Part = EvalX87RemainderValue(State, State.FCW, Big, One, false);
  assert(State.flags[X87FLAG_C2_LOC] == 1);
  assert(Part.Significand == 0 || (Part.SignExponent & MaxExponent) < Bias + 70);

  // 4. Zero divisor -> IE + ES/B when IM unmasked (FCW=0x037E).
  ResetState(State, 0x037E);
  SetSlot(State, 0, One);
  SetSlot(State, 1, {0, 0});
  CommitX87Remainder(State, false);
  assert(State.flags[X87FLAG_IE_LOC] == 1 && State.flags[X87FLAG_ES_LOC] == 1 && State.flags[X87FLAG_B_LOC] == 1);

  // 5. Inf dividend -> IE + ES/B when IM unmasked.
  ResetState(State, 0x037E);
  EvalX87RemainderValue(State, State.FCW, {IntegerBit, MaxExponent}, One, true);
  assert(State.flags[X87FLAG_IE_LOC] == 1 && State.flags[X87FLAG_ES_LOC] == 1 && State.flags[X87FLAG_B_LOC] == 1);

  // 6. Denormal operand -> DE + ES/B when DM unmasked (FCW=0x037D).
  ResetState(State, 0x037D);
  EvalX87RemainderValue(State, State.FCW, {2, 0}, {1, 0}, false);
  assert(State.flags[X87FLAG_DE_LOC] == 1 && State.flags[X87FLAG_ES_LOC] == 1 && State.flags[X87FLAG_B_LOC] == 1);

  // 7. QNaN propagates without IE; SNaN quiets and raises IE + ES/B when unmasked;
  //    Unsupported operand raises IE; -0.0 / +Inf returns -0.0 with C2=0 and Q=0.
  ResetState(State, 0x037E);
  const X87ExtractValue QNaN {IntegerBit | QuietBit | 7u, MaxExponent};
  auto RemQNaN = EvalX87RemainderValue(State, State.FCW, QNaN, One, false);
  assert(RemQNaN.SignExponent == MaxExponent && RemQNaN.Significand == QNaN.Significand);
  assert(State.flags[X87FLAG_IE_LOC] == 0 && State.flags[X87FLAG_ES_LOC] == 0);

  ResetState(State, 0x037E);
  const X87ExtractValue SNaN {IntegerBit | 5u, MaxExponent};
  auto RemSNaN = EvalX87RemainderValue(State, State.FCW, One, SNaN, true);
  assert(RemSNaN.SignExponent == MaxExponent && RemSNaN.Significand == (SNaN.Significand | QuietBit));
  assert(State.flags[X87FLAG_IE_LOC] == 1 && State.flags[X87FLAG_ES_LOC] == 1 && State.flags[X87FLAG_B_LOC] == 1);

  ResetState(State, 0x037E);
  auto RemUnsup = EvalX87RemainderValue(State, State.FCW, {1, Bias}, One, false);
  assert(RemUnsup.SignExponent == (SignBit | MaxExponent) && RemUnsup.Significand == (IntegerBit | QuietBit));
  assert(State.flags[X87FLAG_IE_LOC] == 1 && State.flags[X87FLAG_ES_LOC] == 1);

  ResetState(State, 0x037F);
  auto RemZero = EvalX87RemainderValue(State, State.FCW, {0, SignBit}, {IntegerBit, MaxExponent}, false);
  assert(RemZero.SignExponent == SignBit && RemZero.Significand == 0);
  assert(State.flags[X87FLAG_IE_LOC] == 0 && State.flags[X87FLAG_C2_LOC] == 0 &&
         State.flags[X87FLAG_C0_LOC] == 0 && State.flags[X87FLAG_C3_LOC] == 0 && State.flags[X87FLAG_C1_LOC] == 0);
}
} // namespace

int main() {
  TestExtract();
  TestRemainder();
  return 0;
}
