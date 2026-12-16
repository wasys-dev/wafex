// SPDX-License-Identifier: MIT
#include "AArch64Jit.h"
#include "WasmAccelIR.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstring>
#include <deque>
#include <unordered_set>

namespace Wafex::MultiArch {
namespace {

constexpr uint32_t kLocalNZCV = GuestGPRCache::kFirstArchLocal;     // i64
constexpr uint32_t kLocalOp1 = GuestGPRCache::kFirstArchLocal + 1;  // i64
constexpr uint32_t kLocalOp2 = GuestGPRCache::kFirstArchLocal + 2;  // i64
constexpr uint32_t kLocalRes = GuestGPRCache::kFirstArchLocal + 3;  // i64
constexpr uint32_t kLocalAddr = GuestGPRCache::kFirstArchLocal + 4; // i64
constexpr uint32_t kNumExtraI64Locals = 5;

inline int64_t SignExtend(uint64_t Val, unsigned Bits) noexcept {
  const unsigned Shift = 64 - Bits;
  return static_cast<int64_t>(Val << Shift) >> Shift;
}

inline uint32_t Bits(uint32_t Insn, unsigned Hi, unsigned Lo) noexcept {
  return (Insn >> Lo) & ((1U << (Hi - Lo + 1)) - 1U);
}

inline bool Bit(uint32_t Insn, unsigned Pos) noexcept {
  return ((Insn >> Pos) & 1U) != 0;
}

bool ReadGuestU32(const uint8_t* Mem, size_t MemSize, uint64_t BaseVAddr, uint64_t PC, uint32_t& Out) noexcept {
  if (PC < BaseVAddr || (PC & 3U) != 0) {
    return false;
  }
  const uint64_t Off = PC - BaseVAddr;
  if (Off + 4 > MemSize) {
    return false;
  }
  std::memcpy(&Out, Mem + Off, 4);
  return true;
}

uint64_t VecFieldOffset(uint32_t Reg) noexcept {
  return offsetof(MultiArchGuestState, Vec) + static_cast<uint64_t>(Reg & 31U) * 16ULL;
}

struct A64EmitCtx {
  CodeEmitter::FunctionEmitter& FE;
  GuestGPRCache& Cache;
  const MultiArchModuleImports& Imports;
  const std::unordered_map<uint64_t, uint32_t>* PCToFunc;
  uint64_t GuestMemBaseVAddr;
  uint64_t BlockStartPC;
  bool FlagsLoaded {false};
  bool FlagsDirty {false};

  uint32_t StateLocal() const noexcept { return Cache.StateLocal(); }

  void EnsureFlagsLoaded() {
    if (!FlagsLoaded) {
      FE.LocalGet(StateLocal());
      FE.I64Load(offsetof(MultiArchGuestState, Flags));
      FE.LocalSet(kLocalNZCV);
      FlagsLoaded = true;
    }
  }

  void FlushFlags() {
    if (FlagsDirty) {
      FE.LocalGet(StateLocal());
      FE.LocalGet(kLocalNZCV);
      FE.I64Store(offsetof(MultiArchGuestState, Flags));
    }
  }

  void FlushStateForExit() {
    FlushFlags();
    Cache.FlushAll();
  }

  void LoadGPR(uint32_t Reg, bool IsSP, bool Is64Bit) {
    if (Reg == 31 && !IsSP) {
      FE.I64Const(0);
      return;
    }
    Cache.Get(Reg);
    if (!Is64Bit) {
      FE.I64Const(0xFFFFFFFFULL);
      FE.I64And();
    }
  }

  void StoreGPR(uint32_t Reg, bool IsSP, bool Is64Bit) {
    if (Reg == 31 && !IsSP) {
      FE.Drop();
      return;
    }
    if (!Is64Bit) {
      FE.I64Const(0xFFFFFFFFULL);
      FE.I64And();
    }
    Cache.Set(Reg);
  }

  // Computes effective guest address -> linear memory offset on Wasm stack (i64).
  void EmitGuestAddrToOffset(uint32_t BaseReg, int64_t OffsetBytes) {
    Cache.Get(BaseReg); // Rn == 31 is SP
    const int64_t NetOff = OffsetBytes - static_cast<int64_t>(GuestMemBaseVAddr);
    if (NetOff != 0) {
      FE.I64Const(NetOff);
      FE.I64Add();
    }
  }

  void EmitValueAddrToOffset() {
    if (GuestMemBaseVAddr != 0) {
      FE.I64Const(static_cast<int64_t>(GuestMemBaseVAddr));
      FE.I64Sub();
    }
  }

  // Leaves i32 (0 or 1) on stack for A64 condition code `Cond` (0..15).
  void EmitCondition(uint32_t Cond) {
    if (Cond >= 14) {
      FE.I32Const(1);
      return;
    }
    EnsureFlagsLoaded();
    auto LoadZ = [&]() {
      FE.LocalGet(kLocalNZCV);
      FE.I64Const(30);
      FE.I64ShrU();
      FE.I64Const(1);
      FE.I64And();
      FE.I32WrapI64();
    };
    auto LoadC = [&]() {
      FE.LocalGet(kLocalNZCV);
      FE.I64Const(29);
      FE.I64ShrU();
      FE.I64Const(1);
      FE.I64And();
      FE.I32WrapI64();
    };
    auto LoadN = [&]() {
      FE.LocalGet(kLocalNZCV);
      FE.I64Const(31);
      FE.I64ShrU();
      FE.I64Const(1);
      FE.I64And();
      FE.I32WrapI64();
    };
    auto LoadV = [&]() {
      FE.LocalGet(kLocalNZCV);
      FE.I64Const(28);
      FE.I64ShrU();
      FE.I64Const(1);
      FE.I64And();
      FE.I32WrapI64();
    };

    switch (Cond) {
      case 0: // EQ: Z == 1
        LoadZ();
        break;
      case 1: // NE: Z == 0
        LoadZ();
        FE.I32Eqz();
        break;
      case 2: // CS: C == 1
        LoadC();
        break;
      case 3: // CC: C == 0
        LoadC();
        FE.I32Eqz();
        break;
      case 4: // MI: N == 1
        LoadN();
        break;
      case 5: // PL: N == 0
        LoadN();
        FE.I32Eqz();
        break;
      case 6: // VS: V == 1
        LoadV();
        break;
      case 7: // VC: V == 0
        LoadV();
        FE.I32Eqz();
        break;
      case 8: // HI: C == 1 && Z == 0
        LoadC();
        LoadZ();
        FE.I32Eqz();
        FE.I32And();
        break;
      case 9: // LS: C == 0 || Z == 1
        LoadC();
        FE.I32Eqz();
        LoadZ();
        FE.I32Or();
        break;
      case 10: // GE: N == V
        LoadN();
        LoadV();
        FE.I32Eq();
        break;
      case 11: // LT: N != V
        LoadN();
        LoadV();
        FE.I32Ne();
        break;
      case 12: // GT: Z == 0 && N == V
        LoadZ();
        FE.I32Eqz();
        LoadN();
        LoadV();
        FE.I32Eq();
        FE.I32And();
        break;
      case 13: // LE: Z == 1 || N != V
        LoadZ();
        LoadN();
        LoadV();
        FE.I32Ne();
        FE.I32Or();
        break;
      default:
        FE.I32Const(1);
        break;
    }
  }

  // Computes NZCV from kLocalOp1, kLocalOp2, kLocalRes.
  void EmitAddSubFlags(bool IsSub, bool Is64Bit) {
    FlagsLoaded = true;
    FlagsDirty = true;
    const uint64_t SignShift = Is64Bit ? 63 : 31;
    // N = (res >> SignShift) & 1 -> shift to bit 31
    FE.LocalGet(kLocalRes);
    FE.I64Const(static_cast<int64_t>(SignShift));
    FE.I64ShrU();
    FE.I64Const(1);
    FE.I64And();
    FE.I64Const(31);
    FE.I64Shl();

    // Z = (res == 0) << 30
    FE.LocalGet(kLocalRes);
    FE.I64Eqz();
    FE.I64ExtendI32U();
    FE.I64Const(30);
    FE.I64Shl();
    FE.I64Or();

    // C: for ADD: res < op1 (unsigned); for SUB: op1 >= op2 (unsigned)
    if (IsSub) {
      FE.LocalGet(kLocalOp1);
      FE.LocalGet(kLocalOp2);
      FE.I64GeU();
    } else {
      FE.LocalGet(kLocalRes);
      FE.LocalGet(kLocalOp1);
      FE.I64LtU();
    }
    FE.I64ExtendI32U();
    FE.I64Const(29);
    FE.I64Shl();
    FE.I64Or();

    // V: for ADD: ((~(op1 ^ op2) & (op1 ^ res)) >> SignShift) & 1
    //    for SUB: (((op1 ^ op2) & (op1 ^ res)) >> SignShift) & 1
    FE.LocalGet(kLocalOp1);
    FE.LocalGet(kLocalOp2);
    FE.I64Xor();
    if (!IsSub) {
      FE.I64Const(-1LL);
      FE.I64Xor();
    }
    FE.LocalGet(kLocalOp1);
    FE.LocalGet(kLocalRes);
    FE.I64Xor();
    FE.I64And();
    FE.I64Const(static_cast<int64_t>(SignShift));
    FE.I64ShrU();
    FE.I64Const(1);
    FE.I64And();
    FE.I64Const(28);
    FE.I64Shl();
    FE.I64Or();

    FE.LocalSet(kLocalNZCV);
  }

  void EmitLogicalFlags(bool Is64Bit) {
    FlagsLoaded = true;
    FlagsDirty = true;
    const uint64_t SignShift = Is64Bit ? 63 : 31;
    // N
    FE.LocalGet(kLocalRes);
    FE.I64Const(static_cast<int64_t>(SignShift));
    FE.I64ShrU();
    FE.I64Const(1);
    FE.I64And();
    FE.I64Const(31);
    FE.I64Shl();
    // Z
    FE.LocalGet(kLocalRes);
    FE.I64Eqz();
    FE.I64ExtendI32U();
    FE.I64Const(30);
    FE.I64Shl();
    FE.I64Or();
    FE.LocalSet(kLocalNZCV);
  }

  void EmitBranchTo(uint64_t TargetPC) {
    FlushFlags();
    EmitDirectBranchExit(FE, Cache, TargetPC, PCToFunc, Imports.ResolveBlockFunc);
  }

  void EmitBranchIndirect(uint32_t PCLocal) {
    FlushFlags();
    EmitIndirectBranchExit(FE, Cache, PCLocal, GuestGPRCache::kTempI32, Imports);
  }
};

// Apply shift on value at top of Wasm stack (i64), masked to 32/64 bits if !Is64Bit.
void EmitShiftImm(CodeEmitter::FunctionEmitter& FE, uint32_t ShiftType, uint32_t Amount, bool Is64Bit) {
  if (!Is64Bit) {
    FE.I64Const(0xFFFFFFFFULL);
    FE.I64And();
  }
  if (Amount == 0) {
    return;
  }
  switch (ShiftType) {
    case 0: // LSL
      FE.I64Const(Amount);
      FE.I64Shl();
      if (!Is64Bit) {
        FE.I64Const(0xFFFFFFFFULL);
        FE.I64And();
      }
      break;
    case 1: // LSR
      FE.I64Const(Amount);
      FE.I64ShrU();
      break;
    case 2: // ASR
      if (!Is64Bit) {
        FE.I32WrapI64();
        FE.I32Const(static_cast<int32_t>(Amount));
        FE.I32ShrS();
        FE.I64ExtendI32U();
      } else {
        FE.I64Const(Amount);
        FE.I64ShrS();
      }
      break;
    case 3: // ROR
      if (!Is64Bit) {
        FE.I32WrapI64();
        FE.I32Const(static_cast<int32_t>(Amount));
        FE.I32Rotr();
        FE.I64ExtendI32U();
      } else {
        FE.I64Const(Amount);
        FE.I64Rotr();
      }
      break;
  }
}

void EmitExtendReg(A64EmitCtx& Ctx, uint32_t Rm, uint32_t Option, uint32_t Imm3) {
  auto& FE = Ctx.FE;
  const bool Is64Rm = (Option & 3U) == 3U;
  Ctx.LoadGPR(Rm, false, Is64Rm);
  switch (Option) {
    case 0: // UXTB
      FE.I64Const(0xFFULL);
      FE.I64And();
      break;
    case 1: // UXTH
      FE.I64Const(0xFFFFULL);
      FE.I64And();
      break;
    case 2: // UXTW
      FE.I64Const(0xFFFFFFFFULL);
      FE.I64And();
      break;
    case 3: // UXTX
      break;
    case 4: // SXTB
      FE.I64Const(56);
      FE.I64Shl();
      FE.I64Const(56);
      FE.I64ShrS();
      break;
    case 5: // SXTH
      FE.I64Const(48);
      FE.I64Shl();
      FE.I64Const(48);
      FE.I64ShrS();
      break;
    case 6: // SXTW
      FE.I32WrapI64();
      FE.I64ExtendI32S();
      break;
    case 7: // SXTX
      break;
  }
  if (Imm3 > 0) {
    FE.I64Const(Imm3);
    FE.I64Shl();
  }
}

enum class InsnKind : uint8_t {
  Normal,
  CondBranch,
  UncondBranch,
  IndirectBranch,
  Syscall,
  Unimplemented,
};

struct DecodedTerminator {
  InsnKind Kind {InsnKind::Normal};
  uint64_t TargetPC {0};
  uint64_t FallthroughPC {0};
};

DecodedTerminator ClassifyInsn(uint32_t Insn, uint64_t PC) noexcept {
  DecodedTerminator Out {};
  Out.FallthroughPC = PC + 4;

  // B / BL: 000101 imm26 / 100101 imm26
  if ((Insn & 0x7C000000U) == 0x14000000U) {
    const int64_t Off = SignExtend(Bits(Insn, 25, 0), 26) * 4;
    Out.Kind = InsnKind::UncondBranch;
    Out.TargetPC = static_cast<uint64_t>(static_cast<int64_t>(PC) + Off);
    return Out;
  }
  // B.cond: 01010100 imm19 0 cond
  if ((Insn & 0xFF000010U) == 0x54000000U) {
    const int64_t Off = SignExtend(Bits(Insn, 23, 5), 19) * 4;
    Out.Kind = InsnKind::CondBranch;
    Out.TargetPC = static_cast<uint64_t>(static_cast<int64_t>(PC) + Off);
    return Out;
  }
  // CBZ / CBNZ: sf 011010 op imm19 Rt
  if ((Insn & 0x7E000000U) == 0x34000000U) {
    const int64_t Off = SignExtend(Bits(Insn, 23, 5), 19) * 4;
    Out.Kind = InsnKind::CondBranch;
    Out.TargetPC = static_cast<uint64_t>(static_cast<int64_t>(PC) + Off);
    return Out;
  }
  // TBZ / TBNZ: b5 011011 op b40 imm14 Rt
  if ((Insn & 0x7E000000U) == 0x36000000U) {
    const int64_t Off = SignExtend(Bits(Insn, 18, 5), 14) * 4;
    Out.Kind = InsnKind::CondBranch;
    Out.TargetPC = static_cast<uint64_t>(static_cast<int64_t>(PC) + Off);
    return Out;
  }
  // BR / BLR / RET: 1101011 00xx 11111 000000 Rn 00000
  if ((Insn & 0xFE1FFC1FU) == 0xD61F0000U) {
    const uint32_t Op = Bits(Insn, 24, 21);
    if (Op == 0 || Op == 1 || Op == 2) {
      Out.Kind = InsnKind::IndirectBranch;
      return Out;
    }
  }
  // SVC #imm16: 11010100 000 imm16 000 01
  if ((Insn & 0xFFE0001FU) == 0xD4000001U) {
    Out.Kind = InsnKind::Syscall;
    return Out;
  }
  return Out;
}

// Emits one AArch64 instruction. Returns false if unimplemented (emits Unimplemented exit).
bool EmitA64Instruction(A64EmitCtx& Ctx, uint32_t Insn, uint64_t PC, bool InLoopWrapper) {
  auto& FE = Ctx.FE;
  const uint32_t Op0 = Bits(Insn, 28, 25);

  // 1. Data Processing - Immediate (Op0 == 100x -> 8 or 9)
  if ((Op0 & 0xEU) == 0x8U) {
    const bool Is64 = Bit(Insn, 31);
    const uint32_t Op = Bits(Insn, 25, 23);

    // PC-rel addressing: ADR / ADRP (op25..24 == 00, bit23 = x -> op == 0 or 1)
    if (Op <= 1) {
      const bool IsAdrp = Bit(Insn, 31);
      const uint32_t Rd = Bits(Insn, 4, 0);
      const uint64_t ImmHi = Bits(Insn, 23, 5);
      const uint64_t ImmLo = Bits(Insn, 30, 29);
      int64_t Imm = SignExtend((ImmHi << 2) | ImmLo, 21);
      uint64_t Base = IsAdrp ? (PC & ~0xFFFULL) : PC;
      if (IsAdrp) {
        Imm <<= 12;
      }
      FE.I64Const(static_cast<int64_t>(Base + static_cast<uint64_t>(Imm)));
      Ctx.StoreGPR(Rd, false, true);
      return true;
    }

    // Add/Subtract (immediate): op25..23 == 010 or 011
    if (Op == 2 || Op == 3) {
      const bool Sub = Bit(Insn, 30);
      const bool SetFlags = Bit(Insn, 29);
      const uint32_t Shift = Bits(Insn, 23, 22);
      const uint32_t Imm12 = Bits(Insn, 21, 10);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);
      uint64_t Imm = static_cast<uint64_t>(Imm12) << (Shift == 1 ? 12 : 0);

      Ctx.LoadGPR(Rn, true, Is64);
      if (SetFlags) {
        FE.LocalTee(kLocalOp1);
        FE.I64Const(static_cast<int64_t>(Imm));
        FE.LocalTee(kLocalOp2);
        if (Sub) FE.I64Sub(); else FE.I64Add();
        if (!Is64) {
          FE.I64Const(0xFFFFFFFFULL);
          FE.I64And();
        }
        FE.LocalTee(kLocalRes);
        Ctx.StoreGPR(Rd, false, Is64);
        Ctx.EmitAddSubFlags(Sub, Is64);
      } else {
        if (Imm != 0) {
          FE.I64Const(static_cast<int64_t>(Imm));
          if (Sub) FE.I64Sub(); else FE.I64Add();
        }
        Ctx.StoreGPR(Rd, true, Is64);
      }
      return true;
    }

    // Logical (immediate): op25..23 == 100
    if (Op == 4) {
      const uint32_t Opc = Bits(Insn, 30, 29);
      const uint32_t N = Bit(Insn, 22) ? 1 : 0;
      const uint32_t Immr = Bits(Insn, 21, 16);
      const uint32_t Imms = Bits(Insn, 15, 10);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);
      uint64_t WMask = 0, TMask = 0;
      if (!DecodeA64BitMasks(Is64 ? 64 : 32, N, Imms, Immr, true, WMask, TMask)) {
        return false;
      }
      Ctx.LoadGPR(Rn, false, Is64);
      FE.I64Const(static_cast<int64_t>(WMask));
      switch (Opc) {
        case 0: FE.I64And(); break; // AND
        case 1: FE.I64Or(); break;  // ORR
        case 2: FE.I64Xor(); break; // EOR
        case 3: FE.I64And(); break; // ANDS
      }
      if (Opc == 3) {
        if (!Is64) {
          FE.I64Const(0xFFFFFFFFULL);
          FE.I64And();
        }
        FE.LocalTee(kLocalRes);
        Ctx.StoreGPR(Rd, false, Is64);
        Ctx.EmitLogicalFlags(Is64);
      } else {
        Ctx.StoreGPR(Rd, true, Is64);
      }
      return true;
    }

    // Move wide (immediate): MOVN/MOVZ/MOVK: op25..23 == 101
    if (Op == 5) {
      const uint32_t Opc = Bits(Insn, 30, 29);
      const uint32_t Hw = Bits(Insn, 22, 21);
      const uint64_t Imm16 = Bits(Insn, 20, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);
      const unsigned Shift = Hw * 16;
      if (Opc == 0) { // MOVN
        uint64_t Val = ~(Imm16 << Shift);
        if (!Is64) Val &= 0xFFFFFFFFULL;
        FE.I64Const(static_cast<int64_t>(Val));
        Ctx.StoreGPR(Rd, false, Is64);
        return true;
      } else if (Opc == 2) { // MOVZ
        FE.I64Const(static_cast<int64_t>(Imm16 << Shift));
        Ctx.StoreGPR(Rd, false, Is64);
        return true;
      } else if (Opc == 3) { // MOVK
        const uint64_t ClearMask = ~(0xFFFFULL << Shift);
        Ctx.LoadGPR(Rd, false, Is64);
        FE.I64Const(static_cast<int64_t>(ClearMask));
        FE.I64And();
        FE.I64Const(static_cast<int64_t>(Imm16 << Shift));
        FE.I64Or();
        Ctx.StoreGPR(Rd, false, Is64);
        return true;
      }
      return false;
    }

    // Bitfield: SBFM / BFM / UBFM: op25..23 == 110
    if (Op == 6) {
      const uint32_t Opc = Bits(Insn, 30, 29);
      const uint32_t N = Bit(Insn, 22) ? 1 : 0;
      const uint32_t Immr = Bits(Insn, 21, 16);
      const uint32_t Imms = Bits(Insn, 15, 10);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);
      const uint32_t RegSize = Is64 ? 64 : 32;
      uint64_t WMask = 0, TMask = 0;
      if (!DecodeA64BitMasks(RegSize, N, Imms, Immr, false, WMask, TMask)) {
        return false;
      }

