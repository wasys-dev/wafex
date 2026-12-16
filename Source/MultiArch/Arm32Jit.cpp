// SPDX-License-Identifier: MIT
#include "Arm32Jit.h"

#include <array>
#include <cstdio>
#include <cstring>
#include <deque>
#include <unordered_set>

namespace Wafex::MultiArch {
namespace {

constexpr uint32_t kLocalNZCV = GuestGPRCache::kFirstArchLocal;
constexpr uint32_t kLocalOp1 = GuestGPRCache::kFirstArchLocal + 1;
constexpr uint32_t kLocalOp2 = GuestGPRCache::kFirstArchLocal + 2;
constexpr uint32_t kLocalRes = GuestGPRCache::kFirstArchLocal + 3;
constexpr uint32_t kLocalAddr = GuestGPRCache::kFirstArchLocal + 4;
constexpr uint32_t kNumExtraI64 = 5;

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

inline uint32_t Ror32(uint32_t V, uint32_t Shift) noexcept {
  Shift &= 31U;
  return Shift == 0 ? V : ((V >> Shift) | (V << (32 - Shift)));
}

bool ReadGuestU16(const uint8_t* Mem, size_t MemSize, uint64_t BaseVAddr, uint64_t PC, uint16_t& Out) noexcept {
  const uint64_t CleanPC = PC & ~1ULL;
  if (CleanPC < BaseVAddr) return false;
  const uint64_t Off = CleanPC - BaseVAddr;
  if (Off + 2 > MemSize) return false;
  std::memcpy(&Out, Mem + Off, 2);
  return true;
}

bool ReadGuestU32(const uint8_t* Mem, size_t MemSize, uint64_t BaseVAddr, uint64_t PC, uint32_t& Out) noexcept {
  const uint64_t CleanPC = PC & ~1ULL;
  if (CleanPC < BaseVAddr) return false;
  const uint64_t Off = CleanPC - BaseVAddr;
  if (Off + 4 > MemSize) return false;
  std::memcpy(&Out, Mem + Off, 4);
  return true;
}

struct A32EmitCtx {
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

  void LoadR(uint32_t Reg, uint64_t InsnPC, bool IsThumb) {
    if (Reg == 15) {
      FE.I64Const(static_cast<int64_t>((InsnPC & ~1ULL) + (IsThumb ? 4ULL : 8ULL)));
      return;
    }
    Cache.Get(Reg);
    FE.I64Const(0xFFFFFFFFULL);
    FE.I64And();
  }

  void StoreR(uint32_t Reg) {
    FE.I64Const(0xFFFFFFFFULL);
    FE.I64And();
    if (Reg == 15) {
      FE.LocalSet(GuestGPRCache::kTemp0);
      FlushFlags();
      EmitIndirectBranchExit(FE, Cache, GuestGPRCache::kTemp0, GuestGPRCache::kTempI32, Imports);
      return;
    }
    Cache.Set(Reg);
  }

  void EmitCondition(uint32_t Cond) {
    if (Cond >= 14) {
      FE.I32Const(1);
      return;
    }
    EnsureFlagsLoaded();
    auto LoadBit = [&](uint32_t Shift) {
      FE.LocalGet(kLocalNZCV);
      FE.I64Const(Shift);
      FE.I64ShrU();
      FE.I64Const(1);
      FE.I64And();
      FE.I32WrapI64();
    };
    switch (Cond) {
      case 0: LoadBit(30); break;
      case 1: LoadBit(30); FE.I32Eqz(); break;
      case 2: LoadBit(29); break;
      case 3: LoadBit(29); FE.I32Eqz(); break;
      case 4: LoadBit(31); break;
      case 5: LoadBit(31); FE.I32Eqz(); break;
      case 6: LoadBit(28); break;
      case 7: LoadBit(28); FE.I32Eqz(); break;
      case 8: LoadBit(29); LoadBit(30); FE.I32Eqz(); FE.I32And(); break;
      case 9: LoadBit(29); FE.I32Eqz(); LoadBit(30); FE.I32Or(); break;
      case 10: LoadBit(31); LoadBit(28); FE.I32Eq(); break;
      case 11: LoadBit(31); LoadBit(28); FE.I32Ne(); break;
      case 12: LoadBit(30); FE.I32Eqz(); LoadBit(31); LoadBit(28); FE.I32Eq(); FE.I32And(); break;
      case 13: LoadBit(30); LoadBit(31); LoadBit(28); FE.I32Ne(); FE.I32Or(); break;
      default: FE.I32Const(1); break;
    }
  }

