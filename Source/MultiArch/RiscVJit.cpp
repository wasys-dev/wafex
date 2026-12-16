// SPDX-License-Identifier: MIT
#include "RiscVJit.h"
#include "WasmAccelIR.h"

#include <array>
#include <cstdio>
#include <cstring>
#include <deque>
#include <unordered_set>

namespace Wafex::MultiArch {
namespace {

constexpr uint32_t kLocalOp1 = GuestGPRCache::kFirstArchLocal;
constexpr uint32_t kLocalOp2 = GuestGPRCache::kFirstArchLocal + 1;
constexpr uint32_t kLocalAddr = GuestGPRCache::kFirstArchLocal + 2;
constexpr uint32_t kNumExtraI64 = 3;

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

uint64_t VecFieldOffset(uint32_t Reg) noexcept {
  return offsetof(MultiArchGuestState, Vec) + static_cast<uint64_t>(Reg & 31U) * 16ULL;
}

bool ReadGuestU16(const uint8_t* Mem, size_t MemSize, uint64_t BaseVAddr, uint64_t PC, uint16_t& Out) noexcept {
  if (PC < BaseVAddr || (PC & 1U) != 0) return false;
  const uint64_t Off = PC - BaseVAddr;
  if (Off + 2 > MemSize) return false;
  std::memcpy(&Out, Mem + Off, 2);
  return true;
}

bool ReadGuestU32(const uint8_t* Mem, size_t MemSize, uint64_t BaseVAddr, uint64_t PC, uint32_t& Out) noexcept {
  if (PC < BaseVAddr || (PC & 1U) != 0) return false;
  const uint64_t Off = PC - BaseVAddr;
  if (Off + 4 > MemSize) return false;
  std::memcpy(&Out, Mem + Off, 4);
  return true;
}

bool DecodeRVInsn(const uint8_t* Mem,
                  size_t MemSize,
                  uint64_t BaseVAddr,
                  uint64_t PC,
                  bool Is64,
                  uint32_t& OutInsn,
                  uint32_t& OutLen) noexcept {
  uint16_t Lo = 0;
  if (!ReadGuestU16(Mem, MemSize, BaseVAddr, PC, Lo)) return false;
  if ((Lo & 3U) != 3U) {
    OutInsn = ExpandRVC16(Lo, Is64);
    OutLen = 2;
    return OutInsn != 0;
  }
  uint32_t Full = 0;
  if (!ReadGuestU32(Mem, MemSize, BaseVAddr, PC, Full)) return false;
  OutInsn = Full;
  OutLen = 4;
  return true;
}

struct RVTerm {
  enum class Kind : uint8_t { Normal, CondBranch, UncondJump, IndirectJump, Syscall };
  Kind Type {Kind::Normal};
  uint64_t TargetPC {0};
  uint64_t FallthroughPC {0};
};

RVTerm ClassifyRV(uint32_t Insn, uint64_t PC, uint32_t Len) noexcept {
  RVTerm Out {};
  Out.FallthroughPC = PC + Len;
  const uint32_t Opcode = Insn & 0x7FU;
  if (Opcode == 0x6FU) { // JAL
    const uint32_t Imm =
      (Bit(Insn, 31) ? 0x100000U : 0U) | (Bits(Insn, 19, 12) << 12) |
      (Bit(Insn, 20) ? 0x800U : 0U) | (Bits(Insn, 30, 21) << 1);
    Out.Type = RVTerm::Kind::UncondJump;
    Out.TargetPC = static_cast<uint64_t>(static_cast<int64_t>(PC) + SignExtend(Imm, 21));
    return Out;
  }
  if (Opcode == 0x67U) { // JALR
    Out.Type = RVTerm::Kind::IndirectJump;
    return Out;
  }
  if (Opcode == 0x63U) { // BRANCH
    const uint32_t Imm =
      (Bit(Insn, 31) ? 0x1000U : 0U) | (Bit(Insn, 7) ? 0x800U : 0U) |
      (Bits(Insn, 30, 25) << 5) | (Bits(Insn, 11, 8) << 1);
    Out.Type = RVTerm::Kind::CondBranch;
    Out.TargetPC = static_cast<uint64_t>(static_cast<int64_t>(PC) + SignExtend(Imm, 13));
    return Out;
  }
  if (Insn == 0x00000073U) { // ECALL
    Out.Type = RVTerm::Kind::Syscall;
    return Out;
  }
  return Out;
}

struct RVEmitCtx {
  CodeEmitter::FunctionEmitter& FE;
  GuestGPRCache& Cache;
  const MultiArchModuleImports& Imports;
  const std::unordered_map<uint64_t, uint32_t>* PCToFunc;
  uint64_t GuestMemBaseVAddr;
  uint64_t BlockStartPC;
  bool Is64;

  uint32_t StateLocal() const noexcept { return Cache.StateLocal(); }

  void LoadX(uint32_t Reg) {
    if (Reg == 0) {
      FE.I64Const(0);
      return;
    }
    Cache.Get(Reg);
    if (!Is64) {
      FE.I32WrapI64();
      FE.I64ExtendI32S();
    }
  }

  void LoadXU32(uint32_t Reg) {
    if (Reg == 0) {
      FE.I64Const(0);
      return;
    }
    Cache.Get(Reg);
    FE.I64Const(0xFFFFFFFFULL);
    FE.I64And();
  }

  void StoreX(uint32_t Reg) {
    if (Reg == 0) {
      FE.Drop();
      return;
    }
    if (!Is64) {
      FE.I32WrapI64();
      FE.I64ExtendI32S();
    }
    Cache.Set(Reg);
  }