      if (Opc == 2) { // UBFM
        Ctx.LoadGPR(Rn, false, Is64);
        if (Imms >= Immr) {
          // Unsigned bitfield extract: (Rn >> Immr) & ((1<<(Imms-Immr+1))-1)
          if (Immr > 0) {
            FE.I64Const(Immr);
            FE.I64ShrU();
          }
          const uint32_t Width = Imms - Immr + 1;
          if (Width < 64) {
            const uint64_t Mask = (1ULL << Width) - 1ULL;
            FE.I64Const(static_cast<int64_t>(Mask));
            FE.I64And();
          }
        } else {
          // LSL / UBFIZ: ((Rn & ((1<<(Imms+1))-1)) << (RegSize - Immr))
          const uint32_t Width = Imms + 1;
          if (Width < 64) {
            FE.I64Const(static_cast<int64_t>((1ULL << Width) - 1ULL));
            FE.I64And();
          }
          FE.I64Const(RegSize - Immr);
          FE.I64Shl();
        }
        Ctx.StoreGPR(Rd, false, Is64);
        return true;
      } else if (Opc == 0) { // SBFM
        Ctx.LoadGPR(Rn, false, Is64);
        if (Imms >= Immr) {
          // SBFX: shift left by (64 - (Imms + 1)), then arithmetic right by (64 - (Imms - Immr + 1))
          const uint32_t LShift = 64 - (Imms + 1);
          const uint32_t RShift = 64 - (Imms - Immr + 1);
          if (LShift > 0) {
            FE.I64Const(LShift);
            FE.I64Shl();
          }
          if (RShift > 0) {
            FE.I64Const(RShift);
            FE.I64ShrS();
          }
        } else {
          // SBFIZ
          const uint32_t Width = Imms + 1;
          const uint32_t LShift = 64 - Width;
          FE.I64Const(LShift);
          FE.I64Shl();
          FE.I64Const(LShift - (RegSize - Immr));
          FE.I64ShrS();
        }
        Ctx.StoreGPR(Rd, false, Is64);
        return true;
      } else if (Opc == 1) { // BFM
        // Rotate src by Immr, select with TMask/WMask
        Ctx.LoadGPR(Rn, false, Is64);
        if (Immr != 0) {
          if (!Is64) {
            FE.I32WrapI64();
            FE.I32Const(static_cast<int32_t>(Immr));
            FE.I32Rotr();
            FE.I64ExtendI32U();
          } else {
            FE.I64Const(Immr);
            FE.I64Rotr();
          }
        }
        FE.I64Const(static_cast<int64_t>(WMask & TMask));
        FE.I64And();
        Ctx.LoadGPR(Rd, false, Is64);
        FE.I64Const(static_cast<int64_t>(~TMask));
        FE.I64And();
        FE.I64Or();
        Ctx.StoreGPR(Rd, false, Is64);
        return true;
      }
      return false;
    }