  void EmitAddSubFlags32(bool IsSub) {
    FlagsLoaded = true;
    FlagsDirty = true;
    // N
    FE.LocalGet(kLocalRes); FE.I64Const(31); FE.I64ShrU(); FE.I64Const(1); FE.I64And(); FE.I64Const(31); FE.I64Shl();
    // Z
    FE.LocalGet(kLocalRes); FE.I64Eqz(); FE.I64ExtendI32U(); FE.I64Const(30); FE.I64Shl(); FE.I64Or();
    // C
    if (IsSub) { FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64GeU(); }
    else { FE.LocalGet(kLocalRes); FE.LocalGet(kLocalOp1); FE.I64LtU(); }
    FE.I64ExtendI32U(); FE.I64Const(29); FE.I64Shl(); FE.I64Or();
    // V
    FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64Xor();
    if (!IsSub) { FE.I64Const(-1LL); FE.I64Xor(); }
    FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalRes); FE.I64Xor(); FE.I64And();
    FE.I64Const(31); FE.I64ShrU(); FE.I64Const(1); FE.I64And(); FE.I64Const(28); FE.I64Shl(); FE.I64Or();
    FE.LocalSet(kLocalNZCV);
  }

  void EmitLogicalFlags32() {
    FlagsLoaded = true;
    FlagsDirty = true;
    FE.LocalGet(kLocalRes); FE.I64Const(31); FE.I64ShrU(); FE.I64Const(1); FE.I64And(); FE.I64Const(31); FE.I64Shl();
    FE.LocalGet(kLocalRes); FE.I64Eqz(); FE.I64ExtendI32U(); FE.I64Const(30); FE.I64Shl(); FE.I64Or();
    FE.LocalSet(kLocalNZCV);
  }

