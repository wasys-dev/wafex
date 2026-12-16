// SPDX-License-Identifier: MIT
#include "Arm32Jit.h"
#include "WasmAccelIR.h"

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
  bool IsLink {false};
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
    Ctx.FlushFlags();
    EmitWasmFastInlineSyscall(
        FE, Ctx.Cache, GuestArch::ARM32, 7, 0, PC + 4,
        [&]() {
          FE.LocalGet(Ctx.StateLocal()); FE.LocalGet(GuestGPRCache::kTemp0); FE.I64Store(offsetof(MultiArchGuestState, SyscallNr));
          for (uint32_t I = 0; I < 6; ++I) {
            FE.LocalGet(Ctx.StateLocal());
            Ctx.LoadR(I, PC, false);
            FE.I64Store(offsetof(MultiArchGuestState, SyscallArgs) + static_cast<uint64_t>(I) * 8);
          }
          EmitSyscallInvocation(FE, Ctx.Cache, PC + 4, Ctx.Imports);
          FE.LocalGet(Ctx.StateLocal());
          FE.I64Load(offsetof(MultiArchGuestState, SyscallRet));
          Ctx.StoreR(0);
        });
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
  } else if ((Insn & 0x0FF000F0U) == 0x00600090U) { // MLS
    const uint32_t Rd = Bits(Insn, 19, 16);
    const uint32_t Ra = Bits(Insn, 15, 12);
    const uint32_t Rm = Bits(Insn, 11, 8);
    const uint32_t Rn = Bits(Insn, 3, 0);
    Ctx.LoadR(Ra, PC, false);
    Ctx.LoadR(Rn, PC, false);
    Ctx.LoadR(Rm, PC, false);
    FE.I64Mul();
    FE.I64Sub();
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
  bool IsThumb {false};
  std::vector<uint32_t> Insns;
  std::vector<uint8_t> ThumbWidths;
  std::vector<uint8_t> ThumbConds;
  A32Term Term {};
  bool HasIntraLoop {false};
};

inline bool IsThumb32Prefix(uint16_t H) noexcept {
  const uint32_t Top5 = (H >> 11) & 0x1FU;
  return Top5 == 0x1DU || Top5 == 0x1EU || Top5 == 0x1FU;
}

inline uint32_t ThumbExpandImm(uint32_t Imm12) noexcept {
  const uint32_t Top = (Imm12 >> 10) & 3U;
  const uint32_t Low8 = Imm12 & 0xFFU;
  if (Top == 0U) {
    const uint32_t Sub = (Imm12 >> 8) & 3U;
    if (Sub == 0U) return Low8;
    if (Sub == 1U) return (Low8 << 16) | Low8;
    if (Sub == 2U) return (Low8 << 24) | (Low8 << 8);
    return (Low8 << 24) | (Low8 << 16) | (Low8 << 8) | Low8;
  }
  const uint32_t Val = 0x80U | (Imm12 & 0x7FU);
  const uint32_t Rot = (Imm12 >> 7) & 0x1FU;
  return Ror32(Val, Rot);
}

A32Term ClassifyThumb(uint32_t Word, uint8_t Width, uint64_t PC) noexcept {
  A32Term Out {};
  const uint64_t CleanPC = PC & ~1ULL;
  Out.FallthroughPC = (CleanPC + Width) | 1ULL;

  if (Width == 2) {
    const uint16_t H = static_cast<uint16_t>(Word & 0xFFFFU);
    if ((H & 0xF000U) == 0xD000U) {
      const uint32_t Cond = (H >> 8) & 0xFU;
      if (Cond < 14U) {
        const int64_t Off = SignExtend(H & 0xFFU, 8) * 2 + 4;
        Out.Type = A32Term::Kind::CondBranch;
        Out.TargetPC = static_cast<uint64_t>(static_cast<int64_t>(CleanPC) + Off) | 1ULL;
        return Out;
      }
      if (Cond == 15U) {
        Out.Type = A32Term::Kind::Syscall;
        return Out;
      }
    }
    if ((H & 0xF800U) == 0xE000U) { // B imm11
      const int64_t Off = SignExtend(H & 0x7FFU, 11) * 2 + 4;
      Out.Type = A32Term::Kind::UncondBranch;
      Out.TargetPC = static_cast<uint64_t>(static_cast<int64_t>(CleanPC) + Off) | 1ULL;
      return Out;
    }
    if ((H & 0xF500U) == 0xB100U) { // CBZ / CBNZ
      const uint32_t I = (H >> 9) & 1U;
      const uint32_t Imm5 = (H >> 3) & 0x1FU;
      const uint64_t Off = static_cast<uint64_t>((I << 6) | (Imm5 << 1)) + 4ULL;
      Out.Type = A32Term::Kind::CondBranch;
      Out.TargetPC = (CleanPC + Off) | 1ULL;
      return Out;
    }
    if ((H & 0xFF00U) == 0x4700U) { // BX / BLX Rm
      Out.Type = A32Term::Kind::IndirectBranch;
      Out.IsLink = ((H >> 7) & 1U) != 0;
      return Out;
    }
    if ((H & 0xFF00U) == 0xBD00U) { // POP {..., pc}
      Out.Type = A32Term::Kind::IndirectBranch;
      return Out;
    }
    if ((H & 0xFF87U) == 0x4687U) { // MOV pc, Rm
      Out.Type = A32Term::Kind::IndirectBranch;
      return Out;
    }
    return Out;
  }

  const uint16_t H0 = static_cast<uint16_t>((Word >> 16) & 0xFFFFU);
  const uint16_t H1 = static_cast<uint16_t>(Word & 0xFFFFU);
  if ((H0 & 0xF800U) == 0xF000U && (H1 & 0x8000U) == 0x8000U) {
    const uint32_t S = (H0 >> 10) & 1U;
    const uint32_t J1 = (H1 >> 13) & 1U;
    const uint32_t J2 = (H1 >> 11) & 1U;
    if ((H1 & 0x5000U) == 0x5000U || (H1 & 0xD000U) == 0x9000U) {
      // BL, BLX(imm), or B.W
      const bool IsBL = (H1 & 0xD000U) == 0xD000U;
      const bool IsBLX = (H1 & 0xD000U) == 0xC000U;
      const uint32_t I1 = ~(J1 ^ S) & 1U;
      const uint32_t I2 = ~(J2 ^ S) & 1U;
      const uint32_t Imm24 = (S << 23) | (I1 << 22) | (I2 << 21) | ((H0 & 0x3FFU) << 11) | (H1 & 0x7FFU);
      const int64_t Off = SignExtend(Imm24, 24) * 2 + 4;
      Out.Type = A32Term::Kind::UncondBranch;
      Out.IsLink = IsBL || IsBLX;
      if (IsBLX) {
        Out.TargetPC = (static_cast<uint64_t>(static_cast<int64_t>((CleanPC + 4ULL) & ~3ULL) + (Off - 4))) & ~3ULL;
      } else {
        Out.TargetPC = static_cast<uint64_t>(static_cast<int64_t>(CleanPC) + Off) | 1ULL;
      }
      return Out;
    }
    if ((H1 & 0xD000U) == 0x8000U) {
      // B.cond.W
      const uint32_t Cond = (H0 >> 6) & 0xFU;
      if (Cond < 14U) {
        const uint32_t Imm20 = (S << 19) | (J2 << 18) | (J1 << 17) | ((H0 & 0x3FU) << 11) | (H1 & 0x7FFU);
        const int64_t Off = SignExtend(Imm20, 20) * 2 + 4;
        Out.Type = A32Term::Kind::CondBranch;
        Out.TargetPC = static_cast<uint64_t>(static_cast<int64_t>(CleanPC) + Off) | 1ULL;
        return Out;
      }
    }
  }
  if (H0 == 0xE8BDU && (H1 & 0x8000U) != 0) { // POP.W / LDMIA sp!, {..., pc}
    Out.Type = A32Term::Kind::IndirectBranch;
    return Out;
  }
  return Out;
}