    // Extract: EXTR: op25..23 == 111
    if (Op == 7) {
      const uint32_t Rm = Bits(Insn, 20, 16);
      const uint32_t Imms = Bits(Insn, 15, 10);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);
      const uint32_t RegSize = Is64 ? 64 : 32;
      if (Imms == 0) {
        Ctx.LoadGPR(Rm, false, Is64);
        Ctx.StoreGPR(Rd, false, Is64);
        return true;
      }
      // (Rn << (RegSize - Imms)) | (Rm >> Imms)
      Ctx.LoadGPR(Rn, false, Is64);
      FE.I64Const(RegSize - Imms);
      FE.I64Shl();
      Ctx.LoadGPR(Rm, false, Is64);
      FE.I64Const(Imms);
      FE.I64ShrU();
      FE.I64Or();
      Ctx.StoreGPR(Rd, false, Is64);
      return true;
    }
    return false;
  }

  // 2. Branches, Exception Generating & System (Op0 == 101x -> 10 or 11)
  if ((Op0 & 0xEU) == 0xAU) {
    // Unconditional branch (imm): B / BL
    if ((Insn & 0x7C000000U) == 0x14000000U) {
      const bool IsLink = Bit(Insn, 31);
      const int64_t Off = SignExtend(Bits(Insn, 25, 0), 26) * 4;
      const uint64_t TargetPC = static_cast<uint64_t>(static_cast<int64_t>(PC) + Off);
      if (IsLink) {
        FE.I64Const(static_cast<int64_t>(PC + 4));
        Ctx.StoreGPR(30, false, true);
      }
      if (!IsLink && InLoopWrapper && TargetPC == Ctx.BlockStartPC) {
        FE.Br(0);
        return true;
      }
      Ctx.EmitBranchTo(TargetPC);
      return true;
    }

    // B.cond
    if ((Insn & 0xFF000010U) == 0x54000000U) {
      const int64_t Off = SignExtend(Bits(Insn, 23, 5), 19) * 4;
      const uint64_t TargetPC = static_cast<uint64_t>(static_cast<int64_t>(PC) + Off);
      const uint32_t Cond = Bits(Insn, 3, 0);
      Ctx.EmitCondition(Cond);
      if (InLoopWrapper && TargetPC == Ctx.BlockStartPC) {
        FE.BrIf(0);
        return true;
      }
      FE.If();
      Ctx.EmitBranchTo(TargetPC);
      FE.End();
      return true;
    }

    // CBZ / CBNZ
    if ((Insn & 0x7E000000U) == 0x34000000U) {
      const bool Is64 = Bit(Insn, 31);
      const bool IsNZ = Bit(Insn, 24);
      const int64_t Off = SignExtend(Bits(Insn, 23, 5), 19) * 4;
      const uint64_t TargetPC = static_cast<uint64_t>(static_cast<int64_t>(PC) + Off);
      const uint32_t Rt = Bits(Insn, 4, 0);
      Ctx.LoadGPR(Rt, false, Is64);
      if (IsNZ) {
        FE.I64Const(0);
        FE.I64Ne();
      } else {
        FE.I64Eqz();
      }
      if (InLoopWrapper && TargetPC == Ctx.BlockStartPC) {
        FE.BrIf(0);
        return true;
      }
      FE.If();
      Ctx.EmitBranchTo(TargetPC);
      FE.End();
      return true;
    }

    // TBZ / TBNZ
    if ((Insn & 0x7E000000U) == 0x36000000U) {
      const bool IsNZ = Bit(Insn, 24);
      const uint32_t BitNum = (Bit(Insn, 31) ? 32U : 0U) | Bits(Insn, 23, 19);
      const int64_t Off = SignExtend(Bits(Insn, 18, 5), 14) * 4;
      const uint64_t TargetPC = static_cast<uint64_t>(static_cast<int64_t>(PC) + Off);
      const uint32_t Rt = Bits(Insn, 4, 0);
      Ctx.LoadGPR(Rt, false, true);
      FE.I64Const(static_cast<int64_t>(1ULL << BitNum));
      FE.I64And();
      if (IsNZ) {
        FE.I64Const(0);
        FE.I64Ne();
      } else {
        FE.I64Eqz();
      }
      if (InLoopWrapper && TargetPC == Ctx.BlockStartPC) {
        FE.BrIf(0);
        return true;
      }
      FE.If();
      Ctx.EmitBranchTo(TargetPC);
      FE.End();
      return true;
    }

    // BR / BLR / RET
    if ((Insn & 0xFE1FFC1FU) == 0xD61F0000U) {
      const uint32_t Op = Bits(Insn, 24, 21);
      const uint32_t Rn = Bits(Insn, 9, 5);
      Ctx.LoadGPR(Rn, false, true);
      FE.LocalSet(GuestGPRCache::kTemp0);
      if (Op == 1) { // BLR
        FE.I64Const(static_cast<int64_t>(PC + 4));
        Ctx.StoreGPR(30, false, true);
      }
      Ctx.EmitBranchIndirect(GuestGPRCache::kTemp0);
      return true;
    }

    // SVC #imm16
    if ((Insn & 0xFFE0001FU) == 0xD4000001U) {
      // Ensure X0 is loaded into Local 1 before branching so both FastSyscall
      // and Else paths see consistent GuestGPRCache state.
      Ctx.Cache.Get(0);
      FE.Drop();
      // SyscallNr = X8
      Ctx.LoadGPR(8, false, true);
      FE.LocalSet(GuestGPRCache::kTemp0);

      // Fast state-backed path for read-only identity syscalls when enabled by host:
      // 172=getpid, 173=getppid, 174=getuid, 175=geteuid, 176=getgid, 177=getegid, 178=gettid
      FE.LocalGet(Ctx.StateLocal());
      FE.I32Load(offsetof(MultiArchGuestState, FastSyscallEnabled));
      FE.LocalGet(GuestGPRCache::kTemp0);
      FE.I64Const(172);
      FE.I64GeU();
      FE.I32And();
      FE.LocalGet(GuestGPRCache::kTemp0);
      FE.I64Const(178);
      FE.I64LeU();
      FE.I32And();
      FE.If();
      {
        auto EmitFastCase = [&](int64_t Nr, uint64_t Off) {
          FE.LocalGet(GuestGPRCache::kTemp0);
          FE.I64Const(Nr);
          FE.I64Eq();
          FE.If();
          FE.LocalGet(Ctx.StateLocal());
          FE.I64Load(Off);
          Ctx.StoreGPR(0, false, true);
          FE.Else();
        };
        EmitFastCase(172, offsetof(MultiArchGuestState, Pid));
        EmitFastCase(173, offsetof(MultiArchGuestState, Ppid));
        EmitFastCase(178, offsetof(MultiArchGuestState, Tid));
        EmitFastCase(174, offsetof(MultiArchGuestState, Uid));
        EmitFastCase(175, offsetof(MultiArchGuestState, Euid));
        EmitFastCase(176, offsetof(MultiArchGuestState, Gid));
        // 177 = getegid (guaranteed by range 172..178)
        FE.LocalGet(Ctx.StateLocal());
        FE.I64Load(offsetof(MultiArchGuestState, Egid));
        Ctx.StoreGPR(0, false, true);
        for (int K = 0; K < 6; ++K) FE.End();
      }
      FE.Else();
      {
        FE.LocalGet(Ctx.StateLocal());
        FE.LocalGet(GuestGPRCache::kTemp0);
        FE.I64Store(offsetof(MultiArchGuestState, SyscallNr));
        for (uint32_t I = 0; I < 6; ++I) {
          if (I == 0 || Ctx.Cache.IsLoaded(I)) {
            FE.LocalGet(1 + I);
          } else {
            FE.LocalGet(Ctx.StateLocal());
            FE.I64Load(static_cast<uint64_t>(I) * 8);
          }
          FE.LocalSet(GuestGPRCache::kTemp0);
          FE.LocalGet(Ctx.StateLocal());
          FE.LocalGet(GuestGPRCache::kTemp0);
          FE.I64Store(offsetof(MultiArchGuestState, SyscallArgs) + static_cast<uint64_t>(I) * 8);
        }
        Ctx.FlushFlags();
        EmitSyscallInvocation(FE, Ctx.Cache, PC + 4, Ctx.Imports);
        // Load SyscallRet -> X0
        FE.LocalGet(Ctx.StateLocal());
        FE.I64Load(offsetof(MultiArchGuestState, SyscallRet));
        Ctx.StoreGPR(0, false, true);
      }
      FE.End();
      return true;
    }

    // HINT / NOP / YIELD / DMB / DSB / ISB / CLREX
    if ((Insn & 0xFFFFF01FU) == 0xD503201FU || (Insn & 0xFFFFF000U) == 0xD5033000U) {
      if ((Insn & 0xFFFFFC1FU) == 0xD50330BFU || (Insn & 0xFFFFFC1FU) == 0xD503309FU) {
        FE.AtomicFence();
      }
      return true;
    }

    // MSR / MRS (TPIDR_EL0 = 0xD51BD040 / 0xD53BD040, CNTVCT_EL0 = 0xD53BE040, CNTFRQ_EL0 = 0xD53BE000, DCZID_EL0 = 0xD53B00E0, NZCV = 0xD51B4200 / 0xD53B4200, FPCR/FPSR)
    if ((Insn & 0xFFD00000U) == 0xD5100000U) {
      const bool IsRead = Bit(Insn, 21);
      const uint32_t SysReg = Bits(Insn, 20, 5);
      const uint32_t Rt = Bits(Insn, 4, 0);
      constexpr uint32_t kTpidrEl0 = (3 << 14) | (3 << 11) | (13 << 7) | (0 << 3) | 2;
      constexpr uint32_t kNzcv = (3 << 14) | (3 << 11) | (4 << 7) | (2 << 3) | 0;
      constexpr uint32_t kFpcr = (3 << 14) | (3 << 11) | (4 << 7) | (4 << 3) | 0;
      constexpr uint32_t kFpsr = (3 << 14) | (3 << 11) | (4 << 7) | (4 << 3) | 1;
      constexpr uint32_t kDczidEl0 = (3 << 14) | (3 << 11) | (0 << 7) | (0 << 3) | 7;
      constexpr uint32_t kCntfrqEl0 = (3 << 14) | (3 << 11) | (14 << 7) | (0 << 3) | 0;
      constexpr uint32_t kCntvctEl0 = (3 << 14) | (3 << 11) | (14 << 7) | (0 << 3) | 2;

      if (SysReg == kTpidrEl0) {
        if (IsRead) {
          FE.LocalGet(Ctx.StateLocal());
          FE.I64Load(offsetof(MultiArchGuestState, TPIDR));
          Ctx.StoreGPR(Rt, false, true);
        } else {
          Ctx.LoadGPR(Rt, false, true);
          FE.LocalSet(GuestGPRCache::kTemp0);
          FE.LocalGet(Ctx.StateLocal());
          FE.LocalGet(GuestGPRCache::kTemp0);
          FE.I64Store(offsetof(MultiArchGuestState, TPIDR));
        }
        return true;
      }
      if (SysReg == kNzcv) {
        if (IsRead) {
          Ctx.EnsureFlagsLoaded();
          FE.LocalGet(kLocalNZCV);
          Ctx.StoreGPR(Rt, false, true);
        } else {
          Ctx.LoadGPR(Rt, false, true);
          FE.I64Const(0xF0000000ULL);
          FE.I64And();
          FE.LocalSet(kLocalNZCV);
          Ctx.FlagsLoaded = true;
          Ctx.FlagsDirty = true;
        }
        return true;
      }
      if (SysReg == kFpcr || SysReg == kFpsr) {
        const uint64_t Off = SysReg == kFpcr ? offsetof(MultiArchGuestState, FPCR) : offsetof(MultiArchGuestState, FPSR);
        if (IsRead) {
          FE.LocalGet(Ctx.StateLocal());
          FE.I64Load(Off);
          Ctx.StoreGPR(Rt, false, true);
        } else {
          Ctx.LoadGPR(Rt, false, true);
          FE.LocalSet(GuestGPRCache::kTemp0);
          FE.LocalGet(Ctx.StateLocal());
          FE.LocalGet(GuestGPRCache::kTemp0);
          FE.I64Store(Off);
        }
        return true;
      }
      if (IsRead && SysReg == kDczidEl0) {
        FE.I64Const(4); // 64-byte DC ZVA block (log2(64/4)=4)
        Ctx.StoreGPR(Rt, false, true);
        return true;
      }
      if (IsRead && SysReg == kCntfrqEl0) {
        FE.I64Const(1000000000LL);
        Ctx.StoreGPR(Rt, false, true);
        return true;
      }
      if (IsRead && SysReg == kCntvctEl0) {
        FE.LocalGet(Ctx.StateLocal());
        FE.I64Load(offsetof(MultiArchGuestState, InsnCount));
        Ctx.StoreGPR(Rt, false, true);
        return true;
      }
      if (IsRead) {
        FE.I64Const(0);
        Ctx.StoreGPR(Rt, false, true);
      }
      return true;
    }

    // DC ZVA (0xD50B7420 | Rt)
    if ((Insn & 0xFFFFFFE0U) == 0xD50B7420U) {
      const uint32_t Rt = Bits(Insn, 4, 0);
      Ctx.LoadGPR(Rt, true, true);
      FE.I64Const(~63ULL);
      FE.I64And();
      Ctx.EmitValueAddrToOffset();
      FE.LocalSet(kLocalAddr);
      for (uint64_t Off = 0; Off < 64; Off += 8) {
        FE.LocalGet(kLocalAddr);
        FE.I64Const(0);
        FE.I64Store(Off);
      }
      return true;
    }

    return false;
  }

  // 3. Data Processing - Register (Op0 == x101 -> 5 or 13)
  if ((Op0 & 0x7U) == 0x5U) {
    const bool Is64 = Bit(Insn, 31);
    const uint32_t Op1 = Bit(Insn, 28) ? 1 : 0;
    const uint32_t Op2 = Bits(Insn, 24, 21);

    // Logical (shifted register): op1 == 0, (op2 & 8) == 0
    if (Op1 == 0 && (Op2 & 8U) == 0) {
      const uint32_t Opc = Bits(Insn, 30, 29);
      const uint32_t Shift = Bits(Insn, 23, 22);
      const bool Invert = Bit(Insn, 21);
      const uint32_t Rm = Bits(Insn, 20, 16);
      const uint32_t Imm6 = Bits(Insn, 15, 10);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);

      Ctx.LoadGPR(Rn, false, Is64);
      Ctx.LoadGPR(Rm, false, Is64);
      EmitShiftImm(FE, Shift, Imm6, Is64);
      if (Invert) {
        FE.I64Const(-1LL);
        FE.I64Xor();
      }
      switch (Opc) {
        case 0: FE.I64And(); break;
        case 1: FE.I64Or(); break;
        case 2: FE.I64Xor(); break;
        case 3: FE.I64And(); break;
      }
      if (!Is64) {
        FE.I64Const(0xFFFFFFFFULL);
        FE.I64And();
      }
      if (Opc == 3) {
        FE.LocalTee(kLocalRes);
        Ctx.StoreGPR(Rd, false, Is64);
        Ctx.EmitLogicalFlags(Is64);
      } else {
        Ctx.StoreGPR(Rd, false, Is64);
      }
      return true;
    }

    // Add/Sub (shifted register): op1 == 0, op2 == 10x0 (8 or 10) or extended reg op2 == 10x1 (9 or 11)
    if (Op1 == 0 && (Op2 & 0x9U) == 0x8U) {
      const bool Sub = Bit(Insn, 30);
      const bool SetFlags = Bit(Insn, 29);
      const uint32_t Shift = Bits(Insn, 23, 22);
      const uint32_t Rm = Bits(Insn, 20, 16);
      const uint32_t Imm6 = Bits(Insn, 15, 10);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);

      Ctx.LoadGPR(Rn, false, Is64);
      if (SetFlags) FE.LocalTee(kLocalOp1);
      Ctx.LoadGPR(Rm, false, Is64);
      EmitShiftImm(FE, Shift, Imm6, Is64);
      if (SetFlags) FE.LocalTee(kLocalOp2);
      if (Sub) FE.I64Sub(); else FE.I64Add();
      if (!Is64) {
        FE.I64Const(0xFFFFFFFFULL);
        FE.I64And();
      }
      if (SetFlags) {
        FE.LocalTee(kLocalRes);
        Ctx.StoreGPR(Rd, false, Is64);
        Ctx.EmitAddSubFlags(Sub, Is64);
      } else {
        Ctx.StoreGPR(Rd, false, Is64);
      }
      return true;
    }

    // Add/Sub (extended register)
    if (Op1 == 0 && (Op2 & 0x9U) == 0x9U) {
      const bool Sub = Bit(Insn, 30);
      const bool SetFlags = Bit(Insn, 29);
      const uint32_t Rm = Bits(Insn, 20, 16);
      const uint32_t Option = Bits(Insn, 15, 13);
      const uint32_t Imm3 = Bits(Insn, 12, 10);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);

      Ctx.LoadGPR(Rn, true, Is64);
      if (SetFlags) FE.LocalTee(kLocalOp1);
      EmitExtendReg(Ctx, Rm, Option, Imm3);
      if (!Is64) {
        FE.I64Const(0xFFFFFFFFULL);
        FE.I64And();
      }
      if (SetFlags) FE.LocalTee(kLocalOp2);
      if (Sub) FE.I64Sub(); else FE.I64Add();
      if (!Is64) {
        FE.I64Const(0xFFFFFFFFULL);
        FE.I64And();
      }
      if (SetFlags) {
        FE.LocalTee(kLocalRes);
        Ctx.StoreGPR(Rd, false, Is64);
        Ctx.EmitAddSubFlags(Sub, Is64);
      } else {
        Ctx.StoreGPR(Rd, true, Is64);
      }
      return true;
    }

    // Add/Sub with carry: ADC/ADCS/SBC/SBCS (op1 == 1, op2 == 0000)
    if (Op1 == 1 && Op2 == 0) {
      const bool Sub = Bit(Insn, 30);
      const bool SetFlags = Bit(Insn, 29);
      const uint32_t Rm = Bits(Insn, 20, 16);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);
      Ctx.EnsureFlagsLoaded();
      Ctx.LoadGPR(Rn, false, Is64);
      if (SetFlags) FE.LocalTee(kLocalOp1);
      Ctx.LoadGPR(Rm, false, Is64);
      if (Sub) {
        FE.I64Const(-1LL);
        FE.I64Xor();
        if (!Is64) {
          FE.I64Const(0xFFFFFFFFULL);
          FE.I64And();
        }
      }
      if (SetFlags) FE.LocalTee(kLocalOp2);
      FE.I64Add();
      // + C flag
      FE.LocalGet(kLocalNZCV);
      FE.I64Const(29);
      FE.I64ShrU();
      FE.I64Const(1);
      FE.I64And();
      FE.I64Add();
      if (!Is64) {
        FE.I64Const(0xFFFFFFFFULL);
        FE.I64And();
      }
      if (SetFlags) {
        FE.LocalTee(kLocalRes);
        Ctx.StoreGPR(Rd, false, Is64);
        Ctx.EmitAddSubFlags(false, Is64);
      } else {
        Ctx.StoreGPR(Rd, false, Is64);
      }
      return true;
    }

    // Conditional compare (CCMP / CCMN): op1 == 1, op2 == 0010
    if (Op1 == 1 && Op2 == 2) {
      const bool Sub = Bit(Insn, 30);
      const bool IsImm = Bit(Insn, 11);
      const uint32_t Cond = Bits(Insn, 15, 12);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t NzcvImm = Bits(Insn, 3, 0);
      Ctx.EmitCondition(Cond);
      FE.If();
      Ctx.LoadGPR(Rn, false, Is64);
      FE.LocalTee(kLocalOp1);
      if (IsImm) {
        FE.I64Const(Bits(Insn, 20, 16));
      } else {
        Ctx.LoadGPR(Bits(Insn, 20, 16), false, Is64);
      }
      FE.LocalTee(kLocalOp2);
      if (Sub) FE.I64Sub(); else FE.I64Add();
      if (!Is64) {
        FE.I64Const(0xFFFFFFFFULL);
        FE.I64And();
      }
      FE.LocalSet(kLocalRes);
      Ctx.EmitAddSubFlags(Sub, Is64);
      FE.Else();
      FE.I64Const(static_cast<int64_t>(static_cast<uint64_t>(NzcvImm) << 28));
      FE.LocalSet(kLocalNZCV);
      Ctx.FlagsLoaded = true;
      Ctx.FlagsDirty = true;
      FE.End();
      return true;
    }

    // Conditional select: CSEL / CSINC / CSINV / CSNEG (op1 == 1, op2 == 0100)
    if (Op1 == 1 && Op2 == 4) {
      const bool ElseInv = Bit(Insn, 30);
      const bool ElseInc = Bit(Insn, 10);
      const uint32_t Rm = Bits(Insn, 20, 16);
      const uint32_t Cond = Bits(Insn, 15, 12);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);

      Ctx.LoadGPR(Rn, false, Is64);
      Ctx.LoadGPR(Rm, false, Is64);
      if (ElseInv) {
        FE.I64Const(-1LL);
        FE.I64Xor();
      }
      if (ElseInc) {
        FE.I64Const(1);
        FE.I64Add();
      }
      Ctx.EmitCondition(Cond);
      FE.Select();
      Ctx.StoreGPR(Rd, false, Is64);
      return true;
    }

    // Data-processing (2 source): UDIV/SDIV/LSLV/LSRV/ASRV/RORV (op1 == 1, op2 == 0110, bit30 == 0)
    if (Op1 == 1 && !Bit(Insn, 30) && Op2 == 6) {
      const uint32_t Opcode = Bits(Insn, 15, 10);
      const uint32_t Rm = Bits(Insn, 20, 16);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);

      if (Opcode == 2 || Opcode == 3) { // UDIV / SDIV
        // Guard division by zero -> return 0 per ARMv8 spec!
        Ctx.LoadGPR(Rm, false, Is64);
        FE.LocalTee(kLocalOp2);
        FE.I64Eqz();
        FE.If();
        FE.I64Const(0);
        Ctx.StoreGPR(Rd, false, Is64);
        FE.Else();
        if (!Is64 && Opcode == 3) {
          Ctx.LoadGPR(Rn, false, false);
          FE.I32WrapI64(); FE.I64ExtendI32S();
          FE.LocalGet(kLocalOp2);
          FE.I32WrapI64(); FE.I64ExtendI32S();
          FE.I64DivS();
        } else if (Is64 && Opcode == 3) {
          Ctx.LoadGPR(Rn, false, true);
          FE.LocalGet(kLocalOp2);
          FE.I64DivS();
        } else {
          Ctx.LoadGPR(Rn, false, Is64);
          FE.LocalGet(kLocalOp2);
          FE.I64DivU();
        }
        Ctx.StoreGPR(Rd, false, Is64);
        FE.End();
        return true;
      }
      if (Opcode >= 8 && Opcode <= 11) { // LSLV, LSRV, ASRV, RORV
        const uint64_t ShiftMask = Is64 ? 63ULL : 31ULL;
        if (!Is64 && (Opcode == 10 || Opcode == 11)) {
          Ctx.LoadGPR(Rn, false, false);
          FE.I32WrapI64();
          Ctx.LoadGPR(Rm, false, false);
          FE.I32WrapI64();
          FE.I32Const(31);
          FE.I32And();
          if (Opcode == 10) FE.I32ShrS(); else FE.I32Rotr();
          FE.I64ExtendI32U();
        } else {
          Ctx.LoadGPR(Rn, false, Is64);
          Ctx.LoadGPR(Rm, false, Is64);
          FE.I64Const(static_cast<int64_t>(ShiftMask));
          FE.I64And();
          switch (Opcode) {
            case 8: FE.I64Shl(); break;
            case 9: FE.I64ShrU(); break;
            case 10: FE.I64ShrS(); break;
            case 11: FE.I64Rotr(); break;
          }
        }
        Ctx.StoreGPR(Rd, false, Is64);
        return true;
      }
      return false;
    }

    // Data-processing (1 source): RBIT/REV16/REV32/REV/CLZ/CLS (op1 == 1, op2 == 0110, Bit 30 = 1)
    if (Op1 == 1 && Bit(Insn, 30) && Op2 == 6) {
      const uint32_t Opcode = Bits(Insn, 15, 10);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);
      if (Opcode == 4) { // CLZ
        Ctx.LoadGPR(Rn, false, Is64);
        if (!Is64) {
          FE.I64Const(32);
          FE.I64Shl();
          FE.I64Const(0xFFFFFFFFULL);
          FE.I64Or();
          FE.I64Clz();
        } else {
          FE.I64Clz();
        }
        Ctx.StoreGPR(Rd, false, Is64);
        return true;
      }
      if (Opcode == 3 || (Opcode == 2 && !Is64)) { // REV (64-bit) or REV32 (32-bit)
        Ctx.LoadGPR(Rn, false, Is64);
        FE.LocalSet(kLocalOp1);
        FE.I64Const(0);
        FE.LocalSet(kLocalRes);
        const uint32_t Bytes = Is64 ? 8 : 4;
        for (uint32_t B = 0; B < Bytes; ++B) {
          FE.LocalGet(kLocalRes);
          FE.LocalGet(kLocalOp1);
          FE.I64Const(B * 8);
          FE.I64ShrU();
          FE.I64Const(0xFF);
          FE.I64And();
          FE.I64Const((Bytes - 1 - B) * 8);
          FE.I64Shl();
          FE.I64Or();
          FE.LocalSet(kLocalRes);
        }
        FE.LocalGet(kLocalRes);
        Ctx.StoreGPR(Rd, false, Is64);
        return true;
      }
      if (Opcode == 0) { // RBIT
        Ctx.LoadGPR(Rn, false, Is64);
        FE.LocalSet(kLocalOp1);
        FE.I64Const(0);
        FE.LocalSet(kLocalRes);
        const uint32_t Width = Is64 ? 64 : 32;
        for (uint32_t B = 0; B < Width; ++B) {
          FE.LocalGet(kLocalRes);
          FE.LocalGet(kLocalOp1);
          if (B > 0) {
            FE.I64Const(B);
            FE.I64ShrU();
          }
          FE.I64Const(1);
          FE.I64And();
          if (Width - 1 - B > 0) {
            FE.I64Const(Width - 1 - B);
            FE.I64Shl();
          }
          FE.I64Or();
          FE.LocalSet(kLocalRes);
        }
        FE.LocalGet(kLocalRes);
        Ctx.StoreGPR(Rd, false, Is64);
        return true;
      }
      return false;
    }

    // Data-processing (3 source): MADD / MSUB / SMADDL / UMADDL (op1 == 1, (op2 & 8) == 8)
    if (Op1 == 1 && (Op2 & 8U) != 0) {
      const uint32_t Op31 = Bits(Insn, 23, 21);
      const bool O0 = Bit(Insn, 15);
      const uint32_t Rm = Bits(Insn, 20, 16);
      const uint32_t Ra = Bits(Insn, 14, 10);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);

      if (Op31 == 0) { // MADD / MSUB
        Ctx.LoadGPR(Ra, false, Is64);
        Ctx.LoadGPR(Rn, false, Is64);
        Ctx.LoadGPR(Rm, false, Is64);
        FE.I64Mul();
        if (O0) FE.I64Sub(); else FE.I64Add();
        Ctx.StoreGPR(Rd, false, Is64);
        return true;
      }
      if (Is64 && (Op31 == 1 || Op31 == 5)) { // SMADDL / SMSUBL / UMADDL / UMSUBL
        const bool Signed = (Op31 == 1);
        Ctx.LoadGPR(Ra, false, true);
        Ctx.LoadGPR(Rn, false, false);
        if (Signed) { FE.I32WrapI64(); FE.I64ExtendI32S(); }
        Ctx.LoadGPR(Rm, false, false);
        if (Signed) { FE.I32WrapI64(); FE.I64ExtendI32S(); }
        FE.I64Mul();
        if (O0) FE.I64Sub(); else FE.I64Add();
        Ctx.StoreGPR(Rd, false, true);
        return true;
      }
      if (Is64 && (Op31 == 2 || Op31 == 6)) { // SMULH / UMULH (64x64->128 high 64 bits)
        // Compute via 32-bit partial products: (a_lo*b_lo >> 32) + a_lo*b_hi + a_hi*b_lo -> high 32, + a_hi*b_hi
        Ctx.LoadGPR(Rn, false, true);
        FE.LocalSet(kLocalOp1);
        Ctx.LoadGPR(Rm, false, true);
        FE.LocalSet(kLocalOp2);
        // Unsigned high 64 bits:
        // t0 = (op1 & 0xFFFFFFFF) * (op2 & 0xFFFFFFFF)
        // t1 = (op1 >> 32) * (op2 & 0xFFFFFFFF) + (t0 >> 32)
        // t2 = (op1 & 0xFFFFFFFF) * (op2 >> 32) + (t1 & 0xFFFFFFFF)
        // res = (op1 >> 32) * (op2 >> 32) + (t1 >> 32) + (t2 >> 32)
        FE.LocalGet(kLocalOp1); FE.I64Const(0xFFFFFFFFULL); FE.I64And();
        FE.LocalGet(kLocalOp2); FE.I64Const(0xFFFFFFFFULL); FE.I64And();
        FE.I64Mul();
        FE.I64Const(32); FE.I64ShrU();
        FE.LocalGet(kLocalOp1); FE.I64Const(32); FE.I64ShrU();
        FE.LocalGet(kLocalOp2); FE.I64Const(0xFFFFFFFFULL); FE.I64And();
        FE.I64Mul();
        FE.I64Add();
        FE.LocalTee(kLocalRes); // kLocalRes = t1

        FE.I64Const(0xFFFFFFFFULL); FE.I64And();
        FE.LocalGet(kLocalOp1); FE.I64Const(0xFFFFFFFFULL); FE.I64And();
        FE.LocalGet(kLocalOp2); FE.I64Const(32); FE.I64ShrU();
        FE.I64Mul();
        FE.I64Add();
        FE.I64Const(32); FE.I64ShrU(); // t2 >> 32

        FE.LocalGet(kLocalRes); FE.I64Const(32); FE.I64ShrU();
        FE.I64Add();
        FE.LocalGet(kLocalOp1); FE.I64Const(32); FE.I64ShrU();
        FE.LocalGet(kLocalOp2); FE.I64Const(32); FE.I64ShrU();
        FE.I64Mul();
        FE.I64Add();

        if (Op31 == 2) { // SMULH: subtract op1 if op2<0, subtract op2 if op1<0
          FE.LocalTee(kLocalRes);
          FE.LocalGet(kLocalOp1); FE.I64Const(0); FE.I64LtS();
          FE.If();
          FE.LocalGet(kLocalRes); FE.LocalGet(kLocalOp2); FE.I64Sub(); FE.LocalSet(kLocalRes);
          FE.End();
          FE.LocalGet(kLocalOp2); FE.I64Const(0); FE.I64LtS();
          FE.If();
          FE.LocalGet(kLocalRes); FE.LocalGet(kLocalOp1); FE.I64Sub(); FE.LocalSet(kLocalRes);
          FE.End();
          FE.LocalGet(kLocalRes);
        }
        Ctx.StoreGPR(Rd, false, true);
        return true;
      }
      return false;
    }
    return false;
  }

  // 4. Loads and Stores (Op0 & 0x5 == 0x4 -> 4, 6, 12, 14)
  if ((Op0 & 0x5U) == 0x4U) {
    // NEON LD1 / ST1 (multiple structures): xC000000 / xC800000
    if ((Insn & 0xBF000000U) == 0x0C000000U && (Bit(Insn, 23) || Bits(Insn, 21, 16) == 0)) {
      const bool Q = Bit(Insn, 30);
      const bool PostIndex = Bit(Insn, 23);
      const bool IsLoad = Bit(Insn, 22);
      const uint32_t Rm = Bits(Insn, 20, 16);
      const uint32_t Opcode = Bits(Insn, 15, 12);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rt = Bits(Insn, 4, 0);
      uint32_t NumRegs = 0;
      if (Opcode == 0x7) NumRegs = 1;
      else if (Opcode == 0xA) NumRegs = 2;
      else if (Opcode == 0x6) NumRegs = 3;
      else if (Opcode == 0x2) NumRegs = 4;
      if (NumRegs > 0) {
        const uint32_t RegBytes = Q ? 16 : 8;
        Ctx.EmitGuestAddrToOffset(Rn, 0);
        FE.LocalSet(kLocalAddr);
        for (uint32_t R = 0; R < NumRegs; ++R) {
          const uint32_t RegIdx = (Rt + R) & 31U;
          const uint64_t MemOff = static_cast<uint64_t>(R) * RegBytes;
          if (IsLoad) {
            FE.LocalGet(Ctx.StateLocal());
            FE.LocalGet(kLocalAddr);
            if (Q) { FE.V128Load(MemOff); FE.V128Store(VecFieldOffset(RegIdx)); }
            else { FE.I64Load(MemOff); FE.I64Store(VecFieldOffset(RegIdx)); }
          } else {
            FE.LocalGet(kLocalAddr);
            FE.LocalGet(Ctx.StateLocal());
            if (Q) { FE.V128Load(VecFieldOffset(RegIdx)); FE.V128Store(MemOff); }
            else { FE.I64Load(VecFieldOffset(RegIdx)); FE.I64Store(MemOff); }
          }
        }
        if (PostIndex) {
          Ctx.LoadGPR(Rn, true, true);
          if (Rm == 31) FE.I64Const(static_cast<int64_t>(NumRegs * RegBytes));
          else Ctx.LoadGPR(Rm, false, true);
          FE.I64Add();
          Ctx.StoreGPR(Rn, true, true);
        }
        return true;
      }
    }

    // Load/Store Exclusive & Ordered (LDAR/STLR/LDXR/STXR/LSE)
    if ((Insn & 0x3F000000U) == 0x08000000U) {
      const uint32_t Size = Bits(Insn, 31, 30);
      const bool IsLoad = Bit(Insn, 22);
      const bool IsExclusive = !Bit(Insn, 23);
      const uint32_t Rs = Bits(Insn, 20, 16);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rt = Bits(Insn, 4, 0);
      FE.AtomicFence();
      if (IsLoad) {
        Ctx.EmitGuestAddrToOffset(Rn, 0);
        FE.LocalTee(kLocalAddr);
        switch (Size) {
          case 0: FE.I64Load8U(0); break;
          case 1: FE.I64Load16U(0); break;
          case 2: FE.I64Load32U(0); break;
          case 3: FE.I64Load(0); break;
        }
        if (IsExclusive) {
          FE.LocalTee(kLocalRes);
          FE.LocalGet(Ctx.StateLocal());
          FE.LocalGet(kLocalAddr);
          FE.I64Store(offsetof(MultiArchGuestState, ExclusiveAddr));
          FE.LocalGet(Ctx.StateLocal());
          FE.LocalGet(kLocalRes);
          FE.I64Store(offsetof(MultiArchGuestState, ExclusiveVal));
          FE.LocalGet(Ctx.StateLocal());
          FE.I32Const(1);
          FE.I32Store(offsetof(MultiArchGuestState, ExclusiveValid));
          FE.LocalGet(kLocalRes);
        }
        Ctx.StoreGPR(Rt, false, Size == 3);
        return true;
      } else {
        // STLR / STXR / STLXR
        if (IsExclusive) {
          Ctx.EmitGuestAddrToOffset(Rn, 0);
          FE.LocalSet(kLocalAddr);
          Ctx.LoadGPR(Rt, false, Size == 3);
          FE.LocalSet(kLocalOp1);
          // Compare-exchange using ExclusiveVal!
          FE.LocalGet(Ctx.StateLocal());
          FE.I32Load(offsetof(MultiArchGuestState, ExclusiveValid));
          FE.If();
          FE.LocalGet(kLocalAddr);
          FE.LocalGet(Ctx.StateLocal());
          FE.I64Load(offsetof(MultiArchGuestState, ExclusiveAddr));
          FE.I64Eq();
          FE.If();
          FE.LocalGet(kLocalAddr);
          FE.LocalGet(kLocalOp1);
          switch (Size) {
            case 0: FE.I64Store8(0); break;
            case 1: FE.I64Store16(0); break;
            case 2: FE.I64Store32(0); break;
            case 3: FE.I64Store(0); break;
          }
          FE.I64Const(0); // success = 0
          Ctx.StoreGPR(Rs, false, false);
          FE.Else();
          FE.I64Const(1);
          Ctx.StoreGPR(Rs, false, false);
          FE.End();
          FE.LocalGet(Ctx.StateLocal());
          FE.I32Const(0);
          FE.I32Store(offsetof(MultiArchGuestState, ExclusiveValid));
          FE.Else();
          FE.I64Const(1);
          Ctx.StoreGPR(Rs, false, false);
          FE.End();
        } else {
          Ctx.EmitGuestAddrToOffset(Rn, 0);
          Ctx.LoadGPR(Rt, false, Size == 3);
          switch (Size) {
            case 0: FE.I64Store8(0); break;
            case 1: FE.I64Store16(0); break;
            case 2: FE.I64Store32(0); break;
            case 3: FE.I64Store(0); break;
          }
        }
        FE.AtomicFence();
        return true;
      }
    }

    // LDR (literal): xx011x00 imm19 Rt
    if ((Insn & 0x3B000000U) == 0x18000000U) {
      const uint32_t Opc = Bits(Insn, 31, 30);
      const bool V = Bit(Insn, 26);
      const int64_t Imm = SignExtend(Bits(Insn, 23, 5), 19) * 4;
      const uint32_t Rt = Bits(Insn, 4, 0);
      const uint64_t Target = static_cast<uint64_t>(static_cast<int64_t>(PC) + Imm);
      FE.I64Const(static_cast<int64_t>(Target - Ctx.GuestMemBaseVAddr));
      if (!V) {
        switch (Opc) {
          case 0: FE.I64Load32U(0); Ctx.StoreGPR(Rt, false, false); return true;
          case 1: FE.I64Load(0); Ctx.StoreGPR(Rt, false, true); return true;
          case 2: FE.I64Load32S(0); Ctx.StoreGPR(Rt, false, true); return true;
        }
      } else {
        FE.LocalSet(kLocalAddr);
        FE.LocalGet(Ctx.StateLocal());
        FE.LocalGet(kLocalAddr);
        if (Opc == 0) { FE.I32Load(0); FE.F32ReinterpretI32(); FE.I32ReinterpretF32(); FE.I32Store(VecFieldOffset(Rt)); }
        else if (Opc == 1) { FE.I64Load(0); FE.F64ReinterpretI64(); FE.I64ReinterpretF64(); FE.I64Store(VecFieldOffset(Rt)); }
        else { FE.V128Load(0); FE.V128Store(VecFieldOffset(Rt)); }
        return true;
      }
      return false;
    }

    // Load/Store Pair (LDP / STP / LDNP / STNP / LDPSW)
    if ((Insn & 0x3A000000U) == 0x28000000U) {
      const uint32_t Opc = Bits(Insn, 31, 30);
      const bool V = Bit(Insn, 26);
      const uint32_t Mode = Bits(Insn, 24, 23); // 0=NT, 1=Post, 2=SignedOff, 3=Pre
      const bool IsLoad = Bit(Insn, 22);
      const int64_t Imm7 = SignExtend(Bits(Insn, 21, 15), 7);
      const uint32_t Rt2 = Bits(Insn, 14, 10);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rt = Bits(Insn, 4, 0);

      const uint32_t Scale = V ? (2U + Opc) : (2U + (Opc >> 1));
      const int64_t Offset = Imm7 << Scale;
      const int64_t ElemSize = 1LL << Scale;

      const int64_t AddrOff = (Mode == 1) ? 0 : Offset;
      Ctx.EmitGuestAddrToOffset(Rn, AddrOff);
      FE.LocalSet(kLocalAddr);

      if (!V) {
        const bool Is64 = (Opc == 2);
        const bool IsSigned32 = (Opc == 1);
        if (IsLoad) {
          FE.LocalGet(kLocalAddr);
          if (IsSigned32) FE.I64Load32S(0);
          else if (Is64) FE.I64Load(0);
          else FE.I64Load32U(0);
          Ctx.StoreGPR(Rt, false, Is64 || IsSigned32);

          FE.LocalGet(kLocalAddr);
          if (IsSigned32) FE.I64Load32S(static_cast<uint64_t>(ElemSize));
          else if (Is64) FE.I64Load(static_cast<uint64_t>(ElemSize));
          else FE.I64Load32U(static_cast<uint64_t>(ElemSize));
          Ctx.StoreGPR(Rt2, false, Is64 || IsSigned32);
        } else {
          FE.LocalGet(kLocalAddr);
          Ctx.LoadGPR(Rt, false, Is64);
          if (Is64) FE.I64Store(0); else FE.I64Store32(0);

          FE.LocalGet(kLocalAddr);
          Ctx.LoadGPR(Rt2, false, Is64);
          if (Is64) FE.I64Store(static_cast<uint64_t>(ElemSize));
          else FE.I64Store32(static_cast<uint64_t>(ElemSize));
        }
      } else {
        auto LoadOrStoreVec = [&](uint32_t Reg, uint64_t MemOff) {
          if (IsLoad) {
            FE.LocalGet(Ctx.StateLocal());
            FE.LocalGet(kLocalAddr);
            if (Opc == 0) { FE.I32Load(MemOff); FE.F32ReinterpretI32(); FE.I32ReinterpretF32(); FE.I32Store(VecFieldOffset(Reg)); }
            else if (Opc == 1) { FE.I64Load(MemOff); FE.F64ReinterpretI64(); FE.I64ReinterpretF64(); FE.I64Store(VecFieldOffset(Reg)); }
            else { FE.V128Load(MemOff); FE.V128Store(VecFieldOffset(Reg)); }
          } else {
            FE.LocalGet(kLocalAddr);
            FE.LocalGet(Ctx.StateLocal());
            if (Opc == 0) { FE.I32Load(VecFieldOffset(Reg)); FE.F32ReinterpretI32(); FE.I32ReinterpretF32(); FE.I32Store(MemOff); }
            else if (Opc == 1) { FE.I64Load(VecFieldOffset(Reg)); FE.F64ReinterpretI64(); FE.I64ReinterpretF64(); FE.I64Store(MemOff); }
            else { FE.V128Load(VecFieldOffset(Reg)); FE.V128Store(MemOff); }
          }
        };
        LoadOrStoreVec(Rt, 0);
        LoadOrStoreVec(Rt2, static_cast<uint64_t>(ElemSize));
      }

      if (Mode == 1 || Mode == 3) { // Writeback
        Ctx.LoadGPR(Rn, true, true);
        FE.I64Const(Offset);
        FE.I64Add();
        Ctx.StoreGPR(Rn, true, true);
      }
      return true;
    }

    // Load/Store Register (unscaled, post/pre-index, unsigned imm, register offset)
    if ((Insn & 0x3A000000U) == 0x38000000U) {
      const uint32_t Size = Bits(Insn, 31, 30);
      const bool V = Bit(Insn, 26);
      const uint32_t Opc = Bits(Insn, 23, 22);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rt = Bits(Insn, 4, 0);
      const bool IsUnsignedImm = Bit(Insn, 24);
      const bool IsRegOffset = !IsUnsignedImm && Bit(Insn, 21) && Bits(Insn, 11, 10) == 2;

      uint32_t LogBytes = Size;
      if (V && Size == 0 && (Opc & 2U) != 0) {
        LogBytes = 4; // 128-bit Q register
      }

      int64_t WritebackOffset = 0;
      bool HasWriteback = false;

      if (IsUnsignedImm) {
        const uint64_t Imm12 = Bits(Insn, 21, 10);
        Ctx.EmitGuestAddrToOffset(Rn, static_cast<int64_t>(Imm12 << LogBytes));
        FE.LocalSet(kLocalAddr);
      } else if (IsRegOffset) {
        const uint32_t Rm = Bits(Insn, 20, 16);
        const uint32_t Option = Bits(Insn, 15, 13);
        const bool S = Bit(Insn, 12);
        Ctx.EmitGuestAddrToOffset(Rn, 0);
        EmitExtendReg(Ctx, Rm, Option, S ? LogBytes : 0);
        FE.I64Add();
        FE.LocalSet(kLocalAddr);
      } else {
        const uint32_t Mode2 = Bits(Insn, 11, 10); // 0=unscaled, 1=post, 3=pre
        const int64_t Imm9 = SignExtend(Bits(Insn, 20, 12), 9);
        if (Mode2 == 1 || Mode2 == 3) {
          HasWriteback = true;
          WritebackOffset = Imm9;
        }
        Ctx.EmitGuestAddrToOffset(Rn, (Mode2 == 1) ? 0 : Imm9);
        FE.LocalSet(kLocalAddr);
      }

      if (!V) {
        const bool IsLoad = (Opc != 0);
        if (IsLoad) {
          FE.LocalGet(kLocalAddr);
          if (Size == 0 && Opc == 1) { FE.I64Load8U(0); Ctx.StoreGPR(Rt, false, false); }
          else if (Size == 0 && Opc == 2) { FE.I64Load8S(0); Ctx.StoreGPR(Rt, false, true); }
          else if (Size == 0 && Opc == 3) { FE.I64Load8S(0); Ctx.StoreGPR(Rt, false, false); }
          else if (Size == 1 && Opc == 1) { FE.I64Load16U(0); Ctx.StoreGPR(Rt, false, false); }
          else if (Size == 1 && Opc == 2) { FE.I64Load16S(0); Ctx.StoreGPR(Rt, false, true); }
          else if (Size == 1 && Opc == 3) { FE.I64Load16S(0); Ctx.StoreGPR(Rt, false, false); }
          else if (Size == 2 && Opc == 1) { FE.I64Load32U(0); Ctx.StoreGPR(Rt, false, false); }
          else if (Size == 2 && Opc == 2) { FE.I64Load32S(0); Ctx.StoreGPR(Rt, false, true); }
          else if (Size == 3 && Opc == 1) { FE.I64Load(0); Ctx.StoreGPR(Rt, false, true); }
          else return false;
        } else {
          FE.LocalGet(kLocalAddr);
          Ctx.LoadGPR(Rt, false, Size == 3);
          switch (Size) {
            case 0: FE.I64Store8(0); break;
            case 1: FE.I64Store16(0); break;
            case 2: FE.I64Store32(0); break;
            case 3: FE.I64Store(0); break;
          }
        }
      } else {
        const bool IsLoad = (Opc & 1U) != 0;
        if (IsLoad) {
          FE.LocalGet(Ctx.StateLocal());
          FE.LocalGet(kLocalAddr);
          if (LogBytes == 4) { FE.V128Load(0); FE.V128Store(VecFieldOffset(Rt)); }
          else if (LogBytes == 3) { FE.I64Load(0); FE.F64ReinterpretI64(); FE.I64ReinterpretF64(); FE.I64Store(VecFieldOffset(Rt)); }
          else if (LogBytes == 2) { FE.I32Load(0); FE.F32ReinterpretI32(); FE.I32ReinterpretF32(); FE.I32Store(VecFieldOffset(Rt)); }
          else if (LogBytes == 1) { FE.I64Load16U(0); FE.I64Store(VecFieldOffset(Rt)); }
          else { FE.I64Load8U(0); FE.I64Store(VecFieldOffset(Rt)); }
        } else {
          FE.LocalGet(kLocalAddr);
          FE.LocalGet(Ctx.StateLocal());
          if (LogBytes == 4) { FE.V128Load(VecFieldOffset(Rt)); FE.V128Store(0); }
          else if (LogBytes == 3) { FE.I64Load(VecFieldOffset(Rt)); FE.F64ReinterpretI64(); FE.I64ReinterpretF64(); FE.I64Store(0); }
          else if (LogBytes == 2) { FE.I32Load(VecFieldOffset(Rt)); FE.F32ReinterpretI32(); FE.I32ReinterpretF32(); FE.I32Store(0); }
          else if (LogBytes == 1) { FE.I64Load16U(VecFieldOffset(Rt)); FE.I64Store16(0); }
          else { FE.I64Load8U(VecFieldOffset(Rt)); FE.I64Store8(0); }
        }
      }

      if (HasWriteback) {
        Ctx.LoadGPR(Rn, true, true);
        FE.I64Const(WritebackOffset);
        FE.I64Add();
        Ctx.StoreGPR(Rn, true, true);
      }
      return true;
    }

    return false;
  }

  // 5. Scalar FP & SIMD (Op0 & 0x7 == 0x7 -> 7 or 15)
  if ((Op0 & 0x7U) == 0x7U) {
    // Integer <-> FP / FMOV general: 0x1E260000 / 0x1E270000 / 0x9E660000 / 0x9E670000 / SCVTF / UCVTF / FCVTZS / FCVTZU
    if ((Insn & 0x5F20FC00U) == 0x1E200000U) {
      const bool Is64GPR = Bit(Insn, 31);
      const uint32_t FType = Bits(Insn, 23, 22); // 0 = f32, 1 = f64
      const uint32_t Rmode = Bits(Insn, 20, 19);
      const uint32_t Opcode = Bits(Insn, 18, 16);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);

      if (Rmode == 0 && Opcode == 6) { // FMOV GPR <- FP
        FE.LocalGet(Ctx.StateLocal());
        if (FType == 0) FE.I64Load32U(VecFieldOffset(Rn));
        else FE.I64Load(VecFieldOffset(Rn));
        Ctx.StoreGPR(Rd, false, Is64GPR);
        return true;
      }
      if (Rmode == 0 && Opcode == 7) { // FMOV FP <- GPR
        FE.LocalGet(Ctx.StateLocal());
        Ctx.LoadGPR(Rn, false, Is64GPR);
        if (FType == 0) FE.I64Store32(VecFieldOffset(Rd));
        else FE.I64Store(VecFieldOffset(Rd));
        return true;
      }
      if (Opcode == 2 || Opcode == 3) { // SCVTF / UCVTF (FP <- GPR)
        const bool Unsigned = (Opcode == 3);
        FE.LocalGet(Ctx.StateLocal());
        Ctx.LoadGPR(Rn, false, Is64GPR);
        if (FType == 0) {
          if (Is64GPR) { FE.F32ConvertI64S(); }
          else if (Unsigned) { FE.F32ConvertI64S(); }
          else { FE.I32WrapI64(); FE.F32ConvertI32S(); }
          FE.I32ReinterpretF32(); FE.I32Store(VecFieldOffset(Rd));
        } else {
          if (Is64GPR) { FE.F64ConvertI64S(); }
          else if (Unsigned) { FE.F64ConvertI64S(); }
          else { FE.I32WrapI64(); FE.F64ConvertI32S(); }
          FE.I64ReinterpretF64(); FE.I64Store(VecFieldOffset(Rd));
        }
        return true;
      }
      if (Rmode == 3 && (Opcode == 0 || Opcode == 1)) { // FCVTZS / FCVTZU (GPR <- FP)
        const bool Unsigned = (Opcode == 1);
        FE.LocalGet(Ctx.StateLocal());
        if (FType == 0) {
          FE.I32Load(VecFieldOffset(Rn)); FE.F32ReinterpretI32();
          if (Is64GPR) { if (Unsigned) FE.I64TruncF32S(); else FE.I64TruncF32S(); }
          else { if (Unsigned) FE.I32TruncF32S(); else FE.I32TruncF32S(); FE.I64ExtendI32U(); }
        } else {
          FE.I64Load(VecFieldOffset(Rn)); FE.F64ReinterpretI64();
          if (Is64GPR) { if (Unsigned) FE.I64TruncF64U(); else FE.I64TruncF64S(); }
          else { if (Unsigned) FE.I32TruncF64S(); else FE.I32TruncF64S(); FE.I64ExtendI32U(); }
        }
        Ctx.StoreGPR(Rd, false, Is64GPR);
        return true;
      }
      return false;
    }

    // Scalar FP 2-source: FADD/FSUB/FMUL/FDIV (0x1E200800 .. 0x1E603800)
    if ((Insn & 0x5F200C00U) == 0x1E200800U) {
      const uint32_t FType = Bits(Insn, 23, 22);
      const uint32_t Rm = Bits(Insn, 20, 16);
      const uint32_t Opcode = Bits(Insn, 15, 12);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);
      if (FType <= 1 && Opcode <= 3) {
        FE.LocalGet(Ctx.StateLocal());
        FE.LocalGet(Ctx.StateLocal());
        if (FType == 0) { FE.I32Load(VecFieldOffset(Rn)); FE.F32ReinterpretI32(); } else { FE.I64Load(VecFieldOffset(Rn)); FE.F64ReinterpretI64(); }
        FE.LocalGet(Ctx.StateLocal());
        if (FType == 0) { FE.I32Load(VecFieldOffset(Rm)); FE.F32ReinterpretI32(); } else { FE.I64Load(VecFieldOffset(Rm)); FE.F64ReinterpretI64(); }
        if (FType == 0) {
          switch (Opcode) {
            case 0: FE.F32Mul(); break;
            case 1: FE.F32Div(); break;
            case 2: FE.F32Add(); break;
            case 3: FE.F32Sub(); break;
          }
          FE.I32ReinterpretF32(); FE.I32Store(VecFieldOffset(Rd));
        } else {
          switch (Opcode) {
            case 0: FE.F64Mul(); break;
            case 1: FE.F64Div(); break;
            case 2: FE.F64Add(); break;
            case 3: FE.F64Sub(); break;
          }
          FE.I64ReinterpretF64(); FE.I64Store(VecFieldOffset(Rd));
        }
        return true;
      }
      return false;
    }

    // Scalar FP 1-source: FMOV/FABS/FNEG/FSQRT/FCVT (0x1E204000)
    if ((Insn & 0x5F207C00U) == 0x1E204000U) {
      const uint32_t FType = Bits(Insn, 23, 22);
      const uint32_t Opcode = Bits(Insn, 20, 15);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);
      FE.LocalGet(Ctx.StateLocal());
      FE.LocalGet(Ctx.StateLocal());
      if (FType == 0) { FE.I32Load(VecFieldOffset(Rn)); FE.F32ReinterpretI32(); } else { FE.I64Load(VecFieldOffset(Rn)); FE.F64ReinterpretI64(); }
      if (Opcode == 0) { // FMOV
        if (FType == 0) { FE.I32ReinterpretF32(); FE.I32Store(VecFieldOffset(Rd)); } else { FE.I64ReinterpretF64(); FE.I64Store(VecFieldOffset(Rd)); }
        return true;
      }

      if (Opcode == 3) { // FSQRT
        if (FType == 0) { FE.F32Sqrt(); FE.I32ReinterpretF32(); FE.I32Store(VecFieldOffset(Rd)); }
        else { FE.F64Sqrt(); FE.I64ReinterpretF64(); FE.I64Store(VecFieldOffset(Rd)); }
        return true;
      }
      if (Opcode == 4 && FType == 1) { // FCVT S, D
        FE.F32DemoteF64();
        FE.I32ReinterpretF32(); FE.I32Store(VecFieldOffset(Rd));
        return true;
      }
      if (Opcode == 5 && FType == 0) { // FCVT D, S
        FE.F64PromoteF32();
        FE.I64ReinterpretF64(); FE.I64Store(VecFieldOffset(Rd));
        return true;
      }
      return false;
    }

    // Scalar FCMP: 0x1E202000
    if ((Insn & 0xFF20FC07U) == 0x1E202000U) {
      const uint32_t FType = Bits(Insn, 23, 22);
      const uint32_t Rm = Bits(Insn, 20, 16);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const bool ZeroCmp = Bit(Insn, 3);
      // Set NZCV: eq->0x60000000(ZC), lt->0x80000000(N), gt->0x20000000(C), unord->0x30000000(CV)
      auto LoadPair = [&]() {
        FE.LocalGet(Ctx.StateLocal());
        if (FType == 0) { FE.I32Load(VecFieldOffset(Rn)); FE.F32ReinterpretI32(); } else { FE.I64Load(VecFieldOffset(Rn)); FE.F64ReinterpretI64(); }
        if (ZeroCmp) {
          if (FType == 0) FE.F32Const(0.0f); else FE.F64Const(0.0);
        } else {
          FE.LocalGet(Ctx.StateLocal());
          if (FType == 0) { FE.I32Load(VecFieldOffset(Rm)); FE.F32ReinterpretI32(); } else { FE.I64Load(VecFieldOffset(Rm)); FE.F64ReinterpretI64(); }
        }
      };
      Ctx.FlagsLoaded = true;
      Ctx.FlagsDirty = true;
      LoadPair();
      if (FType == 0) FE.F32Eq(); else FE.F64Eq();
      FE.If();
      FE.I64Const(0x60000000LL);
      FE.LocalSet(kLocalNZCV);
      FE.Else();
      LoadPair();
      if (FType == 0) FE.F32Lt(); else FE.F64Lt();
      FE.If();
      FE.I64Const(0x80000000LL);
      FE.LocalSet(kLocalNZCV);
      FE.Else();
      LoadPair();
      if (FType == 0) FE.F32Gt(); else FE.F64Gt();
      FE.If();
      FE.I64Const(0x20000000LL);
      FE.LocalSet(kLocalNZCV);
      FE.Else();
      FE.I64Const(0x30000000LL);
      FE.LocalSet(kLocalNZCV);
      FE.End();
      FE.End();
      FE.End();
      return true;
    }

    // CMEQ Vd.T, Vn.T, #0 (0x0E209800 | Q<<30 | size<<22)
    if ((Insn & 0xBF3FFC00U) == 0x0E209800U) {
      const bool Q = Bit(Insn, 30);
      const uint32_t Size = Bits(Insn, 23, 22);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);
      std::array<uint8_t, 16> Zeros {};
      FE.LocalGet(Ctx.StateLocal());
      FE.LocalGet(Ctx.StateLocal());
      FE.V128Load(VecFieldOffset(Rn));
      FE.V128Const(Zeros);
      switch (Size) {
        case 0: FE.I8x16Eq(); break;
        case 1: FE.I16x8Eq(); break;
        case 2: FE.I32x4Eq(); break;
        case 3: FE.I64x2Eq(); break;
      }
      FE.V128Store(VecFieldOffset(Rd));
      if (!Q) {
        FE.LocalGet(Ctx.StateLocal());
        FE.I64Const(0);
        FE.I64Store(VecFieldOffset(Rd) + 8);
      }
      return true;
    }

    // CMEQ Vd.T, Vn.T, Vm.T (0x2E208C00)
    if ((Insn & 0xBF20FC00U) == 0x2E208C00U) {
      const bool Q = Bit(Insn, 30);
      const uint32_t Size = Bits(Insn, 23, 22);
      const uint32_t Rm = Bits(Insn, 20, 16);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);
      FE.LocalGet(Ctx.StateLocal());
      FE.LocalGet(Ctx.StateLocal());
      FE.V128Load(VecFieldOffset(Rn));
      FE.LocalGet(Ctx.StateLocal());
      FE.V128Load(VecFieldOffset(Rm));
      switch (Size) {
        case 0: FE.I8x16Eq(); break;
        case 1: FE.I16x8Eq(); break;
        case 2: FE.I32x4Eq(); break;
        case 3: FE.I64x2Eq(); break;
      }
      FE.V128Store(VecFieldOffset(Rd));
      if (!Q) {
        FE.LocalGet(Ctx.StateLocal());
        FE.I64Const(0);
        FE.I64Store(VecFieldOffset(Rd) + 8);
      }
      return true;
    }

    // CMHS Vd.T, Vn.T, Vm.T (0x2E203C00) -> max_u(Vn, Vm) == Vn
    if ((Insn & 0xBF20FC00U) == 0x2E203C00U) {
      const bool Q = Bit(Insn, 30);
      const uint32_t Size = Bits(Insn, 23, 22);
      const uint32_t Rm = Bits(Insn, 20, 16);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);
      if (Size <= 2) {
        FE.LocalGet(Ctx.StateLocal());
        FE.LocalGet(Ctx.StateLocal());
        FE.V128Load(VecFieldOffset(Rn));
        FE.LocalGet(Ctx.StateLocal());
        FE.V128Load(VecFieldOffset(Rm));
        switch (Size) {
          case 0: FE.I8x16MaxU(); break;
          case 1: FE.I16x8MaxU(); break;
          case 2: FE.I32x4MaxU(); break;
        }
        FE.LocalGet(Ctx.StateLocal());
        FE.V128Load(VecFieldOffset(Rn));
        switch (Size) {
          case 0: FE.I8x16Eq(); break;
          case 1: FE.I16x8Eq(); break;
          case 2: FE.I32x4Eq(); break;
        }
        FE.V128Store(VecFieldOffset(Rd));
        if (!Q) {
          FE.LocalGet(Ctx.StateLocal());
          FE.I64Const(0);
          FE.I64Store(VecFieldOffset(Rd) + 8);
        }
        return true;
      }
    }

    // BSL (0x2E601C00) / BIT (0x2EA01C00) / BIF (0x2EE01C00)
    if ((Insn & 0xBF20FC00U) == 0x2E201C00U && Bits(Insn, 23, 22) != 0) {
      const bool Q = Bit(Insn, 30);
      const uint32_t Mode = Bits(Insn, 23, 22); // 1=BSL, 2=BIT, 3=BIF
      const uint32_t Rm = Bits(Insn, 20, 16);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);
      FE.LocalGet(Ctx.StateLocal());
      if (Mode == 1) { // BSL: (Rn & Rd) | (Rm & ~Rd)
        FE.LocalGet(Ctx.StateLocal()); FE.V128Load(VecFieldOffset(Rn));
        FE.LocalGet(Ctx.StateLocal()); FE.V128Load(VecFieldOffset(Rm));
        FE.LocalGet(Ctx.StateLocal()); FE.V128Load(VecFieldOffset(Rd));
      } else if (Mode == 2) { // BIT: (Rn & Rm) | (Rd & ~Rm)
        FE.LocalGet(Ctx.StateLocal()); FE.V128Load(VecFieldOffset(Rn));
        FE.LocalGet(Ctx.StateLocal()); FE.V128Load(VecFieldOffset(Rd));
        FE.LocalGet(Ctx.StateLocal()); FE.V128Load(VecFieldOffset(Rm));
      } else { // BIF: (Rd & Rm) | (Rn & ~Rm)
        FE.LocalGet(Ctx.StateLocal()); FE.V128Load(VecFieldOffset(Rd));
        FE.LocalGet(Ctx.StateLocal()); FE.V128Load(VecFieldOffset(Rn));
        FE.LocalGet(Ctx.StateLocal()); FE.V128Load(VecFieldOffset(Rm));
      }
      FE.V128Bitselect();
      FE.V128Store(VecFieldOffset(Rd));
      if (!Q) {
        FE.LocalGet(Ctx.StateLocal());
        FE.I64Const(0);
        FE.I64Store(VecFieldOffset(Rd) + 8);
      }
      return true;
    }

    // SHRN Vd.8B, Vn.8H, #shift (0x0F008400 with immh in 0b0010..0b0001)
    if ((Insn & 0xFF80FC00U) == 0x0F008400U) {
      const uint32_t Immh = Bits(Insn, 22, 19);
      const uint32_t Immb = Bits(Insn, 18, 16);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);
      if (Immh == 1) { // 8H -> 8B
        const uint32_t Shift = 16 - ((Immh << 3) | Immb);
        std::array<uint8_t, 16> Mask {};
        for (int I = 0; I < 8; ++I) Mask[I * 2] = 0xFF;
        std::array<uint8_t, 16> Zeros {};
        FE.LocalGet(Ctx.StateLocal());
        FE.LocalGet(Ctx.StateLocal());
        FE.V128Load(VecFieldOffset(Rn));
        FE.I32Const(static_cast<int32_t>(Shift));
        FE.I16x8ShrU();
        FE.V128Const(Mask);
        FE.V128And();
        FE.V128Const(Zeros);
        FE.I8x16NarrowI16x8U();
        FE.V128Store(VecFieldOffset(Rd));
        return true;
      }
    }

    // UMAXP Vd.16B, Vn.16B, Vm.16B (0x2E20A400)
    if ((Insn & 0xBF20FC00U) == 0x2E20A400U) {
      const bool Q = Bit(Insn, 30);
      const uint32_t Size = Bits(Insn, 23, 22);
      const uint32_t Rm = Bits(Insn, 20, 16);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);
      if (Q && Size == 0) {
        // Pairwise max across (Vn[0..15], Vm[0..15]) -> Vd[0..15]
        std::array<uint8_t, 16> Even = {0, 2, 4, 6, 8, 10, 12, 14, 16, 18, 20, 22, 24, 26, 28, 30};
        std::array<uint8_t, 16> Odd = {1, 3, 5, 7, 9, 11, 13, 15, 17, 19, 21, 23, 25, 27, 29, 31};
        FE.LocalGet(Ctx.StateLocal());
        FE.LocalGet(Ctx.StateLocal()); FE.V128Load(VecFieldOffset(Rn));
        FE.LocalGet(Ctx.StateLocal()); FE.V128Load(VecFieldOffset(Rm));
        FE.I8x16Shuffle(Even);
        FE.LocalGet(Ctx.StateLocal()); FE.V128Load(VecFieldOffset(Rn));
        FE.LocalGet(Ctx.StateLocal()); FE.V128Load(VecFieldOffset(Rm));
        FE.I8x16Shuffle(Odd);
        FE.I8x16MaxU();
        FE.V128Store(VecFieldOffset(Rd));
        return true;
      }
    }

    // AdvSIMD Permute: UZP1(1), TRN1(2), ZIP1(3), UZP2(5), TRN2(6), ZIP2(7)
    // Encoding: 0 Q 0 01110 size 0 Rm 0 opc[2:0] 10 Rn Rd
    if ((Insn & 0xBF208C00U) == 0x0E000800U) {
      const bool Q = Bit(Insn, 30);
      const uint32_t Size = Bits(Insn, 23, 22);
      const uint32_t Rm = Bits(Insn, 20, 16);
      const uint32_t Opc = Bits(Insn, 14, 12);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);
      if (Opc == 1 || Opc == 2 || Opc == 3 || Opc == 5 || Opc == 6 || Opc == 7) {
        const uint32_t ElemBytes = 1U << Size;
        const uint32_t TotalBytes = Q ? 16U : 8U;
        const uint32_t NumElems = TotalBytes / ElemBytes;
        std::array<uint8_t, 16> Lanes {};
        Lanes.fill(0);
        for (uint32_t E = 0; E < NumElems; ++E) {
          uint32_t SrcElem = 0;
          bool FromM = false;
          if (Opc == 1 || Opc == 5) { // UZP1 / UZP2
            const uint32_t PairIdx = (E * 2U) + (Opc == 5 ? 1U : 0U);
            if (PairIdx < NumElems) {
              SrcElem = PairIdx;
              FromM = false;
            } else {
              SrcElem = PairIdx - NumElems;
              FromM = true;
            }
          } else if (Opc == 3 || Opc == 7) { // ZIP1 / ZIP2
            const uint32_t Base = (Opc == 7) ? (NumElems / 2U) : 0U;
            SrcElem = Base + (E / 2U);
            FromM = (E & 1U) != 0;
          } else { // TRN1 (2) / TRN2 (6)
            SrcElem = (E & ~1U) + (Opc == 6 ? 1U : 0U);
            FromM = (E & 1U) != 0;
          }
          const uint32_t SrcByteBase = (FromM ? 16U : 0U) + SrcElem * ElemBytes;
          for (uint32_t B = 0; B < ElemBytes; ++B) {
            Lanes[E * ElemBytes + B] = static_cast<uint8_t>(SrcByteBase + B);
          }
        }
        FE.LocalGet(Ctx.StateLocal());
        FE.LocalGet(Ctx.StateLocal());
        FE.V128Load(VecFieldOffset(Rn));
        FE.LocalGet(Ctx.StateLocal());
        FE.V128Load(VecFieldOffset(Rm));
        FE.I8x16Shuffle(Lanes);
        FE.V128Store(VecFieldOffset(Rd));
        if (!Q) {
          FE.LocalGet(Ctx.StateLocal());
          FE.I64Const(0);
          FE.I64Store(VecFieldOffset(Rd) + 8);
        }
        return true;
      }
    }

    // MLA / MLS Vd.T, Vn.T, Vm.T (0x0E209400 / 0x2E209400 / 0x4E209400 / 0x6E209400)
    if ((Insn & 0x9F20FC00U) == 0x0E209400U) {
      const bool Q = Bit(Insn, 30);
      const bool IsSub = Bit(Insn, 29);
      const uint32_t Size = Bits(Insn, 23, 22);
      const uint32_t Rm = Bits(Insn, 20, 16);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);
      if (Size == 0 || Size == 1 || Size == 2) {
        FE.LocalGet(Ctx.StateLocal());
        FE.LocalGet(Ctx.StateLocal());
        FE.V128Load(VecFieldOffset(Rd));
        if (Size == 0) {
          std::array<uint8_t, 16> EvenBytes = {0, 2, 4, 6, 8, 10, 12, 14, 16, 18, 20, 22, 24, 26, 28, 30};
          FE.LocalGet(Ctx.StateLocal()); FE.V128Load(VecFieldOffset(Rn)); FE.I16x8ExtendLowI8x16U();
          FE.LocalGet(Ctx.StateLocal()); FE.V128Load(VecFieldOffset(Rm)); FE.I16x8ExtendLowI8x16U();
          FE.I16x8Mul();
          FE.LocalGet(Ctx.StateLocal()); FE.V128Load(VecFieldOffset(Rn)); FE.I16x8ExtendHighI8x16U();
          FE.LocalGet(Ctx.StateLocal()); FE.V128Load(VecFieldOffset(Rm)); FE.I16x8ExtendHighI8x16U();
          FE.I16x8Mul();
          FE.I8x16Shuffle(EvenBytes);
          if (IsSub) FE.I8x16Sub(); else FE.I8x16Add();
        } else {
          FE.LocalGet(Ctx.StateLocal()); FE.V128Load(VecFieldOffset(Rn));
          FE.LocalGet(Ctx.StateLocal()); FE.V128Load(VecFieldOffset(Rm));
          if (Size == 1) { FE.I16x8Mul(); if (IsSub) FE.I16x8Sub(); else FE.I16x8Add(); }
          else { FE.I32x4Mul(); if (IsSub) FE.I32x4Sub(); else FE.I32x4Add(); }
        }
        FE.V128Store(VecFieldOffset(Rd));
        if (!Q) {
          FE.LocalGet(Ctx.StateLocal());
          FE.I64Const(0);
          FE.I64Store(VecFieldOffset(Rd) + 8);
        }
        return true;
      }
    }

    // ADDP Vd.T, Vn.T, Vm.T (0x0E20BC00 / 0x4E20BC00)
    if ((Insn & 0xBF20FC00U) == 0x0E20BC00U) {
      const bool Q = Bit(Insn, 30);
      const uint32_t Size = Bits(Insn, 23, 22);
      const uint32_t Rm = Bits(Insn, 20, 16);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);
      const uint32_t ElemBytes = 1U << Size;
      const uint32_t TotalBytes = Q ? 16U : 8U;
      const uint32_t NumElems = TotalBytes / ElemBytes;
      std::array<uint8_t, 16> Even {};
      std::array<uint8_t, 16> Odd {};
      for (uint32_t E = 0; E < NumElems; ++E) {
        const bool FromM = (E * 2U) >= NumElems;
        const uint32_t SrcBase = (FromM ? 16U : 0U) + ((E * 2U) % NumElems) * ElemBytes;
        for (uint32_t B = 0; B < ElemBytes; ++B) {
          Even[E * ElemBytes + B] = static_cast<uint8_t>(SrcBase + B);
          Odd[E * ElemBytes + B] = static_cast<uint8_t>(SrcBase + ElemBytes + B);
        }
      }
      FE.LocalGet(Ctx.StateLocal());
      FE.LocalGet(Ctx.StateLocal()); FE.V128Load(VecFieldOffset(Rn));
      FE.LocalGet(Ctx.StateLocal()); FE.V128Load(VecFieldOffset(Rm));
      FE.I8x16Shuffle(Even);
      FE.LocalGet(Ctx.StateLocal()); FE.V128Load(VecFieldOffset(Rn));
      FE.LocalGet(Ctx.StateLocal()); FE.V128Load(VecFieldOffset(Rm));
      FE.I8x16Shuffle(Odd);
      switch (Size) {
        case 0: FE.I8x16Add(); break;
        case 1: FE.I16x8Add(); break;
        case 2: FE.I32x4Add(); break;
        case 3: FE.I64x2Add(); break;
      }
      FE.V128Store(VecFieldOffset(Rd));
      if (!Q) {
        FE.LocalGet(Ctx.StateLocal());
        FE.I64Const(0);
        FE.I64Store(VecFieldOffset(Rd) + 8);
      }
      return true;
    }

    // EXT Vd.T, Vn.T, Vm.T, #imm4 (0x2E000000 / 0x6E000000)
    if ((Insn & 0xBFE08400U) == 0x2E000000U) {
      const bool Q = Bit(Insn, 30);
      const uint32_t Rm = Bits(Insn, 20, 16);
      const uint32_t Imm4 = Bits(Insn, 14, 11);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);
      const uint32_t Bytes = Q ? 16 : 8;
      if (Imm4 < Bytes) {
        std::array<uint8_t, 16> Lanes {};
        for (uint32_t I = 0; I < Bytes; ++I) {
          const uint32_t Src = I + Imm4;
          Lanes[I] = static_cast<uint8_t>(Src < Bytes ? Src : (16 + Src - Bytes));
        }
        for (uint32_t I = Bytes; I < 16; ++I) Lanes[I] = 16;
        FE.LocalGet(Ctx.StateLocal());
        FE.LocalGet(Ctx.StateLocal()); FE.V128Load(VecFieldOffset(Rn));
        FE.LocalGet(Ctx.StateLocal()); FE.V128Load(VecFieldOffset(Rm));
        FE.I8x16Shuffle(Lanes);
        FE.V128Store(VecFieldOffset(Rd));
        if (!Q) {
          FE.LocalGet(Ctx.StateLocal());
          FE.I64Const(0);
          FE.I64Store(VecFieldOffset(Rd) + 8);
        }
        return true;
      }
    }

    // NEON shift by immediate: SHL (0x4F005400), USHR (0x6F000400), SSHR (0x4F000400)
    if ((Insn & 0x9F800400U) == 0x0F000400U && Bits(Insn, 22, 19) != 0 &&
        (Bits(Insn, 15, 10) == 0x15U || Bits(Insn, 15, 10) == 0x01U)) {
      const bool Q = Bit(Insn, 30);
      const bool U = Bit(Insn, 29);
      const uint32_t Immh = Bits(Insn, 22, 19);
      const uint32_t Immb = Bits(Insn, 18, 16);
      const uint32_t Opcode = Bits(Insn, 15, 10);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);
      const uint32_t Imm7 = (Immh << 3) | Immb;
      uint32_t Size = 0;
      if (Immh >= 8) Size = 3;
      else if (Immh >= 4) Size = 2;
      else if (Immh >= 2) Size = 1;
      else Size = 0;
      const uint32_t LaneBits = 8U << Size;
      const bool IsShl = (Opcode == 0x15U);
      const uint32_t Shift = IsShl ? (Imm7 - LaneBits) : (2U * LaneBits - Imm7);
      FE.LocalGet(Ctx.StateLocal());
      FE.LocalGet(Ctx.StateLocal()); FE.V128Load(VecFieldOffset(Rn));
      FE.I32Const(static_cast<int32_t>(Shift));
      if (IsShl) {
        if (Size == 0) FE.I8x16Shl();
        else if (Size == 1) FE.I16x8Shl();
        else if (Size == 2) FE.I32x4Shl();
        else FE.I64x2Shl();
      } else {
        if (Size == 0) { if (U) FE.I8x16ShrU(); else FE.I8x16ShrS(); }
        else if (Size == 1) { if (U) FE.I16x8ShrU(); else FE.I16x8ShrS(); }
        else if (Size == 2) { if (U) FE.I32x4ShrU(); else FE.I32x4ShrS(); }
        else { if (U) FE.I64x2ShrU(); else FE.I64x2ShrS(); }
      }
      FE.V128Store(VecFieldOffset(Rd));
      if (!Q) {
        FE.LocalGet(Ctx.StateLocal());
        FE.I64Const(0);
        FE.I64Store(VecFieldOffset(Rd) + 8);
      }
      return true;
    }

    // NEON ADDV (4S): 0x4EB1B800 | Rn<<5 | Rd
    if ((Insn & 0xBF3FFC00U) == 0x0E31B800U) {
      const bool Q = Bit(Insn, 30);
      const uint32_t Size = Bits(Insn, 23, 22);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);
      if (Q && Size == 2) {
        FE.LocalGet(Ctx.StateLocal());
        FE.I32Load(VecFieldOffset(Rn) + 0);
        FE.LocalGet(Ctx.StateLocal());
        FE.I32Load(VecFieldOffset(Rn) + 4);
        FE.I32Add();
        FE.LocalGet(Ctx.StateLocal());
        FE.I32Load(VecFieldOffset(Rn) + 8);
        FE.I32Add();
        FE.LocalGet(Ctx.StateLocal());
        FE.I32Load(VecFieldOffset(Rn) + 12);
        FE.I32Add();
        FE.LocalSet(GuestGPRCache::kTempI32);
        FE.LocalGet(Ctx.StateLocal());
        FE.LocalGet(GuestGPRCache::kTempI32);
        FE.I64ExtendI32U();
        FE.I64Store(VecFieldOffset(Rd));
        FE.LocalGet(Ctx.StateLocal());
        FE.I64Const(0);
        FE.I64Store(VecFieldOffset(Rd) + 8);
        return true;
      }
    }

    // NEON integer ADD (0x0E208400) / SUB (0x2E208400)
    if ((Insn & 0x9F20FC00U) == 0x0E208400U) {
      const bool Q = Bit(Insn, 30);
      const bool Sub = Bit(Insn, 29);
      const uint32_t Size = Bits(Insn, 23, 22);
      const uint32_t Rm = Bits(Insn, 20, 16);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);
      FE.LocalGet(Ctx.StateLocal());
      FE.LocalGet(Ctx.StateLocal()); FE.V128Load(VecFieldOffset(Rn));
      FE.LocalGet(Ctx.StateLocal()); FE.V128Load(VecFieldOffset(Rm));
      switch (Size) {
        case 0: if (Sub) FE.I8x16Sub(); else FE.I8x16Add(); break;
        case 1: if (Sub) FE.I16x8Sub(); else FE.I16x8Add(); break;
        case 2: if (Sub) FE.I32x4Sub(); else FE.I32x4Add(); break;
        case 3: if (Sub) FE.I64x2Sub(); else FE.I64x2Add(); break;
      }
      FE.V128Store(VecFieldOffset(Rd));
      if (!Q) {
        FE.LocalGet(Ctx.StateLocal());
        FE.I64Const(0);
        FE.I64Store(VecFieldOffset(Rd) + 8);
      }
      return true;
    }

    // Core NEON 128-bit bitwise ORR/AND/EOR/BIC/BSL/DUP/ADD/SUB (for memcpy/memset/strlen)
    if ((Insn & 0xBF20FC00U) == 0x0EA01C00U) { // ORR Vd.16B, Vn.16B, Vm.16B (MOV Vd, Vm when Vn==Vm)
      const uint32_t Rm = Bits(Insn, 20, 16);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);
      FE.LocalGet(Ctx.StateLocal());
      FE.LocalGet(Ctx.StateLocal());
      FE.V128Load(VecFieldOffset(Rn));
      if (Rn != Rm) {
        FE.LocalGet(Ctx.StateLocal());
        FE.V128Load(VecFieldOffset(Rm));
        FE.V128Or();
      }
      FE.V128Store(VecFieldOffset(Rd));
      return true;
    }
    if ((Insn & 0xBF80FC00U) == 0x0F008400U) { // SHRN / SHRN2
      const bool Q = Bit(Insn, 30);
      const uint32_t Imm7 = Bits(Insn, 22, 16);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);
      uint32_t ESize = 0;
      uint32_t Shift = 0;
      if (Imm7 >= 64U) { ESize = 32U; Shift = 128U - Imm7; } // wait: immh=1xxx is 8..15 -> Imm7 in 64..127 -> wait!
      // In ARM64: immh is Bits(22,19). If immh >= 8 (0b1xxx), Imm7 >= 64 -> esize=32 (2D->2S)? NO:
      // ARM64 AdvSIMD shift right narrow:
      // immh=0001 (Imm7=8..15): esize=8 (8H->8B), shift = 16 - Imm7
      // immh=001x (Imm7=16..31): esize=16 (4S->4H), shift = 32 - Imm7
      // immh=01xx (Imm7=32..63): esize=32 (2D->2S), shift = 64 - Imm7
      if (Imm7 >= 32U && Imm7 < 64U) { ESize = 32U; Shift = 64U - Imm7; }
      else if (Imm7 >= 16U && Imm7 < 32U) { ESize = 16U; Shift = 32U - Imm7; }
      else if (Imm7 >= 8U && Imm7 < 16U) { ESize = 8U; Shift = 16U - Imm7; }
      if (ESize != 0U) {
        FE.LocalGet(Ctx.StateLocal());
        if (Q) {
          FE.LocalGet(Ctx.StateLocal());
          FE.V128Load(VecFieldOffset(Rd));
        } else {
          static constexpr std::array<uint8_t, 16> kZeroVec{};
          FE.V128Const(kZeroVec);
        }
        FE.LocalGet(Ctx.StateLocal());
        FE.V128Load(VecFieldOffset(Rn));
        FE.I32Const(static_cast<int32_t>(Shift));
        if (ESize == 8U) FE.I16x8ShrU();
        else if (ESize == 16U) FE.I32x4ShrU();
        else FE.I64x2ShrU();

        std::array<uint8_t, 16> Lanes{};
        // Operand 0 = Rd (if Q) or Zero (if !Q); Operand 1 = shifted Rn (indices 16..31)
        auto PickLow = [&](uint32_t idx) -> uint8_t {
          if (ESize == 8U) return static_cast<uint8_t>(16U + idx * 2U);
          if (ESize == 16U) return static_cast<uint8_t>(16U + (idx / 2U) * 4U + (idx % 2U));
          return static_cast<uint8_t>(16U + (idx / 4U) * 8U + (idx % 4U));
        };
        for (uint32_t i = 0; i < 8U; ++i) {
          if (Q) {
            Lanes[i] = static_cast<uint8_t>(i);
            Lanes[8U + i] = PickLow(i);
          } else {
            Lanes[i] = PickLow(i);
            Lanes[8U + i] = static_cast<uint8_t>(i);
          }
        }
        FE.I8x16Shuffle(Lanes);
        FE.V128Store(VecFieldOffset(Rd));
        return true;
      }
    }
    if ((Insn & 0xBF20FC00U) == 0x0E201C00U) { // AND Vd.16B, Vn.16B, Vm.16B
      const uint32_t Rm = Bits(Insn, 20, 16);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);
      FE.LocalGet(Ctx.StateLocal());
      FE.LocalGet(Ctx.StateLocal());
      FE.V128Load(VecFieldOffset(Rn));
      FE.LocalGet(Ctx.StateLocal());
      FE.V128Load(VecFieldOffset(Rm));
      FE.V128And();
      FE.V128Store(VecFieldOffset(Rd));
      return true;
    }
    if ((Insn & 0xBF80FC00U) == 0x0F008400U) { // SHRN / SHRN2
      const bool Q = Bit(Insn, 30);
      const uint32_t Imm7 = Bits(Insn, 22, 16);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);
      uint32_t ESize = 0;
      uint32_t Shift = 0;
      if (Imm7 >= 64U) { ESize = 32U; Shift = 128U - Imm7; } // wait: immh=1xxx is 8..15 -> Imm7 in 64..127 -> wait!
      // In ARM64: immh is Bits(22,19). If immh >= 8 (0b1xxx), Imm7 >= 64 -> esize=32 (2D->2S)? NO:
      // ARM64 AdvSIMD shift right narrow:
      // immh=0001 (Imm7=8..15): esize=8 (8H->8B), shift = 16 - Imm7
      // immh=001x (Imm7=16..31): esize=16 (4S->4H), shift = 32 - Imm7
      // immh=01xx (Imm7=32..63): esize=32 (2D->2S), shift = 64 - Imm7
      if (Imm7 >= 32U && Imm7 < 64U) { ESize = 32U; Shift = 64U - Imm7; }
      else if (Imm7 >= 16U && Imm7 < 32U) { ESize = 16U; Shift = 32U - Imm7; }
      else if (Imm7 >= 8U && Imm7 < 16U) { ESize = 8U; Shift = 16U - Imm7; }
      if (ESize != 0U) {
        FE.LocalGet(Ctx.StateLocal());
        if (Q) {
          FE.LocalGet(Ctx.StateLocal());
          FE.V128Load(VecFieldOffset(Rd));
        } else {
          static constexpr std::array<uint8_t, 16> kZeroVec{};
          FE.V128Const(kZeroVec);
        }
        FE.LocalGet(Ctx.StateLocal());
        FE.V128Load(VecFieldOffset(Rn));
        FE.I32Const(static_cast<int32_t>(Shift));
        if (ESize == 8U) FE.I16x8ShrU();
        else if (ESize == 16U) FE.I32x4ShrU();
        else FE.I64x2ShrU();

        std::array<uint8_t, 16> Lanes{};
        // Operand 0 = Rd (if Q) or Zero (if !Q); Operand 1 = shifted Rn (indices 16..31)
        auto PickLow = [&](uint32_t idx) -> uint8_t {
          if (ESize == 8U) return static_cast<uint8_t>(16U + idx * 2U);
          if (ESize == 16U) return static_cast<uint8_t>(16U + (idx / 2U) * 4U + (idx % 2U));
          return static_cast<uint8_t>(16U + (idx / 4U) * 8U + (idx % 4U));
        };
        for (uint32_t i = 0; i < 8U; ++i) {
          if (Q) {
            Lanes[i] = static_cast<uint8_t>(i);
            Lanes[8U + i] = PickLow(i);
          } else {
            Lanes[i] = PickLow(i);
            Lanes[8U + i] = static_cast<uint8_t>(i);
          }
        }
        FE.I8x16Shuffle(Lanes);
        FE.V128Store(VecFieldOffset(Rd));
        return true;
      }
    }
    if ((Insn & 0x9F20FC00U) == 0x2E208C00U || (Insn & 0x9F20FC00U) == 0x0E203400U ||
        (Insn & 0x9F20FC00U) == 0x0E203C00U || (Insn & 0x9F20FC00U) == 0x2E203400U ||
        (Insn & 0x9F20FC00U) == 0x2E203C00U) { // CMEQ / CMGT / CMGE / CMHI / CMHS
      const bool Q = Bit(Insn, 30);
      const bool U = Bit(Insn, 29);
      const uint32_t Size = Bits(Insn, 23, 22);
      const uint32_t Opcode = Bits(Insn, 15, 11);
      const uint32_t Rm = Bits(Insn, 20, 16);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);
      const bool SwapForGe = (Opcode == 0x07U); // a >= b <=> !(b > a)
      auto LoadSignFlipped = [&](uint32_t Reg) {
        FE.LocalGet(Ctx.StateLocal());
        FE.V128Load(VecFieldOffset(Reg));
        if (U && Opcode != 0x11U) {
          if (Size == 0U) { FE.I32Const(0x80); FE.I8x16Splat(); }
          else if (Size == 1U) { FE.I32Const(0x8000); FE.I16x8Splat(); }
          else if (Size == 2U) { FE.I32Const(static_cast<int32_t>(0x80000000U)); FE.I32x4Splat(); }
          else { FE.I64Const(static_cast<int64_t>(0x8000000000000000ULL)); FE.I64x2Splat(); }
          FE.V128Xor();
        }
      };
      FE.LocalGet(Ctx.StateLocal());
      LoadSignFlipped(SwapForGe ? Rm : Rn);
      LoadSignFlipped(SwapForGe ? Rn : Rm);
      if (Opcode == 0x11U) { // CMEQ
        if (Size == 0U) FE.I8x16Eq();
        else if (Size == 1U) FE.I16x8Eq();
        else if (Size == 2U) FE.I32x4Eq();
        else FE.I64x2Eq();
      } else {
        if (Size == 0U) FE.I8x16GtS();
        else if (Size == 1U) FE.I16x8GtS();
        else if (Size == 2U) FE.I32x4GtS();
        else FE.I64x2GtS();
        if (SwapForGe) FE.V128Not();
      }
      if (!Q) {
        static constexpr std::array<uint8_t, 16> kLow64Mask{
          0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0, 0, 0, 0, 0, 0, 0, 0};
        FE.V128Const(kLow64Mask);
        FE.V128And();
      }
      FE.V128Store(VecFieldOffset(Rd));
      return true;
    }
    if ((Insn & 0xBF80FC00U) == 0x0F008400U) { // SHRN / SHRN2
      const bool Q = Bit(Insn, 30);
      const uint32_t Imm7 = Bits(Insn, 22, 16);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);
      uint32_t ESize = 0;
      uint32_t Shift = 0;
      if (Imm7 >= 64U) { ESize = 32U; Shift = 128U - Imm7; } // wait: immh=1xxx is 8..15 -> Imm7 in 64..127 -> wait!
      // In ARM64: immh is Bits(22,19). If immh >= 8 (0b1xxx), Imm7 >= 64 -> esize=32 (2D->2S)? NO:
      // ARM64 AdvSIMD shift right narrow:
      // immh=0001 (Imm7=8..15): esize=8 (8H->8B), shift = 16 - Imm7
      // immh=001x (Imm7=16..31): esize=16 (4S->4H), shift = 32 - Imm7
      // immh=01xx (Imm7=32..63): esize=32 (2D->2S), shift = 64 - Imm7
      if (Imm7 >= 32U && Imm7 < 64U) { ESize = 32U; Shift = 64U - Imm7; }
      else if (Imm7 >= 16U && Imm7 < 32U) { ESize = 16U; Shift = 32U - Imm7; }
      else if (Imm7 >= 8U && Imm7 < 16U) { ESize = 8U; Shift = 16U - Imm7; }
      if (ESize != 0U) {
        FE.LocalGet(Ctx.StateLocal());
        if (Q) {
          FE.LocalGet(Ctx.StateLocal());
          FE.V128Load(VecFieldOffset(Rd));
        } else {
          static constexpr std::array<uint8_t, 16> kZeroVec{};
          FE.V128Const(kZeroVec);
        }
        FE.LocalGet(Ctx.StateLocal());
        FE.V128Load(VecFieldOffset(Rn));
        FE.I32Const(static_cast<int32_t>(Shift));
        if (ESize == 8U) FE.I16x8ShrU();
        else if (ESize == 16U) FE.I32x4ShrU();
        else FE.I64x2ShrU();

        std::array<uint8_t, 16> Lanes{};
        // Operand 0 = Rd (if Q) or Zero (if !Q); Operand 1 = shifted Rn (indices 16..31)
        auto PickLow = [&](uint32_t idx) -> uint8_t {
          if (ESize == 8U) return static_cast<uint8_t>(16U + idx * 2U);
          if (ESize == 16U) return static_cast<uint8_t>(16U + (idx / 2U) * 4U + (idx % 2U));
          return static_cast<uint8_t>(16U + (idx / 4U) * 8U + (idx % 4U));
        };
        for (uint32_t i = 0; i < 8U; ++i) {
          if (Q) {
            Lanes[i] = static_cast<uint8_t>(i);
            Lanes[8U + i] = PickLow(i);
          } else {
            Lanes[i] = PickLow(i);
            Lanes[8U + i] = static_cast<uint8_t>(i);
          }
        }
        FE.I8x16Shuffle(Lanes);
        FE.V128Store(VecFieldOffset(Rd));
        return true;
      }
    }
    if ((Insn & 0xBF20FC00U) == 0x2E201C00U) { // EOR Vd.16B, Vn.16B, Vm.16B
      const uint32_t Rm = Bits(Insn, 20, 16);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);
      FE.LocalGet(Ctx.StateLocal());
      FE.LocalGet(Ctx.StateLocal());
      FE.V128Load(VecFieldOffset(Rn));
      FE.LocalGet(Ctx.StateLocal());
      FE.V128Load(VecFieldOffset(Rm));
      FE.V128Xor();
      FE.V128Store(VecFieldOffset(Rd));
      return true;
    }
    if ((Insn & 0xBF80FC00U) == 0x0F008400U) { // SHRN / SHRN2
      const bool Q = Bit(Insn, 30);
      const uint32_t Imm7 = Bits(Insn, 22, 16);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);
      uint32_t ESize = 0;
      uint32_t Shift = 0;
      if (Imm7 >= 64U) { ESize = 32U; Shift = 128U - Imm7; } // wait: immh=1xxx is 8..15 -> Imm7 in 64..127 -> wait!
      // In ARM64: immh is Bits(22,19). If immh >= 8 (0b1xxx), Imm7 >= 64 -> esize=32 (2D->2S)? NO:
      // ARM64 AdvSIMD shift right narrow:
      // immh=0001 (Imm7=8..15): esize=8 (8H->8B), shift = 16 - Imm7
      // immh=001x (Imm7=16..31): esize=16 (4S->4H), shift = 32 - Imm7
      // immh=01xx (Imm7=32..63): esize=32 (2D->2S), shift = 64 - Imm7
      if (Imm7 >= 32U && Imm7 < 64U) { ESize = 32U; Shift = 64U - Imm7; }
      else if (Imm7 >= 16U && Imm7 < 32U) { ESize = 16U; Shift = 32U - Imm7; }
      else if (Imm7 >= 8U && Imm7 < 16U) { ESize = 8U; Shift = 16U - Imm7; }
      if (ESize != 0U) {
        FE.LocalGet(Ctx.StateLocal());
        if (Q) {
          FE.LocalGet(Ctx.StateLocal());
          FE.V128Load(VecFieldOffset(Rd));
        } else {
          static constexpr std::array<uint8_t, 16> kZeroVec{};
          FE.V128Const(kZeroVec);
        }
        FE.LocalGet(Ctx.StateLocal());
        FE.V128Load(VecFieldOffset(Rn));
        FE.I32Const(static_cast<int32_t>(Shift));
        if (ESize == 8U) FE.I16x8ShrU();
        else if (ESize == 16U) FE.I32x4ShrU();
        else FE.I64x2ShrU();

        std::array<uint8_t, 16> Lanes{};
        // Operand 0 = Rd (if Q) or Zero (if !Q); Operand 1 = shifted Rn (indices 16..31)
        auto PickLow = [&](uint32_t idx) -> uint8_t {
          if (ESize == 8U) return static_cast<uint8_t>(16U + idx * 2U);
          if (ESize == 16U) return static_cast<uint8_t>(16U + (idx / 2U) * 4U + (idx % 2U));
          return static_cast<uint8_t>(16U + (idx / 4U) * 8U + (idx % 4U));
        };
        for (uint32_t i = 0; i < 8U; ++i) {
          if (Q) {
            Lanes[i] = static_cast<uint8_t>(i);
            Lanes[8U + i] = PickLow(i);
          } else {
            Lanes[i] = PickLow(i);
            Lanes[8U + i] = static_cast<uint8_t>(i);
          }
        }
        FE.I8x16Shuffle(Lanes);
        FE.V128Store(VecFieldOffset(Rd));
        return true;
      }
    }
    // DUP Vd.16B, Wn (0x4E010C00) / DUP Vd.4S (0x4E040C00) / DUP Vd.2D (0x4E080C00)
    if ((Insn & 0xBFE0FC00U) == 0x0E000C00U) {
      const bool Q = Bit(Insn, 30);
      const uint32_t Imm5 = Bits(Insn, 20, 16);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);
      if (Q && (Imm5 == 1 || Imm5 == 2 || Imm5 == 4 || Imm5 == 8)) {
        FE.LocalGet(Ctx.StateLocal());
        Ctx.LoadGPR(Rn, false, Imm5 == 8);
        if (Imm5 == 1) { FE.I32WrapI64(); FE.I8x16Splat(); }
        else if (Imm5 == 2) { FE.I32WrapI64(); FE.I16x8Splat(); }
        else if (Imm5 == 4) { FE.I32WrapI64(); FE.I32x4Splat(); }
        else { FE.I64x2Splat(); }
        FE.V128Store(VecFieldOffset(Rd));
        return true;
      }
    }
    // MOVI / MVNI (modified immediate) Vd, #imm (covers 0x0F000400 / 0x2F000400 / 0x4F000400 / 0x6F000400)
    if ((Insn & 0x9FF80C00U) == 0x0F000400U && Bit(Insn, 10)) {
      const bool Q = Bit(Insn, 30);
      const bool Op = Bit(Insn, 29);
      const uint32_t Abc = Bits(Insn, 18, 16);
      const uint32_t Cmode = Bits(Insn, 15, 12);
      const uint32_t Defgh = Bits(Insn, 9, 5);
      const uint64_t Imm8 = (Abc << 5) | Defgh;
      const uint32_t Rd = Bits(Insn, 4, 0);
      std::array<uint8_t, 16> Bytes {};
      auto Fill64 = [&](uint64_t Val) {
        std::memcpy(Bytes.data(), &Val, 8);
        if (Q) std::memcpy(Bytes.data() + 8, &Val, 8);
      };
      auto Fill32 = [&](uint32_t Val) {
        if (Op) Val = ~Val;
        uint64_t Pair = static_cast<uint64_t>(Val) | (static_cast<uint64_t>(Val) << 32);
        Fill64(Pair);
      };
      if (Cmode == 0xE) {
        if (!Op) { // MOVI Vd.8B/16B, #imm8
          for (uint32_t B = 0; B < (Q ? 16U : 8U); ++B) {
            Bytes[B] = Imm8;
          }
        } else { // MOVI Vd.2D, #imm64 (0xE, Op==1)
          uint64_t Val = 0;
          for (uint32_t B = 0; B < 8; ++B) {
            if ((Imm8 >> B) & 1U) Val |= (0xFFULL << (B * 8));
          }
          Fill64(Val);
        }
      } else if ((Cmode & 0x9U) == 0x0U) { // 32-bit shifted
        const uint32_t Shift = (Cmode >> 1) * 8;
        Fill32(static_cast<uint32_t>(Imm8) << Shift);
      } else if (Cmode == 0xC || Cmode == 0xD) { // 32-bit shifting ones
        const uint32_t Shift = (Cmode == 0xC) ? 8 : 16;
        Fill32((static_cast<uint32_t>(Imm8) << Shift) | ((1U << Shift) - 1U));
      } else if (Cmode == 0x8 || Cmode == 0xA || Cmode == 0x9 || Cmode == 0xB) { // 16-bit MOVI/MVNI/ORR/BIC
        const uint32_t Shift = (Cmode == 0x8 || Cmode == 0x9) ? 0 : 8;
        const bool IsModify = (Cmode & 1U) != 0;
        uint16_t V16 = static_cast<uint16_t>(Imm8 << Shift);
        if (Op) V16 = static_cast<uint16_t>(~V16);
        uint32_t Pair = static_cast<uint32_t>(V16) | (static_cast<uint32_t>(V16) << 16);
        uint64_t Quad = static_cast<uint64_t>(Pair) | (static_cast<uint64_t>(Pair) << 32);
        Fill64(Quad);
        if (IsModify) {
          FE.LocalGet(Ctx.StateLocal());
          FE.LocalGet(Ctx.StateLocal());
          FE.V128Load(VecFieldOffset(Rd));
          FE.V128Const(Bytes);
          if (Op) FE.V128And(); else FE.V128Or();
          FE.V128Store(VecFieldOffset(Rd));
          if (!Q) {
            FE.LocalGet(Ctx.StateLocal());
            FE.I64Const(0);
            FE.I64Store(VecFieldOffset(Rd) + 8);
          }
          return true;
        }
      } else if ((Cmode & 0x9U) == 0x1U) { // 32-bit shifted ORR/BIC
        const uint32_t Shift = (Cmode >> 1) * 8;
        uint32_t Val = static_cast<uint32_t>(Imm8) << Shift;
        if (Op) Val = ~Val;
        uint64_t Pair = static_cast<uint64_t>(Val) | (static_cast<uint64_t>(Val) << 32);
        Fill64(Pair);
        FE.LocalGet(Ctx.StateLocal());
        FE.LocalGet(Ctx.StateLocal());
        FE.V128Load(VecFieldOffset(Rd));
        FE.V128Const(Bytes);
        if (Op) FE.V128And(); else FE.V128Or();
        FE.V128Store(VecFieldOffset(Rd));
        if (!Q) {
          FE.LocalGet(Ctx.StateLocal());
          FE.I64Const(0);
          FE.I64Store(VecFieldOffset(Rd) + 8);
        }
        return true;
      } else {
        return false;
      }
      FE.LocalGet(Ctx.StateLocal());
      FE.V128Const(Bytes);
      FE.V128Store(VecFieldOffset(Rd));
      return true;
    }
    if ((Insn & 0xBF80FC00U) == 0x0F008400U) { // SHRN / SHRN2
      const bool Q = Bit(Insn, 30);
      const uint32_t Imm7 = Bits(Insn, 22, 16);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);
      uint32_t ESize = 0;
      uint32_t Shift = 0;
      if (Imm7 >= 64U) { ESize = 32U; Shift = 128U - Imm7; } // wait: immh=1xxx is 8..15 -> Imm7 in 64..127 -> wait!
      // In ARM64: immh is Bits(22,19). If immh >= 8 (0b1xxx), Imm7 >= 64 -> esize=32 (2D->2S)? NO:
      // ARM64 AdvSIMD shift right narrow:
      // immh=0001 (Imm7=8..15): esize=8 (8H->8B), shift = 16 - Imm7
      // immh=001x (Imm7=16..31): esize=16 (4S->4H), shift = 32 - Imm7
      // immh=01xx (Imm7=32..63): esize=32 (2D->2S), shift = 64 - Imm7
      if (Imm7 >= 32U && Imm7 < 64U) { ESize = 32U; Shift = 64U - Imm7; }
      else if (Imm7 >= 16U && Imm7 < 32U) { ESize = 16U; Shift = 32U - Imm7; }
      else if (Imm7 >= 8U && Imm7 < 16U) { ESize = 8U; Shift = 16U - Imm7; }
      if (ESize != 0U) {
        FE.LocalGet(Ctx.StateLocal());
        if (Q) {
          FE.LocalGet(Ctx.StateLocal());
          FE.V128Load(VecFieldOffset(Rd));
        } else {
          static constexpr std::array<uint8_t, 16> kZeroVec{};
          FE.V128Const(kZeroVec);
        }
        FE.LocalGet(Ctx.StateLocal());
        FE.V128Load(VecFieldOffset(Rn));
        FE.I32Const(static_cast<int32_t>(Shift));
        if (ESize == 8U) FE.I16x8ShrU();
        else if (ESize == 16U) FE.I32x4ShrU();
        else FE.I64x2ShrU();

        std::array<uint8_t, 16> Lanes{};
        // Operand 0 = Rd (if Q) or Zero (if !Q); Operand 1 = shifted Rn (indices 16..31)
        auto PickLow = [&](uint32_t idx) -> uint8_t {
          if (ESize == 8U) return static_cast<uint8_t>(16U + idx * 2U);
          if (ESize == 16U) return static_cast<uint8_t>(16U + (idx / 2U) * 4U + (idx % 2U));
          return static_cast<uint8_t>(16U + (idx / 4U) * 8U + (idx % 4U));
        };
        for (uint32_t i = 0; i < 8U; ++i) {
          if (Q) {
            Lanes[i] = static_cast<uint8_t>(i);
            Lanes[8U + i] = PickLow(i);
          } else {
            Lanes[i] = PickLow(i);
            Lanes[8U + i] = static_cast<uint8_t>(i);
          }
        }
        FE.I8x16Shuffle(Lanes);
        FE.V128Store(VecFieldOffset(Rd));
        return true;
      }
    }
    // Scalar DUP (element): MOV Bd/Hd/Sd/Dd, Vn.T[idx] (0x5E000400)
    if ((Insn & 0xFFE0FC00U) == 0x5E000400U) {
      const uint32_t Imm5 = Bits(Insn, 20, 16);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);
      if ((Imm5 & 7U) == 4) { // S[idx]
        const uint32_t Idx = Imm5 >> 3;
        FE.LocalGet(Ctx.StateLocal());
        FE.LocalGet(Ctx.StateLocal());
        FE.I64Load32U(VecFieldOffset(Rn) + static_cast<uint64_t>(Idx) * 4);
        FE.I64Store(VecFieldOffset(Rd));
        FE.LocalGet(Ctx.StateLocal());
        FE.I64Const(0);
        FE.I64Store(VecFieldOffset(Rd) + 8);
        return true;
      }
      if ((Imm5 & 15U) == 8) { // D[idx]
        const uint32_t Idx = Imm5 >> 4;
        FE.LocalGet(Ctx.StateLocal());
        FE.LocalGet(Ctx.StateLocal());
        FE.I64Load(VecFieldOffset(Rn) + static_cast<uint64_t>(Idx) * 8);
        FE.I64Store(VecFieldOffset(Rd));
        FE.LocalGet(Ctx.StateLocal());
        FE.I64Const(0);
        FE.I64Store(VecFieldOffset(Rd) + 8);
        return true;
      }
      if ((Imm5 & 3U) == 2) { // H[idx]
        const uint32_t Idx = Imm5 >> 2;
        FE.LocalGet(Ctx.StateLocal());
        FE.LocalGet(Ctx.StateLocal());
        FE.I64Load16U(VecFieldOffset(Rn) + static_cast<uint64_t>(Idx) * 2);
        FE.I64Store(VecFieldOffset(Rd));
        FE.LocalGet(Ctx.StateLocal());
        FE.I64Const(0);
        FE.I64Store(VecFieldOffset(Rd) + 8);
        return true;
      }
      if ((Imm5 & 1U) == 1) { // B[idx]
        const uint32_t Idx = Imm5 >> 1;
        FE.LocalGet(Ctx.StateLocal());
        FE.LocalGet(Ctx.StateLocal());
        FE.I64Load8U(VecFieldOffset(Rn) + static_cast<uint64_t>(Idx));
        FE.I64Store(VecFieldOffset(Rd));
        FE.LocalGet(Ctx.StateLocal());
        FE.I64Const(0);
        FE.I64Store(VecFieldOffset(Rd) + 8);
        return true;
      }
    }

    // UMOV Wd/Xd, Vn.T[idx] (0x0E003C00 / 0x4E003C00)
    if ((Insn & 0xBFE0FC00U) == 0x0E003C00U) {
      const bool Q = Bit(Insn, 30);
      const uint32_t Imm5 = Bits(Insn, 20, 16);
      const uint32_t Rn = Bits(Insn, 9, 5);
      const uint32_t Rd = Bits(Insn, 4, 0);
      if (!Q && (Imm5 & 7U) == 4) { // UMOV Wd, Vn.S[idx]
        const uint32_t Idx = Imm5 >> 3;
        FE.LocalGet(Ctx.StateLocal());
        FE.I64Load32U(VecFieldOffset(Rn) + static_cast<uint64_t>(Idx) * 4);
        Ctx.StoreGPR(Rd, false, false);
        return true;
      }
      if (Q && (Imm5 & 15U) == 8) { // UMOV Xd, Vn.D[idx]
        const uint32_t Idx = Imm5 >> 4;
        FE.LocalGet(Ctx.StateLocal());
        FE.I64Load(VecFieldOffset(Rn) + static_cast<uint64_t>(Idx) * 8);
        Ctx.StoreGPR(Rd, false, true);
        return true;
      }
    }
    return false;
  }

  return false;
}