  void EmitAddr(uint32_t Rs1, int64_t Imm) {
    if (Is64) LoadX(Rs1);
    else LoadXU32(Rs1);
    const int64_t Net = Imm - static_cast<int64_t>(GuestMemBaseVAddr);
    if (Net != 0) {
      FE.I64Const(Net);
      FE.I64Add();
    }
  }
};

bool EmitRVInstruction(RVEmitCtx& Ctx, uint32_t Insn, uint64_t PC, uint32_t Len, bool InLoopWrapper) {
  auto& FE = Ctx.FE;
  const uint32_t Opcode = Insn & 0x7FU;
  const uint32_t Rd = Bits(Insn, 11, 7);
  const uint32_t Funct3 = Bits(Insn, 14, 12);
  const uint32_t Rs1 = Bits(Insn, 19, 15);
  const uint32_t Rs2 = Bits(Insn, 24, 20);
  const uint32_t Funct7 = Bits(Insn, 31, 25);

  if (Opcode == 0x37U) { // LUI
    FE.I64Const(SignExtend(Insn & 0xFFFFF000U, 32));
    Ctx.StoreX(Rd);
    return true;
  }
  if (Opcode == 0x17U) { // AUIPC
    const int64_t Imm = SignExtend(Insn & 0xFFFFF000U, 32);
    FE.I64Const(static_cast<int64_t>(PC) + Imm);
    Ctx.StoreX(Rd);
    return true;
  }
  if (Opcode == 0x6FU) { // JAL
    const uint32_t Imm =
      (Bit(Insn, 31) ? 0x100000U : 0U) | (Bits(Insn, 19, 12) << 12) |
      (Bit(Insn, 20) ? 0x800U : 0U) | (Bits(Insn, 30, 21) << 1);
    const uint64_t Target = static_cast<uint64_t>(static_cast<int64_t>(PC) + SignExtend(Imm, 21));
    FE.I64Const(static_cast<int64_t>(PC + Len));
    Ctx.StoreX(Rd);
    if (Rd == 0 && InLoopWrapper && Target == Ctx.BlockStartPC) {
      FE.Br(0);
      return true;
    }
    EmitDirectBranchExit(FE, Ctx.Cache, Target, Ctx.PCToFunc, Ctx.Imports.ResolveBlockFunc);
    return true;
  }
  if (Opcode == 0x67U) { // JALR
    const int64_t Imm = SignExtend(Bits(Insn, 31, 20), 12);
    Ctx.LoadX(Rs1);
    if (Imm != 0) {
      FE.I64Const(Imm);
      FE.I64Add();
    }
    FE.I64Const(~1ULL);
    FE.I64And();
    if (!Ctx.Is64) {
      FE.I64Const(0xFFFFFFFFULL);
      FE.I64And();
    }
    FE.LocalSet(GuestGPRCache::kTemp0);
    FE.I64Const(static_cast<int64_t>(PC + Len));
    Ctx.StoreX(Rd);
    EmitIndirectBranchExit(FE, Ctx.Cache, GuestGPRCache::kTemp0, GuestGPRCache::kTempI32, Ctx.Imports);
    return true;
  }
  if (Opcode == 0x63U) { // BRANCH
    const uint32_t Imm =
      (Bit(Insn, 31) ? 0x1000U : 0U) | (Bit(Insn, 7) ? 0x800U : 0U) |
      (Bits(Insn, 30, 25) << 5) | (Bits(Insn, 11, 8) << 1);
    const uint64_t Target = static_cast<uint64_t>(static_cast<int64_t>(PC) + SignExtend(Imm, 13));
    const bool Unsigned = (Funct3 == 6 || Funct3 == 7);
    if (Unsigned && !Ctx.Is64) {
      Ctx.LoadXU32(Rs1);
      Ctx.LoadXU32(Rs2);
    } else {
      Ctx.LoadX(Rs1);
      Ctx.LoadX(Rs2);
    }
    switch (Funct3) {
      case 0: FE.I64Eq(); break;
      case 1: FE.I64Ne(); break;
      case 4: FE.I64LtS(); break;
      case 5: FE.I64GeS(); break;
      case 6: FE.I64LtU(); break;
      case 7: FE.I64GeU(); break;
      default: return false;
    }
    if (InLoopWrapper && Target == Ctx.BlockStartPC) {
      FE.BrIf(0);
      return true;
    }
    FE.If();
    EmitDirectBranchExit(FE, Ctx.Cache, Target, Ctx.PCToFunc, Ctx.Imports.ResolveBlockFunc);
    FE.End();
    return true;
  }
  if (Opcode == 0x03U) { // LOAD
    const int64_t Imm = SignExtend(Bits(Insn, 31, 20), 12);
    Ctx.EmitAddr(Rs1, Imm);
    switch (Funct3) {
      case 0: FE.I64Load8S(0); break;
      case 1: FE.I64Load16S(0); break;
      case 2: FE.I64Load32S(0); break;
      case 3: if (!Ctx.Is64) return false; FE.I64Load(0); break;
      case 4: FE.I64Load8U(0); break;
      case 5: FE.I64Load16U(0); break;
      case 6: if (!Ctx.Is64) return false; FE.I64Load32U(0); break;
      default: return false;
    }
    Ctx.StoreX(Rd);
    return true;
  }
  if (Opcode == 0x23U) { // STORE
    const int64_t Imm = SignExtend((Bits(Insn, 31, 25) << 5) | Rd, 12);
    Ctx.EmitAddr(Rs1, Imm);
    Ctx.LoadX(Rs2);
    switch (Funct3) {
      case 0: FE.I64Store8(0); break;
      case 1: FE.I64Store16(0); break;
      case 2: FE.I64Store32(0); break;
      case 3: if (!Ctx.Is64) return false; FE.I64Store(0); break;
      default: return false;
    }
    return true;
  }
  if (Opcode == 0x13U) { // OP-IMM
    const int64_t Imm = SignExtend(Bits(Insn, 31, 20), 12);
    const uint32_t Shamt = Ctx.Is64 ? Bits(Insn, 25, 20) : Bits(Insn, 24, 20);
    switch (Funct3) {
      case 0: Ctx.LoadX(Rs1); FE.I64Const(Imm); FE.I64Add(); break;
      case 2: Ctx.LoadX(Rs1); FE.I64Const(Imm); FE.I64LtS(); FE.I64ExtendI32U(); break;
      case 3:
        if (!Ctx.Is64) { Ctx.LoadXU32(Rs1); FE.I64Const(static_cast<uint32_t>(Imm)); }
        else { Ctx.LoadX(Rs1); FE.I64Const(Imm); }
        FE.I64LtU(); FE.I64ExtendI32U(); break;
      case 4: Ctx.LoadX(Rs1); FE.I64Const(Imm); FE.I64Xor(); break;
      case 6: Ctx.LoadX(Rs1); FE.I64Const(Imm); FE.I64Or(); break;
      case 7: Ctx.LoadX(Rs1); FE.I64Const(Imm); FE.I64And(); break;
      case 1: Ctx.LoadX(Rs1); FE.I64Const(Shamt); FE.I64Shl(); break;
      case 5:
        if (Bit(Insn, 30)) {
          Ctx.LoadX(Rs1);
          FE.I64Const(Shamt);
          FE.I64ShrS();
        } else {
          if (Ctx.Is64) Ctx.LoadX(Rs1); else Ctx.LoadXU32(Rs1);
          FE.I64Const(Shamt);
          FE.I64ShrU();
        }
        break;
      default: return false;
    }
    Ctx.StoreX(Rd);
    return true;
  }
  if (Opcode == 0x1BU && Ctx.Is64) { // OP-IMM-32
    const int64_t Imm = SignExtend(Bits(Insn, 31, 20), 12);
    const uint32_t Shamt = Bits(Insn, 24, 20);
    Ctx.LoadX(Rs1);
    switch (Funct3) {
      case 0: FE.I64Const(Imm); FE.I64Add(); break;
      case 1: FE.I64Const(Shamt); FE.I64Shl(); break;
      case 5:
        if (Bit(Insn, 30)) {
          FE.I32WrapI64(); FE.I64ExtendI32S();
          FE.I64Const(Shamt); FE.I64ShrS();
        } else {
          FE.I64Const(0xFFFFFFFFULL); FE.I64And();
          FE.I64Const(Shamt); FE.I64ShrU();
        }
        break;
      default: return false;
    }
    FE.I32WrapI64();
    FE.I64ExtendI32S();
    Ctx.StoreX(Rd);
    return true;
  }
  if (Opcode == 0x33U) { // OP (RV64I/32I + M extension)
    if (Funct7 == 0x01U) { // M extension
      const uint64_t ShiftMask = Ctx.Is64 ? 63ULL : 31ULL;
      (void)ShiftMask;
      switch (Funct3) {
        case 0: // MUL
          Ctx.LoadX(Rs1); Ctx.LoadX(Rs2); FE.I64Mul();
          Ctx.StoreX(Rd); return true;
        case 1: // MULH
        case 2: // MULHSU
        case 3: { // MULHU
          if (!Ctx.Is64) {
            if (Funct3 == 3) { Ctx.LoadXU32(Rs1); Ctx.LoadXU32(Rs2); }
            else if (Funct3 == 2) { Ctx.LoadX(Rs1); Ctx.LoadXU32(Rs2); }
            else { Ctx.LoadX(Rs1); Ctx.LoadX(Rs2); }
            FE.I64Mul();
            FE.I64Const(32);
            FE.I64ShrU();
            Ctx.StoreX(Rd);
            return true;
          }
          // RV64 64x64->128 high 64 bits
          Ctx.LoadX(Rs1); FE.LocalSet(kLocalOp1);
          Ctx.LoadX(Rs2); FE.LocalSet(kLocalOp2);
          FE.LocalGet(kLocalOp1); FE.I64Const(0xFFFFFFFFULL); FE.I64And();
          FE.LocalGet(kLocalOp2); FE.I64Const(0xFFFFFFFFULL); FE.I64And();
          FE.I64Mul();
          FE.I64Const(32); FE.I64ShrU();
          FE.LocalGet(kLocalOp1); FE.I64Const(32); FE.I64ShrU();
          FE.LocalGet(kLocalOp2); FE.I64Const(0xFFFFFFFFULL); FE.I64And();
          FE.I64Mul();
          FE.I64Add();
          FE.LocalTee(kLocalAddr);
          FE.I64Const(0xFFFFFFFFULL); FE.I64And();
          FE.LocalGet(kLocalOp1); FE.I64Const(0xFFFFFFFFULL); FE.I64And();
          FE.LocalGet(kLocalOp2); FE.I64Const(32); FE.I64ShrU();
          FE.I64Mul();
          FE.I64Add();
          FE.I64Const(32); FE.I64ShrU();
          FE.LocalGet(kLocalAddr); FE.I64Const(32); FE.I64ShrU();
          FE.I64Add();
          FE.LocalGet(kLocalOp1); FE.I64Const(32); FE.I64ShrU();
          FE.LocalGet(kLocalOp2); FE.I64Const(32); FE.I64ShrU();
          FE.I64Mul();
          FE.I64Add();
          if (Funct3 == 1 || Funct3 == 2) {
            FE.LocalTee(kLocalAddr);
            FE.LocalGet(kLocalOp1); FE.I64Const(0); FE.I64LtS();
            FE.If();
            FE.LocalGet(kLocalAddr); FE.LocalGet(kLocalOp2); FE.I64Sub(); FE.LocalSet(kLocalAddr);
            FE.End();
            if (Funct3 == 1) {
              FE.LocalGet(kLocalOp2); FE.I64Const(0); FE.I64LtS();
              FE.If();
              FE.LocalGet(kLocalAddr); FE.LocalGet(kLocalOp1); FE.I64Sub(); FE.LocalSet(kLocalAddr);
              FE.End();
            }
            FE.LocalGet(kLocalAddr);
          }
          Ctx.StoreX(Rd);
          return true;
        }
        case 4: // DIV
        case 5: // DIVU
        case 6: // REM
        case 7: { // REMU
          const bool Unsigned = (Funct3 == 5 || Funct3 == 7);
          const bool IsRem = (Funct3 == 6 || Funct3 == 7);
          if (Unsigned && !Ctx.Is64) { Ctx.LoadXU32(Rs1); FE.LocalSet(kLocalOp1); Ctx.LoadXU32(Rs2); FE.LocalSet(kLocalOp2); }
          else { Ctx.LoadX(Rs1); FE.LocalSet(kLocalOp1); Ctx.LoadX(Rs2); FE.LocalSet(kLocalOp2); }
          FE.LocalGet(kLocalOp2); FE.I64Eqz();
          FE.If();
          if (IsRem) FE.LocalGet(kLocalOp1);
          else FE.I64Const(-1LL);
          Ctx.StoreX(Rd);
          FE.Else();
          if (!Unsigned) {
            const int64_t IntMin = Ctx.Is64 ? INT64_MIN : static_cast<int64_t>(INT32_MIN);
            FE.LocalGet(kLocalOp1); FE.I64Const(IntMin); FE.I64Eq();
            FE.LocalGet(kLocalOp2); FE.I64Const(-1LL); FE.I64Eq();
            FE.I32And();
            FE.If();
            FE.I64Const(IsRem ? 0LL : IntMin);
            Ctx.StoreX(Rd);
            FE.Else();
            FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2);
            if (IsRem) FE.I64RemS(); else FE.I64DivS();
            Ctx.StoreX(Rd);
            FE.End();
          } else {
            FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2);
            if (IsRem) FE.I64RemU(); else FE.I64DivU();
            Ctx.StoreX(Rd);
          }
          FE.End();
          return true;
        }
        default: return false;
      }
    }
    const uint64_t ShiftMask = Ctx.Is64 ? 63ULL : 31ULL;
    switch (Funct3) {
      case 0:
        Ctx.LoadX(Rs1); Ctx.LoadX(Rs2);
        if (Bit(Insn, 30)) FE.I64Sub(); else FE.I64Add();
        break;
      case 1:
        Ctx.LoadX(Rs1); Ctx.LoadX(Rs2); FE.I64Const(static_cast<int64_t>(ShiftMask)); FE.I64And(); FE.I64Shl();
        break;
      case 2:
        Ctx.LoadX(Rs1); Ctx.LoadX(Rs2); FE.I64LtS(); FE.I64ExtendI32U();
        break;
      case 3:
        if (!Ctx.Is64) { Ctx.LoadXU32(Rs1); Ctx.LoadXU32(Rs2); }
        else { Ctx.LoadX(Rs1); Ctx.LoadX(Rs2); }
        FE.I64LtU(); FE.I64ExtendI32U();
        break;
      case 4: Ctx.LoadX(Rs1); Ctx.LoadX(Rs2); FE.I64Xor(); break;
      case 5:
        if (Bit(Insn, 30)) {
          Ctx.LoadX(Rs1); Ctx.LoadX(Rs2); FE.I64Const(static_cast<int64_t>(ShiftMask)); FE.I64And(); FE.I64ShrS();
        } else {
          if (Ctx.Is64) Ctx.LoadX(Rs1); else Ctx.LoadXU32(Rs1);
          Ctx.LoadX(Rs2); FE.I64Const(static_cast<int64_t>(ShiftMask)); FE.I64And(); FE.I64ShrU();
        }
        break;
      case 6: Ctx.LoadX(Rs1); Ctx.LoadX(Rs2); FE.I64Or(); break;
      case 7: Ctx.LoadX(Rs1); Ctx.LoadX(Rs2); FE.I64And(); break;
      default: return false;
    }
    Ctx.StoreX(Rd);
    return true;
  }
  if (Opcode == 0x3BU && Ctx.Is64) { // OP-32 (RV64W + M-W)
    if (Funct7 == 0x01U) {
      if (Funct3 == 0) { // MULW
        Ctx.LoadX(Rs1); Ctx.LoadX(Rs2); FE.I64Mul();
        FE.I32WrapI64(); FE.I64ExtendI32S(); Ctx.StoreX(Rd); return true;
      }
      if (Funct3 >= 4 && Funct3 <= 7) { // DIVW, DIVUW, REMW, REMUW
        const bool IsUnsigned = (Funct3 & 1U) != 0;
        const bool IsRem = (Funct3 >= 6U);
        Ctx.LoadX(Rs2);
        FE.I32WrapI64();
        FE.I32Eqz();
        FE.If();
        if (IsRem) {
          if (IsUnsigned) Ctx.LoadXU32(Rs1);
          else { Ctx.LoadX(Rs1); FE.I32WrapI64(); FE.I64ExtendI32S(); }
        } else {
          FE.I64Const(-1LL);
        }
        FE.I32WrapI64(); FE.I64ExtendI32S();
        Ctx.StoreX(Rd);
        FE.Else();
        if (IsUnsigned) {
          Ctx.LoadXU32(Rs1);
          Ctx.LoadXU32(Rs2);
          if (IsRem) FE.I64RemU(); else FE.I64DivU();
        } else {
          Ctx.LoadX(Rs1); FE.I32WrapI64(); FE.I64ExtendI32S();
          Ctx.LoadX(Rs2); FE.I32WrapI64(); FE.I64ExtendI32S();
          FE.LocalTee(kLocalOp2);
          FE.I64Const(-1LL);
          FE.I64Eq();
          FE.If();
          FE.Drop();
          if (IsRem) FE.I64Const(0);
          else { Ctx.LoadX(Rs1); FE.I32WrapI64(); FE.I64ExtendI32S(); }
          FE.Else();
          FE.LocalGet(kLocalOp2);
          if (IsRem) FE.I64RemS(); else FE.I64DivS();
          FE.End();
        }
        FE.I32WrapI64(); FE.I64ExtendI32S();
        Ctx.StoreX(Rd);
        FE.End();
        return true;
      }
      return false;
    }
    switch (Funct3) {
      case 0:
        Ctx.LoadX(Rs1); Ctx.LoadX(Rs2);
        if (Bit(Insn, 30)) FE.I64Sub(); else FE.I64Add();
        break;
      case 1:
        Ctx.LoadX(Rs1); Ctx.LoadX(Rs2); FE.I64Const(31); FE.I64And(); FE.I64Shl();
        break;
      case 5:
        if (Bit(Insn, 30)) {
          Ctx.LoadX(Rs1); FE.I32WrapI64(); FE.I64ExtendI32S();
          Ctx.LoadX(Rs2); FE.I64Const(31); FE.I64And(); FE.I64ShrS();
        } else {
          Ctx.LoadXU32(Rs1);
          Ctx.LoadX(Rs2); FE.I64Const(31); FE.I64And(); FE.I64ShrU();
        }
        break;
      default: return false;
    }
    FE.I32WrapI64();
    FE.I64ExtendI32S();
    Ctx.StoreX(Rd);
    return true;
  }
  if (Opcode == 0x2FU) { // Atomic (LR/SC/AMOSWAP/AMOADD...)
    const uint32_t Funct5 = Bits(Insn, 31, 27);
    FE.AtomicFence();
    Ctx.EmitAddr(Rs1, 0);
    FE.LocalSet(kLocalAddr);
    if (Funct5 == 2) { // LR
      FE.LocalGet(kLocalAddr);
      if (Funct3 == 2) FE.I64Load32S(0); else FE.I64Load(0);
      FE.LocalTee(kLocalOp1);
      FE.LocalGet(Ctx.StateLocal()); FE.LocalGet(kLocalAddr); FE.I64Store(offsetof(MultiArchGuestState, ExclusiveAddr));
      FE.LocalGet(Ctx.StateLocal()); FE.I32Const(1); FE.I32Store(offsetof(MultiArchGuestState, ExclusiveValid));
      FE.LocalGet(kLocalOp1);
      Ctx.StoreX(Rd);
      return true;
    }
    if (Funct5 == 3) { // SC
      FE.LocalGet(Ctx.StateLocal()); FE.I32Load(offsetof(MultiArchGuestState, ExclusiveValid));
      FE.If();
      FE.LocalGet(kLocalAddr); Ctx.LoadX(Rs2);
      if (Funct3 == 2) FE.I64Store32(0); else FE.I64Store(0);
      FE.I64Const(0); Ctx.StoreX(Rd);
      FE.LocalGet(Ctx.StateLocal()); FE.I32Const(0); FE.I32Store(offsetof(MultiArchGuestState, ExclusiveValid));
      FE.Else();
      FE.I64Const(1); Ctx.StoreX(Rd);
      FE.End();
      return true;
    }
    // AMO
    FE.LocalGet(kLocalAddr);
    if (Funct3 == 2) FE.I64Load32S(0); else FE.I64Load(0);
    FE.LocalSet(kLocalOp1);
    Ctx.LoadX(Rs2);
    FE.LocalSet(kLocalOp2);
    FE.LocalGet(kLocalAddr);
    if (Funct5 == 1) { FE.LocalGet(kLocalOp2); } // AMOSWAP
    else if (Funct5 == 0) { FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64Add(); } // AMOADD
    else if (Funct5 == 4) { FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64Xor(); }
    else if (Funct5 == 12) { FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64And(); }
    else if (Funct5 == 8) { FE.LocalGet(kLocalOp1); FE.LocalGet(kLocalOp2); FE.I64Or(); }
    else return false;
    if (Funct3 == 2) FE.I64Store32(0); else FE.I64Store(0);
    FE.LocalGet(kLocalOp1);
    Ctx.StoreX(Rd);
    FE.AtomicFence();
    return true;
  }
  if (Opcode == 0x0FU) { // FENCE
    FE.AtomicFence();
    return true;
  }
  if (Insn == 0x00000073U) { // ECALL: a7=x17 nr, a0..a5=x10..x15 args, a0=x10 ret
    EmitWasmFastInlineSyscall(
        FE, Ctx.Cache, Ctx.Is64 ? GuestArch::RISCV64 : GuestArch::RISCV32, 17, 10, PC + Len,
        [&]() {
          FE.LocalGet(Ctx.StateLocal()); FE.LocalGet(GuestGPRCache::kTemp0); FE.I64Store(offsetof(MultiArchGuestState, SyscallNr));
          for (uint32_t I = 0; I < 6; ++I) {
            FE.LocalGet(Ctx.StateLocal());
            Ctx.LoadX(10 + I);
            FE.I64Store(offsetof(MultiArchGuestState, SyscallArgs) + static_cast<uint64_t>(I) * 8);
          }
          EmitSyscallInvocation(FE, Ctx.Cache, PC + Len, Ctx.Imports);
          FE.LocalGet(Ctx.StateLocal());
          FE.I64Load(offsetof(MultiArchGuestState, SyscallRet));
          Ctx.StoreX(10);
        });
    return true;
  }
  if (Opcode == 0x07U) { // FLW / FLD
    const int64_t Imm = SignExtend(Bits(Insn, 31, 20), 12);
    Ctx.EmitAddr(Rs1, Imm);
    FE.LocalSet(kLocalAddr);
    FE.LocalGet(Ctx.StateLocal());
    FE.LocalGet(kLocalAddr);
    if (Funct3 == 2) { FE.I32Load(0); FE.I32Store(VecFieldOffset(Rd)); }
    else if (Funct3 == 3) { FE.I64Load(0); FE.I64Store(VecFieldOffset(Rd)); }
    else return false;
    return true;
  }
  if (Opcode == 0x27U) { // FSW / FSD
    const int64_t Imm = SignExtend((Bits(Insn, 31, 25) << 5) | Rd, 12);
    Ctx.EmitAddr(Rs1, Imm);
    FE.LocalSet(kLocalAddr);
    FE.LocalGet(kLocalAddr);
    FE.LocalGet(Ctx.StateLocal());
    if (Funct3 == 2) { FE.I32Load(VecFieldOffset(Rs2)); FE.I32Store(0); }
    else if (Funct3 == 3) { FE.I64Load(VecFieldOffset(Rs2)); FE.I64Store(0); }
    else return false;
    return true;
  }
  if (Opcode == 0x53U) { // OP-FP (FADD/FSUB/FMUL/FDIV/FSQRT/FMV/FEQ/FLT/FLE)
    const uint32_t Fmt = Bits(Insn, 26, 25); // 0=S, 1=D
    const uint32_t FOp = Bits(Insn, 31, 27);
    if (Fmt <= 1 && FOp <= 3) {
      FE.LocalGet(Ctx.StateLocal());
      FE.LocalGet(Ctx.StateLocal());
      if (Fmt == 0) { FE.I32Load(VecFieldOffset(Rs1)); FE.F32ReinterpretI32(); }
      else { FE.I64Load(VecFieldOffset(Rs1)); FE.F64ReinterpretI64(); }
      FE.LocalGet(Ctx.StateLocal());
      if (Fmt == 0) { FE.I32Load(VecFieldOffset(Rs2)); FE.F32ReinterpretI32(); }
      else { FE.I64Load(VecFieldOffset(Rs2)); FE.F64ReinterpretI64(); }
      if (Fmt == 0) {
        if (FOp == 0) FE.F32Add(); else if (FOp == 1) FE.F32Sub(); else if (FOp == 2) FE.F32Mul(); else FE.F32Div();
        FE.I32ReinterpretF32(); FE.I32Store(VecFieldOffset(Rd));
      } else {
        if (FOp == 0) FE.F64Add(); else if (FOp == 1) FE.F64Sub(); else if (FOp == 2) FE.F64Mul(); else FE.F64Div();
        FE.I64ReinterpretF64(); FE.I64Store(VecFieldOffset(Rd));
      }
      return true;
    }
    if (Fmt <= 1 && FOp == 0x14U) { // FEQ/FLT/FLE
      FE.LocalGet(Ctx.StateLocal());
      if (Fmt == 0) { FE.I32Load(VecFieldOffset(Rs1)); FE.F32ReinterpretI32(); }
      else { FE.I64Load(VecFieldOffset(Rs1)); FE.F64ReinterpretI64(); }
      FE.LocalGet(Ctx.StateLocal());
      if (Fmt == 0) { FE.I32Load(VecFieldOffset(Rs2)); FE.F32ReinterpretI32(); }
      else { FE.I64Load(VecFieldOffset(Rs2)); FE.F64ReinterpretI64(); }
      if (Fmt == 0) {
        if (Funct3 == 2) FE.F32Eq(); else if (Funct3 == 1) FE.F32Lt(); else FE.F32Le();
      } else {
        if (Funct3 == 2) FE.F64Eq(); else if (Funct3 == 1) FE.F64Lt(); else FE.F64Le();
      }
      FE.I64ExtendI32U();
      Ctx.StoreX(Rd);
      return true;
    }
    if (Fmt <= 1 && FOp == 0x1CU) { // FMV.X.W / FMV.X.D
      FE.LocalGet(Ctx.StateLocal());
      if (Fmt == 0) FE.I64Load32S(VecFieldOffset(Rs1)); else FE.I64Load(VecFieldOffset(Rs1));
      Ctx.StoreX(Rd);
      return true;
    }
    if (Fmt <= 1 && FOp == 0x1EU) { // FMV.W.X / FMV.D.X
      FE.LocalGet(Ctx.StateLocal());
      Ctx.LoadX(Rs1);
      if (Fmt == 0) FE.I64Store32(VecFieldOffset(Rd)); else FE.I64Store(VecFieldOffset(Rd));
      return true;
    }
  }
  return false;
}

