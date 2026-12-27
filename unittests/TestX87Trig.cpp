// SPDX-License-Identifier: MIT
#include "Interface/Core/Helpers/X87TrigState.h"

#include <cassert>
#include <cstdint>

namespace {
using FEXCore::CPU::X87Trig::Ext80Value;
using FEXCore::CPU::X87Trig::IndefiniteExt80;
using FEXCore::CPU::X87Trig::OneExt80;
using FEXCore::CPU::X87Trig::TryHandleF2XM1Special;
using FEXCore::CPU::X87Trig::WriteSlotExt80;
} // namespace

int main() {
  FEXCore::Core::CpuStateFrame Frame {};
  Frame.State.FCW = 0x037F;
  Frame.State.flags[FEXCore::X86State::X87FLAG_TOP_LOC] = 7;

  // 1. F2XM1(qNaN) returns qNaN cleanly via TryHandleF2XM1Special.
  const Ext80Value QNaN {0, 0x7fff, UINT64_C(0xc000000000000001)};
  Ext80Value F2xm1Out {};
  assert(TryHandleF2XM1Special(&Frame, QNaN, F2xm1Out, [](const Ext80Value& V) { return V; }));
  assert(F2xm1Out.Exponent == 0x7fff && (F2xm1Out.Significand & UINT64_C(0x7fffffffffffffff)) != 0);

  // F2XM1(-Inf) -> -1.0
  const Ext80Value NegInf {1, 0x7fff, UINT64_C(0x8000000000000000)};
  assert(TryHandleF2XM1Special(&Frame, NegInf, F2xm1Out, [](const Ext80Value& V) { return V; }));
  assert(F2xm1Out.Sign == 1 && F2xm1Out.Exponent == 0x3fff && F2xm1Out.Significand == UINT64_C(0x8000000000000000));

  // F2XM1(+Inf) -> +Inf, (+/-0.0) -> (+/-0.0), (+1.0) -> +1.0, (-1.0) -> -0.5, unsupported -> Indefinite+IE, 0.5 -> false.
  const Ext80Value PosInf {0, 0x7fff, UINT64_C(0x8000000000000000)};
  assert(TryHandleF2XM1Special(&Frame, PosInf, F2xm1Out, [](const Ext80Value& V) { return V; }));
  assert(F2xm1Out.Sign == 0 && F2xm1Out.Exponent == 0x7fff && F2xm1Out.Significand == UINT64_C(0x8000000000000000));

  assert(TryHandleF2XM1Special(&Frame, {1, 0, 0}, F2xm1Out, [](const Ext80Value& V) { return V; }));
  assert(F2xm1Out.Sign == 1 && F2xm1Out.Exponent == 0 && F2xm1Out.Significand == 0);

  assert(TryHandleF2XM1Special(&Frame, OneExt80(), F2xm1Out, [](const Ext80Value& V) { return V; }));
  assert(F2xm1Out.Sign == 0 && F2xm1Out.Exponent == 0x3fff && F2xm1Out.Significand == UINT64_C(0x8000000000000000));

  assert(TryHandleF2XM1Special(&Frame, {1, 0x3fff, UINT64_C(0x8000000000000000)}, F2xm1Out,
                               [](const Ext80Value& V) { return V; }));
  assert(F2xm1Out.Sign == 1 && F2xm1Out.Exponent == 0x3ffe && F2xm1Out.Significand == UINT64_C(0x8000000000000000));

  Frame.State.flags[FEXCore::X86State::X87FLAG_IE_LOC] = 0;
  assert(TryHandleF2XM1Special(&Frame, {0, 0x3fff, 1}, F2xm1Out, [](const Ext80Value& V) { return V; }));
  assert(Frame.State.flags[FEXCore::X86State::X87FLAG_IE_LOC] == 1);
  assert(F2xm1Out.Sign == 1 && F2xm1Out.Exponent == 0x7fff && F2xm1Out.Significand == UINT64_C(0xc000000000000000));

  assert(!TryHandleF2XM1Special(&Frame, {0, 0x3ffe, UINT64_C(0x8000000000000000)}, F2xm1Out,
                                [](const Ext80Value& V) { return V; }));

  bool FaultRecorded = false;
  auto Fault = [&](FEXCore::Core::CpuStateFrame*) { FaultRecorded = true; };
  auto Eval = [&](uint16_t, const Ext80Value& In, uint8_t Kind, Ext80Value& Out1, Ext80Value& Out2) -> bool {
    if (In.Exponent == 0x7fff) {
      if ((In.Significand & UINT64_C(0x7fffffffffffffff)) != 0) {
        Out1 = In;
        Out2 = Kind == 2 ? OneExt80() : In;
        return true;
      }
      Frame.State.flags[FEXCore::X86State::X87FLAG_IE_LOC] = 1;
      Out1 = IndefiniteExt80();
      Out2 = Kind == 2 ? OneExt80() : IndefiniteExt80();
      return true;
    }
    if (In.Exponent == 0 && In.Significand == 0) {
      Out1 = (Kind == 1) ? OneExt80() : In;
      Out2 = OneExt80();
      return true;
    }
    Out1 = OneExt80();
    Out2 = OneExt80();
    return true;
  };

  // 2. FPTAN large angle (>= 2^63) sets C2=1 and must NOT push or change TOP.
  Frame.State.AbridgedFTW = 0;
  Frame.State.flags[FEXCore::X86State::X87FLAG_TOP_LOC] = 7;
  WriteSlotExt80(Frame.State, 7, {0, 0x3fff + 64, UINT64_C(0x8000000000000000)});
  FEXCore::CPU::X87Trig::CommitX87TrigStack(&Frame, 2, Eval, Fault);
  assert(!FaultRecorded);
  assert(Frame.State.flags[FEXCore::X86State::X87FLAG_C2_LOC] == 1);
  assert(Frame.State.flags[FEXCore::X86State::X87FLAG_TOP_LOC] == 7);

  // 3. FSINCOS large angle (>= 2^63) sets C2=1 and must NOT push or change TOP.
  FEXCore::CPU::X87Trig::CommitX87TrigStack(&Frame, 3, Eval, Fault);
  assert(Frame.State.flags[FEXCore::X86State::X87FLAG_C2_LOC] == 1);
  assert(Frame.State.flags[FEXCore::X86State::X87FLAG_TOP_LOC] == 7);

  // 4. FPTAN(+0.0) clears C2, writes +0.0 to ST(1) and pushes 1.0 to ST(0) (TOP=6).
  WriteSlotExt80(Frame.State, 7, {0, 0, 0});
  FEXCore::CPU::X87Trig::CommitX87TrigStack(&Frame, 2, Eval, Fault);
  assert(Frame.State.flags[FEXCore::X86State::X87FLAG_C2_LOC] == 0);
  assert(Frame.State.flags[FEXCore::X86State::X87FLAG_TOP_LOC] == 6);
  assert(Frame.State.mm[7][0] == 0 && Frame.State.mm[7][1] == 0);
  assert(Frame.State.mm[6][0] == UINT64_C(0x8000000000000000) && Frame.State.mm[6][1] == 0x3fff);

  // 5. FSINCOS(-0.0) clears C2, writes -0.0 to ST(1) and pushes 1.0 to ST(0) (TOP=6).
  Frame.State.AbridgedFTW = 0;
  Frame.State.flags[FEXCore::X86State::X87FLAG_TOP_LOC] = 7;
  WriteSlotExt80(Frame.State, 7, {1, 0, 0});
  FEXCore::CPU::X87Trig::CommitX87TrigStack(&Frame, 3, Eval, Fault);
  assert(Frame.State.flags[FEXCore::X86State::X87FLAG_C2_LOC] == 0);
  assert(Frame.State.flags[FEXCore::X86State::X87FLAG_TOP_LOC] == 6);
  assert(Frame.State.mm[7][0] == 0 && Frame.State.mm[7][1] == 0x8000);
  assert(Frame.State.mm[6][0] == UINT64_C(0x8000000000000000) && Frame.State.mm[6][1] == 0x3fff);

  // 6. FSINCOS(+Inf) clears C2, sets IE=1, writes indefinite qNaN.
  Frame.State.AbridgedFTW = 0;
  Frame.State.flags[FEXCore::X86State::X87FLAG_TOP_LOC] = 7;
  Frame.State.flags[FEXCore::X86State::X87FLAG_IE_LOC] = 0;
  WriteSlotExt80(Frame.State, 7, {0, 0x7fff, UINT64_C(0x8000000000000000)});
  FEXCore::CPU::X87Trig::CommitX87TrigStack(&Frame, 3, Eval, Fault);
  assert(Frame.State.flags[FEXCore::X86State::X87FLAG_C2_LOC] == 0);
  assert(Frame.State.flags[FEXCore::X86State::X87FLAG_IE_LOC] == 1);
  assert(Frame.State.mm[6][0] == UINT64_C(0xc000000000000000) && Frame.State.mm[6][1] == 0xffff);

  // 7. Empty ST(0) -> stack underflow (SF=1, IE=1); masked writes Indefinite, unmasked invokes Fault.
  Frame.State.AbridgedFTW = 0;
  Frame.State.flags[FEXCore::X86State::X87FLAG_TOP_LOC] = 7;
  Frame.State.flags[FEXCore::X86State::X87FLAG_SF_LOC] = 0;
  Frame.State.flags[FEXCore::X86State::X87FLAG_IE_LOC] = 0;
  Frame.State.FCW = 0x037F;
  FaultRecorded = false;
  FEXCore::CPU::X87Trig::CommitX87TrigStack(&Frame, 0, Eval, Fault);
  assert(!FaultRecorded && Frame.State.flags[FEXCore::X86State::X87FLAG_SF_LOC] == 1 &&
         Frame.State.flags[FEXCore::X86State::X87FLAG_IE_LOC] == 1);
  assert(Frame.State.mm[7][0] == UINT64_C(0xc000000000000000) && Frame.State.mm[7][1] == 0xffff);

  Frame.State.AbridgedFTW = 0;
  Frame.State.flags[FEXCore::X86State::X87FLAG_SF_LOC] = 0;
  Frame.State.flags[FEXCore::X86State::X87FLAG_IE_LOC] = 0;
  Frame.State.FCW = 0x037E;
  FaultRecorded = false;
  FEXCore::CPU::X87Trig::CommitX87TrigStack(&Frame, 0, Eval, Fault);
  assert(FaultRecorded && Frame.State.flags[FEXCore::X86State::X87FLAG_SF_LOC] == 1 &&
         Frame.State.flags[FEXCore::X86State::X87FLAG_IE_LOC] == 1);

  // 8. Stack overflow on FPTAN/FSINCOS push when slot 6 is already occupied -> SF=1, IE=1, C1=1.
  Frame.State.FCW = 0x037F;
  Frame.State.AbridgedFTW = 0;
  Frame.State.flags[FEXCore::X86State::X87FLAG_TOP_LOC] = 7;
  Frame.State.flags[FEXCore::X86State::X87FLAG_SF_LOC] = 0;
  Frame.State.flags[FEXCore::X86State::X87FLAG_IE_LOC] = 0;
  Frame.State.flags[FEXCore::X86State::X87FLAG_C1_LOC] = 0;
  WriteSlotExt80(Frame.State, 7, {0, 0, 0});
  WriteSlotExt80(Frame.State, 6, OneExt80());
  FEXCore::CPU::X87Trig::CommitX87TrigStack(&Frame, 2, Eval, Fault);
  assert(Frame.State.flags[FEXCore::X86State::X87FLAG_SF_LOC] == 1 &&
         Frame.State.flags[FEXCore::X86State::X87FLAG_IE_LOC] == 1 &&
         Frame.State.flags[FEXCore::X86State::X87FLAG_C1_LOC] == 1);
  assert(Frame.State.flags[FEXCore::X86State::X87FLAG_TOP_LOC] == 6);
  assert(Frame.State.mm[7][0] == UINT64_C(0xc000000000000000) && Frame.State.mm[7][1] == 0xffff);
  assert(Frame.State.mm[6][0] == UINT64_C(0xc000000000000000) && Frame.State.mm[6][1] == 0xffff);

  // 9. Stack overflow on FPTAN/FSINCOS with |x| >= 2^63 still triggers SF/IE/C1=1, C2=0, TOP--.
  Frame.State.FCW = 0x037F;
  Frame.State.AbridgedFTW = 0;
  Frame.State.flags[FEXCore::X86State::X87FLAG_TOP_LOC] = 0;
  Frame.State.flags[FEXCore::X86State::X87FLAG_SF_LOC] = 0;
  Frame.State.flags[FEXCore::X86State::X87FLAG_IE_LOC] = 0;
  Frame.State.flags[FEXCore::X86State::X87FLAG_C1_LOC] = 0;
  Frame.State.flags[FEXCore::X86State::X87FLAG_C2_LOC] = 1;
  WriteSlotExt80(Frame.State, 0, {0, 0x3fff + 64, UINT64_C(0x8000000000000000)});
  WriteSlotExt80(Frame.State, 7, OneExt80());
  FEXCore::CPU::X87Trig::CommitX87TrigStack(&Frame, 2, Eval, Fault);
  assert(Frame.State.flags[FEXCore::X86State::X87FLAG_SF_LOC] == 1 &&
         Frame.State.flags[FEXCore::X86State::X87FLAG_IE_LOC] == 1 &&
         Frame.State.flags[FEXCore::X86State::X87FLAG_C1_LOC] == 1 &&
         Frame.State.flags[FEXCore::X86State::X87FLAG_C2_LOC] == 0);
  assert(Frame.State.flags[FEXCore::X86State::X87FLAG_TOP_LOC] == 7);
  assert(Frame.State.mm[7][0] == UINT64_C(0xc000000000000000) && Frame.State.mm[7][1] == 0xffff);
  assert(Frame.State.mm[0][0] == UINT64_C(0xc000000000000000) && Frame.State.mm[0][1] == 0xffff);

  // 10. Masked stack underflow on pushing ops (FPTAN/FSINCOS) decrements TOP and writes
  //     Indefinite to both ST(0) and ST(1), matching x86-64 hardware silicon.
  const uint8_t PushKinds[] = {2, 3};
  for (uint8_t Kind : PushKinds) {
    Frame.State.FCW = 0x037F;
    Frame.State.AbridgedFTW = 0;
    Frame.State.flags[FEXCore::X86State::X87FLAG_TOP_LOC] = 0;
    Frame.State.flags[FEXCore::X86State::X87FLAG_SF_LOC] = 0;
    Frame.State.flags[FEXCore::X86State::X87FLAG_IE_LOC] = 0;
    Frame.State.flags[FEXCore::X86State::X87FLAG_C1_LOC] = 1;
    Frame.State.mm[0][0] = 0; Frame.State.mm[0][1] = 0;
    Frame.State.mm[7][0] = 0; Frame.State.mm[7][1] = 0;
    FaultRecorded = false;
    FEXCore::CPU::X87Trig::CommitX87TrigStack(&Frame, Kind, Eval, Fault);
    assert(!FaultRecorded && Frame.State.flags[FEXCore::X86State::X87FLAG_SF_LOC] == 1 &&
           Frame.State.flags[FEXCore::X86State::X87FLAG_IE_LOC] == 1 &&
           Frame.State.flags[FEXCore::X86State::X87FLAG_C1_LOC] == 0);
    assert(Frame.State.flags[FEXCore::X86State::X87FLAG_TOP_LOC] == 7);
    assert(Frame.State.mm[7][0] == UINT64_C(0xc000000000000000) && Frame.State.mm[7][1] == 0xffff);
    assert(Frame.State.mm[0][0] == UINT64_C(0xc000000000000000) && Frame.State.mm[0][1] == 0xffff);
  }

  return 0;
}