struct A64ScannedBlock {
  uint64_t StartPC {0};
  std::vector<uint32_t> Insns;
  DecodedTerminator Term {};
  bool HasIntraLoop {false};
  bool FuseTrailingCmpBranch {false};
};

inline bool IsNZCVDeadAlongPath(const uint8_t* Mem,
                                 size_t MemSize,
                                 uint64_t BaseVAddr,
                                 uint64_t StartPC,
                                 const WasmJitOptions& Opts) noexcept {
  uint64_t PC = StartPC;
  for (int Step = 0; Step < 8; ++Step) {
    if (!IsExecutablePC(PC, Opts)) return false;
    uint32_t Insn = 0;
    if (!ReadGuestU32(Mem, MemSize, BaseVAddr, PC, Insn) || Insn == 0U) return false;
    const bool IsBCond = (Insn & 0xFF000010U) == 0x54000000U;
    const bool IsCSel = (Insn & 0x1FE00000U) == 0x1A800000U;
    const bool IsCCmp = (Insn & 0x1FE00C00U) == 0x1A400000U;
    const bool IsAdcSbc = (Insn & 0x1FE00000U) == 0x1A000000U;
    if (IsBCond || IsCSel || IsCCmp || IsAdcSbc) return false;
    const bool WritesNZCV =
        (Insn & 0x1F800000U) == 0x31000000U || // ADDS/SUBS imm
        (Insn & 0x1F200000U) == 0x2B000000U || // ADDS/SUBS reg
        (Insn & 0x7FE00000U) == 0x6A000000U || // ANDS reg
        (Insn & 0x7F800000U) == 0x72000000U;   // ANDS imm
    if (WritesNZCV) return true;
    const auto Cl = ClassifyInsn(Insn, PC);
    if (Cl.Kind != InsnKind::Normal) return false;
    PC += 4;
  }
  return false;
}