struct RVScannedInsn {
  uint64_t PC {0};
  uint32_t Insn {0};
  uint32_t Len {4};
};

struct RVScannedBlock {
  uint64_t StartPC {0};
  std::vector<RVScannedInsn> Insns;
  RVTerm Term {};
  bool HasIntraLoop {false};
};

RVScannedBlock ScanRVBlock(const uint8_t* Mem,
                           size_t MemSize,
                           uint64_t BaseVAddr,
                           uint64_t StartPC,
                           bool Is64,
                           const WasmJitOptions& Opts) {
  RVScannedBlock Block {};
  Block.StartPC = StartPC;
  uint64_t PC = StartPC;
  for (uint32_t I = 0; I < Opts.MaxBlockInsns; ++I) {
    uint32_t Insn = 0, Len = 4;
    if (!DecodeRVInsn(Mem, MemSize, BaseVAddr, PC, Is64, Insn, Len)) {
      Block.Term.FallthroughPC = PC;
      break;
    }
    Block.Insns.push_back(RVScannedInsn{PC, Insn, Len});
    const auto Term = ClassifyRV(Insn, PC, Len);
    if (Term.Type == RVTerm::Kind::CondBranch || Term.Type == RVTerm::Kind::UncondJump) {
      if (Opts.EnableInlineLoops && Term.TargetPC == StartPC &&
          (Term.Type == RVTerm::Kind::CondBranch || Bits(Insn, 11, 7) == 0)) {
        Block.HasIntraLoop = true;
        if (Term.Type == RVTerm::Kind::CondBranch) {
          PC += Len;
          continue;
        }
      }
      Block.Term = Term;
      break;
    }
    if (Term.Type == RVTerm::Kind::IndirectJump) {
      Block.Term = Term;
      break;
    }
    PC += Len;
    if (I + 1 == Opts.MaxBlockInsns) {
      Block.Term.Type = RVTerm::Kind::Normal;
      Block.Term.FallthroughPC = PC;
    }
  }
  return Block;
}