bool EmitThumbInstruction(A32EmitCtx& Ctx,
                          uint32_t Word,
                          uint8_t Width,
                          uint8_t Cond,
                          uint64_t PC,
                          bool InLoopWrapper) {
  auto& FE = Ctx.FE;
  const uint64_t CleanPC = PC & ~1ULL;

  // IT instruction itself is a no-op at emit time (condition already tracked in Cond)
  if (Width == 2 && (Word & 0xFF00U) == 0xBF00U) {
    return true;
  }

  const bool HasCond = (Cond < 14U);
  if (HasCond) {
    Ctx.EmitCondition(Cond);
    FE.If();
  }

  auto LoadImm32 = [&](uint32_t V) {
    FE.I64Const(static_cast<int64_t>(V));
  };

  auto EmitMemLoad = [&](uint32_t Rt, uint32_t Bytes, bool Signed) {
    FE.LocalSet(kLocalAddr);
    if (Bytes == 1) {
      if (Signed) FE.I64Load8S(0); else FE.I64Load8U(0);
    } else if (Bytes == 2) {
      if (Signed) FE.I64Load16S(0); else FE.I64Load16U(0);
    } else {
      FE.I64Load32U(0);
    }
    if (Bytes != 4 || Signed) {
      FE.LocalGet(kLocalAddr);
      // Wait: address must be on stack BEFORE load! Fixed below per call site.
    }
    Ctx.StoreR(Rt);
  };
  (void)EmitMemLoad;

  auto EmitLoadAtAddrLocal = [&](uint32_t Rt, uint32_t Bytes, bool Signed) {
    FE.LocalGet(kLocalAddr);
    if (Bytes == 1) {
      if (Signed) FE.I64Load8S(0); else FE.I64Load8U(0);
    } else if (Bytes == 2) {
      if (Signed) FE.I64Load16S(0); else FE.I64Load16U(0);
    } else {
      FE.I64Load32U(0);
    }
    Ctx.StoreR(Rt);
  };

  auto EmitStoreAtAddrLocal = [&](uint32_t Rt, uint32_t Bytes) {
    FE.LocalGet(kLocalAddr);
    Ctx.LoadR(Rt, PC, true);
    if (Bytes == 1) FE.I64Store8(0);
    else if (Bytes == 2) FE.I64Store16(0);
    else FE.I64Store32(0);
  };

  bool Ok = false;

  if (Width == 2) {
    const uint16_t H = static_cast<uint16_t>(Word & 0xFFFFU);
    const uint32_t Top5 = (H >> 11) & 0x1FU;
    const uint32_t Top6 = (H >> 10) & 0x3FU;

    if (Top5 <= 2U) { // LSL / LSR / ASR imm5
      const uint32_t Imm5 = (H >> 6) & 0x1FU;
      const uint32_t Rm = (H >> 3) & 7U;
      const uint32_t Rd = H & 7U;
      Ctx.LoadR(Rm, PC, true);
      if (Top5 == 0U) {
        if (Imm5 != 0U) { FE.I64Const(Imm5); FE.I64Shl(); }
      } else if (Top5 == 1U) {
        const uint32_t Sh = Imm5 == 0U ? 32U : Imm5;
        if (Sh == 32U) { FE.Drop(); FE.I64Const(0); }
        else { FE.I64Const(Sh); FE.I64ShrU(); }
      } else {
        const uint32_t Sh = Imm5 == 0U ? 32U : Imm5;
        FE.I32WrapI64();
        FE.I64ExtendI32S();
        FE.I64Const(Sh == 32U ? 31U : Sh);
        FE.I64ShrS();
      }
      FE.I64Const(0xFFFFFFFFULL); FE.I64And();
      FE.LocalSet(kLocalRes);
      FE.LocalGet(kLocalRes);
      Ctx.StoreR(Rd);
      if (!HasCond) Ctx.EmitLogicalFlags32();
      Ok = true;
    } else if (Top5 == 3U) { // ADD/SUB reg/imm3
      const uint32_t Op = (H >> 9) & 3U;
      const uint32_t RnRm = (H >> 6) & 7U;
      const uint32_t Rn = (H >> 3) & 7U;
      const uint32_t Rd = H & 7U;
      const bool IsSub = (Op & 1U) != 0;
      const bool IsImm = (Op & 2U) != 0;
      Ctx.LoadR(Rn, PC, true); FE.LocalSet(kLocalOp1);
      if (IsImm) { FE.I64Const(RnRm); } else { Ctx.LoadR(RnRm, PC, true); }
      FE.LocalSet(kLocalOp2);
      FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2);
      if (IsSub) FE.I64Sub(); else FE.I64Add();
      FE.I64Const(0xFFFFFFFFULL); FE.I64And();
      FE.LocalSet(kLocalRes);
      FE.LocalGet(kLocalRes); Ctx.StoreR(Rd);
      if (!HasCond) Ctx.EmitAddSubFlags32(IsSub);
      Ok = true;
    } else if (Top5 >= 4U && Top5 <= 7U) { // MOV / CMP / ADD / SUB imm8
      const uint32_t Rdn = (H >> 8) & 7U;
      const uint32_t Imm8 = H & 0xFFU;
      if (Top5 == 4U) { // MOVS Rd, #imm8
        FE.I64Const(Imm8);
        FE.LocalSet(kLocalRes);
        FE.LocalGet(kLocalRes);
        Ctx.StoreR(Rdn);
        if (!HasCond) Ctx.EmitLogicalFlags32();
      } else if (Top5 == 5U) { // CMP Rn, #imm8
        Ctx.LoadR(Rdn, PC, true); FE.LocalSet(kLocalOp1);
        FE.I64Const(Imm8); FE.LocalSet(kLocalOp2);
        FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64Sub();
        FE.I64Const(0xFFFFFFFFULL); FE.I64And();
        FE.LocalSet(kLocalRes);
        Ctx.EmitAddSubFlags32(true);
      } else { // ADD / SUB Rdn, #imm8
        const bool IsSub = (Top5 == 7U);
        Ctx.LoadR(Rdn, PC, true); FE.LocalSet(kLocalOp1);
        FE.I64Const(Imm8); FE.LocalSet(kLocalOp2);
        FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2);
        if (IsSub) FE.I64Sub(); else FE.I64Add();
        FE.I64Const(0xFFFFFFFFULL); FE.I64And();
        FE.LocalSet(kLocalRes);
        FE.LocalGet(kLocalRes); Ctx.StoreR(Rdn);
        if (!HasCond) Ctx.EmitAddSubFlags32(IsSub);
      }
      Ok = true;
    } else if (Top6 == 0x10U) { // Data-processing (register)
      const uint32_t Op = (H >> 6) & 0xFU;
      const uint32_t Rm = (H >> 3) & 7U;
      const uint32_t Rdn = H & 7U;
      Ctx.LoadR(Rdn, PC, true); FE.LocalSet(kLocalOp1);
      Ctx.LoadR(Rm, PC, true); FE.LocalSet(kLocalOp2);
      switch (Op) {
        case 0: FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64And(); break; // AND
        case 1: FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64Xor(); break; // EOR
        case 2: FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64Const(0xFF); FE.I64And(); FE.I64Shl(); break; // LSL
        case 3: FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64Const(0xFF); FE.I64And(); FE.I64ShrU(); break; // LSR
        case 4: // ASR
          FE.LocalGet(kLocalOp1); FE.I32WrapI64(); FE.I64ExtendI32S();
          FE.LocalGet(kLocalOp2); FE.I64Const(31); FE.I64And(); FE.I64ShrS();
          break;
        case 5: // ADC
          Ctx.EnsureFlagsLoaded();
          FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64Add();
          FE.LocalGet(kLocalNZCV); FE.I64Const(29); FE.I64ShrU(); FE.I64Const(1); FE.I64And();
          FE.I64Add();
          break;
        case 6: // SBC
          Ctx.EnsureFlagsLoaded();
          FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64Sub();
          FE.I64Const(1); FE.LocalGet(kLocalNZCV); FE.I64Const(29); FE.I64ShrU(); FE.I64Const(1); FE.I64And(); FE.I64Sub();
          FE.I64Sub();
          break;
        case 7: // ROR
          FE.LocalGet(kLocalOp1); FE.I32WrapI64();
          FE.LocalGet(kLocalOp2); FE.I32WrapI64(); FE.I32Rotr();
          FE.I64ExtendI32U();
          break;
        case 8: FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64And(); break; // TST
        case 9: // RSB (NEG) Rd, Rn, #0
          FE.I64Const(0); FE.LocalGet(kLocalOp2); FE.I64Sub();
          FE.LocalSet(kLocalRes);
          FE.LocalGet(kLocalOp2); FE.LocalSet(kLocalOp2);
          FE.I64Const(0); FE.LocalSet(kLocalOp1);
          FE.LocalGet(kLocalRes);
          break;
        case 10: FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64Sub(); break; // CMP
        case 11: FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64Add(); break; // CMN
        case 12: FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64Or(); break;  // ORR
        case 13: FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64Mul(); break; // MUL
        case 14: FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64Const(-1LL); FE.I64Xor(); FE.I64And(); break; // BIC
        case 15: FE.LocalGet(kLocalOp2); FE.I64Const(-1LL); FE.I64Xor(); break; // MVN
      }
      FE.I64Const(0xFFFFFFFFULL); FE.I64And();
      FE.LocalSet(kLocalRes);
      if (Op != 8 && Op != 10 && Op != 11) {
        FE.LocalGet(kLocalRes);
        Ctx.StoreR(Rdn);
      }
      if (!HasCond || Op == 8 || Op == 10 || Op == 11) {
        if (Op == 5 || Op == 9 || Op == 10) Ctx.EmitAddSubFlags32(Op != 5);
        else if (Op == 6 || Op == 11) Ctx.EmitAddSubFlags32(Op == 6);
        else Ctx.EmitLogicalFlags32();
      }
      Ok = true;
    } else if (Top6 == 0x11U) { // Special data & branch exchange
      const uint32_t Op = (H >> 8) & 3U;
      const uint32_t D = (H >> 7) & 1U;
      const uint32_t Rm = (H >> 3) & 0xFU;
      const uint32_t Rdn = (D << 3) | (H & 7U);
      if (Op == 0U) { // ADD Rdn, Rm
        Ctx.LoadR(Rdn, PC, true);
        Ctx.LoadR(Rm, PC, true);
        FE.I64Add();
        Ctx.StoreR(Rdn);
        Ok = true;
      } else if (Op == 1U) { // CMP Rn, Rm
        Ctx.LoadR(Rdn, PC, true); FE.LocalSet(kLocalOp1);
        Ctx.LoadR(Rm, PC, true); FE.LocalSet(kLocalOp2);
        FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64Sub();
        FE.I64Const(0xFFFFFFFFULL); FE.I64And();
        FE.LocalSet(kLocalRes);
        Ctx.EmitAddSubFlags32(true);
        Ok = true;
      } else if (Op == 2U) { // MOV Rd, Rm
        Ctx.LoadR(Rm, PC, true);
        Ctx.StoreR(Rdn);
        Ok = true;
      } else { // BX / BLX Rm
        Ctx.LoadR(Rm, PC, true);
        FE.LocalSet(GuestGPRCache::kTemp0);
        if (D != 0U) { // BLX Rm -> LR = (CleanPC + 2) | 1
          LoadImm32(static_cast<uint32_t>((CleanPC + 2ULL) | 1ULL));
          Ctx.StoreR(14);
        }
        Ctx.FlushFlags();
        EmitIndirectBranchExit(FE, Ctx.Cache, GuestGPRCache::kTemp0, GuestGPRCache::kTempI32, Ctx.Imports);
        Ok = true;
      }
    } else if (Top5 == 9U) { // LDR Rt, [PC, #imm8*4]
      const uint32_t Rt = (H >> 8) & 7U;
      const uint32_t Imm = (H & 0xFFU) * 4U;
      const uint64_t TargetAddr = ((CleanPC + 4ULL) & ~3ULL) + Imm;
      FE.I64Const(static_cast<int64_t>(TargetAddr - Ctx.GuestMemBaseVAddr));
      FE.LocalSet(kLocalAddr);
      EmitLoadAtAddrLocal(Rt, 4, false);
      Ok = true;
    } else if ((H & 0xF000U) == 0x5000U) { // Load/store register offset
      const uint32_t Op = (H >> 9) & 7U;
      const uint32_t Rm = (H >> 6) & 7U;
      const uint32_t Rn = (H >> 3) & 7U;
      const uint32_t Rt = H & 7U;
      Ctx.LoadR(Rn, PC, true);
      Ctx.LoadR(Rm, PC, true);
      FE.I64Add();
      if (Ctx.GuestMemBaseVAddr != 0) {
        FE.I64Const(static_cast<int64_t>(Ctx.GuestMemBaseVAddr));
        FE.I64Sub();
      }
      FE.LocalSet(kLocalAddr);
      switch (Op) {
        case 0: EmitStoreAtAddrLocal(Rt, 4); break;
        case 1: EmitStoreAtAddrLocal(Rt, 2); break;
        case 2: EmitStoreAtAddrLocal(Rt, 1); break;
        case 3: EmitLoadAtAddrLocal(Rt, 1, true); break;
        case 4: EmitLoadAtAddrLocal(Rt, 4, false); break;
        case 5: EmitLoadAtAddrLocal(Rt, 2, false); break;
        case 6: EmitLoadAtAddrLocal(Rt, 1, false); break;
        case 7: EmitLoadAtAddrLocal(Rt, 2, true); break;
      }
      Ok = true;
    } else if ((H & 0xE000U) == 0x6000U || (H & 0xF000U) == 0x8000U) { // LDR/STR/LDRB/STRB/LDRH/STRH imm5
      const uint32_t Imm5 = (H >> 6) & 0x1FU;
      const uint32_t Rn = (H >> 3) & 7U;
      const uint32_t Rt = H & 7U;
      const bool IsLoad = ((H >> 11) & 1U) != 0;
      uint32_t Bytes = 4U;
      if ((H & 0xF000U) == 0x7000U) Bytes = 1U;
      else if ((H & 0xF000U) == 0x8000U) Bytes = 2U;
      Ctx.LoadR(Rn, PC, true);
      FE.I64Const(static_cast<int64_t>(Imm5 * Bytes) - static_cast<int64_t>(Ctx.GuestMemBaseVAddr));
      FE.I64Add();
      FE.LocalSet(kLocalAddr);
      if (IsLoad) EmitLoadAtAddrLocal(Rt, Bytes, false);
      else EmitStoreAtAddrLocal(Rt, Bytes);
      Ok = true;
    } else if (Top5 == 18U || Top5 == 19U) { // STR/LDR Rt, [SP, #imm8*4]
      const uint32_t Rt = (H >> 8) & 7U;
      const uint32_t Imm = (H & 0xFFU) * 4U;
      Ctx.LoadR(13, PC, true);
      FE.I64Const(static_cast<int64_t>(Imm) - static_cast<int64_t>(Ctx.GuestMemBaseVAddr));
      FE.I64Add();
      FE.LocalSet(kLocalAddr);
      if (Top5 == 19U) EmitLoadAtAddrLocal(Rt, 4, false);
      else EmitStoreAtAddrLocal(Rt, 4);
      Ok = true;
    } else if (Top5 == 20U || Top5 == 21U) { // ADR / ADD Rd, SP, #imm8*4
      const uint32_t Rd = (H >> 8) & 7U;
      const uint32_t Imm = (H & 0xFFU) * 4U;
      if (Top5 == 20U) {
        LoadImm32(static_cast<uint32_t>(((CleanPC + 4ULL) & ~3ULL) + Imm));
      } else {
        Ctx.LoadR(13, PC, true);
        FE.I64Const(Imm);
        FE.I64Add();
      }
      Ctx.StoreR(Rd);
      Ok = true;
    } else if ((H & 0xFF00U) == 0xB000U) { // ADD/SUB SP, #imm7*4
      const bool IsSub = ((H >> 7) & 1U) != 0;
      const uint32_t Imm = (H & 0x7FU) * 4U;
      Ctx.LoadR(13, PC, true);
      FE.I64Const(Imm);
      if (IsSub) FE.I64Sub(); else FE.I64Add();
      Ctx.StoreR(13);
      Ok = true;
    } else if ((H & 0xF500U) == 0xB100U) { // CBZ / CBNZ
      const bool IsNZ = ((H >> 11) & 1U) != 0;
      const uint32_t Rn = H & 7U;
      const uint32_t I = (H >> 9) & 1U;
      const uint32_t Imm5 = (H >> 3) & 0x1FU;
      const uint64_t TargetPC = (CleanPC + static_cast<uint64_t>((I << 6) | (Imm5 << 1)) + 4ULL) | 1ULL;
      Ctx.LoadR(Rn, PC, true);
      FE.I64Eqz();
      if (IsNZ) { FE.I32Eqz(); }
      FE.If();
      if (InLoopWrapper && TargetPC == Ctx.BlockStartPC) {
        FE.Br(HasCond ? 2 : 1);
      } else {
        Ctx.EmitBranchTo(TargetPC);
      }
      FE.End();
      Ok = true;
    } else if ((H & 0xFF00U) == 0xB200U) { // SXTH / SXTB / UXTH / UXTB
      const uint32_t Op = (H >> 6) & 3U;
      const uint32_t Rm = (H >> 3) & 7U;
      const uint32_t Rd = H & 7U;
      Ctx.LoadR(Rm, PC, true);
      if (Op == 0U) { FE.I64Const(16); FE.I64Shl(); FE.I32WrapI64(); FE.I64ExtendI32S(); FE.I64Const(16); FE.I64ShrS(); }
      else if (Op == 1U) { FE.I64Const(24); FE.I64Shl(); FE.I32WrapI64(); FE.I64ExtendI32S(); FE.I64Const(24); FE.I64ShrS(); }
      else if (Op == 2U) { FE.I64Const(0xFFFFU); FE.I64And(); }
      else { FE.I64Const(0xFFU); FE.I64And(); }
      Ctx.StoreR(Rd);
      Ok = true;
    } else if ((H & 0xFE00U) == 0xB400U) { // PUSH
      const uint32_t M = (H >> 8) & 1U;
      const uint32_t Mask = (H & 0xFFU) | (M << 14);
      const uint32_t Count = static_cast<uint32_t>(__builtin_popcount(Mask));
      Ctx.LoadR(13, PC, true);
      FE.I64Const(static_cast<int64_t>(Count) * 4LL);
      FE.I64Sub();
      FE.LocalTee(kLocalOp1);
      Ctx.StoreR(13);
      uint32_t Idx = 0;
      for (uint32_t R = 0; R < 16; ++R) {
        if ((Mask & (1U << R)) == 0) continue;
        FE.LocalGet(kLocalOp1);
        FE.I64Const(static_cast<int64_t>(Idx) * 4LL - static_cast<int64_t>(Ctx.GuestMemBaseVAddr));
        FE.I64Add();
        Ctx.LoadR(R, PC, true);
        FE.I64Store32(0);
        ++Idx;
      }
      Ok = true;
    } else if ((H & 0xFE00U) == 0xBC00U) { // POP
      const uint32_t P = (H >> 8) & 1U;
      const uint32_t Mask = (H & 0xFFU) | (P << 15);
      const uint32_t Count = static_cast<uint32_t>(__builtin_popcount(Mask));
      Ctx.LoadR(13, PC, true);
      FE.LocalSet(kLocalOp1);
      uint32_t Idx = 0;
      bool LoadedPC = false;
      for (uint32_t R = 0; R < 16; ++R) {
        if ((Mask & (1U << R)) == 0) continue;
        FE.LocalGet(kLocalOp1);
        FE.I64Const(static_cast<int64_t>(Idx) * 4LL - static_cast<int64_t>(Ctx.GuestMemBaseVAddr));
        FE.I64Add();
        FE.I64Load32U(0);
        if (R == 15) {
          FE.LocalSet(GuestGPRCache::kTemp0);
          LoadedPC = true;
        } else {
          Ctx.StoreR(R);
        }
        ++Idx;
      }
      FE.LocalGet(kLocalOp1);
      FE.I64Const(static_cast<int64_t>(Count) * 4LL);
      FE.I64Add();
      Ctx.StoreR(13);
      if (LoadedPC) {
        Ctx.FlushFlags();
        EmitIndirectBranchExit(FE, Ctx.Cache, GuestGPRCache::kTemp0, GuestGPRCache::kTempI32, Ctx.Imports);
      }
      Ok = true;
    } else if ((H & 0xF000U) == 0xD000U) {
      const uint32_t BCond = (H >> 8) & 0xFU;
      if (BCond < 14U) {
        const int64_t Off = SignExtend(H & 0xFFU, 8) * 2 + 4;
        const uint64_t TargetPC = static_cast<uint64_t>(static_cast<int64_t>(CleanPC) + Off) | 1ULL;
        Ctx.EmitCondition(BCond);
        FE.If();
        if (InLoopWrapper && TargetPC == Ctx.BlockStartPC) {
          FE.Br(HasCond ? 2 : 1);
        } else {
          Ctx.EmitBranchTo(TargetPC);
        }
        FE.End();
        Ok = true;
      } else if (BCond == 15U) { // SVC #imm8
        Ctx.FlushFlags();
        const uint64_t NextThumbPC = (CleanPC + 2ULL) | 1ULL;
        EmitWasmFastInlineSyscall(
            FE, Ctx.Cache, GuestArch::ARM32, 7, 0, NextThumbPC,
            [&]() {
              FE.LocalGet(Ctx.StateLocal());
              FE.LocalGet(GuestGPRCache::kTemp0);
              FE.I64Store(offsetof(MultiArchGuestState, SyscallNr));
              for (uint32_t I = 0; I < 6; ++I) {
                FE.LocalGet(Ctx.StateLocal());
                Ctx.LoadR(I, PC, true);
                FE.I64Store(offsetof(MultiArchGuestState, SyscallArgs) + static_cast<uint64_t>(I) * 8ULL);
              }
              EmitSyscallInvocation(FE, Ctx.Cache, NextThumbPC, Ctx.Imports);
              FE.LocalGet(Ctx.StateLocal());
              FE.I64Load(offsetof(MultiArchGuestState, SyscallRet));
              Ctx.StoreR(0);
            });
        Ok = true;
      }
    } else if ((H & 0xF800U) == 0xE000U) { // B imm11
      const int64_t Off = SignExtend(H & 0x7FFU, 11) * 2 + 4;
      const uint64_t TargetPC = static_cast<uint64_t>(static_cast<int64_t>(CleanPC) + Off) | 1ULL;
      if (InLoopWrapper && TargetPC == Ctx.BlockStartPC) {
        FE.Br(HasCond ? 1 : 0);
      } else {
        Ctx.EmitBranchTo(TargetPC);
      }
      Ok = true;
    }
  } else {
    // 32-bit Thumb-2 (T32)
    const uint16_t H0 = static_cast<uint16_t>((Word >> 16) & 0xFFFFU);
    const uint16_t H1 = static_cast<uint16_t>(Word & 0xFFFFU);
    const auto Term = ClassifyThumb(Word, 4, PC);

    if (Term.Type == A32Term::Kind::UncondBranch || Term.Type == A32Term::Kind::CondBranch) {
      if (Term.Type == A32Term::Kind::UncondBranch) {
        if (Term.IsLink) {
          LoadImm32(static_cast<uint32_t>((CleanPC + 4ULL) | 1ULL));
          Ctx.StoreR(14);
        }
        if (InLoopWrapper && !Term.IsLink && Term.TargetPC == Ctx.BlockStartPC) {
          FE.Br(HasCond ? 1 : 0);
        } else {
          Ctx.EmitBranchTo(Term.TargetPC);
        }
        Ok = true;
      } else {
        const uint32_t BCond = (H0 >> 6) & 0xFU;
        Ctx.EmitCondition(BCond);
        FE.If();
        if (InLoopWrapper && Term.TargetPC == Ctx.BlockStartPC) {
          FE.Br(HasCond ? 2 : 1);
        } else {
          Ctx.EmitBranchTo(Term.TargetPC);
        }
        FE.End();
        Ok = true;
      }
    } else if ((H0 & 0xFE00U) == 0xEA00U && (H1 & 0x8000U) == 0U) { // Data processing (shifted register)
      const uint32_t Op = (H0 >> 5) & 0xFU;
      const bool S = ((H0 >> 4) & 1U) != 0;
      const uint32_t Rn = H0 & 0xFU;
      const uint32_t Rd = (H1 >> 8) & 0xFU;
      const uint32_t Rm = H1 & 0xFU;
      const uint32_t Imm3 = (H1 >> 12) & 7U;
      const uint32_t Imm2 = (H1 >> 6) & 3U;
      const uint32_t ShiftType = (H1 >> 4) & 3U;
      const uint32_t ShiftAmt = (Imm3 << 2) | Imm2;
      // Compute shifted Rm -> kLocalOp2
      Ctx.LoadR(Rm, PC, true);
      if (ShiftType == 0U) { // LSL
        if (ShiftAmt != 0U) { FE.I64Const(ShiftAmt); FE.I64Shl(); FE.I64Const(0xFFFFFFFFULL); FE.I64And(); }
      } else if (ShiftType == 1U) { // LSR
        const uint32_t Sh = ShiftAmt == 0U ? 32U : ShiftAmt;
        if (Sh == 32U) { FE.Drop(); FE.I64Const(0); }
        else { FE.I64Const(Sh); FE.I64ShrU(); }
      } else if (ShiftType == 2U) { // ASR
        const uint32_t Sh = ShiftAmt == 0U ? 31U : ShiftAmt;
        FE.I32WrapI64(); FE.I64ExtendI32S(); FE.I64Const(Sh); FE.I64ShrS(); FE.I64Const(0xFFFFFFFFULL); FE.I64And();
      } else { // ROR / RRX
        const uint32_t Sh = ShiftAmt == 0U ? 1U : ShiftAmt;
        FE.I32WrapI64(); FE.I32Const(static_cast<int32_t>(Sh)); FE.I32Rotr(); FE.I64ExtendI32U();
      }
      FE.LocalSet(kLocalOp2);
      if (Rn == 15U && (Op == 2U || Op == 3U)) { // MOV.W / MVN.W (shifted reg)
        FE.LocalGet(kLocalOp2);
        if (Op == 3U) { FE.I64Const(-1LL); FE.I64Xor(); FE.I64Const(0xFFFFFFFFULL); FE.I64And(); }
        FE.LocalSet(kLocalRes);
        FE.LocalGet(kLocalRes);
        Ctx.StoreR(Rd);
        if (S && !HasCond) Ctx.EmitLogicalFlags32();
        Ok = true;
      } else {
        Ctx.LoadR(Rn, PC, true); FE.LocalSet(kLocalOp1);
        bool IsAddSub = false, IsSub = false;
        const bool WriteRd = (Rd != 15U);
        if (Op == 0U) { FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64And(); Ok = true; }
        else if (Op == 1U) { FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64Const(-1LL); FE.I64Xor(); FE.I64And(); Ok = true; }
        else if (Op == 2U) { FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64Or(); Ok = true; }
        else if (Op == 3U) { FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64Const(-1LL); FE.I64Xor(); FE.I64Or(); Ok = true; }
        else if (Op == 4U) { FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64Xor(); Ok = true; }
        else if (Op == 8U || Op == 10U) { FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64Add(); IsAddSub = true; IsSub = false; Ok = true; }
        else if (Op == 13U) { FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64Sub(); IsAddSub = true; IsSub = true; Ok = true; }
        else if (Op == 14U) { FE.LocalGet(kLocalOp2); FE.LocalGet(kLocalOp1); FE.I64Sub(); IsAddSub = true; IsSub = true; Ok = true; }
        if (Ok) {
          FE.I64Const(0xFFFFFFFFULL); FE.I64And();
          FE.LocalSet(kLocalRes);
          if (WriteRd) { FE.LocalGet(kLocalRes); Ctx.StoreR(Rd); }
          if (S && !HasCond) {
            if (Op == 14U) {
              FE.LocalGet(kLocalOp1); FE.LocalSet(GuestGPRCache::kTemp0);
              FE.LocalGet(kLocalOp2); FE.LocalSet(kLocalOp1);
              FE.LocalGet(GuestGPRCache::kTemp0); FE.LocalSet(kLocalOp2);
            }
            if (IsAddSub) Ctx.EmitAddSubFlags32(IsSub);
            else Ctx.EmitLogicalFlags32();
          }
        }
      }
    } else if ((H0 & 0xFB50U) == 0xF240U && (H1 & 0x8000U) == 0U) { // MOVW / MOVT
      const bool IsTop = ((H0 >> 7) & 1U) != 0;
      const uint32_t Imm4 = H0 & 0xFU;
      const uint32_t I = (H0 >> 10) & 1U;
      const uint32_t Imm3 = (H1 >> 12) & 7U;
      const uint32_t Rd = (H1 >> 8) & 0xFU;
      const uint32_t Imm8 = H1 & 0xFFU;
      const uint32_t Imm16 = (Imm4 << 12) | (I << 11) | (Imm3 << 8) | Imm8;
      if (IsTop) {
        Ctx.LoadR(Rd, PC, true);
        FE.I64Const(0xFFFFULL);
        FE.I64And();
        FE.I64Const(static_cast<int64_t>(Imm16) << 16);
        FE.I64Or();
      } else {
        FE.I64Const(Imm16);
      }
      Ctx.StoreR(Rd);
      Ok = true;
    } else if ((H0 & 0xFA00U) == 0xF000U && (H1 & 0x8000U) == 0U) { // Data processing (modified immediate)
      const uint32_t Op = (H0 >> 5) & 0xFU;
      const bool S = ((H0 >> 4) & 1U) != 0;
      const uint32_t Rn = H0 & 0xFU;
      const uint32_t Rd = (H1 >> 8) & 0xFU;
      const uint32_t Imm12 = (((H0 >> 10) & 1U) << 11) | (((H1 >> 12) & 7U) << 8) | (H1 & 0xFFU);
      const uint32_t Imm = ThumbExpandImm(Imm12);
      if (Rn == 15U && (Op == 2U || Op == 3U)) { // MOV.W / MVN.W Rd, #imm
        const uint32_t V = (Op == 3U) ? ~Imm : Imm;
        LoadImm32(V);
        FE.LocalSet(kLocalRes);
        FE.LocalGet(kLocalRes);
        Ctx.StoreR(Rd);
        if (S && !HasCond) Ctx.EmitLogicalFlags32();
        Ok = true;
      } else {
        Ctx.LoadR(Rn, PC, true); FE.LocalSet(kLocalOp1);
        LoadImm32(Imm); FE.LocalSet(kLocalOp2);
        bool IsAddSub = false, IsSub = false, WriteRd = (Rd != 15U);
        if (Op == 0U) { FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64And(); } // AND / TST
        else if (Op == 1U) { FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64Const(-1LL); FE.I64Xor(); FE.I64And(); } // BIC
        else if (Op == 2U) { FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64Or(); } // ORR
        else if (Op == 4U) { FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64Xor(); } // EOR
        else if (Op == 8U || Op == 10U) { // ADD / CMN
          FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64Add();
          IsAddSub = true; IsSub = false;
        } else if (Op == 13U) { // SUB / CMP
          FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64Sub();
          IsAddSub = true; IsSub = true;
        } else if (Op == 14U) { // RSB
          FE.LocalGet(kLocalOp2); FE.LocalGet(kLocalOp1); FE.I64Sub();
          FE.LocalSet(kLocalRes);
          FE.LocalGet(kLocalRes);
          Ctx.StoreR(Rd);
          if (S && !HasCond) {
            FE.LocalGet(kLocalOp1); FE.LocalSet(GuestGPRCache::kTemp0);
            FE.LocalGet(kLocalOp2); FE.LocalSet(kLocalOp1);
            FE.LocalGet(GuestGPRCache::kTemp0); FE.LocalSet(kLocalOp2);
            Ctx.EmitAddSubFlags32(true);
          }
          Ok = true;
        } else {
          WriteRd = false;
        }
        if (!Ok && (Op == 0U || Op == 1U || Op == 2U || Op == 4U || Op == 8U || Op == 10U || Op == 13U)) {
          FE.I64Const(0xFFFFFFFFULL); FE.I64And();
          FE.LocalSet(kLocalRes);
          if (WriteRd) {
            FE.LocalGet(kLocalRes);
            Ctx.StoreR(Rd);
          }
          if (S && !HasCond) {
            if (IsAddSub) Ctx.EmitAddSubFlags32(IsSub);
            else Ctx.EmitLogicalFlags32();
          }
          Ok = true;
        }
      }
    } else if ((H0 & 0xFFE0U) == 0xFB00U && (H1 & 0x00E0U) == 0x0000U) { // MUL.W / MLA / MLS
      const uint32_t Rn = H0 & 0xFU;
      const uint32_t Ra = (H1 >> 12) & 0xFU;
      const uint32_t Rd = (H1 >> 8) & 0xFU;
      const uint32_t Rm = H1 & 0xFU;
      if ((H1 & 0xF0U) == 0x10U) { // MLS: Ra - Rn * Rm
        Ctx.LoadR(Ra, PC, true);
        Ctx.LoadR(Rn, PC, true);
        Ctx.LoadR(Rm, PC, true);
        FE.I64Mul();
        FE.I64Sub();
      } else {
        Ctx.LoadR(Rn, PC, true);
        Ctx.LoadR(Rm, PC, true);
        FE.I64Mul();
        if (Ra != 15U) {
          Ctx.LoadR(Ra, PC, true);
          FE.I64Add();
        }
      }
      Ctx.StoreR(Rd);
      Ok = true;
    } else if ((H0 & 0xFFD0U) == 0xFB80U && (H1 & 0x00F0U) == 0x0000U) { // SMULL / UMULL
      const bool IsUnsigned = ((H0 >> 5) & 1U) != 0;
      const uint32_t Rn = H0 & 0xFU;
      const uint32_t RdLo = (H1 >> 12) & 0xFU;
      const uint32_t RdHi = (H1 >> 8) & 0xFU;
      const uint32_t Rm = H1 & 0xFU;
      if (IsUnsigned) {
        Ctx.LoadR(Rn, PC, true);
        Ctx.LoadR(Rm, PC, true);
      } else {
        Ctx.LoadR(Rn, PC, true); FE.I32WrapI64(); FE.I64ExtendI32S();
        Ctx.LoadR(Rm, PC, true); FE.I32WrapI64(); FE.I64ExtendI32S();
      }
      FE.I64Mul();
      FE.LocalTee(kLocalRes);
      Ctx.StoreR(RdLo);
      FE.LocalGet(kLocalRes);
      FE.I64Const(32);
      FE.I64ShrU();
      Ctx.StoreR(RdHi);
      Ok = true;
    } else if ((H0 & 0xFFD0U) == 0xFB90U && (H1 & 0x00F0U) == 0x00F0U) { // SDIV / UDIV
      const bool IsUnsigned = ((H0 >> 5) & 1U) != 0;
      const uint32_t Rn = H0 & 0xFU;
      const uint32_t Rd = (H1 >> 8) & 0xFU;
      const uint32_t Rm = H1 & 0xFU;
      Ctx.LoadR(Rm, PC, true);
      FE.I64Eqz();
      FE.If();
      FE.I64Const(0);
      Ctx.StoreR(Rd);
      FE.Else();
      if (IsUnsigned) {
        Ctx.LoadR(Rn, PC, true);
        Ctx.LoadR(Rm, PC, true);
        FE.I64DivU();
      } else {
        Ctx.LoadR(Rn, PC, true); FE.I32WrapI64(); FE.I64ExtendI32S();
        Ctx.LoadR(Rm, PC, true); FE.I32WrapI64(); FE.I64ExtendI32S();
        FE.I64DivS();
      }
      Ctx.StoreR(Rd);
      FE.End();
      Ok = true;
    } else if ((H0 & 0xFF00U) == 0xF800U) { // Load/store single data item (T32)
      const uint32_t SizeBits = (H0 >> 5) & 3U;
      const uint32_t Bytes = (SizeBits == 0U) ? 1U : (SizeBits == 1U ? 2U : 4U);
      const bool IsSigned = ((H0 >> 8) & 1U) != 0; // wait: 0xF9xx is signed load
      const bool IsLoad = ((H0 >> 4) & 1U) != 0;
      const uint32_t Rn = H0 & 0xFU;
      const uint32_t Rt = (H1 >> 12) & 0xFU;
      const bool IsUImm12 = ((H0 >> 7) & 1U) != 0;
      if (IsUImm12) {
        const uint32_t Imm12 = H1 & 0xFFFU;
        if (Rn == 15U) {
          const uint64_t Base = (CleanPC + 4ULL) & ~3ULL;
          FE.I64Const(static_cast<int64_t>(Base + Imm12 - Ctx.GuestMemBaseVAddr));
        } else {
          Ctx.LoadR(Rn, PC, true);
          FE.I64Const(static_cast<int64_t>(Imm12) - static_cast<int64_t>(Ctx.GuestMemBaseVAddr));
          FE.I64Add();
        }
        FE.LocalSet(kLocalAddr);
        if (IsLoad) EmitLoadAtAddrLocal(Rt, Bytes, IsSigned);
        else EmitStoreAtAddrLocal(Rt, Bytes);
        Ok = true;
      } else if ((H1 & 0x0FC0U) == 0x0000U) { // Register offset shifted by imm2
        const uint32_t Rm = H1 & 0xFU;
        const uint32_t Shift = (H1 >> 4) & 3U;
        Ctx.LoadR(Rn, PC, true);
        Ctx.LoadR(Rm, PC, true);
        if (Shift != 0U) { FE.I64Const(Shift); FE.I64Shl(); }
        FE.I64Add();
        if (Ctx.GuestMemBaseVAddr != 0) {
          FE.I64Const(static_cast<int64_t>(Ctx.GuestMemBaseVAddr));
          FE.I64Sub();
        }
        FE.LocalSet(kLocalAddr);
        if (IsLoad) EmitLoadAtAddrLocal(Rt, Bytes, IsSigned);
        else EmitStoreAtAddrLocal(Rt, Bytes);
        Ok = true;
      }
    } else if (H0 == 0xE92DU || H0 == 0xE8BDU) { // PUSH.W / POP.W
      const bool IsPop = (H0 == 0xE8BDU);
      const uint32_t Mask = H1 & 0xFFFFU;
      const uint32_t Count = static_cast<uint32_t>(__builtin_popcount(Mask));
      if (!IsPop) {
        Ctx.LoadR(13, PC, true);
        FE.I64Const(static_cast<int64_t>(Count) * 4LL);
        FE.I64Sub();
        FE.LocalTee(kLocalOp1);
        Ctx.StoreR(13);
        uint32_t Idx = 0;
        for (uint32_t R = 0; R < 16; ++R) {
          if ((Mask & (1U << R)) == 0) continue;
          FE.LocalGet(kLocalOp1);
          FE.I64Const(static_cast<int64_t>(Idx) * 4LL - static_cast<int64_t>(Ctx.GuestMemBaseVAddr));
          FE.I64Add();
          Ctx.LoadR(R, PC, true);
          FE.I64Store32(0);
          ++Idx;
        }
      } else {
        Ctx.LoadR(13, PC, true);
        FE.LocalSet(kLocalOp1);
        uint32_t Idx = 0;
        bool LoadedPC = false;
        for (uint32_t R = 0; R < 16; ++R) {
          if ((Mask & (1U << R)) == 0) continue;
          FE.LocalGet(kLocalOp1);
          FE.I64Const(static_cast<int64_t>(Idx) * 4LL - static_cast<int64_t>(Ctx.GuestMemBaseVAddr));
          FE.I64Add();
          FE.I64Load32U(0);
          if (R == 15) {
            FE.LocalSet(GuestGPRCache::kTemp0);
            LoadedPC = true;
          } else {
            Ctx.StoreR(R);
          }
          ++Idx;
        }
        FE.LocalGet(kLocalOp1);
        FE.I64Const(static_cast<int64_t>(Count) * 4LL);
        FE.I64Add();
        Ctx.StoreR(13);
        if (LoadedPC) {
          Ctx.FlushFlags();
          EmitIndirectBranchExit(FE, Ctx.Cache, GuestGPRCache::kTemp0, GuestGPRCache::kTempI32, Ctx.Imports);
        }
      }
      Ok = true;
    }
  }

  if (HasCond) {
    FE.End();
  }
  return Ok;
}

