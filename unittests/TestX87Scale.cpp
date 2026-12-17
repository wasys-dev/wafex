// SPDX-License-Identifier: MIT
#include "Interface/Core/Helpers/X87ScaleState.h"

#include <cassert>
#include <cstdint>

namespace {
using FEXCore::CPU::X87Scale::Ext80Value;
using FEXCore::CPU::X87Scale::InfinityExponent;
using FEXCore::CPU::X87Scale::IntegerBit;
using FEXCore::CPU::X87Scale::ScaleExt80;

void ResetFlags(FEXCore::Core::CpuStateFrame& Frame) {
  for (unsigned i = FEXCore::X86State::X87FLAG_IE_LOC; i <= FEXCore::X86State::X87FLAG_B_LOC; ++i) {
    Frame.State.flags[i] = 0;
  }
}
} // namespace

int main() {
  FEXCore::Core::CpuStateFrame Frame {};
  bool MulCalled = false;
  auto MockMul = [&](uint16_t FCW, const Ext80Value& L, const Ext80Value& R) -> Ext80Value {
    MulCalled = true;
    // Simulate overflow / underflow / NaN signaling in MockMul.
    if (L.Exponent == InfinityExponent && (L.Significand & (IntegerBit - 1)) != 0) {
      if ((L.Significand & (IntegerBit >> 1)) == 0) {
        FEXCore::CPU::X87Scale::RecordX87Flag(&Frame, FCW, FEXCore::X86State::X87FLAG_IE_LOC, 0x0001);
      }
      return {L.Sign, InfinityExponent, L.Significand | (IntegerBit >> 1)};
    }
    if (L.Exponent == InfinityExponent - 1 && R.Exponent == 0x3fff + 1) {
      FEXCore::CPU::X87Scale::RecordX87Flag(&Frame, FCW, FEXCore::X86State::X87FLAG_OE_LOC, 0x0008);
      FEXCore::CPU::X87Scale::RecordX87Flag(&Frame, FCW, FEXCore::X86State::X87FLAG_PE_LOC, 0x0020);
      return {L.Sign, InfinityExponent, IntegerBit};
    }
    if (L.Exponent == 1 && R.Exponent == 1) {
      FEXCore::CPU::X87Scale::RecordX87Flag(&Frame, FCW, FEXCore::X86State::X87FLAG_UE_LOC, 0x0010);
      FEXCore::CPU::X87Scale::RecordX87Flag(&Frame, FCW, FEXCore::X86State::X87FLAG_PE_LOC, 0x0020);
      return {L.Sign, 0, 0};
    }
    return L;
  };

  // 1. Exact +/- 0 with finite scale preserves sign and raises no exceptions.
  ResetFlags(Frame);
  MulCalled = false;
  const Ext80Value NegZero {1, 0, 0};
  const Ext80Value ScaleTwo {0, 0x3fff + 1, IntegerBit};
  auto R1 = ScaleExt80(&Frame, 0x0340, NegZero, ScaleTwo, MockMul);
  assert(!MulCalled && R1.Sign == 1 && R1.Exponent == 0 && R1.Significand == 0);
  assert(Frame.State.flags[FEXCore::X86State::X87FLAG_ES_LOC] == 0);

  // 2. 0 * 2^(+Inf) -> IE + ES/B when IM unmasked (FCW=0x037E).
  ResetFlags(Frame);
  const Ext80Value PosInf {0, InfinityExponent, IntegerBit};
  auto R2 = ScaleExt80(&Frame, 0x037E, {0, 0, 0}, PosInf, MockMul);
  assert(R2.Exponent == InfinityExponent && (R2.Significand & (IntegerBit >> 1)) != 0);
  assert(Frame.State.flags[FEXCore::X86State::X87FLAG_IE_LOC] == 1);
  assert(Frame.State.flags[FEXCore::X86State::X87FLAG_ES_LOC] == 1);
  assert(Frame.State.flags[FEXCore::X86State::X87FLAG_B_LOC] == 1);

  // 3. +Inf * 2^(-Inf) -> IE masked (FCW=0x037F) sets IE=1, ES=0.
  ResetFlags(Frame);
  const Ext80Value NegInf {1, InfinityExponent, IntegerBit};
  auto R3 = ScaleExt80(&Frame, 0x037F, PosInf, NegInf, MockMul);
  assert(R3.Exponent == InfinityExponent);
  assert(Frame.State.flags[FEXCore::X86State::X87FLAG_IE_LOC] == 1);
  assert(Frame.State.flags[FEXCore::X86State::X87FLAG_ES_LOC] == 0);

  // 4. Finite * 2^(-Inf) -> +/-0, Finite * 2^(+Inf) -> +/-Inf.
  ResetFlags(Frame);
  auto R4a = ScaleExt80(&Frame, 0x0340, {1, 0x3fff, IntegerBit}, NegInf, MockMul);
  assert(R4a.Sign == 1 && R4a.Exponent == 0 && R4a.Significand == 0);
  auto R4b = ScaleExt80(&Frame, 0x0340, {1, 0x3fff, IntegerBit}, PosInf, MockMul);
  assert(R4b.Sign == 1 && R4b.Exponent == InfinityExponent && R4b.Significand == IntegerBit);

  // 5. sNaN with unmasked IM sets IE and ES/B.
  ResetFlags(Frame);
  MulCalled = false;
  const Ext80Value SNaN {0, InfinityExponent, IntegerBit | 1};
  auto R5 = ScaleExt80(&Frame, 0x037E, SNaN, ScaleTwo, MockMul);
  assert(MulCalled && R5.Exponent == InfinityExponent);
  assert(Frame.State.flags[FEXCore::X86State::X87FLAG_IE_LOC] == 1);
  assert(Frame.State.flags[FEXCore::X86State::X87FLAG_ES_LOC] == 1);

  // 6. Denormal input with unmasked DM sets DE and ES/B.
  ResetFlags(Frame);
  const Ext80Value Denorm {0, 0, 1};
  auto R6 = ScaleExt80(&Frame, 0x037D, Denorm, ScaleTwo, MockMul);
  assert(R6.Exponent > 0 && R6.Significand == IntegerBit);
  assert(Frame.State.flags[FEXCore::X86State::X87FLAG_DE_LOC] == 1);
  assert(Frame.State.flags[FEXCore::X86State::X87FLAG_ES_LOC] == 1);

  // 7. Overflow with unmasked OM (FCW=0x0377) sets OE, PE, ES/B.
  ResetFlags(Frame);
  MulCalled = false;
  const Ext80Value HugeScale {0, 0x3fff + 15, IntegerBit};
  auto R7 = ScaleExt80(&Frame, 0x0377, {0, 0x7ffe, IntegerBit}, HugeScale, MockMul);
  assert(MulCalled && R7.Exponent == InfinityExponent);
  assert(Frame.State.flags[FEXCore::X86State::X87FLAG_OE_LOC] == 1);
  assert(Frame.State.flags[FEXCore::X86State::X87FLAG_ES_LOC] == 1);

  // 8. Underflow with unmasked UM (FCW=0x036F) sets UE, PE, ES/B.
  ResetFlags(Frame);
  MulCalled = false;
  const Ext80Value NegHugeScale {1, 0x3fff + 15, IntegerBit};
  auto R8 = ScaleExt80(&Frame, 0x036F, {0, 1, IntegerBit}, NegHugeScale, MockMul);
  assert(MulCalled && R8.Exponent == 0 && R8.Significand == 0);
  assert(Frame.State.flags[FEXCore::X86State::X87FLAG_UE_LOC] == 1);
  assert(Frame.State.flags[FEXCore::X86State::X87FLAG_ES_LOC] == 1);

  // 9. Unsupported encoding raises IE; (+/-0) * 2^(-Inf) -> (+/-0) without IE;
  //    (+Inf) * 2^(+Inf) -> (+Inf) without IE; |Scale| < 1.0 (0.5) leaves Value unchanged.
  ResetFlags(Frame);
  auto R9 = ScaleExt80(&Frame, 0x037E, {0, 0x3fff, 1}, ScaleTwo, MockMul);
  assert(R9.Exponent == InfinityExponent && (R9.Significand & (IntegerBit >> 1)) != 0);
  assert(Frame.State.flags[FEXCore::X86State::X87FLAG_IE_LOC] == 1 &&
         Frame.State.flags[FEXCore::X86State::X87FLAG_ES_LOC] == 1);

  ResetFlags(Frame);
  auto R10a = ScaleExt80(&Frame, 0x037E, NegZero, NegInf, MockMul);
  assert(R10a.Sign == 1 && R10a.Exponent == 0 && R10a.Significand == 0);
  auto R10b = ScaleExt80(&Frame, 0x037E, PosInf, PosInf, MockMul);
  assert(R10b.Sign == 0 && R10b.Exponent == InfinityExponent && R10b.Significand == IntegerBit);
  assert(Frame.State.flags[FEXCore::X86State::X87FLAG_IE_LOC] == 0);

  ResetFlags(Frame);
  MulCalled = false;
  const Ext80Value Half {0, 0x3ffe, IntegerBit};
  const Ext80Value Three {0, 0x4000, UINT64_C(0xc000000000000000)};
  auto R11 = ScaleExt80(&Frame, 0x037F, Three, Half, MockMul);
  assert(!MulCalled && R11.Sign == 0 && R11.Exponent == Three.Exponent && R11.Significand == Three.Significand);

  return 0;
}