bool TryEmitRVBulkMemLoop(RVEmitCtx& Ctx, const RVScannedBlock& Block) {
  if (!Block.HasIntraLoop) return false;
  const size_t TotalN = Block.Insns.size();
  const size_t N = (TotalN >= 6 && (Block.Insns[5].Insn & 0x0000707FU) == 0x00001063U && Bits(Block.Insns[5].Insn, 24, 20) == 0) ? 6
                 : (TotalN >= 4 && (Block.Insns[3].Insn & 0x0000707FU) == 0x00001063U && Bits(Block.Insns[3].Insn, 24, 20) == 0) ? 4
                 : 0;
  if (N == 0) return false;

  const uint32_t BrInsn = Block.Insns[N - 1].Insn;
  const uint32_t DecInsn = Block.Insns[N - 2].Insn;
  const uint32_t CntReg = Bits(BrInsn, 19, 15);
  if (CntReg == 0) return false;
  const auto BrTerm = ClassifyRV(BrInsn, Block.Insns[N - 1].PC, Block.Insns[N - 1].Len);
  if (BrTerm.TargetPC != Block.StartPC) return false;
  const uint64_t FallthroughPC = Block.Insns[N - 1].PC + Block.Insns[N - 1].Len;

  // ADDI Cnt, Cnt, -1
  if ((DecInsn & 0xFFF0707FU) != 0xFFF00013U) return false;
  if (Bits(DecInsn, 11, 7) != CntReg || Bits(DecInsn, 19, 15) != CntReg) return false;

  auto MatchAddi = [](uint32_t Insn, uint32_t& Reg, int64_t& Imm) -> bool {
    if ((Insn & 0x0000707FU) != 0x00000013U) return false;
    Reg = Bits(Insn, 11, 7);
    if (Reg == 0 || Reg != Bits(Insn, 19, 15)) return false;
    Imm = SignExtend(Bits(Insn, 31, 20), 12);
    return true;
  };

  if (N == 6) {
    const uint32_t Ld = Block.Insns[0].Insn;
    const uint32_t St = Block.Insns[1].Insn;
    if ((Ld & 0xFFF0007FU) != 0x00000003U || (St & 0xFE000FFFU) != 0x00000023U) return false;
    const uint32_t LdF3 = Bits(Ld, 14, 12);
    const uint32_t StF3 = Bits(St, 14, 12);
    uint32_t ElemBytes = 0;
    if ((LdF3 == 4 || LdF3 == 0) && StF3 == 0) ElemBytes = 1;
    else if ((LdF3 == 2 || LdF3 == 6) && StF3 == 2) ElemBytes = 4;
    else if (LdF3 == 3 && StF3 == 3 && Ctx.Is64) ElemBytes = 8;
    else return false;

    const uint32_t SrcReg = Bits(Ld, 19, 15);
    const uint32_t ValReg = Bits(Ld, 11, 7);
    const uint32_t DstReg = Bits(St, 19, 15);
    const uint32_t StVal = Bits(St, 24, 20);
    if (ValReg == 0 || ValReg != StVal) return false;
    uint32_t Inc1 = 0, Inc2 = 0;
    int64_t Imm1 = 0, Imm2 = 0;
    if (!MatchAddi(Block.Insns[2].Insn, Inc1, Imm1) || !MatchAddi(Block.Insns[3].Insn, Inc2, Imm2)) return false;
    if (Imm1 != static_cast<int64_t>(ElemBytes) || Imm2 != static_cast<int64_t>(ElemBytes)) return false;
    if (!((Inc1 == SrcReg && Inc2 == DstReg) || (Inc1 == DstReg && Inc2 == SrcReg))) return false;
    if (SrcReg == DstReg || SrcReg == CntReg || DstReg == CntReg || ValReg == SrcReg || ValReg == DstReg || ValReg == CntReg) return false;

    EmitWasmBulkMemCopy(Ctx.FE, Ctx.Cache, DstReg, SrcReg, CntReg, ElemBytes, Ctx.GuestMemBaseVAddr, GuestGPRCache::kTemp0);
    EmitDirectBranchExit(Ctx.FE, Ctx.Cache, FallthroughPC, Ctx.PCToFunc, Ctx.Imports.ResolveBlockFunc);
    return true;
  } else {
    const uint32_t St = Block.Insns[0].Insn;
    if ((St & 0xFE000FFFU) != 0x00000023U) return false;
    const uint32_t StF3 = Bits(St, 14, 12);
    const uint32_t ValReg = Bits(St, 24, 20);
    const uint32_t DstReg = Bits(St, 19, 15);
    uint32_t ElemBytes = 0;
    if (StF3 == 0) ElemBytes = 1;
    else if (StF3 == 2 && ValReg == 0) ElemBytes = 4;
    else if (StF3 == 3 && ValReg == 0 && Ctx.Is64) ElemBytes = 8;
    else return false;

    uint32_t IncReg = 0;
    int64_t Imm = 0;
    if (!MatchAddi(Block.Insns[1].Insn, IncReg, Imm) || IncReg != DstReg || Imm != static_cast<int64_t>(ElemBytes)) return false;
    if (DstReg == CntReg || ValReg == DstReg || ValReg == CntReg) return false;

    EmitWasmBulkMemFill(Ctx.FE, Ctx.Cache, DstReg, ValReg == 0 ? UINT32_MAX : ValReg, CntReg, ElemBytes, Ctx.GuestMemBaseVAddr, GuestGPRCache::kTemp0);
    EmitDirectBranchExit(Ctx.FE, Ctx.Cache, FallthroughPC, Ctx.PCToFunc, Ctx.Imports.ResolveBlockFunc);
    return true;
  }
}