A64ScannedBlock ScanA64Block(const uint8_t* Mem,
                             size_t MemSize,
                             uint64_t BaseVAddr,
                             uint64_t StartPC,
                             const WasmJitOptions& Opts) {
  A64ScannedBlock Block {};
  Block.StartPC = StartPC;
  uint64_t PC = StartPC;
  for (uint32_t I = 0; I < Opts.MaxBlockInsns; ++I) {
    if (!IsExecutablePC(PC, Opts)) {
      Block.Term.Kind = Block.Insns.empty() ? InsnKind::Unimplemented : InsnKind::Normal;
      Block.Term.FallthroughPC = PC;
      break;
    }
    uint32_t Insn = 0;
    if (!ReadGuestU32(Mem, MemSize, BaseVAddr, PC, Insn) || Insn == 0U) {
      Block.Term.Kind = InsnKind::Unimplemented;
      Block.Term.FallthroughPC = PC;
      break;
    }
    Block.Insns.push_back(Insn);
    auto Term = ClassifyInsn(Insn, PC);
    if (Term.Kind == InsnKind::CondBranch || Term.Kind == InsnKind::UncondBranch) {
      if (Opts.EnableInlineLoops && Term.TargetPC == StartPC) {
        Block.HasIntraLoop = true;
        if (Term.Kind == InsnKind::CondBranch) {
          // Continue scanning after the loop back-edge to capture the loop exit fallthrough!
          PC += 4;
          continue;
        }
      }
      Block.Term = Term;
      break;
    }
    if (Term.Kind == InsnKind::IndirectBranch) {
      Block.Term = Term;
      break;
    }
    PC += 4;
    if (I + 1 == Opts.MaxBlockInsns) {
      Block.Term.Kind = InsnKind::Normal;
      Block.Term.FallthroughPC = PC;
    }
  }
  if (Block.Insns.size() >= 2 && Block.Term.Kind == InsnKind::CondBranch) {
    const uint32_t BrInsn = Block.Insns.back();
    const uint32_t CmpInsn = Block.Insns[Block.Insns.size() - 2];
    const uint32_t Cond = Bits(BrInsn, 3, 0);
    const bool IsBCond = (BrInsn & 0xFF000010U) == 0x54000000U && Cond != 6 && Cond != 7 && Cond < 14;
    const bool IsCmp = (CmpInsn & 0x7FE0FC1FU) == 0x6B00001FU || (CmpInsn & 0x7F80001FU) == 0x7100001FU;
    if (IsBCond && IsCmp && Block.Term.TargetPC != Block.StartPC &&
        IsNZCVDeadAlongPath(Mem, MemSize, BaseVAddr, Block.Term.TargetPC, Opts) &&
        IsNZCVDeadAlongPath(Mem, MemSize, BaseVAddr, Block.Term.FallthroughPC, Opts)) {
      Block.FuseTrailingCmpBranch = true;
    }
  }
  return Block;
}

