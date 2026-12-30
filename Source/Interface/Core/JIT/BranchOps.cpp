// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "FastSyscallGate.h"
#include "Interface/Core/Runtime/FastSyscallContext.h"
#include "Interface/Core/Runtime/GuestAddressSpace.h"
#include "Interface/Core/Runtime/GuestMemoryCache.h"

#include <FEXCore/Core/GuestArch.h>

#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#if defined(ARCHITECTURE_wasm64)
#include <sys/syscall.h>
#endif

namespace FEXCore::CPU::Wasm64 {
namespace {
  IR::CondClass NormalizeCondition(IR::CondClass Condition) {
    // Match the existing native backend's condition aliases. The flag packing
    // path also uses FU/FNU when reading the x86 overflow flag.
    switch (Condition) {
    case IR::CondClass::FLU: return IR::CondClass::SLT;
    case IR::CondClass::FGE: return IR::CondClass::SGE;
    case IR::CondClass::FLEU: return IR::CondClass::SLE;
    case IR::CondClass::FGT: return IR::CondClass::SGT;
    case IR::CondClass::FU: return IR::CondClass::VS;
    case IR::CondClass::FNU: return IR::CondClass::VC;
    default: return Condition;
    }
  }
  std::optional<IR::CondClass> TryInvertCondition(IR::CondClass Condition) {
    switch (NormalizeCondition(Condition)) {
    case IR::CondClass::EQ: return IR::CondClass::NEQ;
    case IR::CondClass::NEQ: return IR::CondClass::EQ;
    case IR::CondClass::SLT: return IR::CondClass::SGE;
    case IR::CondClass::SGE: return IR::CondClass::SLT;
    case IR::CondClass::SLE: return IR::CondClass::SGT;
    case IR::CondClass::SGT: return IR::CondClass::SLE;
    case IR::CondClass::ULT: return IR::CondClass::UGE;
    case IR::CondClass::UGE: return IR::CondClass::ULT;
    case IR::CondClass::ULE: return IR::CondClass::UGT;
    case IR::CondClass::UGT: return IR::CondClass::ULE;
    case IR::CondClass::TSTZ: return IR::CondClass::TSTNZ;
    case IR::CondClass::TSTNZ: return IR::CondClass::TSTZ;
    case IR::CondClass::MI: return IR::CondClass::PL;
    case IR::CondClass::PL: return IR::CondClass::MI;
    case IR::CondClass::VS: return IR::CondClass::VC;
    case IR::CondClass::VC: return IR::CondClass::VS;
    default: return std::nullopt;
    }
  }
} // namespace

void EmitNZCVCondition(CodeEmitter::FunctionEmitter& Function, IR::CondClass Condition) {
  Condition = NormalizeCondition(Condition);
  if (Condition == IR::CondClass::AL) {
    Function.I32Const(1);
    return;
  }

  const auto EmitI32BitFromTop = [&](uint32_t Shift, bool Invert = false) {
    if (Shift == 31) {
      Function.I32Const(0);
      Invert ? Function.I32GeS() : Function.I32LtS();
      return;
    }
    if (Invert) {
      Function.I32Const(static_cast<int32_t>(31u - Shift));
      Function.I32Shl();
      Function.I32Const(0);
      Function.I32GeS();
      return;
    }
    Function.I32Const(static_cast<int32_t>(Shift));
    Function.I32ShrU();
    Function.I32Const(1);
    Function.I32And();
  };

  switch (Condition) {
  case IR::CondClass::EQ:
  case IR::CondClass::NEQ:
  case IR::CondClass::UGE:
  case IR::CondClass::ULT:
  case IR::CondClass::MI:
  case IR::CondClass::PL:
  case IR::CondClass::VS:
  case IR::CondClass::VC: {
    Function.LocalGet(WasmNZCVLocal);
    const uint32_t Shift = (Condition == IR::CondClass::EQ || Condition == IR::CondClass::NEQ) ? 30
                         : (Condition == IR::CondClass::UGE || Condition == IR::CondClass::ULT) ? 29
                         : (Condition == IR::CondClass::MI || Condition == IR::CondClass::PL) ? 31
                                                                                              : 28;
    const bool Invert = Condition == IR::CondClass::NEQ || Condition == IR::CondClass::ULT ||
                        Condition == IR::CondClass::PL || Condition == IR::CondClass::VC;
    EmitI32BitFromTop(Shift, Invert);
    return;
  }
  default: break;
  }

  // Compound predicates consume the packed i32 directly. Keep a canonical
  // boolean result for select, conditional arithmetic and branch users.
  constexpr int32_t Carry = 1 << 29;
  constexpr int32_t Zero = 1 << 30;
  switch (Condition) {
  case IR::CondClass::UGT:
  case IR::CondClass::ULE:
    // Shift Z into bit 31 and C into bit 30, then extract {Z, C} == 0b01 (Z=0, C=1).
    (void)Carry;
    (void)Zero;
    Function.LocalGet(WasmNZCVLocal);
    Function.I32Const(1);
    Function.I32Shl();
    Function.I32Const(30);
    Function.I32ShrU();
    Function.I32Const(1);
    Condition == IR::CondClass::UGT ? Function.I32Eq() : Function.I32Ne();
    return;
  case IR::CondClass::SGE:
  case IR::CondClass::SLT:
  case IR::CondClass::SGT:
  case IR::CondClass::SLE:
    // Fold overflow into the sign bit. Preserve Z for the two predicates
    // that need it, regardless of the unused low bits in the flag word.
    if (Condition == IR::CondClass::SGE || Condition == IR::CondClass::SLT) {
      Function.LocalGet(WasmNZCVLocal);
      Function.LocalGet(WasmNZCVLocal);
      Function.I32Const(3);
      Function.I32Shl();
      Function.I32Xor();
      Function.I32Const(0);
      Condition == IR::CondClass::SGE ? Function.I32GeS() : Function.I32LtS();
      return;
    }
    // (NZCV >>u 30) puts {S, Z} in bits {1, 0}; ((NZCV >>u 27) & 2) puts V in bit 1.
    // XOR gives {S ^ V, Z} with bits 31..2 cleared: == 0 iff SGT (Z==0 && S==V).
    (void)Zero;
    Function.LocalGet(WasmNZCVLocal);
    Function.I32Const(30);
    Function.I32ShrU();
    Function.LocalGet(WasmNZCVLocal);
    Function.I32Const(27);
    Function.I32ShrU();
    Function.I32Const(2);
    Function.I32And();
    Function.I32Xor();
    Function.I32Eqz();
    if (Condition == IR::CondClass::SLE) {
      Function.I32Eqz();
    }
    return;
  default: ERROR_AND_DIE_FMT("Wasm64 does not implement NZCV condition {}", static_cast<uint32_t>(Condition));
  }
}

uint64_t RequireInlineConstant(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, const char* Description) {
  uint64_t Constant = 0;
  if (TryGetIntegerConstant(IR, Value, Constant)) {
    return Constant;
  }
  Require(!Value.IsInvalid() && !Value.IsImmediate(), "Wasm64 {} requires an inline integer constant", Description);
  const auto* Header = IR.GetOp<IR::IROp_Header>(Value);
  Require(false, "Wasm64 {} requires an inline integer constant, got {}", Description, IR::GetName(Header->Op));
  return 0;
}

bool IsZeroConstantForWidth(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, uint32_t Width) {
  uint64_t Constant = 0;
  if (!TryGetIntegerConstant(IR, Value, Constant)) {
    return false;
  }
  const uint64_t Mask = Width == 64 ? ~uint64_t {0} : ((uint64_t {1} << Width) - 1);
  return (Constant & Mask) == 0;
}

void EmitCompareOperand(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Value, uint32_t Width,
                        uint64_t GuestEntry, bool Signed) {
  if (Width == 32) {
    EmitI32Value(Function, IR, Value, GuestEntry);
    return;
  }
  if (Width < 32) {
    uint64_t ConstVal = 0;
    if (TryGetIntegerConstant(IR, Value, ConstVal)) {
      const uint64_t Masked = ConstVal & ((uint64_t {1} << Width) - 1);
      if (Signed) {
        const uint32_t Shift = 64 - Width;
        const int64_t SignedVal = static_cast<int64_t>(Masked << Shift) >> Shift;
        Function.I64Const(SignedVal);
      } else {
        Function.I64Const(static_cast<int64_t>(Masked));
      }
      return;
    }
  }
  EmitValue(Function, IR, Value, GuestEntry);
  if (Width < 32) {
    if (Signed) {
      const uint32_t Shift = 64 - Width;
      Function.I64Const(Shift);
      Function.I64Shl();
      Function.I64Const(Shift);
      Function.I64ShrS();
    } else {
      Function.I64Const(static_cast<int64_t>((uint64_t {1} << Width) - 1));
      Function.I64And();
    }
  }
}

void EmitSubtractionSignCondition(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, const IR::IROp_CondJump* CondJump,
                                  IR::CondClass Condition, uint32_t Width, bool SignedOverflow, uint64_t GuestEntry) {
  const bool SignSet = SignedOverflow ? Condition == IR::CondClass::VS
                                      : Condition == IR::CondClass::MI;
  const bool Cmp2IsZero = !SignedOverflow && IsZeroConstantForWidth(IR, CondJump->Cmp2, Width);
  if (Width == 32) {
    const auto Operand = [&](IR::OrderedNodeWrapper Value) { EmitCompareOperand(Function, IR, Value, Width, GuestEntry); };
    if (Cmp2IsZero) {
      Operand(CondJump->Cmp1);
      Function.I32Const(0);
      SignSet ? Function.I32LtS() : Function.I32GeS();
      return;
    }
    if (SignedOverflow) {
      // The sign bit of (a ^ b) & (a ^ (a - b)) is subtraction overflow.
      Operand(CondJump->Cmp1);
      Operand(CondJump->Cmp2);
      Function.I32Xor();
      Operand(CondJump->Cmp1);
    }
    Operand(CondJump->Cmp1);
    Operand(CondJump->Cmp2);
    Function.I32Sub();
    if (SignedOverflow) {
      Function.I32Xor();
      Function.I32And();
    }
    Function.I32Const(0);
    SignSet ? Function.I32LtS() : Function.I32GeS();
    return;
  }

  if (!SignedOverflow) {
    if (Cmp2IsZero) {
      // (a - 0) << (64 - Width) only observes bit (Width - 1) of a; skip mask and sub.
      EmitValue(Function, IR, CondJump->Cmp1, GuestEntry);
    } else {
      EmitCompareOperand(Function, IR, CondJump->Cmp1, Width, GuestEntry, false);
      EmitCompareOperand(Function, IR, CondJump->Cmp2, Width, GuestEntry, false);
      Function.I64Sub();
    }
    if (Width < 64) {
      Function.I64Const(64 - Width);
      Function.I64Shl();
    }
    Function.I64Const(0);
    if (SignSet) {
      Function.I64LtS();
    } else {
      Function.I64GeS();
    }
    return;
  }

  EmitCompareOperand(Function, IR, CondJump->Cmp1, Width, GuestEntry, false);
  Function.LocalSet(WasmScratchLocal0);
  EmitCompareOperand(Function, IR, CondJump->Cmp2, Width, GuestEntry, false);
  Function.LocalSet(WasmScratchLocal1);

  // C3-w231: ((a ^ b) & (a ^ (a - b)))[Width - 1] without WasmArithmeticResultLocal
  // spill (-4 B, -3 ops on all widths) and sign-bit lt_s/ge_s 0 for w64 (-10..-11 B).
  Function.LocalGet(WasmScratchLocal0);
  Function.LocalGet(WasmScratchLocal1);
  Function.I64Xor();
  Function.LocalGet(WasmScratchLocal0);
  Function.LocalGet(WasmScratchLocal0);
  Function.LocalGet(WasmScratchLocal1);
  Function.I64Sub();
  Function.I64Xor();
  Function.I64And();
  if (Width == 64) {
    Function.I64Const(0);
    SignSet ? Function.I64LtS() : Function.I64GeS();
    return;
  }
  if (Width == 16 && SignSet) {
    Function.I64Const(48);
    Function.I64Shl();
    Function.I64Const(0);
    Function.I64LtS();
    return;
  }
  Function.I64Const(std::bit_cast<int64_t>(uint64_t {1} << (Width - 1)));
  Function.I64And();
  Function.I64Eqz();
  // Eqz is true for no overflow. VS wants overflow; VC wants no overflow.
  if (SignSet) {
    Function.I32Eqz();
  }
}

void EmitCondJumpCondition(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, const IR::IROp_CondJump* CondJump,
                           uint64_t GuestEntry, bool Invert, bool AllowNonCanonicalTruthy) {
  IR::CondClass EffectiveCond = CondJump->Cond;
  bool NeedTrailingEqz = false;
  if (Invert) {
    if (const auto Inverted = TryInvertCondition(CondJump->Cond)) {
      EffectiveCond = *Inverted;
    } else {
      NeedTrailingEqz = true;
    }
  }

  if (CondJump->FromNZCV) {
    EmitNZCVCondition(Function, EffectiveCond);
    if (NeedTrailingEqz) {
      Function.I32Eqz();
    }
    return;
  }

  IR::CondClass Condition = NormalizeCondition(EffectiveCond);

  if (Condition == IR::CondClass::AL) {
    Function.I32Const(NeedTrailingEqz ? 0 : 1);
    return;
  }
  if (Condition == IR::CondClass::TSTZ || Condition == IR::CondClass::TSTNZ) {
    // Native TSTZ/TSTNZ lowering uses TBZ/TBNZ and does not need an explicit
    // comparison width. Those IR nodes leave CompareSize invalid; test the
    // normalized 64-bit GPR value in that case. Keep an explicitly supplied
    // 32/64-bit width meaningful for callers that do provide one.
    uint32_t Width = 64;
  switch (CondJump->CompareSize) {
  case IR::OpSize::iInvalid: Width = 64; break;
  case IR::OpSize::i8Bit: Width = 8; break;
  case IR::OpSize::i16Bit: Width = 16; break;
  case IR::OpSize::i32Bit: Width = 32; break;
  case IR::OpSize::i64Bit: Width = 64; break;
  default: Require(false, "Wasm64 CondJump requires an 8, 16, 32, or 64-bit comparison size"); break;
  }
    const uint64_t Bit = RequireInlineConstant(IR, CondJump->Cmp2, "bit-test condition");
    Require(Bit < Width, "Wasm64 bit-test condition index {} is outside its {}-bit operand", Bit, Width);
    EmitCompareOperand(Function, IR, CondJump->Cmp1, Width, GuestEntry);
    if (Condition == IR::CondClass::TSTNZ && Width == 64 && Bit == 0) {
      Function.I32WrapI64();
      Function.I32Const(1);
      Function.I32And();
      return;
    }
    // C3-w228: Sign-bit TSTZ/TSTNZ uses lt_s/ge_s 0 (-5..-11 B, canonical 0/1);
    // high 64-bit bits [34..62] avoid 6..10 B SLEB128 masks (-1..-7 B, canonical 0/1).
    if (Width == 32 && Bit == 31) {
      Function.I32Const(0);
      Condition == IR::CondClass::TSTNZ ? Function.I32LtS() : Function.I32GeS();
      return;
    }
    if (Width == 64 && Bit == 63) {
      Function.I64Const(0);
      Condition == IR::CondClass::TSTNZ ? Function.I64LtS() : Function.I64GeS();
      return;
    }
    if (Width == 64 && Bit >= 34 && Bit <= 62) {
      Function.I64Const(static_cast<int64_t>(Bit));
      Function.I64ShrU();
      Function.I32WrapI64();
      Function.I32Const(1);
      Function.I32And();
      if (Condition == IR::CondClass::TSTZ) {
        Function.I32Eqz();
      }
      return;
    }
    if (Width == 32) {
      Function.I32Const(std::bit_cast<int32_t>(uint32_t {1} << Bit));
      Function.I32And();
      if (Condition == IR::CondClass::TSTNZ && (AllowNonCanonicalTruthy || Bit == 0)) {
        return;
      }
      Function.I32Eqz();
    } else {
      Function.I64Const(std::bit_cast<int64_t>(uint64_t {1} << Bit));
      Function.I64And();
      Function.I64Eqz();
    }
    if (Condition == IR::CondClass::TSTNZ) {
      Function.I32Eqz();
    }
    return;
  }
  // Several native frontend conditionals have no explicit comparison size.
  // The native backend interprets every non-i32 value as a 64-bit GPR test;
  // keep that contract for iInvalid while still rejecting unsupported explicit
  // widths in Wasm lowering.
  uint32_t Width = 64;
  switch (CondJump->CompareSize) {
  case IR::OpSize::iInvalid: Width = 64; break;
  case IR::OpSize::i8Bit: Width = 8; break;
  case IR::OpSize::i16Bit: Width = 16; break;
  case IR::OpSize::i32Bit: Width = 32; break;
  case IR::OpSize::i64Bit: Width = 64; break;
  default: Require(false, "Wasm64 CondJump requires an 8, 16, 32, or 64-bit comparison size"); break;
  }
  if (Condition == IR::CondClass::MI || Condition == IR::CondClass::PL) {
    EmitSubtractionSignCondition(Function, IR, CondJump, Condition, Width, false, GuestEntry);
    return;
  }
  if (Condition == IR::CondClass::VS || Condition == IR::CondClass::VC) {
    EmitSubtractionSignCondition(Function, IR, CondJump, Condition, Width, true, GuestEntry);
    return;
  }

  const bool Signed = Condition == IR::CondClass::SGE || Condition == IR::CondClass::SLT ||
                      Condition == IR::CondClass::SGT || Condition == IR::CondClass::SLE;
  const bool Cmp2IsZero = IsZeroConstantForWidth(IR, CondJump->Cmp2, Width);
  const bool Cmp1IsZero = !Cmp2IsZero && IsZeroConstantForWidth(IR, CondJump->Cmp1, Width);
  if (AllowNonCanonicalTruthy && Width <= 32 && Condition == IR::CondClass::NEQ && (Cmp2IsZero || Cmp1IsZero)) {
    EmitCompareOperand(Function, IR, Cmp2IsZero ? CondJump->Cmp1 : CondJump->Cmp2, Width, GuestEntry, false);
    if (Width < 32) {
      Function.I32WrapI64();
    }
    return;
  }
  if (Condition == IR::CondClass::EQ && (Cmp2IsZero || Cmp1IsZero)) {
    EmitCompareOperand(Function, IR, Cmp2IsZero ? CondJump->Cmp1 : CondJump->Cmp2, Width, GuestEntry, false);
    Width == 32 ? Function.I32Eqz() : Function.I64Eqz();
    return;
  }
  if (Condition == IR::CondClass::NEQ && (Cmp2IsZero || Cmp1IsZero)) {
    EmitCompareOperand(Function, IR, Cmp2IsZero ? CondJump->Cmp1 : CondJump->Cmp2, Width, GuestEntry, false);
    Width == 32 ? Function.I32Eqz() : Function.I64Eqz();
    Function.I32Eqz();
    return;
  }
  const bool IsZeroUle = (Cmp2IsZero && Condition == IR::CondClass::ULE) ||
                         (Cmp1IsZero && Condition == IR::CondClass::UGE);
  const bool IsZeroUgt = (Cmp2IsZero && Condition == IR::CondClass::UGT) ||
                         (Cmp1IsZero && Condition == IR::CondClass::ULT);
  if (IsZeroUle || IsZeroUgt) {
    EmitCompareOperand(Function, IR, Cmp2IsZero ? CondJump->Cmp1 : CondJump->Cmp2, Width, GuestEntry, false);
    if (IsZeroUle) {
      Width == 32 ? Function.I32Eqz() : Function.I64Eqz();
      return;
    }
    if (AllowNonCanonicalTruthy && Width <= 32) {
      if (Width < 32) {
        Function.I32WrapI64();
      }
      return;
    }
    Width == 32 ? Function.I32Eqz() : Function.I64Eqz();
    Function.I32Eqz();
    return;
  }

  EmitCompareOperand(Function, IR, CondJump->Cmp1, Width, GuestEntry, Signed);
  EmitCompareOperand(Function, IR, CondJump->Cmp2, Width, GuestEntry, Signed);
  switch (Condition) {
  case IR::CondClass::EQ: Width == 32 ? Function.I32Eq() : Function.I64Eq(); break;
  case IR::CondClass::NEQ: Width == 32 ? Function.I32Ne() : Function.I64Ne(); break;
  case IR::CondClass::UGE: Width == 32 ? Function.I32GeU() : Function.I64GeU(); break;
  case IR::CondClass::ULT: Width == 32 ? Function.I32LtU() : Function.I64LtU(); break;
  case IR::CondClass::UGT: Width == 32 ? Function.I32GtU() : Function.I64GtU(); break;
  case IR::CondClass::ULE: Width == 32 ? Function.I32LeU() : Function.I64LeU(); break;
  case IR::CondClass::SGE: Width == 32 ? Function.I32GeS() : Function.I64GeS(); break;
  case IR::CondClass::SLT: Width == 32 ? Function.I32LtS() : Function.I64LtS(); break;
  case IR::CondClass::SGT: Width == 32 ? Function.I32GtS() : Function.I64GtS(); break;
  case IR::CondClass::SLE: Width == 32 ? Function.I32LeS() : Function.I64LeS(); break;
  default: ERROR_AND_DIE_FMT("Wasm64 does not implement non-NZCV branch condition {}", static_cast<uint32_t>(Condition));
  }
}

void LoweringContext::Op_Thunk(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  (void)IROp;
  Require(ThunkImport.has_value(), "Wasm thunk helper is unavailable");
  const auto* Thunk = IR.GetOp<IR::IROp_Thunk>(CodeNode);
  if (HasLocalBudget) {
    EmitFlushLocalBudget(Function);
  }
  EmitMaterializeGuestRegisters(Function, DirtyRegisters);
  EmitPublishGuestRIP(Function);
  constexpr uint32_t SignalRestoreGenerationOffset = offsetof(FEXCore::Core::CpuStateFrame, WasmSignalRestoreGeneration);
  Function.LocalGet(WasmStateParameter);
  Require(Function.I64Load(SignalRestoreGenerationOffset), "Wasm64 could not snapshot the signal-restore generation before a thunk");
  Function.LocalSet(WasmScratchLocal2);

  Function.LocalGet(WasmStateParameter);
  EmitValue(Function, IR, Thunk->ArgPtr, GuestEntry);
  static_assert(sizeof(Thunk->ThunkNameHash.data) == 32);
  for (uint32_t Word = 0; Word < 4; ++Word) {
    uint64_t Value = 0;
    for (uint32_t Byte = 0; Byte < 8; ++Byte) {
      Value |= uint64_t {Thunk->ThunkNameHash.data[Word * 8 + Byte]} << (Byte * 8);
    }
    Function.I64Const(std::bit_cast<int64_t>(Value));
  }
  CallImport(*ThunkImport);

  // The host thunk's guest-memory helpers have already updated the materialized
  // frame on failure. Check that record before a signal-generation change can
  // take the Continue path, and do not restore stale post-RA locals over it.
  EmitGuestMemoryFaultCheck(*this, false);

  Function.LocalGet(WasmStateParameter);
  Require(Function.I64Load(SignalRestoreGenerationOffset), "Wasm64 could not reload the signal-restore generation after a thunk");
  Function.LocalGet(WasmScratchLocal2);
  Function.I64Ne();
  Function.If();
  Function.I64Const(static_cast<int64_t>(WasmExitReason::Continue));
  Function.Return();
  Function.End();

  EmitRestoreGuestRegisters(Function, UsedRegisters);
  if (HasLocalBudget) {
    constexpr uint32_t BudgetOffset = offsetof(FEXCore::Core::CpuStateFrame, CooperativeDispatchBudget);
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load32U(BudgetOffset), "Wasm64 could not reload cooperative dispatch budget after thunk");
    Function.LocalSet(WasmBudgetLocal);
  }
  if (HasHoistedStackPage) {
    Function.I64Const(std::bit_cast<int64_t>(WasmInvalidStackPageSentinel));
    Function.LocalSet(WasmStackGuestPageLocal);
  }
  if (HasMruPageCache) {
    // C3-w222: Chain sentinel reset via local.tee to drop redundant reloads (-6..-14 B).
    const bool HasRead34 = HasMultiPageBucketMru || HasQuadReadMru;
    Function.I64Const(std::bit_cast<int64_t>(WasmInvalidStackPageSentinel));
    Function.LocalTee(WasmMruReadPageLocal);
    Function.LocalTee(WasmMruRead2PageLocal);
    Function.LocalTee(WasmMruWritePageLocal);
    if (HasRead34 || HasMultiPageBucketMru) {
      Function.LocalTee(WasmMruWrite2PageLocal);
      if (HasRead34) {
        Function.LocalTee(WasmMruRead3PageLocal);
        if (HasMultiPageBucketMru) {
          Function.LocalTee(WasmMruRead4PageLocal);
          Function.LocalTee(WasmMruWrite3PageLocal);
          Function.LocalSet(WasmMruWrite4PageLocal);
        } else {
          Function.LocalSet(WasmMruRead4PageLocal);
        }
      } else {
        Function.LocalTee(WasmMruWrite3PageLocal);
        Function.LocalSet(WasmMruWrite4PageLocal);
      }
    } else {
      Function.LocalSet(WasmMruWrite2PageLocal);
    }
  }
  return;
}