bool TryEmitRVRotate(RVEmitCtx& Ctx, const std::vector<RVScannedInsn>& Insns, size_t& Index, uint64_t& NextPC) {
  if (Index + 2 >= Insns.size()) return false;
  const uint32_t I0 = Insns[Index].Insn;
  const uint32_t I1 = Insns[Index + 1].Insn;
  const uint32_t I2 = Insns[Index + 2].Insn;
  // Match SRLI t, src, k; SLLI t2, src, (W-k); OR dst, t, t2 (with t != src, t2 != src, dst == t or t2)
  const uint32_t Width = Ctx.Is64 ? 64U : 32U;
  auto IsShiftImm = [&](uint32_t Insn, uint32_t F3, uint32_t& Rd, uint32_t& Rs1, uint32_t& Sh) -> bool {
    if ((Insn & 0x0000707FU) != (0x00000013U | (F3 << 12))) return false;
    if (Ctx.Is64 && Bits(Insn, 31, 26) != 0) return false;
    if (!Ctx.Is64 && Bits(Insn, 31, 25) != 0) return false;
    Rd = Bits(Insn, 11, 7);
    Rs1 = Bits(Insn, 19, 15);
    Sh = Ctx.Is64 ? Bits(Insn, 25, 20) : Bits(Insn, 24, 20);
    return Rd != 0 && Rs1 != 0 && Sh > 0 && Sh < Width;
  };
  uint32_t Rd0 = 0, Rs0 = 0, Sh0 = 0, Rd1 = 0, Rs1 = 0, Sh1 = 0;
  if (!IsShiftImm(I0, 5, Rd0, Rs0, Sh0) || !IsShiftImm(I1, 1, Rd1, Rs1, Sh1)) return false;
  if (Rs0 != Rs1 || Rd0 == Rd1 || Rd0 == Rs0 || Rd1 == Rs0 || Sh0 + Sh1 != Width) return false;
  // OR dst, Rd0, Rd1 (or Rd1, Rd0)
  if ((I2 & 0xFE00707FU) != 0x00006033U) return false;
  const uint32_t OrRd = Bits(I2, 11, 7);
  const uint32_t OrA = Bits(I2, 19, 15);
  const uint32_t OrB = Bits(I2, 24, 20);
  if (!((OrA == Rd0 && OrB == Rd1) || (OrA == Rd1 && OrB == Rd0))) return false;
  if (OrRd != Rd0 && OrRd != Rd1) return false;

  Ctx.LoadX(Rs0);
  Ctx.FE.I64Const(static_cast<int64_t>(Sh0));
  EmitWasmNativeBitOp(Ctx.FE, WasmAccelBitOp::Rotr, Ctx.Is64);
  Ctx.StoreX(OrRd);
  NextPC = Insns[Index + 2].PC + Insns[Index + 2].Len;
  Index += 2;
  return true;
}