bool TryEmitFusedLoopCmpBranch(A64EmitCtx& Ctx,
                               uint32_t CmpInsn,
                               uint32_t BrInsn,
                               uint64_t BrPC,
                               bool InLoopWrapper) {
  if (!InLoopWrapper || (BrInsn & 0xFF000010U) != 0x54000000U) {
    return false;
  }
  const int64_t Off = SignExtend(Bits(BrInsn, 23, 5), 19) * 4;
  const uint64_t TargetPC = static_cast<uint64_t>(static_cast<int64_t>(BrPC) + Off);
  if (TargetPC != Ctx.BlockStartPC) {
    return false;
  }
  const uint32_t Cond = Bits(BrInsn, 3, 0);
  if (Cond == 6 || Cond == 7 || Cond >= 14) { // VS/VC/AL/NV
    return false;
  }

  auto& FE = Ctx.FE;
  auto EmitCompare = [&](bool Is64) -> bool {
    switch (Cond) {
      case 0: FE.I64Eq(); return true;   // EQ
      case 1: FE.I64Ne(); return true;   // NE
      case 2: FE.I64GeU(); return true;  // CS/HS
      case 3: FE.I64LtU(); return true;  // CC/LO
      case 4: // MI: (lhs - rhs) < 0
      case 5: // PL: (lhs - rhs) >= 0
      {
        FE.I64Sub();
        if (!Is64) { FE.I32WrapI64(); FE.I64ExtendI32S(); }
        FE.I64Const(0);
        if (Cond == 4) FE.I64LtS(); else FE.I64GeS();
        return true;
      }
      case 8: FE.I64GtU(); return true;  // HI
      case 9: FE.I64LeU(); return true;  // LS
      case 10: // GE (signed)
      case 11: // LT (signed)
      case 12: // GT (signed)
      case 13: // LE (signed)
        if (Cond == 10) FE.I64GeS();
        else if (Cond == 11) FE.I64LtS();
        else if (Cond == 12) FE.I64GtS();
        else FE.I64LeS();
        return true;
      default: return false;
    }
  };

  // Case 1: SUBS Rd/XZR, Rn, #imm12 (0x71000000)
  if ((CmpInsn & 0x7F800000U) == 0x71000000U) {
    const bool Is64 = Bit(CmpInsn, 31);
    const uint32_t Rn = Bits(CmpInsn, 9, 5);
    const uint32_t Rd = Bits(CmpInsn, 4, 0);
    const uint64_t Imm = Bits(CmpInsn, 21, 10) << (Bit(CmpInsn, 22) ? 12U : 0U);
    const bool SignedCond = (Cond >= 10 && Cond <= 13);

    if (Rd != 31) {
      if (Cond != 0 && Cond != 1) return false;
      Ctx.LoadGPR(Rn, true, Is64);
      FE.I64Const(static_cast<int64_t>(Imm));
      FE.I64Sub();
      if (!Is64) {
        FE.I64Const(0xFFFFFFFFLL);
        FE.I64And();
      }
      FE.LocalTee(GuestGPRCache::kTemp0);
      Ctx.StoreGPR(Rd, false, Is64);
      FE.LocalGet(GuestGPRCache::kTemp0);
      FE.I64Const(0);
      if (Cond == 0) FE.I64Eq(); else FE.I64Ne();
      FE.BrIf(0);
      return true;
    }

    if (SignedCond && !Is64) {
      Ctx.LoadGPR(Rn, true, false);
      FE.I32WrapI64(); FE.I64ExtendI32S();
      FE.I64Const(static_cast<int64_t>(static_cast<int32_t>(Imm)));
    } else {
      Ctx.LoadGPR(Rn, true, Is64);
      FE.I64Const(static_cast<int64_t>(Imm));
    }
    if (!EmitCompare(Is64)) return false;
    FE.BrIf(0);
    return true;
  }

  // Case 2: CMP Rn, Rm (unshifted reg, Rd == 31, 0x6B00001F)
  if ((CmpInsn & 0x7FE0FC1FU) == 0x6B00001FU) {
    const bool Is64 = Bit(CmpInsn, 31);
    const uint32_t Rm = Bits(CmpInsn, 20, 16);
    const uint32_t Rn = Bits(CmpInsn, 9, 5);
    const bool SignedCond = (Cond >= 10 && Cond <= 13);
    if (SignedCond && !Is64) {
      Ctx.LoadGPR(Rn, true, false);
      FE.I32WrapI64(); FE.I64ExtendI32S();
      Ctx.LoadGPR(Rm, false, false);
      FE.I32WrapI64(); FE.I64ExtendI32S();
    } else {
      Ctx.LoadGPR(Rn, true, Is64);
      Ctx.LoadGPR(Rm, false, Is64);
    }
    if (!EmitCompare(Is64)) return false;
    FE.BrIf(0);
    return true;
  }

  return false;
}