namespace {
uint32_t DepthToDispatchLoop(const LoweringContext& Context) {
  const uint32_t ControlDepth = Context.Function.CurrentControlDepth();
  const uint32_t DispatchLoopDepth = Context.DispatchLoopDepth;
  Require(DispatchLoopDepth != 0 && ControlDepth >= DispatchLoopDepth, "Wasm64 IR jump requires an open dispatch loop");
  return ControlDepth - DispatchLoopDepth;
}

std::optional<uint32_t> DirectBranchDepth(const LoweringContext& Context, uint32_t Target) {
  if (Context.NextBlockIndex && Target >= *Context.NextBlockIndex) {
    return (Target - *Context.NextBlockIndex) + Context.MruMissExtraDepth;
  }
  if (Context.MruInnerLoopHeaderBlock && Target == *Context.MruInnerLoopHeaderBlock) {
    return DepthToDispatchLoop(Context);
  }
  if (Context.LoopStartsAtEntry) {
    Require(Target == 0, "Wasm64 unexpected interior backedge to IR block {}", Target);
    return DepthToDispatchLoop(Context);
  }
  return std::nullopt;
}

void EmitBlockJump(LoweringContext& Context, uint32_t Target) {
  if (Target == Context.NextBlockIndex &&
      (Context.MruMissExtraDepth == 0 || Target <= Context.MruInnerLoopLastBlock)) {
    return; // The next body follows the enclosing block's end.
  }
  if (const auto Depth = DirectBranchDepth(Context, Target)) {
    Require(Context.Function.Br(*Depth), "Wasm64 could not branch directly to IR block {}", Target);
    return;
  }
  Context.Function.I64Const(Target);
  Context.Function.LocalSet(WasmBlockIndexLocal);
  Require(Context.Function.Br(DepthToDispatchLoop(Context)), "Wasm64 could not jump back to the dispatcher");
}

void EmitConditionalBlockJump(LoweringContext& Context, uint32_t Target, bool Likely = false) {
  if (const auto Depth = DirectBranchDepth(Context, Target)) {
    Require(Context.Function.BrIf(*Depth), "Wasm64 could not emit conditional direct block jump to {}", Target);
    return;
  }
  if (Likely) {
    Context.Function.IfLikely();
  } else {
    Context.Function.If();
  }
  Context.Function.I64Const(Target);
  Context.Function.LocalSet(WasmBlockIndexLocal);
  Require(Context.Function.Br(DepthToDispatchLoop(Context)), "Wasm64 could not emit conditional dispatch jump to {}", Target);
  Context.Function.End();
}

void EmitNestedBlockJump(LoweringContext& Context, uint32_t Target) {
  const uint32_t CurDepth = Context.Function.CurrentControlDepth();
  if (Context.NextBlockIndex && Target >= *Context.NextBlockIndex) {
    Require(CurDepth >= Context.BlockBodyDepth, "Wasm64 nested block jump depth underflow");
    const uint32_t Depth = (CurDepth - Context.BlockBodyDepth) + (Target - *Context.NextBlockIndex);
    Require(Context.Function.Br(Depth), "Wasm64 could not branch from nested block to IR block {}", Target);
    return;
  }
  if (Context.LoopStartsAtEntry) {
    Require(Target == 0, "Wasm64 unexpected interior backedge to IR block {}", Target);
    Require(Context.Function.Br(DepthToDispatchLoop(Context)), "Wasm64 could not branch to loop entry");
    return;
  }
  Context.Function.I64Const(Target);
  Context.Function.LocalSet(WasmBlockIndexLocal);
  Require(Context.Function.Br(DepthToDispatchLoop(Context)), "Wasm64 could not branch from nested block to dispatcher");
}

bool EmitIndirectEntryTableDispatch(LoweringContext& Context,
                                    const fextl::vector<LoweringContext::EntryPointTarget>& Targets) {
  const size_t K = Targets.size();
  if (K < 5 || K > 128) {
    return false;
  }
  // When LoopStartsAtEntry is true, the dispatcher switch is omitted and only
  // block 0 is a legal backedge target; avoid asserting on interior backedges.
  if (Context.LoopStartsAtEntry) {
    for (const auto& T : Targets) {
      if (T.BlockIndex != 0 && (!Context.NextBlockIndex || T.BlockIndex < *Context.NextBlockIndex)) {
        return false;
      }
    }
  }

  size_t MinPow2 = 1;
  while (MinPow2 < K) {
    MinPow2 <<= 1;
  }
  constexpr uint64_t Multipliers[] = {
    1ULL, 3ULL, 5ULL, 7ULL, 11ULL, 13ULL, 17ULL, 31ULL, 65537ULL,
    0x9E3779B97F4A7C15ULL, 0xBF58476D1CE4E5B9ULL, 0x94D049BB133111EBULL,
  };
  constexpr uint32_t Shifts[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 12, 16, 20, 24, 28, 32, 48, 56};

  size_t ChosenTableSize = 0;
  uint64_t ChosenMult = 0;
  uint32_t ChosenShift = 0;
  std::array<int16_t, 256> BucketToTarget {};

  auto FindPerfectHash = [&]() {
    for (size_t TableSize = MinPow2; TableSize <= 256 && TableSize <= MinPow2 * 4; TableSize <<= 1) {
      const uint64_t Mask = static_cast<uint64_t>(TableSize - 1);
      for (uint64_t Mult : Multipliers) {
        for (uint32_t Shift : Shifts) {
          BucketToTarget.fill(-1);
          bool Collision = false;
          for (size_t i = 0; i < K; ++i) {
            const uint32_t Bucket = static_cast<uint32_t>(((Targets[i].GuestRIP * Mult) >> Shift) & Mask);
            if (BucketToTarget[Bucket] >= 0) {
              Collision = true;
              break;
            }
            BucketToTarget[Bucket] = static_cast<int16_t>(i);
          }
          if (!Collision) {
            ChosenTableSize = TableSize;
            ChosenMult = Mult;
            ChosenShift = Shift;
            return true;
          }
        }
      }
    }
    return false;
  };

  if (!FindPerfectHash()) {
    return false;
  }

  auto& Function = Context.Function;
  Function.Block(); // $Miss
  // Z2 W624: Delta-encode GuestRIP comparisons against optimal BaseRIP when
  // wrapping-mod-2^64 SLEB128 encoding strictly saves bytes (matching IRCompiler.cpp).
  // Compute WasmScratchLocal0 = GuestRIP - DispatchBaseRIP BEFORE BrTable so every
  // target arm (t = 0..K-1) sees the initialized delta instead of skipping it.
  auto Sleb64Len = [](int64_t V) noexcept -> size_t {
    size_t N = 1;
    for (;;) {
      const uint8_t B = static_cast<uint8_t>(V & 0x7f);
      V >>= 7;
      if ((V == 0 && (B & 0x40) == 0) || (V == -1 && (B & 0x40) != 0)) {
        return N;
      }
      ++N;
    }
  };
  uint64_t DispatchBaseRIP = 0;
  bool UseDeltaRIP = false;
  size_t BestNetSaved = 0;
  for (size_t c = 0; c < K; ++c) {
    const uint64_t CandBase = Targets[c].GuestRIP;
    const size_t SetupBytes = 6u + Sleb64Len(std::bit_cast<int64_t>(CandBase));
    size_t FullBytes = 0;
    size_t DeltaBytes = 0;
    for (size_t i = 0; i < K; ++i) {
      FullBytes += 2u + Sleb64Len(std::bit_cast<int64_t>(Targets[i].GuestRIP));
      const int64_t DeltaV = std::bit_cast<int64_t>(Targets[i].GuestRIP - CandBase);
      DeltaBytes += (DeltaV == 0) ? 2u : (2u + Sleb64Len(DeltaV));
    }
    if (FullBytes > DeltaBytes + SetupBytes) {
      const size_t Net = FullBytes - DeltaBytes - SetupBytes;
      if (Net > BestNetSaved) {
        BestNetSaved = Net;
        DispatchBaseRIP = CandBase;
        UseDeltaRIP = true;
      }
    }
  }
  if (UseDeltaRIP) {
    Function.LocalGet(WasmScratchLocal1);
    Function.I64Const(std::bit_cast<int64_t>(DispatchBaseRIP));
    Function.I64Sub();
    Function.LocalSet(WasmScratchLocal0);
  }

  const uint32_t MissDepth = Function.CurrentControlDepth();
  for (size_t t = 0; t < K; ++t) {
    Function.Block();
  }

  fextl::vector<uint32_t> TableDepths(ChosenTableSize, static_cast<uint32_t>(K));
  for (size_t b = 0; b < ChosenTableSize; ++b) {
    if (BucketToTarget[b] >= 0) {
      TableDepths[b] = static_cast<uint32_t>(BucketToTarget[b]);
    }
  }

  Function.LocalGet(WasmScratchLocal1);
  if (ChosenMult != 1) {
    Function.I64Const(std::bit_cast<int64_t>(ChosenMult));
    Function.I64Mul();
  }
  if (ChosenShift != 0) {
    Function.I64Const(static_cast<int64_t>(ChosenShift));
    Function.I64ShrU();
  }
  Function.I32WrapI64();
  Function.I32Const(static_cast<int32_t>(ChosenTableSize - 1));
  Function.I32And();
  Require(Function.BrTable(std::span<const uint32_t> {TableDepths}, static_cast<uint32_t>(K)),
          "Wasm64 could not encode indirect entrypoint br_table");

  for (size_t t = 0; t < K; ++t) {
    Function.End();
    if (UseDeltaRIP) {
      const int64_t Delta = std::bit_cast<int64_t>(Targets[t].GuestRIP - DispatchBaseRIP);
      Function.LocalGet(WasmScratchLocal0);
      if (Delta == 0) {
        Function.I64Eqz();
        Function.I32Eqz();
      } else {
        Function.I64Const(Delta);
        Function.I64Ne();
      }
    } else {
      Function.LocalGet(WasmScratchLocal1);
      Function.I64Const(std::bit_cast<int64_t>(Targets[t].GuestRIP));
      Function.I64Ne();
    }
    const uint32_t CurDepth = Function.CurrentControlDepth();
    Require(CurDepth >= MissDepth, "Wasm64 indirect table dispatch depth underflow");
    Require(Function.BrIfUnlikely(CurDepth - MissDepth), "Wasm64 could not branch to indirect table miss");
    EmitNestedBlockJump(Context, Targets[t].BlockIndex);
  }

  Function.End(); // $Miss
  return true;
}
} // namespace