fextl::vector<uint8_t> EmitRVBlockBody(const RVScannedBlock& Block,
                                       uint64_t BaseVAddr,
                                       bool Is64,
                                       const MultiArchModuleImports& Imports,
                                       const std::unordered_map<uint64_t, uint32_t>* PCToFunc) {
  auto Locals = GuestGPRCache::MakeBaseLocals(kNumExtraI64, 0);
  CodeEmitter::FunctionEmitter FE({CodeEmitter::ValType::I64}, std::move(Locals),
                                  CodeEmitter::FunctionEmitter::LocalLayout::FirstUse);
  GuestGPRCache Cache(FE, 0);
  RVEmitCtx Ctx{FE, Cache, Imports, PCToFunc, BaseVAddr, Block.StartPC, Is64};

  if (TryEmitRVBulkMemLoop(Ctx, Block)) {
    return FE.FinishAndTake();
  }

  if (Block.HasIntraLoop) {
    std::array<bool, 32> UsedRegs {};
    for (const auto& S : Block.Insns) {
      UsedRegs[Bits(S.Insn, 11, 7)] = true;
      UsedRegs[Bits(S.Insn, 19, 15)] = true;
      UsedRegs[Bits(S.Insn, 24, 20)] = true;
    }
    for (uint32_t R = 1; R < 32; ++R) {
      if (UsedRegs[R]) {
        Cache.Get(R);
        FE.Drop();
      }
    }
    FE.Loop();
  }

  bool Terminated = false;
  uint64_t NextPC = Block.StartPC;
  for (size_t I = 0; I < Block.Insns.size(); ++I) {
    if (TryEmitRVRotate(Ctx, Block.Insns, I, NextPC)) {
      continue;
    }
    const auto& S = Block.Insns[I];
    const auto Term = ClassifyRV(S.Insn, S.PC, S.Len);
    if (!EmitRVInstruction(Ctx, S.Insn, S.PC, S.Len, Block.HasIntraLoop)) {
      Cache.FlushAll();
      FE.LocalGet(0); FE.I64Const(static_cast<int64_t>(S.PC)); FE.I64Store(offsetof(MultiArchGuestState, TrapPC));
      FE.LocalGet(0); FE.I32Const(static_cast<int32_t>(S.Insn)); FE.I32Store(offsetof(MultiArchGuestState, TrapInsn));
      FE.LocalGet(0); FE.I32Const(static_cast<int32_t>(MultiArchExitReason::Unimplemented)); FE.I32Store(offsetof(MultiArchGuestState, ExitReason));
      FE.I64Const(static_cast<int64_t>(MultiArchExitReason::Unimplemented));
      FE.Return();
      Terminated = true;
      break;
    }
    if ((Term.Type == RVTerm::Kind::UncondJump && !(Block.HasIntraLoop && Term.TargetPC == Block.StartPC && Bits(S.Insn, 11, 7) == 0)) ||
        Term.Type == RVTerm::Kind::IndirectJump) {
      Terminated = true;
      break;
    }
    if (I + 1 == Block.Insns.size() && Term.Type == RVTerm::Kind::CondBranch &&
        !(Block.HasIntraLoop && Term.TargetPC == Block.StartPC)) {
      EmitDirectBranchExit(FE, Cache, S.PC + S.Len, PCToFunc, Imports.ResolveBlockFunc);
      Terminated = true;
      break;
    }
    NextPC = S.PC + S.Len;
  }

  if (TryEmitRVBulkMemLoop(Ctx, Block)) {
    return FE.FinishAndTake();
  }

  if (Block.HasIntraLoop) {
    FE.End();
    if (Terminated) FE.I64Const(0);
  }
  if (!Terminated) {
    EmitDirectBranchExit(FE, Cache, NextPC, PCToFunc, Imports.ResolveBlockFunc);
  }
  return FE.FinishAndTake();
}

} // namespace