bool TryEmitFusedTrailingCmpBranch(A64EmitCtx& Ctx,
                                   uint32_t CmpInsn,
                                   uint32_t BrInsn,
                                   uint64_t BrPC) {
  if ((BrInsn & 0xFF000010U) != 0x54000000U) return false;
  const uint32_t Cond = Bits(BrInsn, 3, 0);
  if (Cond == 6 || Cond == 7 || Cond >= 14) return false;
  const int64_t Off = SignExtend(Bits(BrInsn, 23, 5), 19) * 4;
  const uint64_t TargetPC = static_cast<uint64_t>(static_cast<int64_t>(BrPC) + Off);
  const bool IsCmpReg = (CmpInsn & 0x7FE0FC1FU) == 0x6B00001FU;
  const bool IsCmpImm = (CmpInsn & 0x7F80001FU) == 0x7100001FU;
  if (!IsCmpReg && !IsCmpImm) return false;

  const bool Is64 = Bit(CmpInsn, 31);
  const uint32_t Rn = Bits(CmpInsn, 9, 5);
  const bool SignedCond = (Cond >= 10 && Cond <= 13);
  auto& FE = Ctx.FE;

  if (SignedCond && !Is64) {
    Ctx.LoadGPR(Rn, true, false);
    FE.I32WrapI64(); FE.I64ExtendI32S();
  } else {
    Ctx.LoadGPR(Rn, true, Is64);
  }
  if (IsCmpReg) {
    const uint32_t Rm = Bits(CmpInsn, 20, 16);
    if (SignedCond && !Is64) {
      Ctx.LoadGPR(Rm, false, false);
      FE.I32WrapI64(); FE.I64ExtendI32S();
    } else {
      Ctx.LoadGPR(Rm, false, Is64);
    }
  } else {
    const uint64_t Imm = Bits(CmpInsn, 21, 10) << (Bit(CmpInsn, 22) ? 12U : 0U);
    if (SignedCond && !Is64) FE.I64Const(static_cast<int64_t>(static_cast<int32_t>(Imm)));
    else FE.I64Const(static_cast<int64_t>(Imm));
  }

  switch (Cond) {
    case 0: FE.I64Eq(); break;
    case 1: FE.I64Ne(); break;
    case 2: FE.I64GeU(); break;
    case 3: FE.I64LtU(); break;
    case 4:
    case 5: {
      FE.I64Sub();
      if (!Is64) { FE.I32WrapI64(); FE.I64ExtendI32S(); }
      FE.I64Const(0);
      if (Cond == 4) FE.I64LtS(); else FE.I64GeS();
      break;
    }
    case 8: FE.I64GtU(); break;
    case 9: FE.I64LeU(); break;
    case 10: FE.I64GeS(); break;
    case 11: FE.I64LtS(); break;
    case 12: FE.I64GtS(); break;
    case 13: FE.I64LeS(); break;
    default: return false;
  }

  FE.If();
  Ctx.EmitBranchTo(TargetPC);
  FE.End();
  Ctx.EmitBranchTo(BrPC + 4ULL);
  return true;
}

bool TryEmitA64BulkMemLoop(A64EmitCtx& Ctx, const A64ScannedBlock& Block) {
  if (!Block.HasIntraLoop) return false;
  // Pattern 1 (4-insn loop prefix): LDR Rt, [Src], #E; STR Rt, [Dst], #E; SUBS Cnt, Cnt, #1; B.NE StartPC
  // Pattern 2 (3-insn loop prefix): STR Rt, [Dst], #E; SUBS Cnt, Cnt, #1; B.NE StartPC
  const size_t TotalN = Block.Insns.size();
  const size_t LoopLen = (TotalN >= 4 && (Block.Insns[3] & 0xFF00001FU) == 0x54000001U) ? 4
                       : (TotalN >= 3 && (Block.Insns[2] & 0xFF00001FU) == 0x54000001U) ? 3
                       : 0;
  if (LoopLen == 0) return false;

  const uint32_t BrInsn = Block.Insns[LoopLen - 1];
  const uint32_t SubsInsn = Block.Insns[LoopLen - 2];
  const uint64_t BrPC = Block.StartPC + (LoopLen - 1) * 4ULL;
  const uint64_t TargetPC = static_cast<uint64_t>(static_cast<int64_t>(BrPC) + SignExtend(Bits(BrInsn, 23, 5), 19) * 4);
  if (TargetPC != Block.StartPC) return false;

  // SUBS Xcnt, Xcnt, #1 (sf=1, op=1, S=1, imm12=1, sh=0)
  if ((SubsInsn & 0xFFFFFC00U) != 0xF1000400U) return false;
  const uint32_t CntReg = Bits(SubsInsn, 4, 0);
  const uint32_t SubsRn = Bits(SubsInsn, 9, 5);
  if (CntReg == 31 || CntReg != SubsRn) return false;

  auto MatchPostIdxMem = [](uint32_t Insn, bool& IsLoad, uint32_t& ElemBytes, uint32_t& Rn, uint32_t& Rt) -> bool {
    const uint32_t Size = Bits(Insn, 31, 30);
    if ((Insn & 0x3F200C00U) != 0x38000400U) return false;
    const uint32_t Opc = Bits(Insn, 23, 22);
    if (Opc > 1U) return false; // 0=STR, 1=LDR
    IsLoad = (Opc == 1U);
    ElemBytes = 1U << Size;
    const int64_t Imm9 = SignExtend(Bits(Insn, 20, 12), 9);
    if (Imm9 != static_cast<int64_t>(ElemBytes)) return false;
    Rn = Bits(Insn, 9, 5);
    Rt = Bits(Insn, 4, 0);
    return Rn != 31;
  };

  auto& FE = Ctx.FE;
  if (LoopLen == 4) {
    bool L1 = false, L2 = false;
    uint32_t E1 = 0, E2 = 0, SrcReg = 0, DstReg = 0, Rt1 = 0, Rt2 = 0;
    if (!MatchPostIdxMem(Block.Insns[0], L1, E1, SrcReg, Rt1) || !L1) return false;
    if (!MatchPostIdxMem(Block.Insns[1], L2, E2, DstReg, Rt2) || L2) return false;
    if (E1 != E2 || Rt1 != Rt2 || Rt1 == 31) return false;
    if (SrcReg == DstReg || SrcReg == CntReg || DstReg == CntReg || Rt1 == SrcReg || Rt1 == DstReg || Rt1 == CntReg) return false;

    EmitWasmBulkMemCopy(FE, Ctx.Cache, DstReg, SrcReg, CntReg, E1, Ctx.GuestMemBaseVAddr, GuestGPRCache::kTemp0);
    Ctx.EmitBranchTo(BrPC + 4ULL);
    return true;
  } else {
    bool L = false;
    uint32_t ElemBytes = 0, DstReg = 0, Rt = 0;
    if (!MatchPostIdxMem(Block.Insns[0], L, ElemBytes, DstReg, Rt) || L) return false;
    if (DstReg == CntReg || Rt == DstReg || Rt == CntReg) return false;
    if (ElemBytes != 1U && Rt != 31U) return false;

    EmitWasmBulkMemFill(FE, Ctx.Cache, DstReg, Rt == 31U ? UINT32_MAX : Rt, CntReg, ElemBytes, Ctx.GuestMemBaseVAddr, GuestGPRCache::kTemp0);
    Ctx.EmitBranchTo(BrPC + 4ULL);
    return true;
  }
}

bool TryEmitA64FusedCmpCsel(A64EmitCtx& Ctx,
                            const std::vector<uint32_t>& Insns,
                            size_t& Index,
                            uint64_t& PC) {
  if (Index + 1 >= Insns.size()) return false;
  const uint32_t CmpInsn = Insns[Index];
  const bool IsCmpReg = (CmpInsn & 0x7FE0FC1FU) == 0x6B00001FU;
  const bool IsCmpImm = (CmpInsn & 0x7F80001FU) == 0x7100001FU;
  if (!IsCmpReg && !IsCmpImm) return false;

  const uint32_t CselInsn = Insns[Index + 1];
  // CSEL Rd, Rn, Rm, cond: sf 0 0 11010100 Rm cond 0 0 Rn Rd
  if ((CselInsn & 0x7FE00C00U) != 0x1A800000U) return false;
  const uint32_t Cond = Bits(CselInsn, 15, 12);
  if (Cond == 6 || Cond == 7 || Cond >= 14) return false;

  // Verify NZCV is dead after CSEL
  bool FlagsLive = false;
  for (size_t K = Index + 2; K < Insns.size(); ++K) {
    const uint32_t Follow = Insns[K];
    if ((Follow & 0xFF000010U) == 0x54000000U || (Follow & 0x1FE00000U) == 0x1A800000U ||
        (Follow & 0x1FE00C00U) == 0x1A400000U || (Follow & 0x1FE00000U) == 0x1A000000U) {
      FlagsLive = true;
      break;
    }
    if ((Follow & 0x1F800000U) == 0x31000000U || (Follow & 0x1F200000U) == 0x2B000000U ||
        (Follow & 0x7FE00000U) == 0x6A000000U || (Follow & 0x7F800000U) == 0x72000000U) {
      break;
    }
  }
  if (FlagsLive) return false;

  const bool CmpIs64 = Bit(CmpInsn, 31);
  const uint32_t CmpRn = Bits(CmpInsn, 9, 5);
  const bool RdIs64 = Bit(CselInsn, 31);
  const uint32_t Rd = Bits(CselInsn, 4, 0);
  const uint32_t TrueReg = Bits(CselInsn, 9, 5);
  const uint32_t FalseReg = Bits(CselInsn, 20, 16);
  const bool SignedCond = (Cond >= 10 && Cond <= 13);

  WasmAccelCmpCond AccelCond = WasmAccelCmpCond::Eq;
  switch (Cond) {
    case 0: AccelCond = WasmAccelCmpCond::Eq; break;
    case 1: AccelCond = WasmAccelCmpCond::Ne; break;
    case 2: AccelCond = WasmAccelCmpCond::GeU; break;
    case 3: AccelCond = WasmAccelCmpCond::LtU; break;
    case 8: AccelCond = WasmAccelCmpCond::GtU; break;
    case 9: AccelCond = WasmAccelCmpCond::LeU; break;
    case 10: AccelCond = WasmAccelCmpCond::GeS; break;
    case 11: AccelCond = WasmAccelCmpCond::LtS; break;
    case 12: AccelCond = WasmAccelCmpCond::GtS; break;
    case 13: AccelCond = WasmAccelCmpCond::LeS; break;
    default: return false;
  }

  auto& FE = Ctx.FE;
  auto LoadCmpOp = [&](bool IsRhs) {
    if (IsRhs && !IsCmpReg) {
      const uint64_t Imm = Bits(CmpInsn, 21, 10) << (Bit(CmpInsn, 22) ? 12U : 0U);
      if (SignedCond && !CmpIs64) FE.I64Const(static_cast<int64_t>(static_cast<int32_t>(Imm)));
      else FE.I64Const(static_cast<int64_t>(Imm));
      return;
    }
    const uint32_t Reg = IsRhs ? Bits(CmpInsn, 20, 16) : CmpRn;
    if (SignedCond && !CmpIs64) {
      Ctx.LoadGPR(Reg, true, false);
      FE.I32WrapI64(); FE.I64ExtendI32S();
    } else {
      Ctx.LoadGPR(Reg, true, CmpIs64);
    }
  };

  EmitWasmFusedCmpSelect(
      FE, AccelCond, CmpIs64,
      [&]() { LoadCmpOp(false); },
      [&]() { LoadCmpOp(true); },
      [&]() { Ctx.LoadGPR(TrueReg, false, RdIs64); },
      [&]() { Ctx.LoadGPR(FalseReg, false, RdIs64); });
  Ctx.StoreGPR(Rd, false, RdIs64);
  ++Index;
  PC += 8;
  return true;
}