A32ScannedBlock ScanThumbBlock(const uint8_t* Mem,
                               size_t MemSize,
                               uint64_t BaseVAddr,
                               uint64_t StartPC,
                               const WasmJitOptions& Opts) {
  A32ScannedBlock Block {};
  Block.StartPC = StartPC;
  Block.IsThumb = true;
  uint64_t PC = StartPC;
  uint8_t ITState = 0; // low 4 bits = mask, high 4 bits = firstcond
  for (uint32_t I = 0; I < Opts.MaxBlockInsns; ++I) {
    uint16_t H0 = 0;
    if (!ReadGuestU16(Mem, MemSize, BaseVAddr, PC, H0)) {
      Block.Term.FallthroughPC = PC;
      break;
    }
    uint32_t Word = H0;
    uint8_t Width = 2;
    if (IsThumb32Prefix(H0)) {
      uint16_t H1 = 0;
      if (!ReadGuestU16(Mem, MemSize, BaseVAddr, (PC & ~1ULL) + 2ULL, H1)) {
        Block.Term.FallthroughPC = PC;
        break;
      }
      Word = (static_cast<uint32_t>(H0) << 16) | H1;
      Width = 4;
    }
    uint8_t Cond = 14;
    if ((ITState & 0xFU) != 0) {
      Cond = (ITState >> 4) & 0xFU;
      if ((ITState & 0x7U) == 0) {
        ITState = 0;
      } else {
        ITState = static_cast<uint8_t>((ITState & 0xE0U) | ((ITState << 1) & 0x1FU));
      }
    }
    if (Width == 2 && (H0 & 0xFF00U) == 0xBF00U && (H0 & 0xFU) != 0U) {
      ITState = static_cast<uint8_t>(H0 & 0xFFU);
    }

    Block.Insns.push_back(Word);
    Block.ThumbWidths.push_back(Width);
    Block.ThumbConds.push_back(Cond);

    const auto Term = ClassifyThumb(Word, Width, PC);
    if (Term.Type == A32Term::Kind::CondBranch || Term.Type == A32Term::Kind::UncondBranch) {
      if (Opts.EnableInlineLoops && Term.TargetPC == StartPC && !Term.IsLink) {
        Block.HasIntraLoop = true;
        if (Term.Type == A32Term::Kind::CondBranch) {
          PC = ((PC & ~1ULL) + Width) | 1ULL;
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
    PC = ((PC & ~1ULL) + Width) | 1ULL;
    if (I + 1 == Opts.MaxBlockInsns) {
      Block.Term.Type = A32Term::Kind::Normal;
      Block.Term.FallthroughPC = PC;
    }
  }
  return Block;
}

A32ScannedBlock ScanA32Block(const uint8_t* Mem,
                             size_t MemSize,
                             uint64_t BaseVAddr,
                             uint64_t StartPC,
                             const WasmJitOptions& Opts) {
  if ((StartPC & 1ULL) != 0) {
    return ScanThumbBlock(Mem, MemSize, BaseVAddr, StartPC, Opts);
  }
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

bool TryEmitA32BulkMemLoop(A32EmitCtx& Ctx, const A32ScannedBlock& Block) {
  if (!Block.HasIntraLoop || Block.IsThumb) return false;
  const size_t TotalN = Block.Insns.size();
  const size_t N = (TotalN >= 4 && (Block.Insns[3] & 0xFF000000U) == 0x1A000000U) ? 4
                 : (TotalN >= 3 && (Block.Insns[2] & 0xFF000000U) == 0x1A000000U) ? 3
                 : 0;
  if (N == 0) return false;
  const uint32_t BrInsn = Block.Insns[N - 1];
  const uint32_t SubsInsn = Block.Insns[N - 2];
  const uint64_t BrPC = Block.StartPC + (N - 1) * 4ULL;
  const uint64_t TargetPC = static_cast<uint64_t>(static_cast<int64_t>(BrPC) + SignExtend(Bits(BrInsn, 23, 0), 24) * 4 + 8);
  if (TargetPC != Block.StartPC) return false;
  // SUBS Rcnt, Rcnt, #1: cond=E, 001 0010 1 Rn Rd 0000 00000001
  if ((SubsInsn & 0xFFF00FFFU) != 0xE2500001U) return false;
  const uint32_t CntReg = Bits(SubsInsn, 15, 12);
  if (CntReg >= 13 || CntReg != Bits(SubsInsn, 19, 16)) return false;

  auto MatchPostIdx = [](uint32_t Insn, bool& IsLoad, uint32_t& ElemBytes, uint32_t& Rn, uint32_t& Rt) -> bool {
    if ((Insn & 0xFF300000U) != 0xE4100000U && (Insn & 0xFF300000U) != 0xE4000000U) return false;
    if (Bit(Insn, 24) || !Bit(Insn, 23) || Bit(Insn, 21)) return false;
    IsLoad = Bit(Insn, 20);
    ElemBytes = Bit(Insn, 22) ? 1U : 4U;
    if (Bits(Insn, 11, 0) != ElemBytes) return false;
    Rn = Bits(Insn, 19, 16);
    Rt = Bits(Insn, 15, 12);
    return Rn < 13 && Rt < 13;
  };

  if (N == 4) {
    bool L1 = false, L2 = false;
    uint32_t E1 = 0, E2 = 0, SrcReg = 0, DstReg = 0, Rt1 = 0, Rt2 = 0;
    if (!MatchPostIdx(Block.Insns[0], L1, E1, SrcReg, Rt1) || !L1) return false;
    if (!MatchPostIdx(Block.Insns[1], L2, E2, DstReg, Rt2) || L2) return false;
    if (E1 != E2 || Rt1 != Rt2) return false;
    if (SrcReg == DstReg || SrcReg == CntReg || DstReg == CntReg || Rt1 == SrcReg || Rt1 == DstReg || Rt1 == CntReg) return false;
    EmitWasmBulkMemCopy(Ctx.FE, Ctx.Cache, DstReg, SrcReg, CntReg, E1, Ctx.GuestMemBaseVAddr, GuestGPRCache::kTemp0);
    Ctx.EmitBranchTo(BrPC + 4ULL);
    return true;
  } else {
    bool L = false;
    uint32_t ElemBytes = 0, DstReg = 0, Rt = 0;
    if (!MatchPostIdx(Block.Insns[0], L, ElemBytes, DstReg, Rt) || L || ElemBytes != 1U) return false;
    if (DstReg == CntReg || Rt == DstReg || Rt == CntReg) return false;
    EmitWasmBulkMemFill(Ctx.FE, Ctx.Cache, DstReg, Rt, CntReg, 1U, Ctx.GuestMemBaseVAddr, GuestGPRCache::kTemp0);
    Ctx.EmitBranchTo(BrPC + 4ULL);
    return true;
  }
}

bool TryEmitA32FusedCmpSelect(A32EmitCtx& Ctx,
                              const std::vector<uint32_t>& Insns,
                              size_t& Index,
                              uint64_t& PC) {
  if (Index + 1 >= Insns.size()) return false;
  const uint32_t CmpInsn = Insns[Index];
  const uint32_t MovInsn = Insns[Index + 1];
  // Unconditional CMP Rn, #imm or Rm (cond=E, opcode=1010, S=1, Rd=0)
  if ((CmpInsn & 0xFDF0F000U) != 0xE1500000U) return false;
  if (!Bit(CmpInsn, 25) && (Bit(CmpInsn, 7) || Bit(CmpInsn, 4))) return false;
  if (!Bit(CmpInsn, 25) && Bits(CmpInsn, 11, 4) != 0) return false; // unshifted Rm
  // Conditional MOVcc Rd, Rm/#imm (cond < 14, opcode=1101, S=0)
  const uint32_t Cond = Bits(MovInsn, 31, 28);
  if (Cond == 6 || Cond == 7 || Cond >= 14) return false;
  if ((MovInsn & 0x0DF00000U) != 0x01A00000U) return false;
  if (!Bit(MovInsn, 25) && Bits(MovInsn, 11, 4) != 0) return false;
  const uint32_t Rd = Bits(MovInsn, 15, 12);
  if (Rd >= 15) return false;

  // Verify NZCV is dead after MOVcc (followed by unconditional S=1 data-proc or CMP/TST in block)
  bool FlagsDead = false;
  for (size_t K = Index + 2; K < Insns.size(); ++K) {
    const uint32_t F = Insns[K];
    if (Bits(F, 31, 28) != 14U) break; // conditional read
    if (Bits(F, 27, 26) == 0 && !(Bit(F, 25) == 0 && Bit(F, 7) && Bit(F, 4)) && Bit(F, 20)) {
      FlagsDead = true;
      break;
    }
    if ((F & 0x0F000000U) == 0x0A000000U) break;
  }
  if (!FlagsDead) return false;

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

  const bool SignedCond = (Cond >= 10 && Cond <= 13);
  const uint32_t Rn = Bits(CmpInsn, 19, 16);
  auto& FE = Ctx.FE;
  auto LoadCmpVal = [&](uint32_t R) {
    Ctx.LoadR(R, PC, false);
    if (SignedCond) { FE.I32WrapI64(); FE.I64ExtendI32S(); }
  };
  auto LoadMovTrue = [&]() {
    if (Bit(MovInsn, 25)) {
      const uint32_t Rot = Bits(MovInsn, 11, 8) * 2;
      FE.I64Const(Ror32(Bits(MovInsn, 7, 0), Rot));
    } else {
      Ctx.LoadR(Bits(MovInsn, 3, 0), PC + 4, false);
    }
  };
  EmitWasmFusedCmpSelect(
      FE, AccelCond, false,
      [&]() { LoadCmpVal(Rn); },
      [&]() {
        if (Bit(CmpInsn, 25)) {
          const uint32_t V = Ror32(Bits(CmpInsn, 7, 0), Bits(CmpInsn, 11, 8) * 2);
          FE.I64Const(SignedCond ? static_cast<int64_t>(static_cast<int32_t>(V)) : static_cast<int64_t>(V));
        } else {
          LoadCmpVal(Bits(CmpInsn, 3, 0));
        }
      },
      LoadMovTrue,
      [&]() { Ctx.LoadR(Rd, PC + 4, false); });
  Ctx.StoreR(Rd);
  ++Index;
  PC += 8;
  return true;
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

  if (TryEmitA32BulkMemLoop(Ctx, Block)) {
    return FE.FinishAndTake();
  }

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
    if (!Block.IsThumb && TryEmitA32FusedCmpSelect(Ctx, Block.Insns, I, PC)) {
      continue;
    }
    const uint32_t Insn = Block.Insns[I];
    const uint8_t Width = Block.IsThumb ? Block.ThumbWidths[I] : 4;
    const uint8_t TCond = Block.IsThumb ? Block.ThumbConds[I] : 14;
    const auto Term = Block.IsThumb ? ClassifyThumb(Insn, Width, PC) : ClassifyA32(Insn, PC);
    const bool Emitted = Block.IsThumb
        ? EmitThumbInstruction(Ctx, Insn, Width, TCond, PC, Block.HasIntraLoop)
        : EmitA32Instruction(Ctx, Insn, PC, Block.HasIntraLoop);
    if (!Emitted) {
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
      Ctx.EmitBranchTo(Term.FallthroughPC);
      Terminated = true;
      break;
    }
    PC = Block.IsThumb ? (((PC & ~1ULL) + Width) | 1ULL) : (PC + 4ULL);
  }

  if (TryEmitA32BulkMemLoop(Ctx, Block)) {
    return FE.FinishAndTake();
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
  const auto Block = ScanA32Block(GuestMem, GuestMemSize, GuestMemBaseVAddr, EntryPC, Opts);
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
  OutBlock.EntryPC = EntryPC;
  OutBlock.EndPC = (EntryPC & ~1ULL) + Block.Insns.size() * (Block.IsThumb ? 2ULL : 4ULL);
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
    const uint64_t MinBytes = (PC & 1ULL) ? 2ULL : 4ULL;
    if (Clean >= GuestMemBaseVAddr && IsExecutablePC(Clean, Opts) &&
        (Clean - GuestMemBaseVAddr) + MinBytes <= GuestMemSize) {
      if (Visited.insert(PC).second) Queue.push_back(PC);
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
    for (size_t I = 0; I < Scanned.Insns.size(); ++I) {
      const uint32_t Insn = Scanned.Insns[I];
      const uint8_t Width = Scanned.IsThumb ? Scanned.ThumbWidths[I] : 4;
      const auto Term = Scanned.IsThumb ? ClassifyThumb(Insn, Width, CurPC) : ClassifyA32(Insn, CurPC);
      if (Term.Type == A32Term::Kind::CondBranch) {
        Enqueue(Term.TargetPC);
        Enqueue(Term.FallthroughPC);
      } else if (Term.Type == A32Term::Kind::UncondBranch) {
        Enqueue(Term.TargetPC);
        if (Scanned.IsThumb ? Term.IsLink : Bit(Insn, 24)) Enqueue(Term.FallthroughPC);
      }
      CurPC = Scanned.IsThumb ? (((CurPC & ~1ULL) + Width) | 1ULL) : (CurPC + 4ULL);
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
    if (B.StartPC == EntryPC) Builder.ExportFunction(FuncIdx, "run");
    char ExportName[32];
    std::snprintf(ExportName, sizeof(ExportName), "b_%llx", static_cast<unsigned long long>(B.StartPC));
    Builder.ExportFunction(FuncIdx, ExportName);
    TotalInsns += B.Insns.size();
    BlockPCs.push_back(B.StartPC);
  }

  auto Finalized = Builder.Finalize();
  OutProgram = CompiledWasmProgram{};
  OutProgram.Arch = GuestArch::ARM32;
  OutProgram.EntryPC = EntryPC;
  OutProgram.TotalInsns = TotalInsns;
  OutProgram.BlockPCs = std::move(BlockPCs);
  OutProgram.PCToFuncIndex = std::move(PCToFunc);
  OutProgram.WasmModuleBytes.assign(Finalized.begin(), Finalized.end());
  return true;
}

} // namespace Wafex::MultiArch