  void EmitBranchTo(uint64_t TargetPC) {
    FlushFlags();
    EmitDirectBranchExit(FE, Cache, TargetPC, PCToFunc, Imports.ResolveBlockFunc);
  }
};

struct A32Term {
  enum class Kind : uint8_t { Normal, CondBranch, UncondBranch, IndirectBranch, Syscall };
  Kind Type {Kind::Normal};
  uint64_t TargetPC {0};
  uint64_t FallthroughPC {0};
};

A32Term ClassifyA32(uint32_t Insn, uint64_t PC) noexcept {
  A32Term Out {};
  Out.FallthroughPC = PC + 4;
  const uint32_t Cond = Bits(Insn, 31, 28);
  if ((Insn & 0x0E000000U) == 0x0A000000U && Cond < 15) { // B / BL
    const int64_t Off = SignExtend(Bits(Insn, 23, 0), 24) * 4 + 8;
    Out.TargetPC = static_cast<uint64_t>(static_cast<int64_t>(PC) + Off);
    Out.Type = (Cond == 14 && !Bit(Insn, 24)) ? A32Term::Kind::UncondBranch : A32Term::Kind::CondBranch;
    if (Cond == 14 && Bit(Insn, 24)) Out.Type = A32Term::Kind::UncondBranch;
    return Out;
  }
  if ((Insn & 0x0FFFFFF0U) == 0x012FFF10U || (Insn & 0x0FFFFFF0U) == 0x012FFF30U) { // BX / BLX
    Out.Type = A32Term::Kind::IndirectBranch;
    return Out;
  }
  if ((Insn & 0x0F000000U) == 0x0F000000U && Cond < 15) { // SVC
    Out.Type = A32Term::Kind::Syscall;
    return Out;
  }
  if ((Insn & 0x0E108000U) == 0x08108000U && Cond < 15) { // LDM/POP with PC
    Out.Type = A32Term::Kind::IndirectBranch;
    return Out;
  }
  return Out;
}

bool EmitA32Instruction(A32EmitCtx& Ctx, uint32_t Insn, uint64_t PC, bool InLoopWrapper) {
  auto& FE = Ctx.FE;
  const uint32_t Cond = Bits(Insn, 31, 28);

  // Unconditional barrier / NOP (Cond == 15)
  if (Cond == 15) {
    if ((Insn & 0xFFFFFFF0U) == 0xF57FF040U || (Insn & 0xFFFFFFF0U) == 0xF57FF050U ||
        (Insn & 0xFFFFFFF0U) == 0xF57FF060U) {
      FE.AtomicFence();
      return true;
    }
    return false;
  }

  // Fast path for unconditional branches before Cond wrapper
  if ((Insn & 0x0E000000U) == 0x0A000000U) { // B / BL
    const bool Link = Bit(Insn, 24);
    const int64_t Off = SignExtend(Bits(Insn, 23, 0), 24) * 4 + 8;
    const uint64_t Target = static_cast<uint64_t>(static_cast<int64_t>(PC) + Off);
    if (Cond < 14) {
      Ctx.EmitCondition(Cond);
      if (!Link && InLoopWrapper && Target == Ctx.BlockStartPC) {
        FE.BrIf(0);
        return true;
      }
      FE.If();
    } else if (!Link && InLoopWrapper && Target == Ctx.BlockStartPC) {
      FE.Br(0);
      return true;
    }
    if (Link) {
      FE.I64Const(static_cast<int64_t>(PC + 4));
      Ctx.StoreR(14);
    }
    Ctx.EmitBranchTo(Target);
    if (Cond < 14) FE.End();
    return true;
  }

  const bool HasCond = (Cond < 14);
  if (HasCond) {
    Ctx.EmitCondition(Cond);
    FE.If();
  }

  bool Ok = false;

  // BX / BLX Rm
  if ((Insn & 0x0FFFFFD0U) == 0x012FFF10U) {
    const bool Link = Bit(Insn, 5);
    const uint32_t Rm = Bits(Insn, 3, 0);
    Ctx.LoadR(Rm, PC, false);
    FE.I64Const(~1ULL);
    FE.I64And();
    FE.LocalSet(GuestGPRCache::kTemp0);
    if (Link) {
      FE.I64Const(static_cast<int64_t>(PC + 4));
      Ctx.StoreR(14);
    }
    Ctx.FlushFlags();
    EmitIndirectBranchExit(FE, Ctx.Cache, GuestGPRCache::kTemp0, GuestGPRCache::kTempI32, Ctx.Imports);
    Ok = true;
  }
  // SVC #imm24
  else if ((Insn & 0x0F000000U) == 0x0F000000U) {
    Ctx.LoadR(7, PC, false);
    FE.LocalSet(GuestGPRCache::kTemp0);
    FE.LocalGet(Ctx.StateLocal()); FE.LocalGet(GuestGPRCache::kTemp0); FE.I64Store(offsetof(MultiArchGuestState, SyscallNr));
    for (uint32_t I = 0; I < 6; ++I) {
      Ctx.LoadR(I, PC, false);
      FE.LocalSet(GuestGPRCache::kTemp0);
      FE.LocalGet(Ctx.StateLocal()); FE.LocalGet(GuestGPRCache::kTemp0);
      FE.I64Store(offsetof(MultiArchGuestState, SyscallArgs) + static_cast<uint64_t>(I) * 8);
    }
    Ctx.FlushFlags();
    EmitSyscallInvocation(FE, Ctx.Cache, PC + 4, Ctx.Imports);
    FE.LocalGet(Ctx.StateLocal());
    FE.I64Load(offsetof(MultiArchGuestState, SyscallRet));
    Ctx.StoreR(0);
    Ok = true;
  }
  // MRC p15, 0, Rt, c13, c0, 3 (TPIDRURO)
  else if ((Insn & 0x0FFF0FFFU) == 0x0E1D0F70U) {
    const uint32_t Rt = Bits(Insn, 15, 12);
    FE.LocalGet(Ctx.StateLocal());
    FE.I64Load(offsetof(MultiArchGuestState, TPIDR));
    Ctx.StoreR(Rt);
    Ok = true;
  }
  // MOVW / MOVT
  else if ((Insn & 0x0FB00000U) == 0x03000000U) {
    const bool IsTop = Bit(Insn, 22);
    const uint32_t Imm16 = (Bits(Insn, 19, 16) << 12) | Bits(Insn, 11, 0);
    const uint32_t Rd = Bits(Insn, 15, 12);
    if (!IsTop) {
      FE.I64Const(Imm16);
      Ctx.StoreR(Rd);
    } else {
      Ctx.LoadR(Rd, PC, false);
      FE.I64Const(0xFFFFULL);
      FE.I64And();
      FE.I64Const(static_cast<int64_t>(static_cast<uint64_t>(Imm16) << 16));
      FE.I64Or();
      Ctx.StoreR(Rd);
    }
    Ok = true;
  }
  // MUL / MLA / UMULL / SMULL / SDIV / UDIV
  else if ((Insn & 0x0FC000F0U) == 0x00000090U) { // MUL / MLA
    const bool Accum = Bit(Insn, 21);
    const uint32_t Rd = Bits(Insn, 19, 16);
    const uint32_t Ra = Bits(Insn, 15, 12);
    const uint32_t Rm = Bits(Insn, 11, 8);
    const uint32_t Rn = Bits(Insn, 3, 0);
    Ctx.LoadR(Rn, PC, false);
    Ctx.LoadR(Rm, PC, false);
    FE.I64Mul();
    if (Accum) {
      Ctx.LoadR(Ra, PC, false);
      FE.I64Add();
    }
    Ctx.StoreR(Rd);
    Ok = true;
  } else if ((Insn & 0x0FA000F0U) == 0x00800090U) { // UMULL / UMLAL / SMULL / SMLAL
    const bool Signed = Bit(Insn, 22);
    const bool Accum = Bit(Insn, 21);
    const uint32_t RdHi = Bits(Insn, 19, 16);
    const uint32_t RdLo = Bits(Insn, 15, 12);
    const uint32_t Rm = Bits(Insn, 11, 8);
    const uint32_t Rn = Bits(Insn, 3, 0);
    if (!Accum) {
      if (Signed) {
        Ctx.LoadR(Rn, PC, false); FE.I32WrapI64(); FE.I64ExtendI32S();
        Ctx.LoadR(Rm, PC, false); FE.I32WrapI64(); FE.I64ExtendI32S();
      } else {
        Ctx.LoadR(Rn, PC, false);
        Ctx.LoadR(Rm, PC, false);
      }
      FE.I64Mul();
      FE.LocalTee(kLocalRes);
      Ctx.StoreR(RdLo);
      FE.LocalGet(kLocalRes);
      FE.I64Const(32);
      FE.I64ShrU();
      Ctx.StoreR(RdHi);
      Ok = true;
    }
  } else if ((Insn & 0x0FB0F0F0U) == 0x0710F010U) { // SDIV / UDIV
    const bool Unsigned = Bit(Insn, 21);
    const uint32_t Rd = Bits(Insn, 19, 16);
    const uint32_t Rm = Bits(Insn, 11, 8);
    const uint32_t Rn = Bits(Insn, 3, 0);
    Ctx.LoadR(Rm, PC, false);
    FE.LocalTee(kLocalOp2);
    FE.I64Eqz();
    FE.If();
    FE.I64Const(0);
    Ctx.StoreR(Rd);
    FE.Else();
    if (Unsigned) {
      Ctx.LoadR(Rn, PC, false);
      FE.LocalGet(kLocalOp2);
      FE.I64DivU();
    } else {
      Ctx.LoadR(Rn, PC, false); FE.I32WrapI64(); FE.I64ExtendI32S();
      FE.LocalGet(kLocalOp2); FE.I32WrapI64(); FE.I64ExtendI32S();
      FE.I64DivS();
    }
    Ctx.StoreR(Rd);
    FE.End();
    Ok = true;
  }
  // Data Processing (imm or reg)
  else if (Bits(Insn, 27, 26) == 0 && !(Bit(Insn, 25) == 0 && Bit(Insn, 7) && Bit(Insn, 4))) {
    const bool IsImm = Bit(Insn, 25);
    const uint32_t Opcode = Bits(Insn, 24, 21);
    const bool S = Bit(Insn, 20);
    const uint32_t Rn = Bits(Insn, 19, 16);
    const uint32_t Rd = Bits(Insn, 15, 12);

    auto PushOp2 = [&]() {
      if (IsImm) {
        const uint32_t Rot = Bits(Insn, 11, 8) * 2;
        const uint32_t Imm8 = Bits(Insn, 7, 0);
        FE.I64Const(Ror32(Imm8, Rot));
      } else {
        const uint32_t Rm = Bits(Insn, 3, 0);
        const uint32_t ShiftType = Bits(Insn, 6, 5);
        const uint32_t Imm5 = Bits(Insn, 11, 7);
        Ctx.LoadR(Rm, PC, false);
        if (Imm5 != 0 || ShiftType != 0) {
          if (ShiftType == 0) { FE.I64Const(Imm5); FE.I64Shl(); FE.I64Const(0xFFFFFFFFULL); FE.I64And(); }
          else if (ShiftType == 1) { FE.I64Const(Imm5 == 0 ? 32 : Imm5); FE.I64ShrU(); }
          else if (ShiftType == 2) { FE.I32WrapI64(); FE.I32Const(static_cast<int32_t>(Imm5 == 0 ? 31 : Imm5)); FE.I32ShrS(); FE.I64ExtendI32U(); }
          else { FE.I32WrapI64(); FE.I32Const(static_cast<int32_t>(Imm5 == 0 ? 1 : Imm5)); FE.I32Rotr(); FE.I64ExtendI32U(); }
        }
      }
    };

    const bool IsTest = (Opcode >= 8 && Opcode <= 11);
    const bool IsUnary = (Opcode == 13 || Opcode == 15);
    if (!IsUnary) {
      Ctx.LoadR(Rn, PC, false);
      FE.LocalSet(kLocalOp1);
    }
    PushOp2();
    FE.LocalSet(kLocalOp2);

    bool IsSub = false;
    bool IsAddSub = false;
    switch (Opcode) {
      case 0: case 8: // AND / TST
        FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64And(); break;
      case 1: case 9: // EOR / TEQ
        FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64Xor(); break;
      case 2: case 10: // SUB / CMP
        FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64Sub(); IsSub = true; IsAddSub = true; break;
      case 3: // RSB
        FE.LocalGet(kLocalOp2); FE.LocalGet(kLocalOp1); FE.I64Sub(); IsSub = true; IsAddSub = true;
        // swap op1/op2 for flags
        FE.LocalSet(kLocalRes);
        FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.LocalSet(kLocalOp1); FE.LocalSet(kLocalOp2);
        FE.LocalGet(kLocalRes);
        break;
      case 4: case 11: // ADD / CMN
        FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64Add(); IsSub = false; IsAddSub = true; break;
      case 12: // ORR
        FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64Or(); break;
      case 13: // MOV
        FE.LocalGet(kLocalOp2); break;
      case 14: // BIC
        FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64Const(0xFFFFFFFFULL); FE.I64Xor(); FE.I64And(); break;
      case 15: // MVN
        FE.LocalGet(kLocalOp2); FE.I64Const(0xFFFFFFFFULL); FE.I64Xor(); break;
      default:
        FE.I64Const(0);
        break;
    }
    FE.I64Const(0xFFFFFFFFULL);
    FE.I64And();
    FE.LocalTee(kLocalRes);
    if (IsTest) FE.Drop(); else Ctx.StoreR(Rd);
    if (S) {
      if (IsAddSub) Ctx.EmitAddSubFlags32(IsSub);
      else Ctx.EmitLogicalFlags32();
    }
    Ok = true;
  }
  // Single Data Transfer (LDR / STR / LDRB / STRB)
  else if (Bits(Insn, 27, 26) == 1) {
    const bool IsReg = Bit(Insn, 25);
    const bool P = Bit(Insn, 24);
    const bool U = Bit(Insn, 23);
    const bool B = Bit(Insn, 22);
    const bool W = Bit(Insn, 21);
    const bool L = Bit(Insn, 20);
    const uint32_t Rn = Bits(Insn, 19, 16);
    const uint32_t Rt = Bits(Insn, 15, 12);

    Ctx.LoadR(Rn, PC, false);
    FE.LocalSet(kLocalOp1);
    if (!IsReg) {
      FE.I64Const(static_cast<int64_t>(Bits(Insn, 11, 0)));
    } else {
      const uint32_t Rm = Bits(Insn, 3, 0);
      const uint32_t ShiftType = Bits(Insn, 6, 5);
      const uint32_t Imm5 = Bits(Insn, 11, 7);
      Ctx.LoadR(Rm, PC, false);
      if (Imm5 != 0) {
        if (ShiftType == 0) { FE.I64Const(Imm5); FE.I64Shl(); }
        else if (ShiftType == 1) { FE.I64Const(Imm5); FE.I64ShrU(); }
        else if (ShiftType == 2) { FE.I32WrapI64(); FE.I32Const(static_cast<int32_t>(Imm5)); FE.I32ShrS(); FE.I64ExtendI32U(); }
      }
    }
    FE.LocalSet(kLocalOp2);
    FE.LocalGet(kLocalOp1);
    FE.LocalGet(kLocalOp2);
    if (U) FE.I64Add(); else FE.I64Sub();
    FE.I64Const(0xFFFFFFFFULL);
    FE.I64And();
    FE.LocalSet(GuestGPRCache::kTemp1); // new base

    if (P) FE.LocalGet(GuestGPRCache::kTemp1); else FE.LocalGet(kLocalOp1);
    if (Ctx.GuestMemBaseVAddr != 0) {
      FE.I64Const(static_cast<int64_t>(Ctx.GuestMemBaseVAddr));
      FE.I64Sub();
    }
    FE.LocalSet(kLocalAddr);

    if (L) {
      FE.LocalGet(kLocalAddr);
      if (B) FE.I64Load8U(0); else FE.I64Load32U(0);
      Ctx.StoreR(Rt);
    } else {
      FE.LocalGet(kLocalAddr);
      Ctx.LoadR(Rt, PC, false);
      if (B) FE.I64Store8(0); else FE.I64Store32(0);
    }
    if (!P || W) {
      FE.LocalGet(GuestGPRCache::kTemp1);
      Ctx.StoreR(Rn);
    }
    Ok = true;
  }
  // LDM / STM / PUSH / POP
  else if (Bits(Insn, 27, 25) == 4) {
    const bool P = Bit(Insn, 24);
    const bool U = Bit(Insn, 23);
    const bool W = Bit(Insn, 21);
    const bool L = Bit(Insn, 20);
    const uint32_t Rn = Bits(Insn, 19, 16);
    const uint32_t RegList = Bits(Insn, 15, 0);
    uint32_t Count = 0;
    for (uint32_t R = 0; R < 16; ++R) {
      if ((RegList >> R) & 1U) ++Count;
    }
    Ctx.LoadR(Rn, PC, false);
    FE.LocalSet(kLocalOp1);
    const int64_t StartOff = U ? (P ? 4 : 0) : (P ? -static_cast<int64_t>(Count) * 4 : -static_cast<int64_t>(Count) * 4 + 4);
    const int64_t WbOff = U ? static_cast<int64_t>(Count) * 4 : -static_cast<int64_t>(Count) * 4;

    uint32_t Idx = 0;
    bool LoadedPC = false;
    for (uint32_t R = 0; R < 16; ++R) {
      if (!((RegList >> R) & 1U)) continue;
      const int64_t NetOff = StartOff + static_cast<int64_t>(Idx) * 4 - static_cast<int64_t>(Ctx.GuestMemBaseVAddr);
      FE.LocalGet(kLocalOp1);
      if (NetOff != 0) { FE.I64Const(NetOff); FE.I64Add(); }
      if (L) {
        FE.I64Load32U(0);
        if (R == 15) {
          FE.LocalSet(GuestGPRCache::kTemp0);
          LoadedPC = true;
        } else {
          Ctx.StoreR(R);
        }
      } else {
        Ctx.LoadR(R, PC, false);
        FE.I64Store32(0);
      }
      ++Idx;
    }
    if (W) {
      FE.LocalGet(kLocalOp1);
      FE.I64Const(WbOff);
      FE.I64Add();
      Ctx.StoreR(Rn);
    }
    if (LoadedPC) {
      Ctx.FlushFlags();
      EmitIndirectBranchExit(FE, Ctx.Cache, GuestGPRCache::kTemp0, GuestGPRCache::kTempI32, Ctx.Imports);
    }
    Ok = true;
  }

  if (HasCond) {
    FE.End();
  }
  return Ok;
}

struct A32ScannedBlock {
  uint64_t StartPC {0};
  std::vector<uint32_t> Insns;
  A32Term Term {};
  bool HasIntraLoop {false};
};

A32ScannedBlock ScanA32Block(const uint8_t* Mem,
                             size_t MemSize,
                             uint64_t BaseVAddr,
                             uint64_t StartPC,
                             const WasmJitOptions& Opts) {
  A32ScannedBlock Block {};
  Block.StartPC = StartPC;
  uint64_t PC = StartPC;
  for (uint32_t I = 0; I < Opts.MaxBlockInsns; ++I) {
    uint32_t Insn = 0;
    if (!ReadGuestU32(Mem, MemSize, BaseVAddr, PC, Insn)) {
      Block.Term.FallthroughPC = PC;
      break;
    }
    Block.Insns.push_back(Insn);
    const auto Term = ClassifyA32(Insn, PC);
    if (Term.Type == A32Term::Kind::CondBranch || Term.Type == A32Term::Kind::UncondBranch) {
      if (Opts.EnableInlineLoops && Term.TargetPC == StartPC && !Bit(Insn, 24)) {
        Block.HasIntraLoop = true;
        if (Term.Type == A32Term::Kind::CondBranch) {
          PC += 4;
          continue;
        }
      }
      Block.Term = Term;
      break;
    }
    if (Term.Type == A32Term::Kind::IndirectBranch) {
      Block.Term = Term;
      break;
    }
    PC += 4;
    if (I + 1 == Opts.MaxBlockInsns) {
      Block.Term.Type = A32Term::Kind::Normal;
      Block.Term.FallthroughPC = PC;
    }
  }
  return Block;
}

fextl::vector<uint8_t> EmitA32BlockBody(const A32ScannedBlock& Block,
                                        uint64_t BaseVAddr,
                                        const MultiArchModuleImports& Imports,
                                        const std::unordered_map<uint64_t, uint32_t>* PCToFunc) {
  auto Locals = GuestGPRCache::MakeBaseLocals(kNumExtraI64, 0);
  CodeEmitter::FunctionEmitter FE({CodeEmitter::ValType::I64}, std::move(Locals),
                                  CodeEmitter::FunctionEmitter::LocalLayout::FirstUse);
  GuestGPRCache Cache(FE, 0);
  A32EmitCtx Ctx{FE, Cache, Imports, PCToFunc, BaseVAddr, Block.StartPC};

  if (Block.HasIntraLoop) {
    for (uint32_t R = 0; R < 15; ++R) {
      Cache.Get(R);
      FE.Drop();
    }
    Ctx.EnsureFlagsLoaded();
    FE.Loop();
  }

  bool Terminated = false;
  uint64_t PC = Block.StartPC;
  for (size_t I = 0; I < Block.Insns.size(); ++I) {
    const uint32_t Insn = Block.Insns[I];
    const auto Term = ClassifyA32(Insn, PC);
    if (!EmitA32Instruction(Ctx, Insn, PC, Block.HasIntraLoop)) {
      Ctx.FlushFlags();
      Cache.FlushAll();
      FE.LocalGet(0); FE.I64Const(static_cast<int64_t>(PC)); FE.I64Store(offsetof(MultiArchGuestState, TrapPC));
      FE.LocalGet(0); FE.I32Const(static_cast<int32_t>(Insn)); FE.I32Store(offsetof(MultiArchGuestState, TrapInsn));
      FE.LocalGet(0); FE.I32Const(static_cast<int32_t>(MultiArchExitReason::Unimplemented)); FE.I32Store(offsetof(MultiArchGuestState, ExitReason));
      FE.I64Const(static_cast<int64_t>(MultiArchExitReason::Unimplemented));
      FE.Return();
      Terminated = true;
      break;
    }
    if ((Term.Type == A32Term::Kind::UncondBranch && !(Block.HasIntraLoop && Term.TargetPC == Block.StartPC)) ||
        Term.Type == A32Term::Kind::IndirectBranch) {
      Terminated = true;
      break;
    }
    if (I + 1 == Block.Insns.size() && Term.Type == A32Term::Kind::CondBranch &&
        !(Block.HasIntraLoop && Term.TargetPC == Block.StartPC)) {
      Ctx.EmitBranchTo(PC + 4);
      Terminated = true;
      break;
    }
    PC += 4;
  }

  if (Block.HasIntraLoop) {
    FE.End();
    if (Terminated) FE.I64Const(0);
  }
  if (!Terminated) {
    Ctx.EmitBranchTo(PC);
  }
  return FE.FinishAndTake();
}

} // namespace