uint32_t ExpandRVC16(uint16_t Insn, bool Is64Bit) noexcept {
  const uint32_t Op = Insn & 3U;
  const uint32_t Funct3 = (Insn >> 13) & 7U;
  const uint32_t Rd = (Insn >> 7) & 0x1FU;
  const uint32_t Rs2 = (Insn >> 2) & 0x1FU;
  const uint32_t RdP = 8U + ((Insn >> 2) & 7U);
  const uint32_t Rs1P = 8U + ((Insn >> 7) & 7U);
  auto EncI = [](uint32_t Imm, uint32_t Rs1, uint32_t F3, uint32_t RdR, uint32_t Opc) {
    return ((Imm & 0xFFFU) << 20) | (Rs1 << 15) | (F3 << 12) | (RdR << 7) | Opc;
  };
  auto EncS = [](uint32_t Imm, uint32_t Rs2R, uint32_t Rs1, uint32_t F3, uint32_t Opc) {
    return (((Imm >> 5) & 0x7FU) << 25) | (Rs2R << 20) | (Rs1 << 15) | (F3 << 12) | ((Imm & 0x1FU) << 7) | Opc;
  };
  auto EncR = [](uint32_t F7, uint32_t Rs2R, uint32_t Rs1, uint32_t F3, uint32_t RdR, uint32_t Opc) {
    return (F7 << 25) | (Rs2R << 20) | (Rs1 << 15) | (F3 << 12) | (RdR << 7) | Opc;
  };

  if (Op == 0) {
    if (Funct3 == 0) { // C.ADDI4SPN
      uint32_t Imm = (((Insn >> 11) & 3U) << 4) | (((Insn >> 7) & 0xFU) << 6) |
                     (((Insn >> 6) & 1U) << 2) | (((Insn >> 5) & 1U) << 3);
      return Imm == 0 ? 0U : EncI(Imm, 2, 0, RdP, 0x13U);
    }
    if (Funct3 == 2) { // C.LW
      uint32_t Imm = (((Insn >> 10) & 7U) << 3) | (((Insn >> 6) & 1U) << 2) | (((Insn >> 5) & 1U) << 6);
      return EncI(Imm, Rs1P, 2, RdP, 0x03U);
    }
    if (Funct3 == 3 && Is64Bit) { // C.LD
      uint32_t Imm = (((Insn >> 10) & 7U) << 3) | (((Insn >> 5) & 3U) << 6);
      return EncI(Imm, Rs1P, 3, RdP, 0x03U);
    }
    if (Funct3 == 6) { // C.SW
      uint32_t Imm = (((Insn >> 10) & 7U) << 3) | (((Insn >> 6) & 1U) << 2) | (((Insn >> 5) & 1U) << 6);
      return EncS(Imm, RdP, Rs1P, 2, 0x23U);
    }
    if (Funct3 == 7 && Is64Bit) { // C.SD
      uint32_t Imm = (((Insn >> 10) & 7U) << 3) | (((Insn >> 5) & 3U) << 6);
      return EncS(Imm, RdP, Rs1P, 3, 0x23U);
    }
    return 0;
  }

  if (Op == 1) {
    uint32_t Imm6 = (((Insn >> 12) & 1U) << 5) | ((Insn >> 2) & 0x1FU);
    if (Imm6 & 0x20U) Imm6 |= 0xFFFFFFC0U;
    if (Funct3 == 0) return EncI(Imm6, Rd, 0, Rd, 0x13U); // C.NOP / C.ADDI
    if (Funct3 == 1 && Is64Bit) return EncI(Imm6, Rd, 0, Rd, 0x1BU); // C.ADDIW
    if (Funct3 == 2) return EncI(Imm6, 0, 0, Rd, 0x13U); // C.LI
    if (Funct3 == 3) {
      if (Rd == 2) { // C.ADDI16SP
        int32_t Imm = (((Insn >> 12) & 1U) ? -512 : 0) | (((Insn >> 3) & 3U) << 7) |
                      (((Insn >> 5) & 1U) << 6) | (((Insn >> 2) & 1U) << 5) | (((Insn >> 6) & 1U) << 4);
        return EncI(static_cast<uint32_t>(Imm), 2, 0, 2, 0x13U);
      }
      return (Imm6 << 12) | (Rd << 7) | 0x37U; // C.LUI
    }
    if (Funct3 == 4) {
      uint32_t Sub = (Insn >> 10) & 3U;
      if (Sub == 0) return EncI(Imm6 & 0x3FU, Rs1P, 5, Rs1P, 0x13U); // C.SRLI
      if (Sub == 1) return EncI(0x400U | (Imm6 & 0x3FU), Rs1P, 5, Rs1P, 0x13U); // C.SRAI
      if (Sub == 2) return EncI(Imm6, Rs1P, 7, Rs1P, 0x13U); // C.ANDI
      uint32_t F2 = (Insn >> 5) & 3U;
      bool Bit12 = ((Insn >> 12) & 1U) != 0;
      if (!Bit12) {
        if (F2 == 0) return EncR(0x20U, RdP, Rs1P, 0, Rs1P, 0x33U); // C.SUB
        if (F2 == 1) return EncR(0x00U, RdP, Rs1P, 4, Rs1P, 0x33U); // C.XOR
        if (F2 == 2) return EncR(0x00U, RdP, Rs1P, 6, Rs1P, 0x33U); // C.OR
        return EncR(0x00U, RdP, Rs1P, 7, Rs1P, 0x33U);              // C.AND
      } else if (Is64Bit) {
        if (F2 == 0) return EncR(0x20U, RdP, Rs1P, 0, Rs1P, 0x3BU); // C.SUBW
        if (F2 == 1) return EncR(0x00U, RdP, Rs1P, 0, Rs1P, 0x3BU); // C.ADDW
      }
      return 0;
    }
    if (Funct3 == 5 || (Funct3 == 1 && !Is64Bit)) { // C.J / C.JAL
      int32_t Imm = (((Insn >> 12) & 1U) ? -2048 : 0) | (((Insn >> 8) & 1U) << 10) |
                    (((Insn >> 9) & 3U) << 8) | (((Insn >> 6) & 1U) << 7) |
                    (((Insn >> 7) & 1U) << 6) | (((Insn >> 2) & 1U) << 5) |
                    (((Insn >> 11) & 1U) << 4) | (((Insn >> 3) & 7U) << 1);
      uint32_t Link = (Funct3 == 1) ? 1U : 0U;
      uint32_t U = static_cast<uint32_t>(Imm);
      return (((U >> 20) & 1U) << 31) | (((U >> 1) & 0x3FFU) << 21) |
             (((U >> 11) & 1U) << 20) | (((U >> 12) & 0xFFU) << 12) | (Link << 7) | 0x6FU;
    }
    if (Funct3 == 6 || Funct3 == 7) { // C.BEQZ / C.BNEZ
      int32_t Imm = (((Insn >> 12) & 1U) ? -256 : 0) | (((Insn >> 5) & 3U) << 6) |
                    (((Insn >> 2) & 1U) << 5) | (((Insn >> 10) & 3U) << 3) | (((Insn >> 3) & 3U) << 1);
      uint32_t U = static_cast<uint32_t>(Imm);
      return (((U >> 12) & 1U) << 31) | (((U >> 5) & 0x3FU) << 25) |
             (Rs1P << 15) | ((Funct3 == 7 ? 1U : 0U) << 12) |
             (((U >> 1) & 0xFU) << 8) | (((U >> 11) & 1U) << 7) | 0x63U;
    }
    return 0;
  }

  if (Op == 2) {
    uint32_t Shamt = (((Insn >> 12) & 1U) << 5) | ((Insn >> 2) & 0x1FU);
    if (Funct3 == 0) return EncI(Shamt, Rd, 1, Rd, 0x13U); // C.SLLI
    if (Funct3 == 2 && Rd != 0) { // C.LWSP
      uint32_t Imm = (((Insn >> 12) & 1U) << 5) | (((Insn >> 4) & 7U) << 2) | (((Insn >> 2) & 3U) << 6);
      return EncI(Imm, 2, 2, Rd, 0x03U);
    }
    if (Funct3 == 3 && Is64Bit && Rd != 0) { // C.LDSP
      uint32_t Imm = (((Insn >> 12) & 1U) << 5) | (((Insn >> 5) & 3U) << 3) | (((Insn >> 2) & 7U) << 6);
      return EncI(Imm, 2, 3, Rd, 0x03U);
    }
    if (Funct3 == 4) {
      bool Bit12 = ((Insn >> 12) & 1U) != 0;
      if (!Bit12) {
        if (Rs2 == 0) return EncI(0, Rd, 0, 0, 0x67U); // C.JR
        return EncR(0, Rs2, 0, 0, Rd, 0x33U);         // C.MV
      } else {
        if (Rd == 0 && Rs2 == 0) return 0x00100073U;   // C.EBREAK
        if (Rs2 == 0) return EncI(0, Rd, 0, 1, 0x67U); // C.JALR
        return EncR(0, Rs2, Rd, 0, Rd, 0x33U);         // C.ADD
      }
    }
    if (Funct3 == 6) { // C.SWSP
      uint32_t Imm = (((Insn >> 9) & 0xFU) << 2) | (((Insn >> 7) & 3U) << 6);
      return EncS(Imm, Rs2, 2, 2, 0x23U);
    }
    if (Funct3 == 7 && Is64Bit) { // C.SDSP
      uint32_t Imm = (((Insn >> 10) & 7U) << 3) | (((Insn >> 7) & 7U) << 6);
      return EncS(Imm, Rs2, 2, 3, 0x23U);
    }
  }
  return 0;
}

