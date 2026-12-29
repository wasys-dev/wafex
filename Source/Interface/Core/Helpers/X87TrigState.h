// SPDX-License-Identifier: MIT
#pragma once

#include <FEXCore/Core/CoreState.h>
#include <FEXCore/Core/X86Enums.h>

#include <cstdint>

namespace FEXCore::CPU::X87Trig {
struct Ext80Value {
  uint16_t Sign {};
  uint16_t Exponent {};
  uint64_t Significand {};
};

inline constexpr Ext80Value OneExt80() {
  return {0, 0x3fff, UINT64_C(0x8000000000000000)};
}

inline constexpr Ext80Value IndefiniteExt80() {
  return {1, 0x7fff, UINT64_C(0xc000000000000000)};
}

inline Ext80Value ReadSlotExt80(const FEXCore::Core::CPUState& State, unsigned Slot) {
  const uint16_t SignExp = static_cast<uint16_t>(State.mm[Slot][1]);
  return {
    static_cast<uint16_t>((SignExp >> 15) & 1u),
    static_cast<uint16_t>(SignExp & 0x7fffu),
    State.mm[Slot][0],
  };
}

inline void WriteSlotExt80(FEXCore::Core::CPUState& State, unsigned Slot, const Ext80Value& Value) {
  State.mm[Slot][0] = Value.Significand;
  State.mm[Slot][1] = static_cast<uint64_t>(Value.Exponent) | (static_cast<uint64_t>(Value.Sign & 1u) << 15);
  State.AbridgedFTW |= static_cast<uint8_t>(1u << Slot);
}

// Kind: 0=Sin, 1=Cos, 2=Tan, 3=SinCos.
template<typename EvalFn, typename FaultFn>
inline void CommitX87TrigStack(FEXCore::Core::CpuStateFrame* Frame, uint8_t Kind, EvalFn&& EvalTrig, FaultFn&& RecordFault) {
  using namespace FEXCore::X86State;
  auto& State = Frame->State;
  const uint16_t FCW = State.FCW;
  const unsigned Top = State.flags[X87FLAG_TOP_LOC] & 7u;
  const bool Pushes = (Kind == 2 || Kind == 3);
  const unsigned PushSlot = (Top - 1u) & 7u;
  State.flags[X87FLAG_C1_LOC] = 0;

  if ((State.AbridgedFTW & (1u << Top)) == 0) {
    State.flags[X87FLAG_SF_LOC] = 1;
    State.flags[X87FLAG_IE_LOC] = 1;
    if ((FCW & 0x0001) == 0) {
      RecordFault(Frame);
      return;
    }
    WriteSlotExt80(State, Top, IndefiniteExt80());
    if (Pushes) {
      WriteSlotExt80(State, PushSlot, IndefiniteExt80());
      State.flags[X87FLAG_TOP_LOC] = static_cast<uint8_t>(PushSlot);
    }
    return;
  }

  // Stack overflow takes precedence over the |x| >= 2^63 out-of-range check.
  if (Pushes && (State.AbridgedFTW & (1u << PushSlot)) != 0) {
    State.flags[X87FLAG_SF_LOC] = 1;
    State.flags[X87FLAG_IE_LOC] = 1;
    State.flags[X87FLAG_C1_LOC] = 1;
    State.flags[X87FLAG_C2_LOC] = 0;
    if ((FCW & 0x0001) == 0) {
      RecordFault(Frame);
      return;
    }
    WriteSlotExt80(State, Top, IndefiniteExt80());
    WriteSlotExt80(State, PushSlot, IndefiniteExt80());
    State.flags[X87FLAG_TOP_LOC] = static_cast<uint8_t>(PushSlot);
    return;
  }

  const Ext80Value Input = ReadSlotExt80(State, Top);
  const uint16_t Exp = Input.Exponent;
  if ((Input.Significand >> 63) != 0 && Exp >= (0x3fff + 63) && Exp < 0x7fff) {
    State.flags[X87FLAG_C2_LOC] = 1;
    return;
  }
  State.flags[X87FLAG_C2_LOC] = 0;

  Ext80Value Primary;
  Ext80Value Secondary;
  if (!EvalTrig(FCW, Input, Kind, Primary, Secondary)) {
    return;
  }

  WriteSlotExt80(State, Top, Primary);
  if (Pushes) {
    State.flags[X87FLAG_TOP_LOC] = static_cast<uint8_t>(PushSlot);
    WriteSlotExt80(State, PushSlot, Secondary);
  }
}

// Pure F2XM1 NaN/Inf/Unsupported edge classifier; returns true if handled without cephes.
template<typename QuietNaNFn>
inline bool TryHandleF2XM1Special(FEXCore::Core::CpuStateFrame* Frame, const Ext80Value& Input, Ext80Value& Out,
                                  QuietNaNFn&& QuietNaN) {
  const uint16_t Exponent = Input.Exponent;
  const bool Sign = Input.Sign != 0;
  const bool HasIntegerBit = (Input.Significand >> 63) != 0;

  if (Exponent == 0 && Input.Significand == 0) {
    Out = Input;
    return true;
  }
  if (Exponent != 0 && !HasIntegerBit) {
    Frame->State.flags[FEXCore::X86State::X87FLAG_IE_LOC] = 1;
    Out = IndefiniteExt80();
    return true;
  }
  if (Exponent == 0x7fff) {
    if ((Input.Significand & UINT64_C(0x7fffffffffffffff)) != 0) {
      Out = QuietNaN(Input);
      return true;
    }
    Out = Sign ? Ext80Value {1, 0x3fff, UINT64_C(0x8000000000000000)} : Input;
    return true;
  }
  if (Exponent == 0x3fff && Input.Significand == UINT64_C(0x8000000000000000)) {
    Out = Sign ? Ext80Value {1, 0x3ffe, UINT64_C(0x8000000000000000)} : OneExt80();
    return true;
  }
  return false;
}
} // namespace FEXCore::CPU::X87Trig