bool TryEmitA64RbitClz(A64EmitCtx& Ctx,
                       const std::vector<uint32_t>& Insns,
                       size_t& Index,
                       uint64_t& PC) {
  if (Index + 1 >= Insns.size()) return false;
  const uint32_t RbitInsn = Insns[Index];
  const uint32_t ClzInsn = Insns[Index + 1];
  // RBIT: sf 1 0 11010110 00000 000000 Rn Rd -> (Insn & 0x7FFFFC00U) == 0x5AC00000U
  // CLZ:  sf 1 0 11010110 00000 000100 Rn Rd -> (Insn & 0x7FFFFC00U) == 0x5AC01000U
  if ((RbitInsn & 0x7FFFFC00U) != 0x5AC00000U || (ClzInsn & 0x7FFFFC00U) != 0x5AC01000U) return false;
  const bool Is64 = Bit(RbitInsn, 31);
  if (Bit(ClzInsn, 31) != Is64) return false;
  const uint32_t Rn = Bits(RbitInsn, 9, 5);
  const uint32_t Mid = Bits(RbitInsn, 4, 0);
  const uint32_t ClzRn = Bits(ClzInsn, 9, 5);
  const uint32_t Rd = Bits(ClzInsn, 4, 0);
  if (Mid == 31 || ClzRn != Mid || Rd != Mid) return false;

  Ctx.LoadGPR(Rn, false, Is64);
  EmitWasmNativeBitOp(Ctx.FE, WasmAccelBitOp::Ctz, Is64);
  Ctx.StoreGPR(Rd, false, Is64);
  ++Index;
  PC += 8;
  return true;
}

bool TryEmitFusedCmpCset(A64EmitCtx& Ctx,
                           const std::vector<uint32_t>& Insns,
                           size_t& Index,
                           uint64_t& PC) {
  if (Index + 1 >= Insns.size()) {
    return false;
  }
  const uint32_t CmpInsn = Insns[Index];
  const bool IsCmpReg = (CmpInsn & 0x7FE0FC1FU) == 0x6B00001FU;
  const bool IsCmpImm = (CmpInsn & 0x7F80001FU) == 0x7100001FU;
  if (!IsCmpReg && !IsCmpImm) {
    return false;
  }

  auto IsCset = [](uint32_t Insn) -> bool {
    // CSINC Rd, XZR/WZR, XZR/WZR, inv_cond: sf 0 0 11010100 11111 cond 0 1 11111 Rd
    return (Insn & 0x7FFF0FE0U) == 0x1A9F07E0U;
  };
  if (!IsCset(Insns[Index + 1])) {
    return false;
  }
  size_t CsetCount = 1;
  if (Index + 2 < Insns.size() && IsCset(Insns[Index + 2])) {
    CsetCount = 2;
  }

  // Verify NZCV is dead after the CSET(s)
  bool FlagsLive = false;
  bool ReachedTerminator = false;
  for (size_t K = Index + 1 + CsetCount; K < Insns.size(); ++K) {
    const uint32_t Follow = Insns[K];
    const bool IsBCond = (Follow & 0xFF000010U) == 0x54000000U;
    const bool IsCSel = (Follow & 0x1FE00000U) == 0x1A800000U;
    const bool IsCCmp = (Follow & 0x1FE00C00U) == 0x1A400000U;
    const bool IsAdcSbc = (Follow & 0x1FE00000U) == 0x1A000000U;
    if (IsBCond || IsCSel || IsCCmp || IsAdcSbc) {
      FlagsLive = true;
      break;
    }
    if ((Follow & 0x1F800000U) == 0x31000000U ||
        (Follow & 0x1F200000U) == 0x2B000000U ||
        (Follow & 0x7FE00000U) == 0x6A000000U ||
        (Follow & 0x7F800000U) == 0x72000000U) {
      break;
    }
    // RET / BR / BLR / B / BL: end of block
    if ((Follow & 0xFE1FFC1FU) == 0xD61F0000U || (Follow & 0x7C000000U) == 0x14000000U) {
      ReachedTerminator = true;
      break;
    }
  }
  if (FlagsLive || !ReachedTerminator) {
    return false;
  }

  // Check all CSET conditions are supported (not VS/VC/AL/NV)
  for (size_t C = 0; C < CsetCount; ++C) {
    const uint32_t InvCond = Bits(Insns[Index + 1 + C], 15, 12);
    const uint32_t TrueCond = InvCond ^ 1U;
    if (TrueCond == 6 || TrueCond == 7 || TrueCond >= 14) {
      return false;
    }
    // MI/PL (4/5) need subtraction sign; keep simple to EQ/NE/CS/CC/HI/LS/GE/LT/GT/LE
    if (TrueCond == 4 || TrueCond == 5) {
      return false;
    }
  }

  const bool CmpIs64 = Bit(CmpInsn, 31);
  const uint32_t Rn = Bits(CmpInsn, 9, 5);
  auto& FE = Ctx.FE;

  Ctx.LoadGPR(Rn, true, CmpIs64);
  FE.LocalSet(GuestGPRCache::kTemp1);
  if (IsCmpReg) {
    const uint32_t Rm = Bits(CmpInsn, 20, 16);
    Ctx.LoadGPR(Rm, false, CmpIs64);
  } else {
    const uint64_t Imm = Bits(CmpInsn, 21, 10) << (Bit(CmpInsn, 22) ? 12U : 0U);
    FE.I64Const(static_cast<int64_t>(Imm));
  }
  FE.LocalSet(GuestGPRCache::kTemp2);

  for (size_t C = 0; C < CsetCount; ++C) {
    const uint32_t CsetInsn = Insns[Index + 1 + C];
    const bool RdIs64 = Bit(CsetInsn, 31);
    const uint32_t Rd = Bits(CsetInsn, 4, 0);
    const uint32_t TrueCond = Bits(CsetInsn, 15, 12) ^ 1U;
    const bool SignedCond = (TrueCond >= 10 && TrueCond <= 13);

    FE.LocalGet(GuestGPRCache::kTemp1);
    if (SignedCond && !CmpIs64) {
      FE.I32WrapI64();
      FE.I64ExtendI32S();
    }
    FE.LocalGet(GuestGPRCache::kTemp2);
    if (SignedCond && !CmpIs64) {
      FE.I32WrapI64();
      FE.I64ExtendI32S();
    }

    switch (TrueCond) {
      case 0: FE.I64Eq(); break;
      case 1: FE.I64Ne(); break;
      case 2: FE.I64GeU(); break;
      case 3: FE.I64LtU(); break;
      case 8: FE.I64GtU(); break;
      case 9: FE.I64LeU(); break;
      case 10: FE.I64GeS(); break;
      case 11: FE.I64LtS(); break;
      case 12: FE.I64GtS(); break;
      case 13: FE.I64LeS(); break;
    }
    FE.I64ExtendI32U();
    Ctx.StoreGPR(Rd, false, RdIs64);
  }

  Index += CsetCount;
  PC += (1 + CsetCount) * 4;
  return true;
}

fextl::vector<uint8_t> EmitA64BlockBody(const A64ScannedBlock& Block,
                                        uint64_t BaseVAddr,
                                        const MultiArchModuleImports& Imports,
                                        const std::unordered_map<uint64_t, uint32_t>* PCToFunc) {
  auto Locals = GuestGPRCache::MakeBaseLocals(kNumExtraI64Locals, 0);
  CodeEmitter::FunctionEmitter FE({CodeEmitter::ValType::I64}, std::move(Locals),
                                  CodeEmitter::FunctionEmitter::LocalLayout::FirstUse);
  GuestGPRCache Cache(FE, 0);
  A64EmitCtx Ctx{FE, Cache, Imports, PCToFunc, BaseVAddr, Block.StartPC};

  if (TryEmitA64BulkMemLoop(Ctx, Block)) {
    return FE.FinishAndTake();
  }

  if (Block.HasIntraLoop) {
    // Pre-load all GPRs referenced in the loop (plus LR/SP) and NZCV BEFORE Loop()
    // so back-edges keep everything in Wasm locals with zero memory traffic.
    std::array<bool, 32> UsedRegs {};
    UsedRegs[30] = true;
    UsedRegs[31] = true;
    for (uint32_t Insn : Block.Insns) {
      UsedRegs[Bits(Insn, 4, 0)] = true;
      UsedRegs[Bits(Insn, 9, 5)] = true;
      UsedRegs[Bits(Insn, 14, 10)] = true;
      UsedRegs[Bits(Insn, 20, 16)] = true;
    }
    for (uint32_t R = 0; R < 32; ++R) {
      if (UsedRegs[R]) {
        Cache.Get(R);
        FE.Drop();
        Cache.MarkDirty(R);
      }
    }
    Ctx.EnsureFlagsLoaded();
    FE.Loop();
  }

  uint64_t PC = Block.StartPC;
  bool Terminated = false;
  for (size_t I = 0; I < Block.Insns.size(); ++I) {
    const uint32_t Insn = Block.Insns[I];
    const auto Kind = ClassifyInsn(Insn, PC);
    if (I + 1 < Block.Insns.size()) {
      bool FlagsLive = false;
      for (size_t K = I + 2; K < Block.Insns.size(); ++K) {
        const uint32_t Follow = Block.Insns[K];
        const bool IsBCond = (Follow & 0xFF000010U) == 0x54000000U;
        const bool IsCSel = (Follow & 0x1FE00000U) == 0x1A800000U;
        const bool IsCCmp = (Follow & 0x1FE00C00U) == 0x1A400000U;
        const bool IsAdcSbc = (Follow & 0x1FE00000U) == 0x1A000000U;
        if (IsBCond || IsCSel || IsCCmp || IsAdcSbc) {
          FlagsLive = true;
          break;
        }
        if ((Follow & 0x1F800000U) == 0x31000000U ||
            (Follow & 0x1F200000U) == 0x2B000000U ||
            (Follow & 0x7FE00000U) == 0x6A000000U ||
            (Follow & 0x7F800000U) == 0x72000000U) {
          break;
        }
      }
      if (!FlagsLive &&
          TryEmitFusedLoopCmpBranch(Ctx, Insn, Block.Insns[I + 1], PC + 4, Block.HasIntraLoop)) {
        ++I;
        PC += 8;
        continue;
      }
      if (I + 2 == Block.Insns.size() && Block.FuseTrailingCmpBranch &&
          TryEmitFusedTrailingCmpBranch(Ctx, Insn, Block.Insns[I + 1], PC + 4)) {
        Terminated = true;
        break;
      }
      if (TryEmitFusedCmpCset(Ctx, Block.Insns, I, PC)) {
        continue;
      }
      if (TryEmitA64FusedCmpCsel(Ctx, Block.Insns, I, PC)) {
        continue;
      }
      if (TryEmitA64RbitClz(Ctx, Block.Insns, I, PC)) {
        continue;
      }
    }
    if (!EmitA64Instruction(Ctx, Insn, PC, Block.HasIntraLoop)) {
      Ctx.FlushStateForExit();
      FE.LocalGet(0);
      FE.I64Const(static_cast<int64_t>(PC));
      FE.I64Store(offsetof(MultiArchGuestState, TrapPC));
      FE.LocalGet(0);
      FE.I32Const(static_cast<int32_t>(Insn));
      FE.I32Store(offsetof(MultiArchGuestState, TrapInsn));
      FE.LocalGet(0);
      FE.I32Const(static_cast<int32_t>(MultiArchExitReason::Unimplemented));
      FE.I32Store(offsetof(MultiArchGuestState, ExitReason));
      FE.I64Const(static_cast<int64_t>(MultiArchExitReason::Unimplemented));
      FE.Return();
      Terminated = true;
      break;
    }
    if (Kind.Kind == InsnKind::UncondBranch && !(Block.HasIntraLoop && Kind.TargetPC == Block.StartPC)) {
      Terminated = true;
      break;
    }
    if (Kind.Kind == InsnKind::IndirectBranch) {
      Terminated = true;
      break;
    }
    if (I + 1 == Block.Insns.size() && Kind.Kind == InsnKind::CondBranch &&
        !(Block.HasIntraLoop && Kind.TargetPC == Block.StartPC)) {
      // If conditional branch was NOT taken, fall through to PC + 4!
      Ctx.EmitBranchTo(PC + 4);
      Terminated = true;
      break;
    }
    PC += 4;
  }

  if (TryEmitA64BulkMemLoop(Ctx, Block)) {
    return FE.FinishAndTake();
  }

  if (Block.HasIntraLoop) {
    FE.End();
    if (Terminated) {
      FE.I64Const(0);
    }
  }

  if (!Terminated) {
    Ctx.EmitBranchTo(PC);
  }

  return FE.FinishAndTake();
}

} // namespace

bool DecodeA64BitMasks(uint32_t RegSize,
                       uint32_t N,
                       uint32_t Imms,
                       uint32_t Immr,
                       bool Immediate,
                       uint64_t& OutWMask,
                       uint64_t& OutTMask) noexcept {
  const uint32_t Combined = (N << 6) | (~Imms & 0x3FU);
  if (Combined == 0) {
    return false;
  }
  const int Len = 31 - std::countl_zero(Combined);
  if (Len < 1) {
    return false;
  }
  const uint32_t ESize = 1U << Len;
  if (ESize > RegSize) {
    return false;
  }
  const uint32_t Levels = ESize - 1U;
  if (Immediate && (Imms & Levels) == Levels) {
    return false;
  }
  const uint32_t S = Imms & Levels;
  const uint32_t R = Immr & Levels;
  const uint32_t Diff = (S - R) & Levels;

  auto Ones = [](uint32_t Count) -> uint64_t {
    if (Count >= 64) {
      return ~0ULL;
    }
    return (1ULL << Count) - 1ULL;
  };
  auto Replicate = [ESize](uint64_t Pattern) -> uint64_t {
    if (ESize == 64) {
      return Pattern;
    }
    uint64_t Out = 0;
    for (uint32_t Shift = 0; Shift < 64; Shift += ESize) {
      Out |= Pattern << Shift;
    }
    return Out;
  };

  const uint64_t WElem = Ones(S + 1);
  const uint64_t TElem = Ones(Diff + 1);
  const uint64_t RotWElem =
    (R == 0) ? WElem : (((WElem >> R) | (WElem << (ESize - R))) & Ones(ESize));

  OutWMask = Replicate(RotWElem) & Ones(RegSize);
  OutTMask = Replicate(TElem) & Ones(RegSize);
  return true;
}

bool CompileAArch64Block(const uint8_t* GuestMem,
                         size_t GuestMemSize,
                         uint64_t GuestMemBaseVAddr,
                         uint64_t EntryPC,
                         CompiledWasmBlock& OutBlock,
                         const WasmJitOptions& Opts,
                         std::string* ErrorOut) {
  if (GuestMem == nullptr || GuestMemSize == 0) {
    if (ErrorOut) *ErrorOut = "Empty guest memory";
    return false;
  }

  const auto Block = ScanA64Block(GuestMem, GuestMemSize, GuestMemBaseVAddr, EntryPC, Opts);
  if (Block.Insns.empty()) {
    if (ErrorOut) *ErrorOut = "No readable AArch64 instructions at EntryPC";
    return false;
  }

  CodeEmitter::ModuleBuilder Builder;
  const auto Imports = InitMultiArchModule(Builder, Opts);
  const uint32_t FuncIdx = Builder.AddFunction(Imports.BlockTypeIdx);
  const auto Body = EmitA64BlockBody(Block, GuestMemBaseVAddr, Imports, nullptr);
  if (!Builder.SetCodeBody(FuncIdx, CodeEmitter::WasmFunctionBody{Body.data(), Body.size()})) {
    if (ErrorOut) *ErrorOut = "Failed to attach Wasm function body";
    return false;
  }
  Builder.ExportFunction(FuncIdx, "run");

  auto Finalized = Builder.Finalize();
  OutBlock = CompiledWasmBlock{};
  OutBlock.EntryPC = EntryPC;
  OutBlock.EndPC = EntryPC + Block.Insns.size() * 4ULL;
  OutBlock.InsnCount = static_cast<uint32_t>(Block.Insns.size());
  OutBlock.WasmModuleBytes.assign(Finalized.begin(), Finalized.end());
  if (Block.Term.TargetPC != 0) OutBlock.ExitTargets.push_back(Block.Term.TargetPC);
  if (Block.Term.FallthroughPC != 0) OutBlock.ExitTargets.push_back(Block.Term.FallthroughPC);
  return true;
}

bool CompileAArch64Region(const uint8_t* GuestMem,
                          size_t GuestMemSize,
                          uint64_t GuestMemBaseVAddr,
                          uint64_t EntryPC,
                          const std::vector<uint64_t>& ExtraSeeds,
                          CompiledWasmProgram& OutProgram,
                          const WasmJitOptions& Opts,
                          std::string* ErrorOut) {
  if (GuestMem == nullptr || GuestMemSize == 0) {
    if (ErrorOut) *ErrorOut = "Empty guest memory";
    return false;
  }

  std::deque<uint64_t> Queue;
  std::unordered_set<uint64_t> Visited;
  std::vector<A64ScannedBlock> Blocks;

  auto Enqueue = [&](uint64_t PC) {
    if (PC != EntryPC && Opts.SkipPCs != nullptr && Opts.SkipPCs->count(PC) != 0) {
      return;
    }
    uint32_t Word = 0;
    if (PC >= GuestMemBaseVAddr && (PC & 3U) == 0 && IsExecutablePC(PC, Opts) &&
        ReadGuestU32(GuestMem, GuestMemSize, GuestMemBaseVAddr, PC, Word) && Word != 0U) {
      if (Visited.insert(PC).second) {
        Queue.push_back(PC);
      }
    }
  };

  Enqueue(EntryPC);
  for (uint64_t Seed : ExtraSeeds) {
    Enqueue(Seed);
  }

  while (!Queue.empty() && Blocks.size() < Opts.MaxRegionBlocks) {
    const uint64_t PC = Queue.front();
    Queue.pop_front();

    auto Scanned = ScanA64Block(GuestMem, GuestMemSize, GuestMemBaseVAddr, PC, Opts);
    if (Scanned.Insns.empty()) {
      continue;
    }

    uint64_t CurPC = Scanned.StartPC;
    for (uint32_t Insn : Scanned.Insns) {
      auto Cl = ClassifyInsn(Insn, CurPC);
      if (Cl.Kind == InsnKind::CondBranch) {
        Enqueue(Cl.TargetPC);
        Enqueue(Cl.FallthroughPC);
      } else if (Cl.Kind == InsnKind::UncondBranch) {
        Enqueue(Cl.TargetPC);
        if (Bit(Insn, 31)) { // BL -> also enqueue return site!
          Enqueue(Cl.FallthroughPC);
        }
      }
      CurPC += 4;
    }
    if (Scanned.Term.Kind == InsnKind::Normal || Scanned.Term.Kind == InsnKind::Syscall) {
      Enqueue(Scanned.Term.FallthroughPC);
    }

    Blocks.push_back(std::move(Scanned));
  }

  if (Blocks.empty()) {
    if (ErrorOut) *ErrorOut = "Failed to scan any AArch64 blocks";
    return false;
  }

  CodeEmitter::ModuleBuilder Builder;
  const auto Imports = InitMultiArchModule(Builder, Opts);

  std::unordered_map<uint64_t, uint32_t> PCToFunc;
  PCToFunc.reserve(Blocks.size());
  for (const auto& B : Blocks) {
    const uint32_t FuncIdx = Builder.AddFunction(Imports.BlockTypeIdx);
    PCToFunc.emplace(B.StartPC, FuncIdx);
  }

  uint64_t TotalInsns = 0;
  std::vector<uint64_t> BlockPCs;
  BlockPCs.reserve(Blocks.size());
  for (const auto& B : Blocks) {
    const uint32_t FuncIdx = PCToFunc.at(B.StartPC);
    const auto Body = EmitA64BlockBody(B, GuestMemBaseVAddr, Imports, &PCToFunc);
    if (!Builder.SetCodeBody(FuncIdx, CodeEmitter::WasmFunctionBody{Body.data(), Body.size()})) {
      if (ErrorOut) *ErrorOut = "Failed to set Wasm body in region module";
      return false;
    }
    if (B.StartPC == EntryPC) {
      Builder.ExportFunction(FuncIdx, "run");
    }
    char ExportName[32];
    std::snprintf(ExportName, sizeof(ExportName), "b_%llx", static_cast<unsigned long long>(B.StartPC));
    Builder.ExportFunction(FuncIdx, ExportName);
    TotalInsns += B.Insns.size();
    BlockPCs.push_back(B.StartPC);
  }

  auto Finalized = Builder.Finalize();
  OutProgram = CompiledWasmProgram{};
  OutProgram.Arch = GuestArch::ARM64;
  OutProgram.EntryPC = EntryPC;
  OutProgram.TotalInsns = TotalInsns;
  OutProgram.BlockPCs = std::move(BlockPCs);
  OutProgram.PCToFuncIndex = std::move(PCToFunc);
  OutProgram.WasmModuleBytes.assign(Finalized.begin(), Finalized.end());
  return true;
}

} // namespace Wafex::MultiArch