bool CompileRiscVBlock(GuestArch Arch,
                       const uint8_t* GuestMem,
                       size_t GuestMemSize,
                       uint64_t GuestMemBaseVAddr,
                       uint64_t EntryPC,
                       CompiledWasmBlock& OutBlock,
                       const WasmJitOptions& Opts,
                       std::string* ErrorOut) {
  if (Arch != GuestArch::RISCV64 && Arch != GuestArch::RISCV32) {
    if (ErrorOut) *ErrorOut = "Invalid RISC-V GuestArch";
    return false;
  }
  const bool Is64 = (Arch == GuestArch::RISCV64);
  const auto Block = ScanRVBlock(GuestMem, GuestMemSize, GuestMemBaseVAddr, EntryPC, Is64, Opts);
  if (Block.Insns.empty()) {
    if (ErrorOut) *ErrorOut = "No readable RISC-V instructions";
    return false;
  }
  CodeEmitter::ModuleBuilder Builder;
  const auto Imports = InitMultiArchModule(Builder, Opts);
  const uint32_t FuncIdx = Builder.AddFunction(Imports.BlockTypeIdx);
  const auto Body = EmitRVBlockBody(Block, GuestMemBaseVAddr, Is64, Imports, nullptr);
  Builder.SetCodeBody(FuncIdx, CodeEmitter::WasmFunctionBody{Body.data(), Body.size()});
  Builder.ExportFunction(FuncIdx, "run");

  auto Finalized = Builder.Finalize();
  OutBlock = CompiledWasmBlock{};
  OutBlock.EntryPC = EntryPC;
  OutBlock.EndPC = Block.Insns.back().PC + Block.Insns.back().Len;
  OutBlock.InsnCount = static_cast<uint32_t>(Block.Insns.size());
  OutBlock.WasmModuleBytes.assign(Finalized.begin(), Finalized.end());
  return true;
}

bool CompileRiscVRegion(GuestArch Arch,
                        const uint8_t* GuestMem,
                        size_t GuestMemSize,
                        uint64_t GuestMemBaseVAddr,
                        uint64_t EntryPC,
                        const std::vector<uint64_t>& ExtraSeeds,
                        CompiledWasmProgram& OutProgram,
                        const WasmJitOptions& Opts,
                        std::string* ErrorOut) {
  if (Arch != GuestArch::RISCV64 && Arch != GuestArch::RISCV32) {
    if (ErrorOut) *ErrorOut = "Invalid RISC-V GuestArch";
    return false;
  }
  const bool Is64 = (Arch == GuestArch::RISCV64);
  std::deque<uint64_t> Queue;
  std::unordered_set<uint64_t> Visited;
  std::vector<RVScannedBlock> Blocks;

  auto Enqueue = [&](uint64_t PC) {
    if (PC >= GuestMemBaseVAddr && (PC & 1U) == 0 && IsExecutablePC(PC, Opts) &&
        (PC - GuestMemBaseVAddr) + 2 <= GuestMemSize) {
      if (Visited.insert(PC).second) Queue.push_back(PC);
    }
  };

  Enqueue(EntryPC);
  for (uint64_t Seed : ExtraSeeds) Enqueue(Seed);

  while (!Queue.empty() && Blocks.size() < Opts.MaxRegionBlocks) {
    const uint64_t PC = Queue.front();
    Queue.pop_front();
    auto Scanned = ScanRVBlock(GuestMem, GuestMemSize, GuestMemBaseVAddr, PC, Is64, Opts);
    if (Scanned.Insns.empty()) continue;

    for (const auto& S : Scanned.Insns) {
      const auto Term = ClassifyRV(S.Insn, S.PC, S.Len);
      if (Term.Type == RVTerm::Kind::CondBranch) {
        Enqueue(Term.TargetPC);
        Enqueue(Term.FallthroughPC);
      } else if (Term.Type == RVTerm::Kind::UncondJump) {
        Enqueue(Term.TargetPC);
        if (Bits(S.Insn, 11, 7) != 0) Enqueue(Term.FallthroughPC);
      }
    }
    if (Scanned.Term.Type == RVTerm::Kind::Normal) {
      Enqueue(Scanned.Term.FallthroughPC);
    }
    Blocks.push_back(std::move(Scanned));
  }

  if (Blocks.empty()) {
    if (ErrorOut) *ErrorOut = "Failed to scan any RISC-V blocks";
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
    const auto Body = EmitRVBlockBody(B, GuestMemBaseVAddr, Is64, Imports, &PCToFunc);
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
  OutProgram.Arch = Arch;
  OutProgram.EntryPC = EntryPC;
  OutProgram.TotalInsns = TotalInsns;
  OutProgram.BlockPCs = std::move(BlockPCs);
  OutProgram.PCToFuncIndex = std::move(PCToFunc);
  OutProgram.WasmModuleBytes.assign(Finalized.begin(), Finalized.end());
  return true;
}

} // namespace Wafex::MultiArch