bool CompileArm32Block(const uint8_t* GuestMem,
                       size_t GuestMemSize,
                       uint64_t GuestMemBaseVAddr,
                       uint64_t EntryPC,
                       CompiledWasmBlock& OutBlock,
                       const WasmJitOptions& Opts,
                       std::string* ErrorOut) {
  const uint64_t CleanPC = EntryPC & ~1ULL;
  const auto Block = ScanA32Block(GuestMem, GuestMemSize, GuestMemBaseVAddr, CleanPC, Opts);
  if (Block.Insns.empty()) {
    if (ErrorOut) *ErrorOut = "No readable ARM32 instructions";
    return false;
  }
  CodeEmitter::ModuleBuilder Builder;
  const auto Imports = InitMultiArchModule(Builder, Opts);
  const uint32_t FuncIdx = Builder.AddFunction(Imports.BlockTypeIdx);
  const auto Body = EmitA32BlockBody(Block, GuestMemBaseVAddr, Imports, nullptr);
  Builder.SetCodeBody(FuncIdx, CodeEmitter::WasmFunctionBody{Body.data(), Body.size()});
  Builder.ExportFunction(FuncIdx, "run");

  auto Finalized = Builder.Finalize();
  OutBlock = CompiledWasmBlock{};
  OutBlock.EntryPC = CleanPC;
  OutBlock.EndPC = CleanPC + Block.Insns.size() * 4ULL;
  OutBlock.InsnCount = static_cast<uint32_t>(Block.Insns.size());
  OutBlock.WasmModuleBytes.assign(Finalized.begin(), Finalized.end());
  return true;
}