void LoweringContext::Op_Jump(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  (void)IROp;
  const auto* Jump = IR.GetOp<IR::IROp_Jump>(CodeNode);
  EmitChargeCurrentBlockBudget(*this);
  EmitBlockJump(*this, GetBlockIndex(Jump->TargetBlock, "jump"));
  SawTerminator = true;
}

void LoweringContext::Op_CondJump(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  (void)IROp;
  EmitChargeCurrentBlockBudget(*this);
  const auto* Jump = IR.GetOp<IR::IROp_CondJump>(CodeNode);
  const uint32_t TrueTargetIndex = GetBlockIndex(Jump->TrueBlock, "conditional true branch");
  const uint32_t FalseTargetIndex = GetBlockIndex(Jump->FalseBlock, "conditional false branch");
  const auto TrueDepth = DirectBranchDepth(*this, TrueTargetIndex);
  const auto FalseDepth = DirectBranchDepth(*this, FalseTargetIndex);
  if (TrueTargetIndex == FalseTargetIndex) {
    EmitBlockJump(*this, TrueTargetIndex);
  } else if (TrueDepth || FalseDepth) {
    // Prefer to leave the adjacent body on the fallthrough path. A mixed
    // edge can still branch forward past an indexed backward transfer.
    const bool NextIsInsideLoop =
      (MruMissExtraDepth == 0 || (NextBlockIndex && *NextBlockIndex <= MruInnerLoopLastBlock));
    const bool Invert = !TrueDepth || (FalseDepth && NextIsInsideLoop && TrueTargetIndex == NextBlockIndex);
    EmitCondJumpCondition(Function, IR, Jump, GuestEntry, Invert, true);
    Require(Function.BrIf(Invert ? *FalseDepth : *TrueDepth), "Wasm64 could not encode a direct conditional jump");
    EmitBlockJump(*this, Invert ? TrueTargetIndex : FalseTargetIndex);
  } else {
    Function.I64Const(TrueTargetIndex);
    Function.I64Const(FalseTargetIndex);
    EmitCondJumpCondition(Function, IR, Jump, GuestEntry, false, true);
    Function.Select();
    Function.LocalSet(WasmBlockIndexLocal);
    Require(Function.Br(DepthToDispatchLoop(*this)), "Wasm64 could not branch from an IR conditional back to its dispatch loop");
  }
  SawTerminator = true;
}

void EmitCondJumpFromLocal(LoweringContext& Context, IR::Ref CodeNode, uint32_t CondLocal, bool CondIsI32) {
  EmitChargeCurrentBlockBudget(Context);
  auto& Function = Context.Function;
  const auto* Jump = Context.IR.GetOp<IR::IROp_CondJump>(CodeNode);
  const uint32_t TrueTargetIndex = Context.GetBlockIndex(Jump->TrueBlock, "conditional true branch");
  const uint32_t FalseTargetIndex = Context.GetBlockIndex(Jump->FalseBlock, "conditional false branch");
  const auto TrueDepth = DirectBranchDepth(Context, TrueTargetIndex);
  const auto FalseDepth = DirectBranchDepth(Context, FalseTargetIndex);
  if (TrueTargetIndex == FalseTargetIndex) {
    EmitBlockJump(Context, TrueTargetIndex);
  } else if (TrueDepth || FalseDepth) {
    const bool NextIsInsideLoop =
      (Context.MruMissExtraDepth == 0 || (Context.NextBlockIndex && *Context.NextBlockIndex <= Context.MruInnerLoopLastBlock));
    const bool Invert = !TrueDepth || (FalseDepth && NextIsInsideLoop && TrueTargetIndex == Context.NextBlockIndex);
    Function.LocalGet(CondLocal);
    if (!CondIsI32) {
      Function.I32WrapI64();
    }
    if (Invert) {
      Function.I32Eqz();
    }
    Require(Function.BrIf(Invert ? *FalseDepth : *TrueDepth), "Wasm64 could not encode a direct conditional jump");
    EmitBlockJump(Context, Invert ? TrueTargetIndex : FalseTargetIndex);
  } else {
    Function.I64Const(TrueTargetIndex);
    Function.I64Const(FalseTargetIndex);
    Function.LocalGet(CondLocal);
    if (!CondIsI32) {
      Function.I32WrapI64();
    }
    Function.Select();
    Function.LocalSet(WasmBlockIndexLocal);
    Require(Function.Br(DepthToDispatchLoop(Context)), "Wasm64 could not branch from an IR conditional back to its dispatch loop");
  }
  Context.SawTerminator = true;
}