bool CompileArm32Region(const uint8_t* GuestMem,
                        size_t GuestMemSize,
                        uint64_t GuestMemBaseVAddr,
                        uint64_t EntryPC,
                        const std::vector<uint64_t>& ExtraSeeds,
                        CompiledWasmProgram& OutProgram,
                        const WasmJitOptions& Opts,
                        std::string* ErrorOut) {
  std::deque<uint64_t> Queue;
  std::unordered_set<uint64_t> Visited;
  std::vector<A32ScannedBlock> Blocks;

  auto Enqueue = [&](uint64_t PC) {
    const uint64_t Clean = PC & ~1ULL;
    if (Clean >= GuestMemBaseVAddr && IsExecutablePC(Clean, Opts) &&
        (Clean - GuestMemBaseVAddr) + 4 <= GuestMemSize) {
      if (Visited.insert(Clean).second) Queue.push_back(Clean);
    }
  };

  Enqueue(EntryPC);
  for (uint64_t Seed : ExtraSeeds) Enqueue(Seed);

  while (!Queue.empty() && Blocks.size() < Opts.MaxRegionBlocks) {
    const uint64_t PC = Queue.front();
    Queue.pop_front();
    auto Scanned = ScanA32Block(GuestMem, GuestMemSize, GuestMemBaseVAddr, PC, Opts);
    if (Scanned.Insns.empty()) continue;

    uint64_t CurPC = Scanned.StartPC;
    for (uint32_t Insn : Scanned.Insns) {
      const auto Term = ClassifyA32(Insn, CurPC);
      if (Term.Type == A32Term::Kind::CondBranch) {
        Enqueue(Term.TargetPC);
        Enqueue(Term.FallthroughPC);
      } else if (Term.Type == A32Term::Kind::UncondBranch) {
        Enqueue(Term.TargetPC);
        if (Bit(Insn, 24)) Enqueue(Term.FallthroughPC);
      }
      CurPC += 4;
    }
    if (Scanned.Term.Type == A32Term::Kind::Normal) Enqueue(Scanned.Term.FallthroughPC);
    Blocks.push_back(std::move(Scanned));
  }

  if (Blocks.empty()) {
    if (ErrorOut) *ErrorOut = "Failed to scan any ARM32 blocks";
    return false;
  }

  CodeEmitter::ModuleBuilder Builder;
  const auto Imports = InitMultiArchModule(Builder, Opts);
  std::unordered_map<uint64_t, uint32_t> PCToFunc;
  for (const auto& B : Blocks) PCToFunc.emplace(B.StartPC, Builder.AddFunction(Imports.BlockTypeIdx));

  uint64_t TotalInsns = 0;
  std::vector<uint64_t> BlockPCs;
  for (const auto& B : Blocks) {
    const uint32_t FuncIdx = PCToFunc.at(B.StartPC);
    const auto Body = EmitA32BlockBody(B, GuestMemBaseVAddr, Imports, &PCToFunc);
    Builder.SetCodeBody(FuncIdx, CodeEmitter::WasmFunctionBody{Body.data(), Body.size()});
    if (B.StartPC == (EntryPC & ~1ULL)) Builder.ExportFunction(FuncIdx, "run");
    char ExportName[32];
    std::snprintf(ExportName, sizeof(ExportName), "b_%llx", static_cast<unsigned long long>(B.StartPC));
    Builder.ExportFunction(FuncIdx, ExportName);
    TotalInsns += B.Insns.size();
    BlockPCs.push_back(B.StartPC);
  }

  auto Finalized = Builder.Finalize();
  OutProgram = CompiledWasmProgram{};
  OutProgram.Arch = GuestArch::ARM32;
  OutProgram.EntryPC = EntryPC & ~1ULL;
  OutProgram.TotalInsns = TotalInsns;
  OutProgram.BlockPCs = std::move(BlockPCs);
  OutProgram.PCToFuncIndex = std::move(PCToFunc);
  OutProgram.WasmModuleBytes.assign(Finalized.begin(), Finalized.end());
  return true;
}

} // namespace Wafex::MultiArch