void LoweringContext::Op_Syscall(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  // Charge the owning BB's exact guest instruction count before exiting on
  // syscall / int 0x80 (H1 W180/W181: 25/25 exits audited; only Op_Syscall
  // returned consumed=0 after executing prefix instructions).
  EmitChargeCurrentBlockBudget(*this);
  auto Reason = WasmExitReason::Syscall;
  const bool IsDecodedSyscall =
    IROp->Op == IR::IROps::OP_WASMSYSCALL && IR.GetOp<IR::IROp_WasmSyscall>(CodeNode)->IsSyscallInst;
  if (IROp->Op == IR::IROps::OP_WASMSYSCALL) {
    Reason = IsDecodedSyscall ? WasmExitReason::DecodedSyscall : WasmExitReason::DecodedInt80;
  }
  const std::optional<uint64_t> LastConstantRAX =
    ((KnownFixedGPRConstMask & (1u << FEXCore::X86State::REG_RAX)) != 0u)
      ? std::optional<uint64_t>{KnownFixedGPRConstants[FEXCore::X86State::REG_RAX]}
      : std::nullopt;
  const uint64_t SyscallAdvance =
    IsDecodedSyscall ? 2ULL : (SystemImports ? SystemImports->InlineGetpidRipAdvance : 0ULL);
  const std::optional<uint64_t> ConstNextRIP =
    LastConstantRIP ? std::optional<uint64_t> {*LastConstantRIP + SyscallAdvance} : std::nullopt;
  auto IsFastInlineSyscall = [](uint64_t NR) noexcept {
    switch (NR) {
    case 0:
    case 1:
    case 24:
    case 39:
    case 110:
    case 186:
    case 228:
      return true;
    default:
      return false;
    }
  };
  std::optional<uint32_t> NextEntryBlockIndex;
  if (!CheckTF && !WritesCsIdx && ConstNextRIP && EntryPointTargets != nullptr) {
    for (const auto& Target : *EntryPointTargets) {
      if (Target.GuestRIP == *ConstNextRIP) {
        NextEntryBlockIndex = Target.BlockIndex;
        break;
      }
    }
  }
  const bool HasRawSyscall =
    SystemImports && (SystemImports->RawSyscallFlags.has_value() ||
                      (SystemImports->RawSyscall0.has_value() && SystemImports->RawSyscall3.has_value()));
  const bool HasInlineX86Getpid =
    IsDecodedSyscall && GuestAddressSize == IR::OpSize::i64Bit && !HasRawSyscall &&
    SystemImports && SystemImports->InlineArm64GetpidOffset &&
    SystemImports->ResolveTailTarget && SystemImports->TailBlockType &&
    (!LastConstantRAX.has_value() || *LastConstantRAX == SystemImports->InlineGetpidNr);
  const bool CanInlineFast =
    IsDecodedSyscall && GuestAddressSize == IR::OpSize::i64Bit && !HasInlineX86Getpid &&
    SystemImports && SystemImports->FastSyscall &&
    SystemImports->ResolveTailTarget && SystemImports->TailBlockType &&
    (!LastConstantRAX.has_value() || IsFastInlineSyscall(*LastConstantRAX));
  auto IsArm64LeafSyscall = [](uint64_t Nr) noexcept {
    // sched_yield=124, getpid=172, getppid=173, getuid=174, geteuid=175,
    // getgid=176, getegid=177, gettid=178 (all match generic/wasm64 ABI).
    return Nr == 124 || (Nr >= 172 && Nr <= 178);
  };
  const bool KnownArm64Leaf = LastConstantArm64SyscallNr.has_value() && IsArm64LeafSyscall(*LastConstantArm64SyscallNr);
  const bool KnownArm64NonLeaf = LastConstantArm64SyscallNr.has_value() && !KnownArm64Leaf;
  const bool CanArm64InlineFast =
    !IsDecodedSyscall && !KnownArm64NonLeaf && HasRawSyscall && SystemImports && SystemImports->FastSyscall &&
    SystemImports->ResolveTailTarget && SystemImports->TailBlockType &&
    GuestAddressSize == IR::OpSize::i64Bit;
  const bool LazyMaterialize =
    ((CanInlineFast && HasRawSyscall) || HasInlineX86Getpid) && NextEntryBlockIndex.has_value();
  const bool Arm64LazyMaterialize =
    CanArm64InlineFast && !CheckTF && !WritesCsIdx && NextEntryBlockIndex.has_value();

  auto EmitFlushDeferredSyscallRip = [&]() {
    if (DeferredSyscallRipStore) {
      Function.LocalGet(WasmStateParameter);
      Function.I64Const(std::bit_cast<int64_t>(*DeferredSyscallRipStore));
      Require(Function.I64Store(offsetof(FEXCore::Core::CpuStateFrame, State.rip)),
              "Wasm64 could not store deferred syscall RIP");
    }
  };

  // SyscallOp emits the syscall RIP, RCX/R11 updates and all dirty guest
  // register stores before this terminator. Keep that RIP for the HLE
  // dispatcher; it advances it after handling the syscall.
  if (!LazyMaterialize && !Arm64LazyMaterialize) {
    if (HasDeferredSyscallR11) {
      EmitFlushDeferredSyscallR11(Function, FastMem);
    }
    EmitFlushDeferredSyscallRip();
    EmitMaterializeGuestRegisters(Function, DirtyRegisters);
  }
  if (IsDecodedSyscall && GuestAddressSize == IR::OpSize::i64Bit) {
    constexpr uint32_t RipOffset = offsetof(FEXCore::Core::CpuStateFrame, State.rip);
    constexpr uint32_t RcxOffset = offsetof(FEXCore::Core::CpuStateFrame, State.gregs[FEXCore::X86State::REG_RCX]);
    constexpr uint32_t R11Offset = offsetof(FEXCore::Core::CpuStateFrame, State.gregs[FEXCore::X86State::REG_R11]);
    constexpr uint32_t Flags8Offset = offsetof(FEXCore::Core::CpuStateFrame, State.flags[8]);
    constexpr uint32_t PFOffset = offsetof(FEXCore::Core::CpuStateFrame, State.pf_raw);
    constexpr uint32_t AFOffset = offsetof(FEXCore::Core::CpuStateFrame, State.af_raw);
    constexpr uint32_t NZCVOffset = offsetof(FEXCore::Core::CpuStateFrame, State.flags[FEXCore::X86State::RFLAG_NZCV_LOC]);
    static_assert(Flags8Offset % 8 == 0 && FEXCore::X86State::RFLAG_TF_RAW_LOC == 8 &&
                  FEXCore::X86State::RFLAG_DF_RAW_LOC == 10 && FEXCore::X86State::RFLAG_ID_LOC == 21);

    // Store RCX = RIP + 2.
    if (!LazyMaterialize) {
      Function.LocalGet(WasmStateParameter);
    }
    if (ConstNextRIP) {
      Function.I64Const(std::bit_cast<int64_t>(*ConstNextRIP));
    } else {
      Function.LocalGet(WasmStateParameter);
      Require(Function.I64Load(RipOffset), "Wasm64 could not load RIP for syscall RCX");
      Function.I64Const(2);
      Function.I64Add();
    }
    if (LazyMaterialize) {
      Function.LocalSet(WasmFixedRegisterLocalBase + FEXCore::X86State::REG_RCX);
    } else {
      if ((UsedRegisters.GPRMask & (1u << FEXCore::X86State::REG_RCX)) != 0) {
        Function.LocalTee(WasmFixedRegisterLocalBase + FEXCore::X86State::REG_RCX);
      }
      Require(Function.I64Store(RcxOffset), "Wasm64 could not store syscall RCX");
    }

    // Store R11 = PackRFLAG (SIMD flags[8..23] + NZCV + PF + AF).
    if (LazyMaterialize && HasDeferredSyscallR11) {
      Function.I64Const(1);
      if (UsedRegisters.NZCV) {
        Function.LocalGet(WasmNZCVLocal);
        Function.I64ExtendI32U();
      } else {
        Function.LocalGet(WasmStateParameter);
        Require(Function.I64Load32U(NZCVOffset), "Wasm64 could not load NZCV for deferred syscall R11");
      }
      Function.I64Const(32);
      Function.I64Shl();
      Function.I64Or();

      if (UsedRegisters.PF) {
        Function.LocalGet(WasmFixedRegisterLocalBase + GuestPFRegister);
      } else {
        Function.LocalGet(WasmStateParameter);
        Require(Function.I64Load32U(PFOffset), "Wasm64 could not load pf_raw for deferred syscall R11");
      }
      Function.LocalTee(WasmScratchLocal0);
      Function.I64Const(0xFF);
      Function.I64And();
      Function.I64Const(8);
      Function.I64Shl();
      Function.I64Or();

      if (UsedRegisters.AF) {
        Function.LocalGet(WasmFixedRegisterLocalBase + GuestAFRegister);
      } else {
        Function.LocalGet(WasmStateParameter);
        Require(Function.I64Load32U(AFOffset), "Wasm64 could not load af_raw for deferred syscall R11");
      }
      Function.LocalGet(WasmScratchLocal0);
      Function.I64Xor();
      Function.I64Const(16);
      Function.I64And();
      Function.I64Or();
      Function.LocalSet(WasmMruWriteDeltaLocal);
    } else {
      if (!LazyMaterialize) {
        Function.LocalGet(WasmStateParameter);
      }
      if (HasHoistedSysFlags) {
        Function.LocalGet(WasmPackedSysFlagsLocal);
      } else {
        Function.LocalGet(WasmStateParameter);
        Require(Function.V128Load(Flags8Offset, 3), "Wasm64 could not load flags[8..23] for syscall R11");
        Function.LocalTee(WasmMemFastVecLocal);
        Function.I32Const(7);
        Function.I8x16Shl();
        Function.I8x16Bitmask();
        Function.I32Const(0x3F53);
        Function.I32And();
        Function.LocalGet(WasmMemFastVecLocal);
        Function.I8x16Bitmask();
        Function.I32Const(0x0004);
        Function.I32And();
        Function.I32Or();
        Function.I32Const(8);
        Function.I32Shl();
        Function.I64ExtendI32U();
        Function.I64Const(2);
        Function.I64Or();
      }

      if (UsedRegisters.NZCV) {
        Function.LocalGet(WasmNZCVLocal);
        Function.I64ExtendI32U();
      } else {
        Function.LocalGet(WasmStateParameter);
        Require(Function.I64Load32U(NZCVOffset), "Wasm64 could not load NZCV for syscall R11");
      }
      Function.LocalTee(WasmScratchLocal0);
      Function.I64Const(0xC0000000LL);
      Function.I64And();
      Function.I64Const(24);
      Function.I64ShrU();
      Function.I64Or();
      Function.LocalGet(WasmScratchLocal0);
      Function.I64Const(0x10000000LL);
      Function.I64And();
      Function.I64Const(17);
      Function.I64ShrU();
      Function.I64Or();
      Function.LocalGet(WasmScratchLocal0);
      Function.I64Const(29);
      Function.I64ShrU();
      Function.I64Const(1);
      Function.I64Xor();
      Function.I64Const(1);
      Function.I64And();
      Function.I64Or();

      if (UsedRegisters.PF) {
        Function.LocalGet(WasmFixedRegisterLocalBase + GuestPFRegister);
      } else {
        Function.LocalGet(WasmStateParameter);
        Require(Function.I64Load32U(PFOffset), "Wasm64 could not load pf_raw for syscall R11");
      }
      Function.LocalTee(WasmScratchLocal0);
      Function.I64Const(0xFF);
      Function.I64And();
      Function.I64Popcnt();
      Function.I64Const(1);
      Function.I64Xor();
      Function.I64Const(1);
      Function.I64And();
      Function.I64Const(2);
      Function.I64Shl();
      Function.I64Or();

      if (UsedRegisters.AF) {
        Function.LocalGet(WasmFixedRegisterLocalBase + GuestAFRegister);
      } else {
        Function.LocalGet(WasmStateParameter);
        Require(Function.I64Load32U(AFOffset), "Wasm64 could not load af_raw for syscall R11");
      }
      Function.LocalGet(WasmScratchLocal0);
      Function.I64Xor();
      Function.I64Const(16);
      Function.I64And();
      Function.I64Or();

      if (LazyMaterialize) {
        Function.LocalSet(WasmFixedRegisterLocalBase + FEXCore::X86State::REG_R11);
      } else {
        if ((UsedRegisters.GPRMask & (1u << FEXCore::X86State::REG_R11)) != 0) {
          Function.LocalTee(WasmFixedRegisterLocalBase + FEXCore::X86State::REG_R11);
        }
        Require(Function.I64Store(R11Offset), "Wasm64 could not store syscall R11");
      }
    }
  }
  if (CanInlineFast) {
    constexpr uint32_t BudgetOffset = offsetof(FEXCore::Core::CpuStateFrame, CooperativeDispatchBudget);
    constexpr uint32_t RipOffset = offsetof(FEXCore::Core::CpuStateFrame, State.rip);
    constexpr uint32_t RaxOffset = offsetof(FEXCore::Core::CpuStateFrame, State.gregs[FEXCore::X86State::REG_RAX]);
    constexpr uint32_t RdiOffset = offsetof(FEXCore::Core::CpuStateFrame, State.gregs[FEXCore::X86State::REG_RDI]);
    constexpr uint32_t RsiOffset = offsetof(FEXCore::Core::CpuStateFrame, State.gregs[FEXCore::X86State::REG_RSI]);
    constexpr uint32_t RdxOffset = offsetof(FEXCore::Core::CpuStateFrame, State.gregs[FEXCore::X86State::REG_RDX]);
    constexpr uint32_t GenOffset = offsetof(FEXCore::Core::CpuStateFrame, WasmSignalRestoreGeneration);
    constexpr uint32_t FastCtxPtrOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.ThreadDispatchRemoveCodeEntry);
    constexpr uint32_t CsIdxOffset = offsetof(FEXCore::Core::CpuStateFrame, State.cs_idx);

    auto EmitReadGuestGPR64 = [&](uint32_t Reg, uint32_t FrameOffset, const char* Msg) {
      if ((UsedRegisters.GPRMask & (1u << Reg)) != 0) {
        Function.LocalGet(WasmFixedRegisterLocalBase + Reg);
      } else {
        Function.LocalGet(WasmStateParameter);
        Require(Function.I64Load(FrameOffset), "{}", Msg);
      }
    };
    auto EmitReadGuestGPR32 = [&](uint32_t Reg, uint32_t FrameOffset, const char* Msg) {
      if ((UsedRegisters.GPRMask & (1u << Reg)) != 0) {
        Function.LocalGet(WasmFixedRegisterLocalBase + Reg);
        Function.I32WrapI64();
      } else {
        Function.LocalGet(WasmStateParameter);
        Require(Function.I32Load(FrameOffset), "{}", Msg);
      }
    };
    auto EmitReadGuestGPR32U64 = [&](uint32_t Reg, uint32_t FrameOffset, const char* Msg) {
      if ((UsedRegisters.GPRMask & (1u << Reg)) != 0) {
        Function.LocalGet(WasmFixedRegisterLocalBase + Reg);
        Function.I32WrapI64();
        Function.I64ExtendI32U();
      } else {
        Function.LocalGet(WasmStateParameter);
        Require(Function.I64Load32U(FrameOffset), "{}", Msg);
      }
    };

    if (HasRawSyscall) {
      constexpr int64_t Wasm64SysRead = 63;
      constexpr int64_t Wasm64SysWrite = 64;
      constexpr int64_t Wasm64SysClockGettime = 113;
      constexpr int64_t Wasm64SysSchedYield = 124;
      constexpr int64_t Wasm64SysGetpid = 172;
      constexpr int64_t Wasm64SysGetppid = 173;
      constexpr int64_t Wasm64SysGettid = 178;
#if defined(ARCHITECTURE_wasm64)
      static_assert(SYS_read == Wasm64SysRead);
      static_assert(SYS_write == Wasm64SysWrite);
      static_assert(SYS_clock_gettime == Wasm64SysClockGettime);
      static_assert(SYS_sched_yield == Wasm64SysSchedYield);
      static_assert(SYS_getpid == Wasm64SysGetpid);
      static_assert(SYS_getppid == Wasm64SysGetppid);
      static_assert(SYS_gettid == Wasm64SysGettid);
#endif

      auto EmitBranchOnSudActive = [&](uint32_t FastCtxLocal, auto&& BranchMissFn) {
        EmitFastSyscallSudGate(
            Function,
            FastCtxLocal,
            WasmScratchLocal0,
            [](bool Ok, const char* Msg) { Require(Ok, "{}", Msg); },
            BranchMissFn);
      };

      bool SkipDuplicateInlineBlock = false;
      if (HasHoistedFastSyscall && !WritesCsIdx && LazyMaterialize && SystemImports->RawSyscallFlags) {
        if (LastConstantRAX.has_value() &&
            (*LastConstantRAX == 110 || *LastConstantRAX == 39 || *LastConstantRAX == 186 || *LastConstantRAX == 24)) {
          SkipDuplicateInlineBlock = true;
          const int64_t FastHostNR =
            *LastConstantRAX == 110 ? Wasm64SysGetppid :
            *LastConstantRAX == 39  ? Wasm64SysGetpid :
            *LastConstantRAX == 186 ? Wasm64SysGettid :
                                      Wasm64SysSchedYield;
          Function.Block();
          const uint32_t FastLeafMissDepth = Function.CurrentControlDepth();
          auto BranchLeafMiss = [&](const char* Msg) {
            const uint32_t CurDepth = Function.CurrentControlDepth();
            Require(CurDepth >= FastLeafMissDepth, "Wasm64 fast leaf syscall miss depth underflow");
            Require(Function.BrIfUnlikely(CurDepth - FastLeafMissDepth), Msg);
          };
          Function.LocalGet(WasmMruReadPageLocal);
          Function.I64Eqz();
          BranchLeafMiss("Wasm64 could not branch on null FastSyscallContext at fast leaf syscall");
          Function.LocalGet(WasmMruReadDeltaLocal);
          Function.I32WrapI64();
          Function.I32Const(static_cast<int32_t>(WasmFastSyscallContext::FlagSingleThreadedNoCustomSig));
          Function.I32And();
          Function.I32Eqz();
          BranchLeafMiss("Wasm64 could not branch on fast leaf syscall flags");
          EmitBranchOnSudActive(WasmMruReadPageLocal, BranchLeafMiss);
          Function.I64Const(FastHostNR);
          for (int i = 0; i < 6; ++i) {
            Function.I64Const(0);
          }
          CallImport(*SystemImports->RawSyscallFlags);
          Function.LocalSet(WasmFixedRegisterLocalBase + FEXCore::X86State::REG_RAX);
          EmitNestedBlockJump(*this, *NextEntryBlockIndex);
          Function.End();
        } else if (LastConstantRAX.has_value() && *LastConstantRAX == 228 && HasHoistedStackPage) {
          Function.Block();
          const uint32_t FastClkMissDepth = Function.CurrentControlDepth();
          auto BranchClkMiss = [&](const char* Msg) {
            const uint32_t CurDepth = Function.CurrentControlDepth();
            Require(CurDepth >= FastClkMissDepth, "Wasm64 fast clock_gettime miss depth underflow");
            Require(Function.BrIfUnlikely(CurDepth - FastClkMissDepth), Msg);
          };
          Function.LocalGet(WasmMruReadPageLocal);
          Function.I64Eqz();
          BranchClkMiss("Wasm64 could not branch on null FastSyscallContext at fast clock_gettime");
          Function.LocalGet(WasmMruReadDeltaLocal);
          Function.I64Const(static_cast<int64_t>(WasmFastSyscallContext::FlagSingleThreadedNoCustomSig));
          Function.I64And();
          Function.I64Eqz();
          BranchClkMiss("Wasm64 could not branch on fast clock_gettime flags");
          EmitBranchOnSudActive(WasmMruReadPageLocal, BranchClkMiss);
          EmitReadGuestGPR32(FEXCore::X86State::REG_RDI, RdiOffset,
                             "Wasm64 could not load clockid at fast clock_gettime");
          Function.I32Const(1);
          Function.I32Ne();
          BranchClkMiss("Wasm64 could not branch on non-monotonic fast clockid");
          EmitReadGuestGPR64(FEXCore::X86State::REG_RSI, RsiOffset,
                             "Wasm64 could not load timespec ptr at fast clock_gettime");
          Function.LocalTee(WasmMemFastAddrLocal);
          Function.LocalGet(WasmStackGuestPageLocal);
          Function.I64Sub();
          Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize - 16));
          Function.I64GtU();
          BranchClkMiss("Wasm64 could not branch on fast clock_gettime stack page miss");
          Function.I64Const(Wasm64SysClockGettime);
          Function.I64Const(1);
          Function.LocalGet(WasmMemFastAddrLocal);
          Function.LocalGet(WasmStackHostDeltaLocal);
          Function.I64Add();
          Function.I64Const(0);
          Function.I64Const(0);
          Function.I64Const(0);
          Function.I64Const(0);
          CallImport(*SystemImports->RawSyscallFlags);
          Function.LocalSet(WasmFixedRegisterLocalBase + FEXCore::X86State::REG_RAX);
          EmitNestedBlockJump(*this, *NextEntryBlockIndex);
          Function.End();
        } else if (!LastConstantRAX.has_value() && HasHoistedStackPage) {
          Function.Block();
          const uint32_t FastRWMissDepth = Function.CurrentControlDepth();
          auto BranchRWMiss = [&](const char* Msg) {
            const uint32_t CurDepth = Function.CurrentControlDepth();
            Require(CurDepth >= FastRWMissDepth, "Wasm64 fast read/write miss depth underflow");
            Require(Function.BrIfUnlikely(CurDepth - FastRWMissDepth), Msg);
          };
          constexpr int64_t FastRWFlags = static_cast<int64_t>(
            WasmFastSyscallContext::FlagSingleThreadedNoCustomSig |
            WasmFastSyscallContext::FlagSingleThreadedNoSharedMap);
          Function.LocalGet(WasmMruReadPageLocal);
          Function.I64Eqz();
          BranchRWMiss("Wasm64 could not branch on null FastSyscallContext at fast read/write");
          Function.LocalGet(WasmMruReadDeltaLocal);
          Function.I64Const(FastRWFlags);
          Function.I64And();
          Function.I64Const(FastRWFlags);
          Function.I64Ne();
          BranchRWMiss("Wasm64 could not branch on fast read/write flags");
          EmitBranchOnSudActive(WasmMruReadPageLocal, BranchRWMiss);

          Function.LocalGet(WasmMruWritePageLocal);
          Function.I64Eqz();
          BranchRWMiss("Wasm64 could not branch on null FdModeTable at fast read/write");

          EmitReadGuestGPR64(FEXCore::X86State::REG_RAX, RaxOffset,
                             "Wasm64 could not load RAX at fast read/write");
          Function.LocalTee(WasmScratchLocal0);
          Function.I64Const(1);
          Function.I64GtU();
          BranchRWMiss("Wasm64 could not branch on non-read/write RAX");

          EmitReadGuestGPR32U64(FEXCore::X86State::REG_RDI, RdiOffset,
                                "Wasm64 could not load FD at fast read/write");
          Function.LocalTee(WasmScratchLocal1);
          Function.I64Const(1024);
          Function.I64GeU();
          BranchRWMiss("Wasm64 could not branch on out-of-range FD at fast read/write");

          Function.LocalGet(WasmMruWritePageLocal);
          Function.LocalGet(WasmScratchLocal1);
          Function.I64Const(2);
          Function.I64Shl();
          Function.I64Add();
          Require(Function.I64Load32U(0), "Wasm64 could not load cached FD mode at fast read/write");
          Function.I64Const(0xF000);
          Function.I64And();
          Function.I64Const(0x1000);
          Function.I64Sub();
          Function.I64Const(0x1000);
          Function.I64GtU();
          BranchRWMiss("Wasm64 could not branch on uncached FD mode at fast read/write");

          EmitReadGuestGPR64(FEXCore::X86State::REG_RDX, RdxOffset,
                             "Wasm64 could not load Count at fast read/write");
          Function.LocalTee(WasmMemFastValLocal);
          Function.I64Const(1);
          Function.I64Sub();
          Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize));
          Function.I64GeU();
          BranchRWMiss("Wasm64 could not branch on out-of-range Count at fast read/write");

          EmitReadGuestGPR64(FEXCore::X86State::REG_RSI, RsiOffset,
                             "Wasm64 could not load Buffer at fast read/write");
          Function.LocalTee(WasmMemFastAddrLocal);
          Function.LocalGet(WasmStackGuestPageLocal);
          Function.I64Sub();
          Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize));
          Function.LocalGet(WasmMemFastValLocal);
          Function.I64Sub();
          Function.I64GtU();
          BranchRWMiss("Wasm64 could not branch on fast read/write stack page miss");

          Function.I64Const(Wasm64SysRead);
          Function.LocalGet(WasmScratchLocal0);
          Function.I64Add();
          Function.LocalGet(WasmScratchLocal1);
          Function.LocalGet(WasmMemFastAddrLocal);
          Function.LocalGet(WasmStackHostDeltaLocal);
          Function.I64Add();
          Function.LocalGet(WasmMemFastValLocal);
          Function.I64Const(0);
          Function.I64Const(0);
          Function.I64Const(0);
          CallImport(*SystemImports->RawSyscallFlags);
          Function.LocalTee(WasmFixedRegisterLocalBase + FEXCore::X86State::REG_RAX);
          Function.I64Const(-static_cast<int64_t>(EBADF));
          Function.I64Eq();
          Function.IfUnlikely();
          Function.LocalGet(WasmMruWritePageLocal);
          Function.LocalGet(WasmScratchLocal1);
          Function.I64Const(2);
          Function.I64Shl();
          Function.I64Add();
          Function.I32Const(0);
          Require(Function.I32Store(0), "Wasm64 could not clear FdModeTable on fast EBADF");
          Function.End();
          EmitNestedBlockJump(*this, *NextEntryBlockIndex);
          Function.End();
        }
      }

      if (!SkipDuplicateInlineBlock) {
        Function.Block();
        const uint32_t MissDepth = Function.CurrentControlDepth();
      auto BranchMiss = [&](const char* Msg) {
        const uint32_t CurDepth = Function.CurrentControlDepth();
        Require(CurDepth >= MissDepth, "Wasm64 inline syscall miss depth underflow");
        Require(Function.BrIfUnlikely(CurDepth - MissDepth), Msg);
      };

      // Load FastCtx pointer; null means fast syscall or SUD-free fast path is disabled.
      if (HasHoistedFastSyscall) {
        Function.LocalGet(WasmMruReadPageLocal);
        Function.LocalTee(WasmMemFastPtrLocal);
      } else {
        Function.LocalGet(WasmStateParameter);
        Require(Function.I64Load(FastCtxPtrOffset), "Wasm64 could not load FastSyscallContext pointer");
        Function.LocalTee(WasmMemFastPtrLocal);
      }
      Function.I64Eqz();
      BranchMiss("Wasm64 could not branch on null FastSyscallContext");
      EmitBranchOnSudActive(WasmMemFastPtrLocal, BranchMiss);

      if (WritesCsIdx) {
        Function.LocalGet(WasmStateParameter);
        Require(Function.I64Load16U(CsIdxOffset), "Wasm64 could not load cs_idx at inline syscall");
        Function.LocalGet(WasmMemFastPtrLocal);
        Require(Function.I64Load(offsetof(WasmFastSyscallContext, ExpectedCsIdx)),
                "Wasm64 could not load ExpectedCsIdx at inline syscall");
        Function.I64Ne();
        BranchMiss("Wasm64 could not branch on cs_idx mismatch at inline syscall");
      }

      if (HasHoistedFastSyscall) {
        Function.LocalGet(WasmMruReadDeltaLocal);
      } else {
        Function.LocalGet(WasmMemFastPtrLocal);
        Require(Function.I64Load32U(offsetof(WasmFastSyscallContext, FastFlags)),
                "Wasm64 could not load FastFlags at inline syscall");
      }
      Function.LocalTee(WasmArithmeticResultLocal);
      Function.I64Const(static_cast<int64_t>(WasmFastSyscallContext::FlagSingleThreadedNoCustomSig));
      Function.I64And();
      Function.I64Eqz();
      Function.IfUnlikely();
      if (LazyMaterialize) {
        if (HasDeferredSyscallR11) {
          EmitFlushDeferredSyscallR11(Function, FastMem);
        }
        EmitFlushDeferredSyscallRip();
        EmitMaterializeGuestRegisters(Function, DirtyRegisters);
      }
      // Snapshot signal-restore generation before issuing host syscall.
      Function.LocalGet(WasmStateParameter);
      Require(Function.I64Load(GenOffset), "Wasm64 could not load SignalRestoreGeneration");
      Function.LocalSet(WasmForeignGenerationLocal);
      Function.End();

      // Consumes i64 syscall result on top of stack and tail-exits to RIP + 2.
      auto EmitFinishInlineSyscall = [&]() {
        Function.LocalSet(WasmScratchLocal2);
        Function.LocalGet(WasmArithmeticResultLocal);
        Function.I64Const(static_cast<int64_t>(WasmFastSyscallContext::FlagSingleThreadedNoCustomSig));
        Function.I64And();
        Function.I64Eqz();
        Function.IfUnlikely();
        Function.LocalGet(WasmStateParameter);
        Require(Function.I64Load(GenOffset), "Wasm64 could not reload SignalRestoreGeneration");
        Function.LocalGet(WasmForeignGenerationLocal);
        Function.I64Ne();
        Function.IfUnlikely();
        if (HasLocalBudget) {
          EmitFlushLocalBudget(Function);
        }
        Function.I64Const(static_cast<int64_t>(WasmExitReason::Continue));
        Function.Return();
        Function.End();
        Function.End();

        if (NextEntryBlockIndex.has_value()) {
          Function.LocalGet(WasmScratchLocal2);
          Function.LocalSet(WasmFixedRegisterLocalBase + FEXCore::X86State::REG_RAX);
          EmitNestedBlockJump(*this, *NextEntryBlockIndex);
        } else {
          Function.LocalGet(WasmStateParameter);
          Function.LocalGet(WasmScratchLocal2);
          Require(Function.I64Store(RaxOffset), "Wasm64 could not store inline syscall RAX");
          if (ConstNextRIP) {
            Function.LocalGet(WasmStateParameter);
            Function.I64Const(std::bit_cast<int64_t>(*ConstNextRIP));
            Function.LocalTee(WasmScratchLocal1);
            Require(Function.I64Store(RipOffset), "Wasm64 could not store constant next RIP after inline syscall");
          } else {
            Function.LocalGet(WasmStateParameter);
            Function.LocalGet(WasmStateParameter);
            Require(Function.I64Load(RipOffset), "Wasm64 could not load RIP after inline syscall");
            Function.I64Const(2);
            Function.I64Add();
            Function.LocalTee(WasmScratchLocal1);
            Require(Function.I64Store(RipOffset), "Wasm64 could not store next RIP after inline syscall");
          }
          EmitTailExitSequence(Function, GuestRegisterMask {}, SystemImports, ImportTracker, WritesCsIdx, true,
                               ConstNextRIP, GuestEntry, SelfReturnCallRelocs, HasLocalBudget, false, FastMem);
        }
      };

      // Translates WasmMemFastAddrLocal (GuestAddr) with Width (either constant or WasmMemFastValLocal)
      // and leaves HostAddr (i64) on the stack, or branches to MissDepth.
      auto EmitInlinePageTranslate = [&](uint32_t RequiredPerm, std::optional<uint32_t> ConstWidth) {
        constexpr uint32_t Entries = offsetof(WasmMemoryPageCache, Entries);
        constexpr uint32_t Scale = 5;
        constexpr uint32_t Unit = 1u << Scale;
        static_assert(sizeof(WasmMemoryPageCacheEntry) == Unit);
        constexpr uint64_t EpochMask = UINT64_C(0xffffffff00000000);

        if (HasHoistedStackPage) {
          Function.LocalGet(WasmMemFastAddrLocal);
          Function.LocalGet(WasmStackGuestPageLocal);
          Function.I64Sub();
          Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize));
          if (ConstWidth) {
            Function.I64Const(static_cast<int64_t>(*ConstWidth));
          } else {
            Function.LocalGet(WasmMemFastValLocal);
          }
          Function.I64Sub();
          Function.I64LeU();
          Function.If();
          Function.LocalGet(WasmMemFastAddrLocal);
          Function.LocalGet(WasmStackHostDeltaLocal);
          Function.I64Add();
          Function.LocalSet(WasmScratchLocal2);
          Function.Else();
        }

        if (HasHoistedPageCache) {
          // Fast path: reuse prologue-hoisted WasmPageCacheLocal and WasmMemorySeqReadTagLocal.
          Function.LocalGet(WasmPageCacheLocal);
          Function.LocalTee(WasmScratchLocal0);
          Function.I64Eqz();
          BranchMiss("Wasm64 could not branch on null hoisted PageCache");

          // EntryPtr = PageCache + (((GuestAddr >> 7) ^ (GuestAddr >> 21)) & ((Size - 1) << 5)).
          Function.LocalGet(WasmScratchLocal0);
          Function.LocalGet(WasmMemFastAddrLocal);
          Function.I64Const(WasmMemoryPageShift - Scale);
          Function.I64ShrU();
          Function.LocalGet(WasmMemFastAddrLocal);
          Function.I64Const(WasmMemoryPageShift + WasmMemoryPageCache::MixShift - Scale);
          Function.I64ShrU();
          Function.I64Xor();
          Function.I64Const(static_cast<int64_t>((WasmMemoryPageCacheSize - 1) * Unit));
          Function.I64And();
          Function.I64Add();
          Function.LocalTee(WasmScratchLocal0);

          // Check (PermsAndEpoch & (EpochMask | RequiredPerm)) == ExpectedTag.
          Require(Function.I64Load(Entries + offsetof(WasmMemoryPageCacheEntry, Perms)),
                  "Wasm64 could not load PageCache entry Perms/Epoch");
          Function.I64Const(std::bit_cast<int64_t>(EpochMask | RequiredPerm));
          Function.I64And();
          Function.LocalGet(WasmMemorySeqReadTagLocal);
          if (RequiredPerm != WasmGuestAddressSpace::Read) {
            Function.I64Const(static_cast<int64_t>(WasmGuestAddressSpace::Read ^ RequiredPerm));
            Function.I64Xor();
          }
          Function.I64Ne();
          BranchMiss("Wasm64 could not branch on PageCache perm/epoch mismatch");
        } else {
          // Fallback when PageCache was not hoisted (e.g. MemoryLoad/Store imports unavailable).
          Function.LocalGet(WasmMemFastPtrLocal);
          Require(Function.I64Load(offsetof(WasmFastSyscallContext, WriterStatePtr)), "Wasm64 could not load WriterStatePtr");
          Require(Function.I32Load(0), "Wasm64 could not load WriterState");
          BranchMiss("Wasm64 could not branch on active memory writer");

          Function.LocalGet(WasmMemFastPtrLocal);
          Require(Function.I64Load(offsetof(WasmFastSyscallContext, MemorySeqPtr)), "Wasm64 could not load MemorySeqPtr");
          Require(Function.I64Load(0), "Wasm64 could not load MemorySeq");
          Function.LocalTee(WasmScratchLocal2);
          Function.I32WrapI64();
          Function.I32Const(1);
          Function.I32And();
          BranchMiss("Wasm64 could not branch on odd MemorySeq");

          Function.LocalGet(WasmMemFastPtrLocal);
          Require(Function.I64Load(offsetof(WasmFastSyscallContext, PageCache)), "Wasm64 could not load PageCache");
          Function.LocalTee(WasmScratchLocal0);
          Require(Function.I64Load(offsetof(WasmMemoryPageCache, LocalEpoch)), "Wasm64 could not load PageCache LocalEpoch");
          Function.LocalGet(WasmScratchLocal2);
          Function.I64Ne();
          BranchMiss("Wasm64 could not branch on PageCache LocalEpoch mismatch");

          Function.LocalGet(WasmScratchLocal0);
          Function.LocalGet(WasmMemFastAddrLocal);
          Function.I64Const(WasmMemoryPageShift - Scale);
          Function.I64ShrU();
          Function.LocalGet(WasmMemFastAddrLocal);
          Function.I64Const(WasmMemoryPageShift + WasmMemoryPageCache::MixShift - Scale);
          Function.I64ShrU();
          Function.I64Xor();
          Function.I64Const(static_cast<int64_t>((WasmMemoryPageCacheSize - 1) * Unit));
          Function.I64And();
          Function.I64Add();
          Function.LocalTee(WasmScratchLocal0);

          Require(Function.I64Load(Entries + offsetof(WasmMemoryPageCacheEntry, Perms)),
                  "Wasm64 could not load PageCache entry Perms/Epoch");
          Function.I64Const(std::bit_cast<int64_t>(EpochMask | RequiredPerm));
          Function.I64And();
          Function.LocalGet(WasmScratchLocal2);
          Function.I64Const(32);
          Function.I64Shl();
          Function.I64Const(RequiredPerm);
          Function.I64Or();
          Function.I64Ne();
          BranchMiss("Wasm64 could not branch on PageCache perm/epoch mismatch");
        }

        // Check (GuestAddr - Entry.GuestPage) > (WasmMemoryPageSize - Width).
        Function.LocalGet(WasmMemFastAddrLocal);
        Function.LocalGet(WasmScratchLocal0);
        Require(Function.I64Load(Entries + offsetof(WasmMemoryPageCacheEntry, GuestPage)),
                "Wasm64 could not load PageCache GuestPage");
        Function.I64Sub();
        Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize));
        if (ConstWidth) {
          Function.I64Const(static_cast<int64_t>(*ConstWidth));
        } else {
          Function.LocalGet(WasmMemFastValLocal);
        }
        Function.I64Sub();
        Function.I64GtU();
        BranchMiss("Wasm64 could not branch on PageCache page/width miss");

        // HostAddr = GuestAddr + Entry.HostDelta.
        Function.LocalGet(WasmMemFastAddrLocal);
        Function.LocalGet(WasmScratchLocal0);
        Require(Function.I64Load(Entries + offsetof(WasmMemoryPageCacheEntry, HostDelta)),
                "Wasm64 could not load PageCache HostDelta");
        Function.I64Add();
        if (HasHoistedStackPage) {
          Function.LocalSet(WasmScratchLocal2);
          Function.End();
          Function.LocalGet(WasmScratchLocal2);
        }
      };

      auto EmitLeaf0Syscall = [&](int64_t HostNR) {
        Function.I64Const(HostNR);
        if (SystemImports->RawSyscallFlags) {
          for (int i = 0; i < 6; ++i) {
            Function.I64Const(0);
          }
          CallImport(*SystemImports->RawSyscallFlags);
        } else {
          CallImport(*SystemImports->RawSyscall0);
        }
        EmitFinishInlineSyscall();
      };

      auto EmitClockGettimeSyscall = [&]() {
        EmitReadGuestGPR32(FEXCore::X86State::REG_RDI, RdiOffset,
                           "Wasm64 could not load clockid at inline clock_gettime");
        Function.I32Const(1); // CLOCK_MONOTONIC
        Function.I32Ne();
        BranchMiss("Wasm64 could not branch on non-monotonic clockid");
        EmitReadGuestGPR64(FEXCore::X86State::REG_RSI, RsiOffset,
                           "Wasm64 could not load timespec ptr at inline clock_gettime");
        Function.LocalSet(WasmMemFastAddrLocal);
        EmitInlinePageTranslate(WasmGuestAddressSpace::Write, 16);
        Function.LocalSet(WasmScratchLocal2);
        Function.I64Const(Wasm64SysClockGettime);
        Function.I64Const(1);
        Function.LocalGet(WasmScratchLocal2);
        Function.I64Const(0);
        if (SystemImports->RawSyscallFlags) {
          Function.I64Const(0);
          Function.I64Const(0);
          Function.I64Const(0);
          CallImport(*SystemImports->RawSyscallFlags);
        } else {
          CallImport(*SystemImports->RawSyscall3);
        }
        EmitFinishInlineSyscall();
      };

      auto EmitReadWriteArm = [&](bool IsRead) {
        EmitInlinePageTranslate(IsRead ? WasmGuestAddressSpace::Write : WasmGuestAddressSpace::Read, std::nullopt);
        Function.LocalSet(WasmScratchLocal2);
        Function.I64Const(IsRead ? Wasm64SysRead : Wasm64SysWrite);
        Function.LocalGet(WasmScratchLocal1);
        Function.LocalGet(WasmScratchLocal2);
        Function.LocalGet(WasmMemFastValLocal);
        if (SystemImports->RawSyscallFlags) {
          Function.I64Const(0);
          Function.I64Const(0);
          Function.I64Const(0);
          CallImport(*SystemImports->RawSyscallFlags);
        } else {
          CallImport(*SystemImports->RawSyscall3);
        }
        Function.LocalTee(WasmScratchLocal2);
        Function.I64Const(-static_cast<int64_t>(EBADF));
        Function.I64Eq();
        Function.If();
        Function.LocalGet(WasmMemFastPtrLocal);
        Require(Function.I64Load(offsetof(WasmFastSyscallContext, FdModeTable)), "Wasm64 could not load FdModeTable on EBADF");
        Function.LocalGet(WasmScratchLocal1);
        Function.I64Const(2);
        Function.I64Shl();
        Function.I64Add();
        Function.I32Const(0);
        Require(Function.I32Store(0), "Wasm64 could not clear FdModeTable on EBADF");
        Function.End();
        Function.LocalGet(WasmScratchLocal2);
        EmitFinishInlineSyscall();
      };

      auto EmitReadWriteSyscall = [&](std::optional<bool> ConstIsRead) {
        // Single-threaded & no shared file mappings check via precomputed FastFlags.
        Function.LocalGet(WasmArithmeticResultLocal);
        Function.I64Const(static_cast<int64_t>(WasmFastSyscallContext::FlagSingleThreadedNoSharedMap));
        Function.I64And();
        Function.I64Eqz();
        BranchMiss("Wasm64 could not branch on multithreaded or shared-mapping inline read/write");

        // Check 0 <= FD < 1024 and cached mode is S_IFCHR or S_IFIFO.
        EmitReadGuestGPR32U64(FEXCore::X86State::REG_RDI, RdiOffset,
                              "Wasm64 could not load FD at inline read/write");
        Function.LocalTee(WasmScratchLocal1);
        Function.I64Const(1024);
        Function.I64GeU();
        BranchMiss("Wasm64 could not branch on out-of-range FD");

        if (HasHoistedFastSyscall) {
          Function.LocalGet(WasmMruWritePageLocal);
        } else {
          Function.LocalGet(WasmMemFastPtrLocal);
          Require(Function.I64Load(offsetof(WasmFastSyscallContext, FdModeTable)), "Wasm64 could not load FdModeTable");
        }
        Function.LocalTee(WasmScratchLocal2);
        Function.I64Eqz();
        BranchMiss("Wasm64 could not branch on null FdModeTable at inline read/write");
        Function.LocalGet(WasmScratchLocal2);
        Function.LocalGet(WasmScratchLocal1);
        Function.I64Const(2);
        Function.I64Shl();
        Function.I64Add();
        Require(Function.I64Load32U(0), "Wasm64 could not load cached FD mode");
        Function.I64Const(0xF000);
        Function.I64And();
        Function.I64Const(0x1000); // S_IFIFO
        Function.I64Sub();
        Function.I64Const(0x1000); // S_IFCHR - S_IFIFO
        Function.I64GtU();
        BranchMiss("Wasm64 could not branch on uncached/regular FD mode");

        // Check 1 <= Count <= WasmMemoryPageSize.
        EmitReadGuestGPR64(FEXCore::X86State::REG_RDX, RdxOffset,
                           "Wasm64 could not load Count at inline read/write");
        Function.LocalTee(WasmMemFastValLocal);
        Function.I64Const(1);
        Function.I64Sub();
        Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize));
        Function.I64GeU();
        BranchMiss("Wasm64 could not branch on out-of-range Count");

        EmitReadGuestGPR64(FEXCore::X86State::REG_RSI, RsiOffset,
                           "Wasm64 could not load Buffer at inline read/write");
        Function.LocalSet(WasmMemFastAddrLocal);

        if (ConstIsRead.has_value()) {
          EmitReadWriteArm(*ConstIsRead);
        } else if (HasHoistedStackPage && SystemImports->RawSyscallFlags) {
          Function.LocalGet(WasmMemFastAddrLocal);
          Function.LocalGet(WasmStackGuestPageLocal);
          Function.I64Sub();
          Function.I64Const(static_cast<int64_t>(WasmMemoryPageSize));
          Function.LocalGet(WasmMemFastValLocal);
          Function.I64Sub();
          Function.I64LeU();
          Function.If();
            Function.I64Const(Wasm64SysRead);
            Function.LocalGet(WasmScratchLocal0);
            Function.I64Add();
            Function.LocalGet(WasmScratchLocal1);
            Function.LocalGet(WasmMemFastAddrLocal);
            Function.LocalGet(WasmStackHostDeltaLocal);
            Function.I64Add();
            Function.LocalGet(WasmMemFastValLocal);
            Function.I64Const(0);
            Function.I64Const(0);
            Function.I64Const(0);
            CallImport(*SystemImports->RawSyscallFlags);
            Function.LocalTee(WasmScratchLocal2);
            Function.I64Const(-static_cast<int64_t>(EBADF));
            Function.I64Eq();
            Function.If();
              if (HasHoistedFastSyscall) {
                Function.LocalGet(WasmMruWritePageLocal);
              } else {
                Function.LocalGet(WasmMemFastPtrLocal);
                Require(Function.I64Load(offsetof(WasmFastSyscallContext, FdModeTable)), "Wasm64 could not load FdModeTable on EBADF");
              }
              Function.LocalGet(WasmScratchLocal1);
              Function.I64Const(2);
              Function.I64Shl();
              Function.I64Add();
              Function.I32Const(0);
              Require(Function.I32Store(0), "Wasm64 could not clear FdModeTable on EBADF");
            Function.End();
            Function.LocalGet(WasmScratchLocal2);
            EmitFinishInlineSyscall();
          Function.Else();
            Function.LocalGet(WasmScratchLocal0);
            Function.I64Eqz();
            Function.If();
            EmitReadWriteArm(true);
            Function.Else();
            EmitReadWriteArm(false);
            Function.End();
          Function.End();
        } else {
          Function.LocalGet(WasmScratchLocal0);
          Function.I64Eqz();
          Function.If();
          EmitReadWriteArm(true);
          Function.Else();
          EmitReadWriteArm(false);
          Function.End();
        }
      };

      if (LastConstantRAX.has_value()) {
        switch (*LastConstantRAX) {
        case 110: EmitLeaf0Syscall(Wasm64SysGetppid); break;
        case 228: EmitClockGettimeSyscall(); break;
        case 0: EmitReadWriteSyscall(true); break;
        case 1: EmitReadWriteSyscall(false); break;
        case 39: EmitLeaf0Syscall(Wasm64SysGetpid); break;
        case 186: EmitLeaf0Syscall(Wasm64SysGettid); break;
        case 24: EmitLeaf0Syscall(Wasm64SysSchedYield); break;
        default: Require(false, "Wasm64 unexpected constant RAX {} in inline syscall", *LastConstantRAX); break;
        }
      } else {
        // Load x86-64 syscall number (RAX).
        EmitReadGuestGPR64(FEXCore::X86State::REG_RAX, RaxOffset,
                           "Wasm64 could not load RAX at inline syscall");
        Function.LocalSet(WasmScratchLocal0);

        // Case 0 (read) or 1 (write) first for dynamic syscall wrappers (__syscall_cp_c).
        Function.LocalGet(WasmScratchLocal0);
        Function.I64Const(1);
        Function.I64LeU();
        Function.If();
        EmitReadWriteSyscall(std::nullopt);
        Function.End();

        // Case 110: getppid
        Function.LocalGet(WasmScratchLocal0);
        Function.I64Const(110);
        Function.I64Eq();
        Function.If();
        EmitLeaf0Syscall(Wasm64SysGetppid);
        Function.End();

        // Case 228: clock_gettime
        Function.LocalGet(WasmScratchLocal0);
        Function.I64Const(228);
        Function.I64Eq();
        Function.If();
        EmitClockGettimeSyscall();
        Function.End();

        // Case 39: getpid, 186: gettid, 24: sched_yield
        Function.LocalGet(WasmScratchLocal0);
        Function.I64Const(39);
        Function.I64Eq();
        Function.If();
        EmitLeaf0Syscall(Wasm64SysGetpid);
        Function.End();

        Function.LocalGet(WasmScratchLocal0);
        Function.I64Const(186);
        Function.I64Eq();
        Function.If();
        EmitLeaf0Syscall(Wasm64SysGettid);
        Function.End();

        Function.LocalGet(WasmScratchLocal0);
        Function.I64Const(24);
        Function.I64Eq();
        Function.If();
        EmitLeaf0Syscall(Wasm64SysSchedYield);
        Function.End();
      }

      Function.End(); // InlineMiss
      }
    }
    if (LazyMaterialize) {
      if (HasDeferredSyscallR11) {
        EmitFlushDeferredSyscallR11(Function, FastMem);
      }
      EmitFlushDeferredSyscallRip();
      EmitMaterializeGuestRegisters(Function, DirtyRegisters);
    }
    if (HasLocalBudget) {
      EmitFlushLocalBudget(Function);
    }

    // Fallback to C++ WafexFastSyscall(Frame) when cooperative dispatch budget remains.
    Function.LocalGet(WasmStateParameter);
    Require(Function.I32Load(BudgetOffset), "Wasm64 could not load cooperative dispatch budget at syscall fallback");
    Function.If();
    Function.LocalGet(WasmStateParameter);
    CallImport(*SystemImports->FastSyscall);
    Function.If();
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load(RipOffset, 3), "Wasm64 could not load guest RIP after fast syscall");
    Function.LocalSet(WasmScratchLocal1);
    EmitTailExitSequence(Function, GuestRegisterMask {}, SystemImports, ImportTracker, WritesCsIdx, true,
                         std::nullopt, GuestEntry, SelfReturnCallRelocs, false, false, FastMem);
    Function.End();
    Function.End();
  } else if (HasInlineX86Getpid) {
    constexpr uint32_t RipOffset = offsetof(FEXCore::Core::CpuStateFrame, State.rip);
    constexpr uint32_t RaxOffset = offsetof(FEXCore::Core::CpuStateFrame, State.gregs[FEXCore::X86State::REG_RAX]);
    Function.LocalGet(WasmStateParameter);
    Require(Function.I64Load(*SystemImports->InlineArm64GetpidOffset),
            "Wasm64 could not load inline x86_64 getpid value");
    Function.LocalTee(WasmScratchLocal2);
    Function.I64Eqz();
    Function.I32Eqz();
    if (!LastConstantRAX.has_value()) {
      if ((UsedRegisters.GPRMask & (1u << FEXCore::X86State::REG_RAX)) != 0) {
        Function.LocalGet(WasmFixedRegisterLocalBase + FEXCore::X86State::REG_RAX);
      } else {
        Function.LocalGet(WasmStateParameter);
        Require(Function.I64Load(RaxOffset), "Wasm64 could not load RAX for inline x86_64 getpid");
      }
      Function.I64Const(static_cast<int64_t>(SystemImports->InlineGetpidNr));
      Function.I64Eq();
      Function.I32And();
    }
    Function.If();
    if (NextEntryBlockIndex.has_value()) {
      if ((UsedRegisters.GPRMask & (1u << FEXCore::X86State::REG_RAX)) != 0) {
        Function.LocalGet(WasmScratchLocal2);
        Function.LocalSet(WasmFixedRegisterLocalBase + FEXCore::X86State::REG_RAX);
      }
      Function.LocalGet(WasmStateParameter);
      Function.LocalGet(WasmScratchLocal2);
      Require(Function.I64Store(RaxOffset), "Wasm64 could not store inline x86_64 getpid return");
      EmitNestedBlockJump(*this, *NextEntryBlockIndex);
    } else {
      Function.LocalGet(WasmStateParameter);
      Function.LocalGet(WasmScratchLocal2);
      Require(Function.I64Store(RaxOffset), "Wasm64 could not store inline x86_64 getpid return");
      if (ConstNextRIP) {
        Function.I64Const(std::bit_cast<int64_t>(*ConstNextRIP));
        Function.LocalTee(WasmScratchLocal1);
      } else {
        Function.LocalGet(WasmStateParameter);
        Require(Function.I64Load(RipOffset), "Wasm64 could not load RIP after inline x86_64 getpid");
        Function.I64Const(2);
        Function.I64Add();
        Function.LocalTee(WasmScratchLocal1);
      }
      Function.LocalGet(WasmStateParameter);
      Function.LocalGet(WasmScratchLocal1);
      Require(Function.I64Store(RipOffset), "Wasm64 could not store advanced RIP after inline x86_64 getpid");
      EmitTailExitSequence(Function, GuestRegisterMask {}, SystemImports, ImportTracker, WritesCsIdx, true,
                           ConstNextRIP, GuestEntry, SelfReturnCallRelocs, HasLocalBudget, false, FastMem);
    }
    Function.End();
    if (LazyMaterialize) {
      if (HasDeferredSyscallR11) {
        EmitFlushDeferredSyscallR11(Function, FastMem);
      }
      EmitFlushDeferredSyscallRip();
      EmitMaterializeGuestRegisters(Function, DirtyRegisters);
    }
    if (HasLocalBudget) {
      EmitFlushLocalBudget(Function);
    }
    if (SystemImports && SystemImports->FastSyscall) {
      constexpr uint32_t BudgetOffset = offsetof(FEXCore::Core::CpuStateFrame, CooperativeDispatchBudget);
      Function.LocalGet(WasmStateParameter);
      Require(Function.I32Load(BudgetOffset), "Wasm64 could not load cooperative dispatch budget at syscall fallback");
      Function.If();
      Function.LocalGet(WasmStateParameter);
      CallImport(*SystemImports->FastSyscall);
      Function.If();
      Function.LocalGet(WasmStateParameter);
      Require(Function.I64Load(RipOffset, 3), "Wasm64 could not load guest RIP after fast syscall");
      Function.LocalSet(WasmScratchLocal1);
      EmitTailExitSequence(Function, GuestRegisterMask {}, SystemImports, ImportTracker, WritesCsIdx, true,
                           std::nullopt, GuestEntry, SelfReturnCallRelocs, false, false, FastMem);
      Function.End();
      Function.End();
    }
  } else {
    if (CanArm64InlineFast) {
      constexpr uint32_t RipOffset = offsetof(FEXCore::Core::CpuStateFrame, State.rip);
      constexpr uint32_t RaxOffset = offsetof(FEXCore::Core::CpuStateFrame, State.gregs[0]);
      constexpr uint32_t GuestArchOffset = offsetof(FEXCore::Core::CpuStateFrame, State.GuestExt.GuestArchTag);
      constexpr uint32_t SyscallNrOffset = offsetof(FEXCore::Core::CpuStateFrame, State.GuestExt.SyscallNr);
      constexpr uint32_t FastCtxPtrOffset = offsetof(FEXCore::Core::CpuStateFrame, Pointers.ThreadDispatchRemoveCodeEntry);

      Function.Block();
      const uint32_t Arm64FastMissDepth = Function.CurrentControlDepth();
      auto BranchArm64FastMiss = [&](const char* Msg) {
        const uint32_t CurDepth = Function.CurrentControlDepth();
        Require(CurDepth >= Arm64FastMissDepth, "Wasm64 Arm64 fast syscall miss depth underflow");
        Require(Function.BrIfUnlikely(CurDepth - Arm64FastMissDepth), Msg);
      };

      if (!SystemImports->IsArm64Guest) {
        Function.LocalGet(WasmStateParameter);
        Require(Function.I32Load(GuestArchOffset), "Wasm64 could not load GuestArchTag at Arm64 fast syscall");
        Function.I32Const(static_cast<int32_t>(FEXCore::GuestArch::Arm64));
        Function.I32Ne();
        BranchArm64FastMiss("Wasm64 could not branch on non-Arm64 guest at fast syscall");
      }

      if (HasHoistedFastSyscall && SystemImports->IsArm64Guest) {
        Function.LocalGet(WasmMruReadPageLocal);
        Function.I64Eqz();
        BranchArm64FastMiss("Wasm64 could not branch on null hoisted FastSyscallContext");

        Function.LocalGet(WasmMruReadDeltaLocal);
        Function.I32WrapI64();
        Function.I32Const(static_cast<int32_t>(WasmFastSyscallContext::FlagSingleThreadedNoCustomSig));
        Function.I32And();
        Function.I32Eqz();
        BranchArm64FastMiss("Wasm64 could not branch on hoisted FastFlags");

        Function.LocalGet(WasmMruWritePageLocal);
        Function.LocalTee(WasmScratchLocal0);
        Function.I64Eqz();
        BranchArm64FastMiss("Wasm64 could not branch on null hoisted SudEnabledPtr");
        Function.LocalGet(WasmScratchLocal0);
        Require(Function.I32Load(0), "Wasm64 could not load SudEnabled");
        BranchArm64FastMiss("Wasm64 could not branch on active SUD");
      } else {
        Function.LocalGet(WasmStateParameter);
        Require(Function.I64Load(FastCtxPtrOffset), "Wasm64 could not load FastSyscallContext ptr");
        Function.LocalTee(WasmScratchLocal1);
        Function.I64Eqz();
        BranchArm64FastMiss("Wasm64 could not branch on null FastSyscallContext");

        Function.LocalGet(WasmScratchLocal1);
        Require(Function.I32Load(offsetof(WasmFastSyscallContext, FastFlags)),
                "Wasm64 could not load FastSyscallContext::FastFlags");
        Function.I32Const(static_cast<int32_t>(WasmFastSyscallContext::FlagSingleThreadedNoCustomSig));
        Function.I32And();
        Function.I32Eqz();
        BranchArm64FastMiss("Wasm64 could not branch on FastFlags");

        Function.LocalGet(WasmScratchLocal1);
        Require(Function.I64Load(offsetof(WasmFastSyscallContext, SudEnabledPtr)),
                "Wasm64 could not load FastSyscallContext::SudEnabledPtr");
        Function.LocalTee(WasmScratchLocal0);
        Function.I64Eqz();
        BranchArm64FastMiss("Wasm64 could not branch on null SudEnabledPtr");
        Function.LocalGet(WasmScratchLocal0);
        Require(Function.I32Load(0), "Wasm64 could not load SudEnabled");
        BranchArm64FastMiss("Wasm64 could not branch on active SUD");
      }

      // Arm64 __NR_{sched_yield=124, getpid=172..gettid=178} match wasm64 linux.syscall_flags.
      if (KnownArm64Leaf) {
        Function.I64Const(static_cast<int64_t>(*LastConstantArm64SyscallNr));
      } else {
        Function.LocalGet(WasmStateParameter);
        Require(Function.I64Load(SyscallNrOffset), "Wasm64 could not load GuestExt.SyscallNr");
        Function.LocalTee(WasmScratchLocal2);
        Function.I64Const(172);
        Function.I64Sub();
        Function.I64Const(6);
        Function.I64LeU();
        Function.LocalGet(WasmScratchLocal2);
        Function.I64Const(124);
        Function.I64Eq();
        Function.I32Or();
        Function.I32Eqz();
        BranchArm64FastMiss("Wasm64 could not branch on non-leaf Arm64 syscall");

        Function.LocalGet(WasmScratchLocal2);
      }
      if (SystemImports->RawSyscallFlags) {
        for (int i = 0; i < 6; ++i) {
          Function.I64Const(0);
        }
        Function.Call(ImportTracker->Map(*SystemImports->RawSyscallFlags));
      } else {
        Function.Call(ImportTracker->Map(*SystemImports->RawSyscall0));
      }
      if (NextEntryBlockIndex.has_value()) {
        Function.LocalSet(WasmScratchLocal2);
        if ((UsedRegisters.GPRMask & (1u << 0)) != 0) {
          Function.LocalGet(WasmScratchLocal2);
          Function.LocalSet(WasmFixedRegisterLocalBase + 0);
        }
        Function.LocalGet(WasmStateParameter);
        Function.LocalGet(WasmScratchLocal2);
        Require(Function.I64Store(RaxOffset), "Wasm64 could not store Arm64 raw syscall return");
        EmitNestedBlockJump(*this, *NextEntryBlockIndex);
      } else {
        Function.LocalSet(WasmScratchLocal2);
        Function.LocalGet(WasmStateParameter);
        Function.LocalGet(WasmScratchLocal2);
        Require(Function.I64Store(RaxOffset), "Wasm64 could not store Arm64 raw syscall return");
        Function.LocalGet(WasmStateParameter);
        Require(Function.I64Load(RipOffset), "Wasm64 could not load Arm64 RIP after raw syscall");
        Function.LocalSet(WasmScratchLocal1);
        const std::optional<uint64_t> InlineNextRIP =
            LastConstantRIP ? std::optional<uint64_t>{*LastConstantRIP + SystemImports->InlineGetpidRipAdvance}
                            : std::nullopt;
        EmitTailExitSequence(Function, GuestRegisterMask {}, SystemImports, ImportTracker, WritesCsIdx, true,
                             InlineNextRIP, GuestEntry, SelfReturnCallRelocs, HasLocalBudget, false, FastMem);
      }
      Function.End();
    }
    if (Arm64LazyMaterialize) {
      if (HasDeferredSyscallR11) {
        EmitFlushDeferredSyscallR11(Function, FastMem);
      }
      EmitFlushDeferredSyscallRip();
      EmitMaterializeGuestRegisters(Function, DirtyRegisters);
    }
    if (SystemImports && SystemImports->InlineArm64GetpidOffset &&
        SystemImports->ResolveTailTarget && SystemImports->TailBlockType &&
        GuestAddressSize == IR::OpSize::i64Bit) {
      constexpr uint32_t RipOffset = offsetof(FEXCore::Core::CpuStateFrame, State.rip);
      const uint32_t ResultReg = SystemImports->InlineGetpidResultReg;
      const uint32_t ResultRegOffset =
          offsetof(FEXCore::Core::CpuStateFrame, State.gregs[0]) + ResultReg * sizeof(uint64_t);
      const uint32_t SyscallNrOffset = SystemImports->InlineGetpidNrOffset;
      Function.LocalGet(WasmStateParameter);
      Require(Function.I64Load(*SystemImports->InlineArm64GetpidOffset),
              "Wasm64 could not load inline Arm64/RV64/x86_64 getpid value");
      Function.LocalTee(WasmScratchLocal2);
      Function.I64Eqz();
      Function.I32Eqz();
      Function.LocalGet(WasmStateParameter);
      Require(Function.I64Load(SyscallNrOffset), "Wasm64 could not load inline getpid syscall nr");
      Function.I64Const(static_cast<int64_t>(SystemImports->InlineGetpidNr));
      Function.I64Eq();
      Function.I32And();
      Function.If();
      if (NextEntryBlockIndex.has_value()) {
        if (ResultReg < 16 && (UsedRegisters.GPRMask & (1u << ResultReg)) != 0) {
          Function.LocalGet(WasmScratchLocal2);
          Function.LocalSet(WasmFixedRegisterLocalBase + ResultReg);
        }
        Function.LocalGet(WasmStateParameter);
        Function.LocalGet(WasmScratchLocal2);
        Require(Function.I64Store(ResultRegOffset), "Wasm64 could not store inline getpid return");
        EmitNestedBlockJump(*this, *NextEntryBlockIndex);
      } else {
        Function.LocalGet(WasmStateParameter);
        Function.LocalGet(WasmScratchLocal2);
        Require(Function.I64Store(ResultRegOffset), "Wasm64 could not store inline getpid return");
        Function.LocalGet(WasmStateParameter);
        Require(Function.I64Load(RipOffset), "Wasm64 could not load RIP after inline getpid");
        if (SystemImports->InlineGetpidRipAdvance != 0) {
          Function.I64Const(static_cast<int64_t>(SystemImports->InlineGetpidRipAdvance));
          Function.I64Add();
          Function.LocalTee(WasmScratchLocal1);
          Function.LocalGet(WasmStateParameter);
          Function.LocalGet(WasmScratchLocal1);
          Require(Function.I64Store(RipOffset), "Wasm64 could not store advanced RIP after inline getpid");
        } else {
          Function.LocalSet(WasmScratchLocal1);
        }
        const std::optional<uint64_t> InlineNextRIP =
            LastConstantRIP ? std::optional<uint64_t>{*LastConstantRIP + SystemImports->InlineGetpidRipAdvance}
                            : std::nullopt;
        EmitTailExitSequence(Function, GuestRegisterMask {}, SystemImports, ImportTracker, WritesCsIdx, true,
                             InlineNextRIP, GuestEntry, SelfReturnCallRelocs, HasLocalBudget, false, FastMem);
      }
      Function.End();
    }
    if (HasLocalBudget) {
      EmitFlushLocalBudget(Function);
    }
    if (SystemImports && SystemImports->FastSyscall && SystemImports->IsArm64Guest &&
        SystemImports->ResolveTailTarget && SystemImports->TailBlockType &&
        GuestAddressSize == IR::OpSize::i64Bit) {
      constexpr uint32_t RipOffset = offsetof(FEXCore::Core::CpuStateFrame, State.rip);
      constexpr uint32_t BudgetOffset = offsetof(FEXCore::Core::CpuStateFrame, CooperativeDispatchBudget);
      Function.LocalGet(WasmStateParameter);
      Require(Function.I32Load(BudgetOffset), "Wasm64 could not load cooperative dispatch budget at Arm64 syscall fallback");
      Function.If();
      Function.LocalGet(WasmStateParameter);
      CallImport(*SystemImports->FastSyscall);
      Function.If();
      Function.LocalGet(WasmStateParameter);
      Require(Function.I64Load(RipOffset, 3), "Wasm64 could not load guest RIP after Arm64 fast syscall");
      Function.LocalSet(WasmScratchLocal1);
      EmitTailExitSequence(Function, GuestRegisterMask {}, SystemImports, ImportTracker, WritesCsIdx, true,
                           std::nullopt, GuestEntry, SelfReturnCallRelocs, false, false, FastMem);
      Function.End();
      Function.End();
    }
  }
  Function.I64Const(static_cast<int64_t>(Reason));
  Function.Return();
  SawTerminator = true;
  return;
}

void LoweringContext::Op_ExitFunction(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  (void)IROp;
  const auto* Exit = IR.GetOp<IR::IROp_ExitFunction>(CodeNode);
  const bool HasCallReturnAddress = !Exit->CallReturnAddress.IsInvalid();
  const bool HasCallReturnBlock = !Exit->CallReturnBlock.IsInvalid();
  Require(Exit->Hint == IR::BranchHint::Call || (!HasCallReturnAddress && !HasCallReturnBlock), "Wasm64 JIT only accepts call-return "
                                                                                                "metadata on call exits");
  Require(!HasCallReturnBlock || HasCallReturnAddress, "Wasm64 JIT requires a call return address when a call-return block is provided");
  Require(Exit->PatchSiteAddress == 0 && Exit->PatchSiteSize == 0, "Wasm64 JIT does not implement patchable guest exits");

  uint64_t ConstRIP = 0;
  const bool HasConstRIP = TryResolveConstantValue(Exit->NewRIP, ConstRIP);

  if (!CheckTF && !WritesCsIdx && HasConstRIP && EntryPointTargets != nullptr) {
    for (const auto& Target : *EntryPointTargets) {
      if (Target.GuestRIP == ConstRIP) {
        EmitChargeCurrentBlockBudget(*this);
        EmitBlockJump(*this, Target.BlockIndex);
        SawTerminator = true;
        return;
      }
    }
  }

  // Evaluate NewRIP into WasmScratchLocal1 before short-circuit checks or storing
  // to State.rip, so internal entrypoint hits skip State.rip / register spills.
  EmitValue(Function, IR, Exit->NewRIP, GuestEntry);
  if (!Exit->NewRIP.IsImmediate() && IR.GetOp<IR::IROp_Header>(Exit->NewRIP)->Size == IR::OpSize::i32Bit) {
    NormalizeIntegerTop(Function, IR::OpSize::i32Bit);
  }
  Function.LocalSet(WasmScratchLocal1);
  // Charge the current BB once BEFORE any internal ReturnTargets /
  // EntryPointTargets short-circuit jump OR shared/inline tail exit below.
  // Exit->NewRIP has already been evaluated above, and none of the target
  // comparisons or deferred flag replays below can fault.
  EmitChargeCurrentBlockBudget(*this);

  if (!CheckTF && !WritesCsIdx && !HasConstRIP) {
    if (Exit->Hint == IR::BranchHint::Return && ReturnTargets != nullptr && !ReturnTargets->empty()) {
      for (const auto& Target : *ReturnTargets) {
        Function.LocalGet(WasmScratchLocal1);
        Function.I64Const(std::bit_cast<int64_t>(Target.GuestRIP));
        Function.I64Eq();
        EmitConditionalBlockJump(*this, Target.BlockIndex, true);
      }
    } else if (EntryPointTargets != nullptr && !EntryPointTargets->empty()) {
      const size_t Limit =
        (Exit->Hint == IR::BranchHint::Return || Exit->Hint == IR::BranchHint::None) ? 128u : 4u;
      if (EntryPointTargets->size() <= Limit) {
        if (Exit->Hint == IR::BranchHint::Return) {
          if (EntryPointTargets->size() >= 5u && EmitIndirectEntryTableDispatch(*this, *EntryPointTargets)) {
            // Dispatched via O(1) perfect-hash br_table.
          } else if (EntryPointTargets->size() <= 8u) {
            for (const auto& Target : *EntryPointTargets) {
              if (LoopStartsAtEntry && Target.BlockIndex != 0 &&
                  (!NextBlockIndex || Target.BlockIndex < *NextBlockIndex)) {
                continue;
              }
              if (Target.GuestRIP != GuestEntry) {
                Function.LocalGet(WasmScratchLocal1);
                Function.I64Const(std::bit_cast<int64_t>(Target.GuestRIP));
                Function.I64Eq();
                EmitConditionalBlockJump(*this, Target.BlockIndex);
              }
            }
            // Do not emit a speculative ret-to-GuestEntry back-edge when
            // ReturnTargets is empty: it pulls ret's WasmFastMemLoad64 call
            // into loop @4 (forcing per-iteration TurboFan spills and
            // blocking loop unrolling). Normal tail exit still dispatches to
            // GuestEntry via TailCache/MIC if a caller really returns there.
          }
        } else {
          if (EntryPointTargets->size() <= 4u) {
            for (const auto& Target : *EntryPointTargets) {
              Function.LocalGet(WasmScratchLocal1);
              Function.I64Const(std::bit_cast<int64_t>(Target.GuestRIP));
              Function.I64Eq();
              EmitConditionalBlockJump(*this, Target.BlockIndex);
            }
          } else if (Exit->Hint == IR::BranchHint::None && EntryPointTargets->size() <= 128u) {
            (void)EmitIndirectEntryTableDispatch(*this, *EntryPointTargets);
          }
        }
      }
    }
  }

  const bool ReplayedDeferredFlags =
    RegionDeferredExtRetFlagKinds != 0 || ActiveDeferredReturnFlags.has_value();
  if (RegionDeferredExtRetFlagKinds != 0) {
    EmitRegionDeferredExtRetFlagsReplay();
  }
  if (ActiveDeferredReturnFlags.has_value()) {
    EmitDeferredReturnFlagsReplay();
    ActiveDeferredReturnFlags.reset();
  }

  const bool IsSelfCall = HasConstRIP && ConstRIP == GuestEntry && GuestAddressSize == IR::OpSize::i64Bit &&
                          !WritesCsIdx && SystemImports && SystemImports->ResolveTailTarget &&
                          SystemImports->TailBlockType && SelfReturnCallRelocs != nullptr;
  const bool IsDirectModuleTarget =
    HasConstRIP && GuestAddressSize == IR::OpSize::i64Bit && !WritesCsIdx &&
    SystemImports && SystemImports->FindDirectModuleTarget(ConstRIP).has_value();
  const bool HasDirectModuleReturns =
    !HasConstRIP && Exit->Hint == IR::BranchHint::Return &&
    GuestAddressSize == IR::OpSize::i64Bit && !WritesCsIdx &&
    SystemImports && !SystemImports->DirectModuleReturnTargets.empty();
  const bool HasDirectModuleIndirects =
    !HasConstRIP && Exit->Hint != IR::BranchHint::Return &&
    GuestAddressSize == IR::OpSize::i64Bit && !WritesCsIdx &&
    SystemImports && !SystemImports->DirectModuleIndirectTargets.empty();
  const bool HasSmallerExitDirty =
    ExitDirtyRegisters.GPRMask != DirtyRegisters.GPRMask ||
    ExitDirtyRegisters.ExtGPRMask != DirtyRegisters.ExtGPRMask ||
    ExitDirtyRegisters.XMMMask != DirtyRegisters.XMMMask ||
    ExitDirtyRegisters.ExtVecMask != DirtyRegisters.ExtVecMask ||
    ExitDirtyRegisters.NZCV != DirtyRegisters.NZCV ||
    ExitDirtyRegisters.PF != DirtyRegisters.PF ||
    ExitDirtyRegisters.AF != DirtyRegisters.AF;
  auto CountDirtyStores = [](const GuestRegisterMask& Mask) noexcept -> uint32_t {
    return static_cast<uint32_t>(std::popcount(Mask.GPRMask)) +
           static_cast<uint32_t>(std::popcount(Mask.ExtGPRMask)) +
           2u * (static_cast<uint32_t>(std::popcount(Mask.XMMMask)) +
                 static_cast<uint32_t>(std::popcount(Mask.ExtVecMask))) +
           (Mask.NZCV ? 1u : 0u) + (Mask.PF ? 1u : 0u) + (Mask.AF ? 1u : 0u);
  };
  const uint32_t TotalDirtyWeight = CountDirtyStores(DirtyRegisters);
  const uint32_t ExitDirtyWeight = CountDirtyStores(ExitDirtyRegisters);
  const uint32_t SavedDirtyWeight = TotalDirtyWeight > ExitDirtyWeight ? (TotalDirtyWeight - ExitDirtyWeight) : 0u;
  // Z2 W611: When SharedTailDispatchDepth is open, materialize only
  // (ExitDirtyRegisters \ CommonTailDirtyRegisters) and branch directly past
  // the shared (Dirty \ Common) spill to reuse the single Common spill,
  // State.rip store, budget flush, MIC scan, and TailProbeHelper.
  GuestRegisterMask ExitDeltaDirty {};
  ExitDeltaDirty.GPRMask = ExitDirtyRegisters.GPRMask & ~CommonTailDirtyRegisters.GPRMask;
  ExitDeltaDirty.ExtGPRMask = static_cast<uint16_t>(ExitDirtyRegisters.ExtGPRMask & ~CommonTailDirtyRegisters.ExtGPRMask);
  ExitDeltaDirty.XMMMask = ExitDirtyRegisters.XMMMask & ~CommonTailDirtyRegisters.XMMMask;
  ExitDeltaDirty.ExtVecMask = static_cast<uint16_t>(ExitDirtyRegisters.ExtVecMask & ~CommonTailDirtyRegisters.ExtVecMask);
  ExitDeltaDirty.NZCV = ExitDirtyRegisters.NZCV && !CommonTailDirtyRegisters.NZCV;
  ExitDeltaDirty.PF = ExitDirtyRegisters.PF && !CommonTailDirtyRegisters.PF;
  ExitDeltaDirty.AF = ExitDirtyRegisters.AF && !CommonTailDirtyRegisters.AF;
  const uint32_t DeltaDirtyWeight = CountDirtyStores(ExitDeltaDirty);
  const bool UseSharedPartialSpill =
    SharedTailDispatchDepth != 0 && !IsSelfCall && !IsDirectModuleTarget &&
    !HasDirectModuleReturns && !HasDirectModuleIndirects &&
    !HasDeferredSyscallR11 && !ReplayedDeferredFlags &&
    GuestAddressSize == IR::OpSize::i64Bit && !WritesCsIdx &&
    HasSmallerExitDirty && SavedDirtyWeight >= 1u &&
    DeltaDirtyWeight == 0u;
  if (UseSharedPartialSpill) {
    if (MergeColdIntoTailExit) {
      Function.LocalGet(WasmScratchLocal1);
      Function.LocalSet(WasmActiveGuestRIPLocal);
      Function.I64Const(-1);
      Function.LocalSet(WasmForeignGenerationLocal);
    }
    const auto Depth = Function.CurrentControlDepth();
    Require(Depth >= SharedTailDispatchDepth, "Wasm64 shared tail dispatch block is not open");
    Require(Function.Br(Depth - SharedTailDispatchDepth), "Wasm64 could not branch to shared tail dispatch");
    SawTerminator = true;
    return;
  }
  // Rebased H1-w155: route sibling exits through SharedTailExitDepth (one
  // materialized epilogue + one TailProbeHelper call site per function).
  // EmitChargeCurrentBlockBudget(*this) right below still runs BEFORE the
  // branch so every exit arm charges its own exact CurrentBlockGuestInsns.
  const bool SafeExitDirtyInline =
    !CheckTF && !HasDeferredSyscallR11 && !WritesCsIdx && !ReplayedDeferredFlags &&
    GuestAddressSize == IR::OpSize::i64Bit && HasSmallerExitDirty &&
    EntryPointTargets != nullptr && EntryPointTargets->size() <= 64u &&
    !(Exit->Hint == IR::BranchHint::Return &&
      (ReturnTargets == nullptr || ReturnTargets->empty()) &&
      EntryPointTargets->size() > 8u);
  const bool PreferInlineTailExit =
    SharedTailDispatchDepth == 0 && !IsSelfCall && SafeExitDirtyInline && ExitDirtyWeight == 0u;
  if (SharedTailExitDepth != 0 && !IsSelfCall && !IsDirectModuleTarget &&
      !HasDirectModuleReturns && !HasDirectModuleIndirects && !PreferInlineTailExit) {
    // C3-w202: State.rip store is hoisted once at the SharedTailExitDepth landing
    // (saves (N-1)*7B = -91B across py_re_6448ab's 14 sibling exits).
    const auto Depth = Function.CurrentControlDepth();
    Require(Depth >= SharedTailExitDepth, "Wasm64 shared tail exit block is not open");
    Require(Function.Br(Depth - SharedTailExitDepth), "Wasm64 could not branch to shared tail exit");
    SawTerminator = true;
    return;
  }
  Function.LocalGet(WasmStateParameter);
  Function.LocalGet(WasmScratchLocal1);
  Require(Function.I64Store(offsetof(FEXCore::Core::CpuStateFrame, State.rip), 3), "Wasm64 JIT could not encode the guest RIP store");
  const GuestRegisterMask InlineMask =
    (PreferInlineTailExit || SafeExitDirtyInline) ? ExitDirtyRegisters : DirtyRegisters;
  EmitTailExitSequence(Function, InlineMask,
                       SystemImports, ImportTracker, WritesCsIdx,
                       GuestAddressSize == IR::OpSize::i64Bit,
                       HasConstRIP ? std::optional<uint64_t> {ConstRIP} : std::nullopt,
                       GuestEntry, SelfReturnCallRelocs, HasLocalBudget, HasDeferredSyscallR11, FastMem,
                       Exit->Hint == IR::BranchHint::Return, nullptr, PrivateGlobalMIC,
                       Exit->Hint == IR::BranchHint::Call);
  SawTerminator = true;
  return;
}
} // namespace FEXCore::CPU::Wasm64
