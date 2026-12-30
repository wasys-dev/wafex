// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "ArithmeticFlags.h"

namespace FEXCore::CPU::Wasm64 {

uint32_t RequireIntegerBitWidth(IR::OpSize Size) {
  switch (Size) {
  case IR::OpSize::i32Bit: return 32;
  case IR::OpSize::i64Bit: return 64;
  default: Require(false, "Wasm64 integer lowering requires i32 or i64 IR"); return 0;
  }
}

void NormalizeIntegerTop(CodeEmitter::FunctionEmitter& Function, IR::OpSize Size) {
  (void)RequireIntegerBitWidth(Size);
  if (Size == IR::OpSize::i32Bit) {
    Function.I32WrapI64();
    Function.I64ExtendI32U();
  }
}

uint64_t LowBitsMask(uint32_t Width) {
  if (Width == 0) {
    return 0;
  }
  if (Width >= 64) {
    return ~uint64_t {0};
  }
  return (uint64_t {1} << Width) - 1;
}

void EmitI32Value(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Value, uint64_t GuestEntry) {
  uint64_t ConstVal = 0;
  if (TryGetIntegerConstant(IR, Value, ConstVal)) {
    Function.I32Const(static_cast<int32_t>(static_cast<uint32_t>(ConstVal)));
    return;
  }
  EmitValue(Function, IR, Value, GuestEntry);
  Function.I32WrapI64();
}

bool TryGetIntegerConstant(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, uint64_t& Out) {
  if (Value.IsInvalid() || Value.IsImmediate()) {
    return false;
  }
  const auto* Header = IR.GetOp<IR::IROp_Header>(Value);
  if (Header->Op == IR::IROps::OP_INLINECONSTANT) {
    Out = IR.GetOp<IR::IROp_InlineConstant>(Value)->Constant;
    return true;
  }
  if (Header->Op == IR::IROps::OP_CONSTANT) {
    Out = IR.GetOp<IR::IROp_Constant>(Value)->Constant;
    return true;
  }
  return false;
}

bool TryGetRIPConstant(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, uint64_t GuestEntry, uint64_t& Out) {
  if (TryGetIntegerConstant(IR, Value, Out)) {
    return true;
  }
  if (Value.IsInvalid() || Value.IsImmediate()) {
    return false;
  }
  const auto* Header = IR.GetOp<IR::IROp_Header>(Value);
  if (Header->Op == IR::IROps::OP_INLINEENTRYPOINTOFFSET) {
    const auto* Offset = IR.GetOp<IR::IROp_InlineEntrypointOffset>(Value);
    Out = GuestEntry + static_cast<uint64_t>(Offset->Offset);
    if (Header->Size == IR::OpSize::i32Bit) {
      Out &= 0xFFFFFFFFULL;
    }
    return true;
  }
  if (Header->Op == IR::IROps::OP_ENTRYPOINTOFFSET) {
    const auto* Offset = IR.GetOp<IR::IROp_EntrypointOffset>(Value);
    Out = GuestEntry + static_cast<uint64_t>(Offset->Offset);
    if (Header->Size == IR::OpSize::i32Bit) {
      Out &= 0xFFFFFFFFULL;
    }
    return true;
  }
  return false;
}

void EmitShiftCount(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Count, uint32_t BitWidth,
                    uint64_t GuestEntry) {
  EmitValue(Function, IR, Count, GuestEntry);
  if (BitWidth == 32) {
    Function.I64Const(31);
    Function.I64And();
  }
}


void LoweringContext::Op_ConditionalSelect(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  auto EmitNZCVOrFusedCond = [&](IR::CondClass Cond) {
    if (ActiveFusedNZCVSelect == nullptr) {
      EmitNZCVCondition(Function, Cond);
      return;
    }
    if (Cond == IR::CondClass::AL) {
      Function.I32Const(1);
      return;
    }
    if (!ActiveFusedNZCVSelect->IsTest) {
      IR::IROp_CondJump CondJump;
      CondJump.Cmp1 = ActiveFusedNZCVSelect->Cmp1;
      CondJump.Cmp2 = ActiveFusedNZCVSelect->Cmp2;
      CondJump.Cond = Cond;
      CondJump.CompareSize = ActiveFusedNZCVSelect->CompareSize;
      CondJump.FromNZCV = false;
      EmitCondJumpCondition(Function, IR, &CondJump, GuestEntry);
      return;
    }
    const uint32_t Width = IR::OpSizeAsBits(ActiveFusedNZCVSelect->CompareSize);
    const bool Same = IsSameOperand(ActiveFusedNZCVSelect->Cmp1, ActiveFusedNZCVSelect->Cmp2);
    if (Width == 32) {
      EmitI32Value(Function, IR, ActiveFusedNZCVSelect->Cmp1, GuestEntry);
      if (!Same) {
        EmitI32Value(Function, IR, ActiveFusedNZCVSelect->Cmp2, GuestEntry);
        Function.I32And();
      }
      switch (Cond) {
      case IR::CondClass::EQ: Function.I32Eqz(); break;
      case IR::CondClass::NEQ:
        Function.I32Const(0);
        Function.I32Ne();
        break;
      case IR::CondClass::MI:
      case IR::CondClass::SLT:
        Function.I32Const(0);
        Function.I32LtS();
        break;
      case IR::CondClass::PL:
      case IR::CondClass::SGE:
        Function.I32Const(0);
        Function.I32GeS();
        break;
      default:
        Require(false, "Wasm64 fused TestNZCVSelect encountered unsupported condition {}", static_cast<uint32_t>(Cond));
        break;
      }
    } else {
      EmitValue(Function, IR, ActiveFusedNZCVSelect->Cmp1, GuestEntry);
      if (!Same) {
        EmitValue(Function, IR, ActiveFusedNZCVSelect->Cmp2, GuestEntry);
        Function.I64And();
      }
      switch (Cond) {
      case IR::CondClass::EQ: Function.I64Eqz(); break;
      case IR::CondClass::NEQ:
        Function.I64Const(0);
        Function.I64Ne();
        break;
      case IR::CondClass::MI:
      case IR::CondClass::SLT:
        Function.I64Const(0);
        Function.I64LtS();
        break;
      case IR::CondClass::PL:
      case IR::CondClass::SGE:
        Function.I64Const(0);
        Function.I64GeS();
        break;
      default:
        Require(false, "Wasm64 fused TestNZCVSelect encountered unsupported condition {}", static_cast<uint32_t>(Cond));
        break;
      }
    }
  };

  if (IROp->Op == IR::IROps::OP_NZCVSELECT) {
    (void)RequireIntegerBitWidth(IROp->Size);
    const auto* Select = IR.GetOp<IR::IROp_NZCVSelect>(CodeNode);
    if (IsSameOperand(Select->TrueVal, Select->FalseVal)) {
      EmitValue(Function, IR, Select->TrueVal, GuestEntry);
    } else {
      uint64_t TrueConst = 0;
      uint64_t FalseConst = 0;
      if (IROp->Size <= IR::OpSize::i64Bit &&
          TryResolveConstantValue(Select->TrueVal, TrueConst) &&
          TryResolveConstantValue(Select->FalseVal, FalseConst) &&
          ((TrueConst == 1 && FalseConst == 0) || (TrueConst == 0 && FalseConst == 1))) {
        EmitNZCVOrFusedCond(Select->Cond);
        if (TrueConst == 0) {
          Function.I32Eqz();
        }
        Function.I64ExtendI32U();
        Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
        return;
      }
      uint64_t ArmConst = 0;
      EmitValue(Function, IR, Select->TrueVal, GuestEntry);
      const bool TrueZExt = Function.IsLastEmitZExt32() ||
        (TryResolveConstantValue(Select->TrueVal, ArmConst) && ArmConst <= 0xFFFFFFFFULL);
      EmitValue(Function, IR, Select->FalseVal, GuestEntry);
      const bool FalseZExt = Function.IsLastEmitZExt32() ||
        (TryResolveConstantValue(Select->FalseVal, ArmConst) && ArmConst <= 0xFFFFFFFFULL);
      EmitNZCVOrFusedCond(Select->Cond);
      Function.Select();
      if (IROp->Size == IR::OpSize::i32Bit && TrueZExt && FalseZExt) {
        Function.MarkTopZExt32();
        Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
        return;
      }
    }
    NormalizeIntegerTop(Function, IROp->Size);
    Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
    return;
  }

  if (IROp->Op == IR::IROps::OP_NZCVSELECTINCREMENT) {
    (void)RequireIntegerBitWidth(IROp->Size);
    const auto* Select = IR.GetOp<IR::IROp_NZCVSelectIncrement>(CodeNode);

    // Read both values before writing the destination. This preserves aliases
    // after register allocation, including the common TrueVal == FalseVal case.
    if (IROp->Size == IR::OpSize::i32Bit) {
      EmitI32Value(Function, IR, Select->TrueVal, GuestEntry);
      EmitI32Value(Function, IR, Select->FalseVal, GuestEntry);
      Function.I32Const(1);
      Function.I32Add();
      EmitNZCVOrFusedCond(Select->Cond);
      Function.Select();
      Function.I64ExtendI32U();
      Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
      return;
    }
    EmitValue(Function, IR, Select->TrueVal, GuestEntry);
    EmitValue(Function, IR, Select->FalseVal, GuestEntry);
    Function.I64Const(1);
    Function.I64Add();
    EmitNZCVOrFusedCond(Select->Cond);
    Function.Select();
    NormalizeIntegerTop(Function, IROp->Size);
    Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
    return;
  }

  Require(IROp->Op == IR::IROps::OP_SELECT, "Wasm64 conditional select received unsupported IR op {}", IR::GetName(IROp->Op));
  const auto* Select = IR.GetOp<IR::IROp_Select>(CodeNode);
  if (Select->Cond != IR::CondClass::AL) {
    Require(Select->CompareSize != IR::OpSize::i128Bit, "Wasm64 integer select does not support 128-bit comparisons");
    (void)RequireIntegerBitWidth(Select->CompareSize);
  }
  (void)RequireIntegerBitWidth(IROp->Size);

  if (Select->Cond == IR::CondClass::AL || IsSameOperand(Select->TrueVal, Select->FalseVal)) {
    EmitValue(Function, IR, Select->TrueVal, GuestEntry);
  } else {
    // The non-NZCV condition helper consumes only these comparison fields.
    // This keeps Select's comparison independent from the packed flag state.
    IR::IROp_CondJump CondJump;
    CondJump.Cmp1 = Select->Cmp1;
    CondJump.Cmp2 = Select->Cmp2;
    CondJump.Cond = Select->Cond;
    CondJump.CompareSize = Select->CompareSize;
    CondJump.FromNZCV = false;

    uint64_t TrueConst = 0;
    uint64_t FalseConst = 0;
    if (IROp->Size <= IR::OpSize::i64Bit &&
        TryResolveConstantValue(Select->TrueVal, TrueConst) &&
        TryResolveConstantValue(Select->FalseVal, FalseConst)) {
      const uint64_t FullMask = LowBitsMask(RequireIntegerBitWidth(IROp->Size));
      const uint64_t MaskedTrue = TrueConst & FullMask;
      const uint64_t MaskedFalse = FalseConst & FullMask;
      if ((MaskedTrue == 1 && MaskedFalse == 0) || (MaskedTrue == 0 && MaskedFalse == 1)) {
        EmitCondJumpCondition(Function, IR, &CondJump, GuestEntry);
        if (MaskedTrue == 0) {
          Function.I32Eqz();
        }
        Function.I64ExtendI32U();
        Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
        return;
      }
      if ((MaskedTrue == FullMask && MaskedFalse == 0) || (MaskedTrue == 0 && MaskedFalse == FullMask)) {
        Function.I64Const(0);
        EmitCondJumpCondition(Function, IR, &CondJump, GuestEntry);
        if (MaskedTrue == 0) {
          Function.I32Eqz();
        }
        Function.I64ExtendI32U();
        Function.I64Sub();
        NormalizeIntegerTop(Function, IROp->Size);
        Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
        return;
      }
    }

    uint64_t ArmConst = 0;
    EmitValue(Function, IR, Select->TrueVal, GuestEntry);
    const bool TrueZExt = Function.IsLastEmitZExt32() ||
      (TryResolveConstantValue(Select->TrueVal, ArmConst) && ArmConst <= 0xFFFFFFFFULL);
    EmitValue(Function, IR, Select->FalseVal, GuestEntry);
    const bool FalseZExt = Function.IsLastEmitZExt32() ||
      (TryResolveConstantValue(Select->FalseVal, ArmConst) && ArmConst <= 0xFFFFFFFFULL);
    EmitCondJumpCondition(Function, IR, &CondJump, GuestEntry, false, true);
    Function.Select();
    if (IROp->Size == IR::OpSize::i32Bit && TrueZExt && FalseZExt) {
      Function.MarkTopZExt32();
      Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
      return;
    }
  }
  NormalizeIntegerTop(Function, IROp->Size);
  Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
  return;
}

void LoweringContext::Op_Neg(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const uint32_t BitWidth = RequireIntegerBitWidth(IROp->Size);
  const auto* Neg = IR.GetOp<IR::IROp_Neg>(CodeNode);

  if (BitWidth <= 32) {
    Function.I32Const(0);
    EmitI32Value(Function, IR, Neg->Src, GuestEntry);
    Function.I32Sub();
    if (Neg->Cond != IR::CondClass::AL) {
      EmitI32Value(Function, IR, Neg->Src, GuestEntry);
      EmitNZCVCondition(Function, Neg->Cond);
      Function.Select();
    }
    if (BitWidth < 32) {
      Function.I32Const(static_cast<int32_t>(LowBitsMask(BitWidth)));
      Function.I32And();
    }
    Function.I64ExtendI32U();
    Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
    return;
  }

  Function.I64Const(0);
  EmitValue(Function, IR, Neg->Src, GuestEntry);
  Function.I64Sub();
  if (Neg->Cond != IR::CondClass::AL) {
    EmitValue(Function, IR, Neg->Src, GuestEntry);
    EmitNZCVCondition(Function, Neg->Cond);
    Function.Select();
  }

  NormalizeIntegerTop(Function, IROp->Size);
  Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
  return;
}

void LoweringContext::Op_LoadFlag(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  (void)RequireIntegerBitWidth(IROp->Size);
  const uint32_t ExpectedRegister = IROp->Op == IR::IROps::OP_LOADPF ? GuestPFRegister : GuestAFRegister;
  const IR::PhysicalRegister Destination = IR::PhysicalRegister(CodeNode);
  Require(Destination.AsRegClass() == IR::RegClass::GPRFixed && Destination.Reg == ExpectedRegister, "Wasm64 PF/AF load did not map to its "
                                                                                                     "fixed guest register");
  // Register allocation aliases LoadPF/LoadAF with the dedicated fixed
  // register locals seeded from CpuStateFrame at block entry.
  return;
}

void LoweringContext::Op_StoreFlag(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  (void)RequireIntegerBitWidth(IROp->Size);
  IR::OrderedNodeWrapper Value;
  const uint32_t Destination = IROp->Op == IR::IROps::OP_STOREPF ? GuestPFRegister : GuestAFRegister;
  if (IROp->Op == IR::IROps::OP_STOREPF) {
    const auto* Store = IR.GetOp<IR::IROp_StorePF>(CodeNode);
    Value = Store->Value;
  } else {
    const auto* Store = IR.GetOp<IR::IROp_StoreAF>(CodeNode);
    Value = Store->Value;
  }
  const uint32_t DestLocal = WasmFixedRegisterLocalBase + Destination;
  if (!Value.IsInvalid()) {
    bool IsInline = false;
    if (!Value.IsImmediate()) {
      const auto* Header = IR.GetOp<IR::IROp_Header>(Value);
      IsInline = Header->Op == IR::IROps::OP_INLINECONSTANT || Header->Op == IR::IROps::OP_INLINEENTRYPOINTOFFSET;
    }
    if (!IsInline) {
      const IR::PhysicalRegister SrcReg = Value.IsImmediate() ? IR::PhysicalRegister(Value) : IR::PhysicalRegister(IR.GetNode(Value));
      if ((SrcReg.AsRegClass() == IR::RegClass::GPR || SrcReg.AsRegClass() == IR::RegClass::GPRFixed) &&
          LocalForRegister(SrcReg) == DestLocal) {
        return;
      }
    }
  }
  EmitValue(Function, IR, Value, GuestEntry);
  Function.LocalSet(DestLocal);
  return;
}

void LoweringContext::Op_LoadConditionFlags(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  (void)RequireIntegerBitWidth(IROp->Size);
  Require(IROp->Size == IR::OpSize::i32Bit, "Wasm64 LoadNZCV must produce an i32 value");
  const IR::PhysicalRegister DestReg(CodeNode);
  if (DestReg.IsInvalid()) {
    Require(CodeNode->GetUses() == 0, "Wasm64 LoadNZCV has an unallocated live result");
    return;
  }
  Function.LocalGet(WasmNZCVLocal);
  Function.I64ExtendI32U();
  Function.I64Const(0xf000'0000);
  Function.I64And();
  Function.LocalSet(LocalForRegister(DestReg));
  return;
}

void LoweringContext::Op_StoreConditionFlags(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const auto* Store = IR.GetOp<IR::IROp_StoreNZCV>(CodeNode);
  EmitValue(Function, IR, Store->Value, GuestEntry);
  Function.I64Const(0xf000'0000);
  Function.I64And();
  Function.I32WrapI64();
  Function.LocalSet(WasmNZCVLocal);
  return;
}

void LoweringContext::Op_LoadDirectionFlag(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  constexpr uint32_t DFOffset = offsetof(FEXCore::Core::CpuStateFrame, State.flags[FEXCore::X86State::RFLAG_DF_RAW_LOC]);
  Require(IROp->Size == IR::OpSize::i64Bit, "Wasm64 LoadDF must produce an i64 value");
  Function.LocalGet(WasmStateParameter);
  Require(Function.I64Load8S(DFOffset), "Wasm64 could not sign-extend the guest DF byte");
  Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
  return;
}

void LoweringContext::Op_Add(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const uint32_t BitWidth = RequireIntegerBitWidth(IROp->Size);
  const uint64_t Mask = LowBitsMask(BitWidth);
  const auto* Add = IR.GetOp<IR::IROp_Add>(CodeNode);
  const uint32_t DestLocal = LocalForRegister(IR::PhysicalRegister(CodeNode));
  uint64_t C1 = 0;
  uint64_t C2 = 0;
  const bool HasC1 = TryGetIntegerConstant(IR, Add->Src1, C1);
  const bool HasC2 = TryGetIntegerConstant(IR, Add->Src2, C2);
  if (HasC1 && HasC2) {
    Function.I64Const(std::bit_cast<int64_t>((C1 + C2) & Mask));
    Function.LocalSet(DestLocal);
    return;
  }
  if (HasC2 && (C2 & Mask) == 0) {
    EmitValue(Function, IR, Add->Src1, GuestEntry);
    NormalizeIntegerTop(Function, IROp->Size);
    Function.LocalSet(DestLocal);
    return;
  }
  if (HasC1 && (C1 & Mask) == 0) {
    EmitValue(Function, IR, Add->Src2, GuestEntry);
    NormalizeIntegerTop(Function, IROp->Size);
    Function.LocalSet(DestLocal);
    return;
  }
  if (BitWidth <= 32) {
    EmitI32Value(Function, IR, Add->Src1, GuestEntry);
    EmitI32Value(Function, IR, Add->Src2, GuestEntry);
    Function.I32Add();
    if (BitWidth < 32) {
      Function.I32Const(static_cast<int32_t>(Mask));
      Function.I32And();
    }
    Function.I64ExtendI32U();
    Function.LocalSet(DestLocal);
    return;
  }
  EmitValue(Function, IR, Add->Src1, GuestEntry);
  EmitValue(Function, IR, Add->Src2, GuestEntry);
  Function.I64Add();
  NormalizeIntegerTop(Function, IROp->Size);
  Function.LocalSet(DestLocal);
  return;
}

void LoweringContext::Op_WasmMAdd(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const auto* Op = IR.GetOp<IR::IROp_WasmMAdd>(CodeNode);
  const uint32_t DestLocal = LocalForRegister(IR::PhysicalRegister(CodeNode));
  if (IROp->Size == IR::OpSize::i32Bit) {
    if (Op->Subtract) {
      EmitI32Value(Function, IR, Op->Addend, GuestEntry);
      EmitI32Value(Function, IR, Op->Mul1, GuestEntry);
      EmitI32Value(Function, IR, Op->Mul2, GuestEntry);
      Function.I32Mul();
      Function.I32Sub();
    } else {
      EmitI32Value(Function, IR, Op->Mul1, GuestEntry);
      EmitI32Value(Function, IR, Op->Mul2, GuestEntry);
      Function.I32Mul();
      EmitI32Value(Function, IR, Op->Addend, GuestEntry);
      Function.I32Add();
    }
    Function.I64ExtendI32U();
    Function.LocalSet(DestLocal);
    return;
  }
  if (Op->Subtract) {
    EmitValue(Function, IR, Op->Addend, GuestEntry);
    EmitValue(Function, IR, Op->Mul1, GuestEntry);
    EmitValue(Function, IR, Op->Mul2, GuestEntry);
    Function.I64Mul();
    Function.I64Sub();
  } else {
    EmitValue(Function, IR, Op->Mul1, GuestEntry);
    EmitValue(Function, IR, Op->Mul2, GuestEntry);
    Function.I64Mul();
    EmitValue(Function, IR, Op->Addend, GuestEntry);
    Function.I64Add();
  }
  Function.LocalSet(DestLocal);
}

void LoweringContext::Op_WasmAddrScaleAdd(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const auto* Op = IR.GetOp<IR::IROp_WasmAddrScaleAdd>(CodeNode);
  const uint32_t DestLocal = LocalForRegister(IR::PhysicalRegister(CodeNode));
  if (IROp->Size == IR::OpSize::i32Bit) {
    EmitI32Value(Function, IR, Op->Base, GuestEntry);
    EmitI32Value(Function, IR, Op->Index, GuestEntry);
    if (Op->Shift != 0) {
      Function.I32Const(static_cast<int32_t>(Op->Shift));
      Function.I32Shl();
    }
    Function.I32Add();
    if (Op->Disp != 0) {
      Function.I32Const(Op->Disp);
      Function.I32Add();
    }
    Function.I64ExtendI32U();
    Function.LocalSet(DestLocal);
    return;
  }
  EmitValue(Function, IR, Op->Base, GuestEntry);
  EmitValue(Function, IR, Op->Index, GuestEntry);
  if (Op->Shift != 0) {
    Function.I64Const(static_cast<int64_t>(Op->Shift));
    Function.I64Shl();
  }
  Function.I64Add();
  if (Op->Disp != 0) {
    Function.I64Const(static_cast<int64_t>(Op->Disp));
    Function.I64Add();
  }
  Function.LocalSet(DestLocal);
}

void LoweringContext::Op_WasmBitfieldAndShift(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const auto* Op = IR.GetOp<IR::IROp_WasmBitfieldAndShift>(CodeNode);
  const uint32_t DestLocal = LocalForRegister(IR::PhysicalRegister(CodeNode));
  if (IROp->Size == IR::OpSize::i32Bit) {
    EmitI32Value(Function, IR, Op->Src, GuestEntry);
    if (Op->Shift != 0) {
      Function.I32Const(static_cast<int32_t>(Op->Shift));
      Function.I32ShrU();
    }
    const uint32_t Mask32 = static_cast<uint32_t>(Op->Mask);
    if (Mask32 != 0xFFFFFFFFu) {
      Function.I32Const(std::bit_cast<int32_t>(Mask32));
      Function.I32And();
    }
    Function.I64ExtendI32U();
    Function.LocalSet(DestLocal);
    return;
  }
  EmitValue(Function, IR, Op->Src, GuestEntry);
  if (Op->Shift != 0) {
    Function.I64Const(static_cast<int64_t>(Op->Shift));
    Function.I64ShrU();
  }
  if (Op->Mask != ~0ULL) {
    Function.I64Const(std::bit_cast<int64_t>(Op->Mask));
    Function.I64And();
  }
  Function.LocalSet(DestLocal);
}

void LoweringContext::Op_WasmRotXor(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const auto* Op = IR.GetOp<IR::IROp_WasmRotXor>(CodeNode);
  const uint32_t DestLocal = LocalForRegister(IR::PhysicalRegister(CodeNode));
  if (IROp->Size == IR::OpSize::i32Bit) {
    EmitI32Value(Function, IR, Op->Src1, GuestEntry);
    EmitI32Value(Function, IR, Op->Src2, GuestEntry);
    if (Op->Rot != 0) {
      Function.I32Const(static_cast<int32_t>(Op->Rot));
      Function.I32Rotr();
    }
    Function.I32Xor();
    Function.I64ExtendI32U();
    Function.LocalSet(DestLocal);
    return;
  }
  EmitValue(Function, IR, Op->Src1, GuestEntry);
  EmitValue(Function, IR, Op->Src2, GuestEntry);
  if (Op->Rot != 0) {
    Function.I64Const(static_cast<int64_t>(Op->Rot));
    Function.I64Rotr();
  }
  Function.I64Xor();
  Function.LocalSet(DestLocal);
}

void LoweringContext::Op_WasmXorMul(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const auto* Op = IR.GetOp<IR::IROp_WasmXorMul>(CodeNode);
  const uint32_t DestLocal = LocalForRegister(IR::PhysicalRegister(CodeNode));
  if (IROp->Size == IR::OpSize::i32Bit) {
    EmitI32Value(Function, IR, Op->Src1, GuestEntry);
    EmitI32Value(Function, IR, Op->Src2, GuestEntry);
    Function.I32Xor();
    EmitI32Value(Function, IR, Op->Mul, GuestEntry);
    Function.I32Mul();
    Function.I64ExtendI32U();
    Function.LocalSet(DestLocal);
    return;
  }
  EmitValue(Function, IR, Op->Src1, GuestEntry);
  EmitValue(Function, IR, Op->Src2, GuestEntry);
  Function.I64Xor();
  EmitValue(Function, IR, Op->Mul, GuestEntry);
  Function.I64Mul();
  Function.LocalSet(DestLocal);
}

void LoweringContext::Op_WasmMaskALU(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const auto* Op = IR.GetOp<IR::IROp_WasmMaskALU>(CodeNode);
  const uint32_t DestLocal = LocalForRegister(IR::PhysicalRegister(CodeNode));
  if (IROp->Size == IR::OpSize::i32Bit) {
    EmitI32Value(Function, IR, Op->Src1, GuestEntry);
    Function.I32Const(static_cast<int32_t>(static_cast<uint32_t>(Op->Mask)));
    Function.I32And();
    EmitI32Value(Function, IR, Op->Src2, GuestEntry);
    switch (Op->ALUOp) {
    case 0: Function.I32Add(); break;
    case 1: Function.I32Sub(); break;
    case 2: Function.I32Xor(); break;
    default: Function.I32Or(); break;
    }
    Function.I64ExtendI32U();
    Function.LocalSet(DestLocal);
    return;
  }
  EmitValue(Function, IR, Op->Src1, GuestEntry);
  Function.I64Const(std::bit_cast<int64_t>(Op->Mask));
  Function.I64And();
  EmitValue(Function, IR, Op->Src2, GuestEntry);
  switch (Op->ALUOp) {
  case 0: Function.I64Add(); break;
  case 1: Function.I64Sub(); break;
  case 2: Function.I64Xor(); break;
  default: Function.I64Or(); break;
  }
  Function.LocalSet(DestLocal);
}

void LoweringContext::Op_WasmShiftALU(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const auto* Op = IR.GetOp<IR::IROp_WasmShiftALU>(CodeNode);
  const uint32_t DestLocal = LocalForRegister(IR::PhysicalRegister(CodeNode));
  if (IROp->Size == IR::OpSize::i32Bit) {
    EmitI32Value(Function, IR, Op->Src1, GuestEntry);
    EmitI32Value(Function, IR, Op->Src2, GuestEntry);
    Function.I32Const(static_cast<int32_t>(Op->ShiftAmt));
    switch (Op->ShiftKind) {
    case 0: Function.I32Shl(); break;
    case 1: Function.I32ShrU(); break;
    case 2: Function.I32ShrS(); break;
    default: Require(false, "Wasm64 unsupported ShiftKind {} in WasmShiftALU", Op->ShiftKind); break;
    }
    switch (Op->AluOp) {
    case 0: Function.I32Add(); break;
    case 1: Function.I32Sub(); break;
    case 2: Function.I32And(); break;
    case 3: Function.I32Or(); break;
    case 4: Function.I32Xor(); break;
    default: Require(false, "Wasm64 unsupported AluOp {} in WasmShiftALU", Op->AluOp); break;
    }
    Function.I64ExtendI32U();
    Function.LocalSet(DestLocal);
    return;
  }
  EmitValue(Function, IR, Op->Src1, GuestEntry);
  EmitValue(Function, IR, Op->Src2, GuestEntry);
  Function.I64Const(static_cast<int64_t>(Op->ShiftAmt));
  switch (Op->ShiftKind) {
  case 0: Function.I64Shl(); break;
  case 1: Function.I64ShrU(); break;
  case 2: Function.I64ShrS(); break;
  default: Require(false, "Wasm64 unsupported ShiftKind {} in WasmShiftALU", Op->ShiftKind); break;
  }
  switch (Op->AluOp) {
  case 0: Function.I64Add(); break;
  case 1: Function.I64Sub(); break;
  case 2: Function.I64And(); break;
  case 3: Function.I64Or(); break;
  case 4: Function.I64Xor(); break;
  default: Require(false, "Wasm64 unsupported AluOp {} in WasmShiftALU", Op->AluOp); break;
  }
  Function.LocalSet(DestLocal);
}

void LoweringContext::Op_WasmBitSelect(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const auto* Op = IR.GetOp<IR::IROp_WasmBitSelect>(CodeNode);
  const uint32_t DestLocal = LocalForRegister(IR::PhysicalRegister(CodeNode));
  if (IROp->Size == IR::OpSize::i32Bit) {
    EmitI32Value(Function, IR, Op->Src1, GuestEntry);
    EmitI32Value(Function, IR, Op->Src2, GuestEntry);
    Function.I32Xor();
    EmitI32Value(Function, IR, Op->Mask, GuestEntry);
    Function.I32And();
    EmitI32Value(Function, IR, Op->Src2, GuestEntry);
    Function.I32Xor();
    Function.I64ExtendI32U();
    Function.LocalSet(DestLocal);
    return;
  }
  EmitValue(Function, IR, Op->Src1, GuestEntry);
  EmitValue(Function, IR, Op->Src2, GuestEntry);
  Function.I64Xor();
  EmitValue(Function, IR, Op->Mask, GuestEntry);
  Function.I64And();
  EmitValue(Function, IR, Op->Src2, GuestEntry);
  Function.I64Xor();
  Function.LocalSet(DestLocal);
}

void LoweringContext::Op_WasmExtendALU(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  (void)IROp;
  const auto* Op = IR.GetOp<IR::IROp_WasmExtendALU>(CodeNode);
  const uint32_t DestLocal = LocalForRegister(IR::PhysicalRegister(CodeNode));
  EmitValue(Function, IR, Op->Src1, GuestEntry);
  EmitValue(Function, IR, Op->Src2, GuestEntry);
  switch (Op->ExtKind) {
  case 0:
    Function.I64Const(0xFFLL);
    Function.I64And();
    break;
  case 1:
    Function.I64Const(0xFFFFLL);
    Function.I64And();
    break;
  case 2:
    Function.I32WrapI64();
    Function.I64ExtendI32U();
    break;
  case 3:
    Function.I64Const(56);
    Function.I64Shl();
    Function.I64Const(56);
    Function.I64ShrS();
    break;
  case 4:
    Function.I64Const(48);
    Function.I64Shl();
    Function.I64Const(48);
    Function.I64ShrS();
    break;
  case 5:
    Function.I32WrapI64();
    Function.I64ExtendI32S();
    break;
  default: Require(false, "Wasm64 unsupported ExtKind {} in WasmExtendALU", Op->ExtKind); break;
  }
  if (Op->ShiftAmt != 0) {
    Function.I64Const(static_cast<int64_t>(Op->ShiftAmt));
    Function.I64Shl();
  }
  switch (Op->AluOp) {
  case 0: Function.I64Add(); break;
  case 1: Function.I64Sub(); break;
  case 2: Function.I64And(); break;
  case 3: Function.I64Or(); break;
  case 4: Function.I64Xor(); break;
  default: Require(false, "Wasm64 unsupported AluOp {} in WasmExtendALU", Op->AluOp); break;
  }
  Function.LocalSet(DestLocal);
}

void LoweringContext::Op_WasmMinMax(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const auto* Op = IR.GetOp<IR::IROp_WasmMinMax>(CodeNode);
  const uint32_t DestLocal = LocalForRegister(IR::PhysicalRegister(CodeNode));
  if (IROp->Size == IR::OpSize::i32Bit) {
    EmitI32Value(Function, IR, Op->Src1, GuestEntry);
    EmitI32Value(Function, IR, Op->Src2, GuestEntry);
    EmitI32Value(Function, IR, Op->Src1, GuestEntry);
    EmitI32Value(Function, IR, Op->Src2, GuestEntry);
    switch (Op->Kind) {
    case 0: Function.I32LtS(); break;
    case 1: Function.I32GtS(); break;
    case 2: Function.I32LtU(); break;
    case 3: Function.I32GtU(); break;
    default: Require(false, "Wasm64 unsupported Kind {} in WasmMinMax", Op->Kind); break;
    }
    Function.Select();
    Function.I64ExtendI32U();
    Function.LocalSet(DestLocal);
    return;
  }
  EmitValue(Function, IR, Op->Src1, GuestEntry);
  EmitValue(Function, IR, Op->Src2, GuestEntry);
  EmitValue(Function, IR, Op->Src1, GuestEntry);
  EmitValue(Function, IR, Op->Src2, GuestEntry);
  switch (Op->Kind) {
  case 0: Function.I64LtS(); break;
  case 1: Function.I64GtS(); break;
  case 2: Function.I64LtU(); break;
  case 3: Function.I64GtU(); break;
  default: Require(false, "Wasm64 unsupported Kind {} in WasmMinMax", Op->Kind); break;
  }
  Function.Select();
  Function.LocalSet(DestLocal);
}

void LoweringContext::Op_WasmAbs(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const auto* Op = IR.GetOp<IR::IROp_WasmAbs>(CodeNode);
  const uint32_t DestLocal = LocalForRegister(IR::PhysicalRegister(CodeNode));
  if (IROp->Size == IR::OpSize::i32Bit) {
    EmitI32Value(Function, IR, Op->Src, GuestEntry);
    Function.I32Const(0);
    EmitI32Value(Function, IR, Op->Src, GuestEntry);
    Function.I32Sub();
    EmitI32Value(Function, IR, Op->Src, GuestEntry);
    Function.I32Const(0);
    Function.I32GeS();
    Function.Select();
    Function.I64ExtendI32U();
    Function.LocalSet(DestLocal);
    return;
  }
  EmitValue(Function, IR, Op->Src, GuestEntry);
  Function.I64Const(0);
  EmitValue(Function, IR, Op->Src, GuestEntry);
  Function.I64Sub();
  EmitValue(Function, IR, Op->Src, GuestEntry);
  Function.I64Const(0);
  Function.I64GeS();
  Function.Select();
  Function.LocalSet(DestLocal);
}

void LoweringContext::Op_WasmThreeWayCmp(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const auto* Op = IR.GetOp<IR::IROp_WasmThreeWayCmp>(CodeNode);
  const uint32_t DestLocal = LocalForRegister(IR::PhysicalRegister(CodeNode));
  auto ResolveLocal = [&](IR::OrderedNodeWrapper Value, uint32_t Scratch) -> uint32_t {
    if (!Value.IsInvalid() && !Value.IsImmediate()) {
      const auto* H = IR.GetOp<IR::IROp_Header>(Value);
      if (H->Op != IR::IROps::OP_INLINECONSTANT && H->Op != IR::IROps::OP_CONSTANT) {
        const IR::PhysicalRegister Reg(IR.GetNode(Value));
        if (Reg.AsRegClass() == IR::RegClass::GPR || Reg.AsRegClass() == IR::RegClass::GPRFixed) {
          return LocalForRegister(Reg);
        }
      }
    }
    EmitValue(Function, IR, Value, GuestEntry);
    Function.LocalSet(Scratch);
    return Scratch;
  };
  const uint32_t Src1Local = ResolveLocal(Op->Src1, WasmScratchLocal0);
  const uint32_t Src2Local = ResolveLocal(Op->Src2, WasmScratchLocal1);
  if (Op->CompareSize == IR::OpSize::i32Bit) {
    Function.LocalGet(Src1Local);
    Function.I32WrapI64();
    Function.LocalGet(Src2Local);
    Function.I32WrapI64();
    if (Op->Signed) Function.I32GtS(); else Function.I32GtU();

    Function.LocalGet(Src1Local);
    Function.I32WrapI64();
    Function.LocalGet(Src2Local);
    Function.I32WrapI64();
    if (Op->Signed) Function.I32LtS(); else Function.I32LtU();
  } else {
    Function.LocalGet(Src1Local);
    Function.LocalGet(Src2Local);
    if (Op->Signed) Function.I64GtS(); else Function.I64GtU();

    Function.LocalGet(Src1Local);
    Function.LocalGet(Src2Local);
    if (Op->Signed) Function.I64LtS(); else Function.I64LtU();
  }
  Function.I32Sub();
  if (IROp->Size == IR::OpSize::i64Bit) {
    Function.I64ExtendI32S();
  } else {
    Function.I64ExtendI32U();
  }
  Function.LocalSet(DestLocal);
}

void LoweringContext::Op_Sub(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const uint32_t BitWidth = RequireIntegerBitWidth(IROp->Size);
  const uint64_t Mask = LowBitsMask(BitWidth);
  const auto* Sub = IR.GetOp<IR::IROp_Sub>(CodeNode);
  const uint32_t DestLocal = LocalForRegister(IR::PhysicalRegister(CodeNode));
  uint64_t C1 = 0;
  uint64_t C2 = 0;
  const bool HasC1 = TryGetIntegerConstant(IR, Sub->Src1, C1);
  const bool HasC2 = TryGetIntegerConstant(IR, Sub->Src2, C2);
  if (HasC1 && HasC2) {
    Function.I64Const(std::bit_cast<int64_t>((C1 - C2) & Mask));
    Function.LocalSet(DestLocal);
    return;
  }
  if (HasC2 && (C2 & Mask) == 0) {
    EmitValue(Function, IR, Sub->Src1, GuestEntry);
    NormalizeIntegerTop(Function, IROp->Size);
    Function.LocalSet(DestLocal);
    return;
  }
  if (IsSameOperand(Sub->Src1, Sub->Src2)) {
    Function.I64Const(0);
    Function.LocalSet(DestLocal);
    return;
  }
  if (BitWidth <= 32) {
    EmitI32Value(Function, IR, Sub->Src1, GuestEntry);
    EmitI32Value(Function, IR, Sub->Src2, GuestEntry);
    Function.I32Sub();
    if (BitWidth < 32) {
      Function.I32Const(static_cast<int32_t>(Mask));
      Function.I32And();
    }
    Function.I64ExtendI32U();
    Function.LocalSet(DestLocal);
    return;
  }
  EmitValue(Function, IR, Sub->Src1, GuestEntry);
  EmitValue(Function, IR, Sub->Src2, GuestEntry);
  Function.I64Sub();
  NormalizeIntegerTop(Function, IROp->Size);
  Function.LocalSet(DestLocal);
  return;
}

namespace {
  constexpr int64_t MultiplyLow32Mask = 0xffff'ffffLL;

  void EmitMultiplyHigh64(CodeEmitter::FunctionEmitter& Function, uint32_t Src1Local, uint32_t Src2Local, bool IsSigned) {
    // Split each operand into two 32-bit limbs. Let B=2^32. With
    // t=a1*b0+(a0*b0>>32), the high half is
    // a1*b1+(t>>32)+(((t&B-1)+a0*b1)>>32). Every intermediate fits in i64.
    Function.LocalGet(Src1Local);
    Function.I64Const(MultiplyLow32Mask);
    Function.I64And();
    Function.LocalGet(Src2Local);
    Function.I64Const(MultiplyLow32Mask);
    Function.I64And();
    Function.I64Mul();
    Function.I64Const(32);
    Function.I64ShrU();
    Function.LocalSet(WasmScratchLocal2); // high 32 bits of a0*b0

    Function.LocalGet(Src1Local);
    Function.I64Const(32);
    Function.I64ShrU();
    Function.LocalGet(Src2Local);
    Function.I64Const(MultiplyLow32Mask);
    Function.I64And();
    Function.I64Mul();
    Function.LocalGet(WasmScratchLocal2);
    Function.I64Add();
    Function.LocalSet(WasmArithmeticResultLocal); // t=a1*b0+(a0*b0>>32)

    Function.LocalGet(WasmArithmeticResultLocal);
    Function.I64Const(MultiplyLow32Mask);
    Function.I64And();
    Function.LocalGet(Src1Local);
    Function.I64Const(MultiplyLow32Mask);
    Function.I64And();
    Function.LocalGet(Src2Local);
    Function.I64Const(32);
    Function.I64ShrU();
    Function.I64Mul();
    Function.I64Add();
    Function.I64Const(32);
    Function.I64ShrU();
    Function.LocalSet(WasmScratchLocal2); // carry from t_low+a0*b1

    Function.LocalGet(Src1Local);
    Function.I64Const(32);
    Function.I64ShrU();
    Function.LocalGet(Src2Local);
    Function.I64Const(32);
    Function.I64ShrU();
    Function.I64Mul();
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.I64Const(32);
    Function.I64ShrU();
    Function.I64Add();
    Function.LocalGet(WasmScratchLocal2);
    Function.I64Add();

    if (IsSigned) {
      // Convert the unsigned product's high half to signed multiplication:
      // high_s = high_u - (a<0 ? b : 0) - (b<0 ? a : 0), modulo 2^64.
      Function.LocalGet(Src1Local);
      Function.I64Const(63);
      Function.I64ShrS();
      Function.LocalGet(Src2Local);
      Function.I64And();
      Function.I64Sub();
      Function.LocalGet(Src2Local);
      Function.I64Const(63);
      Function.I64ShrS();
      Function.LocalGet(Src1Local);
      Function.I64And();
      Function.I64Sub();
    }
  }
} // namespace

void LoweringContext::Op_Multiply(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  IR::OrderedNodeWrapper Src1;
  IR::OrderedNodeWrapper Src2;
  switch (IROp->Op) {
  case IR::IROps::OP_MUL: {
    const auto* Multiply = IR.GetOp<IR::IROp_Mul>(CodeNode);
    Src1 = Multiply->Src1;
    Src2 = Multiply->Src2;
    break;
  }
  case IR::IROps::OP_UMUL: {
    const auto* Multiply = IR.GetOp<IR::IROp_UMul>(CodeNode);
    Src1 = Multiply->Src1;
    Src2 = Multiply->Src2;
    break;
  }
  case IR::IROps::OP_UMULL: {
    const auto* Multiply = IR.GetOp<IR::IROp_UMull>(CodeNode);
    Src1 = Multiply->Src1;
    Src2 = Multiply->Src2;
    break;
  }
  case IR::IROps::OP_SMULL: {
    const auto* Multiply = IR.GetOp<IR::IROp_SMull>(CodeNode);
    Src1 = Multiply->Src1;
    Src2 = Multiply->Src2;
    break;
  }
  case IR::IROps::OP_MULH: {
    const auto* Multiply = IR.GetOp<IR::IROp_MulH>(CodeNode);
    Src1 = Multiply->Src1;
    Src2 = Multiply->Src2;
    break;
  }
  case IR::IROps::OP_UMULH: {
    const auto* Multiply = IR.GetOp<IR::IROp_UMulH>(CodeNode);
    Src1 = Multiply->Src1;
    Src2 = Multiply->Src2;
    break;
  }
  default: Require(false, "Wasm64 multiply lowering received non-multiply opcode {}", IR::GetName(IROp->Op)); return;
  }

  const bool IsSigned = IROp->Op == IR::IROps::OP_MUL || IROp->Op == IR::IROps::OP_SMULL || IROp->Op == IR::IROps::OP_MULH;
  const bool IsLong = IROp->Op == IR::IROps::OP_UMULL || IROp->Op == IR::IROps::OP_SMULL;
  const bool IsHigh = IROp->Op == IR::IROps::OP_MULH || IROp->Op == IR::IROps::OP_UMULH;
  const uint32_t Width = IsLong ? 32 : RequireIntegerBitWidth(IROp->Size);

  if (!IsHigh && !IsLong) {
    // Signed and unsigned multiplication have the same low W bits.
    const uint32_t DestLocal = LocalForRegister(IR::PhysicalRegister(CodeNode));
    const uint64_t Mask = LowBitsMask(Width);
    uint64_t C1 = 0;
    uint64_t C2 = 0;
    const bool HasC1 = TryGetIntegerConstant(IR, Src1, C1);
    const bool HasC2 = TryGetIntegerConstant(IR, Src2, C2);
    if (HasC1 && HasC2) {
      Function.I64Const(std::bit_cast<int64_t>((C1 * C2) & Mask));
      Function.LocalSet(DestLocal);
      return;
    }
    if (HasC2 || HasC1) {
      const uint64_t Masked = (HasC2 ? C2 : C1) & Mask;
      const IR::OrderedNodeWrapper VarOperand = HasC2 ? Src1 : Src2;
      if (Masked == 0) {
        Function.I64Const(0);
        Function.LocalSet(DestLocal);
        return;
      }
      if (Masked == 1) {
        EmitValue(Function, IR, VarOperand, GuestEntry);
        NormalizeIntegerTop(Function, IROp->Size);
        Function.LocalSet(DestLocal);
        return;
      }
      if (std::has_single_bit(Masked)) {
        if (Width <= 32) {
          EmitI32Value(Function, IR, VarOperand, GuestEntry);
          Function.I32Const(static_cast<int32_t>(std::countr_zero(Masked)));
          Function.I32Shl();
          if (Width < 32) {
            Function.I32Const(static_cast<int32_t>(Mask));
            Function.I32And();
          }
          Function.I64ExtendI32U();
          Function.LocalSet(DestLocal);
          return;
        }
        EmitValue(Function, IR, VarOperand, GuestEntry);
        Function.I64Const(std::countr_zero(Masked));
        Function.I64Shl();
        NormalizeIntegerTop(Function, IROp->Size);
        Function.LocalSet(DestLocal);
        return;
      }
      if (Masked == Mask) {
        if (Width <= 32) {
          Function.I32Const(0);
          EmitI32Value(Function, IR, VarOperand, GuestEntry);
          Function.I32Sub();
          if (Width < 32) {
            Function.I32Const(static_cast<int32_t>(Mask));
            Function.I32And();
          }
          Function.I64ExtendI32U();
        } else {
          Function.I64Const(0);
          EmitValue(Function, IR, VarOperand, GuestEntry);
          Function.I64Sub();
        }
        Function.LocalSet(DestLocal);
        return;
      }
    }

    if (Width <= 32) {
      EmitI32Value(Function, IR, Src1, GuestEntry);
      EmitI32Value(Function, IR, Src2, GuestEntry);
      Function.I32Mul();
      if (Width < 32) {
        Function.I32Const(static_cast<int32_t>(Mask));
        Function.I32And();
      }
      Function.I64ExtendI32U();
      Function.LocalSet(DestLocal);
      return;
    }

    EmitValue(Function, IR, Src1, GuestEntry);
    EmitValue(Function, IR, Src2, GuestEntry);
    Function.I64Mul();
    NormalizeIntegerTop(Function, IROp->Size);
    Function.LocalSet(DestLocal);
    return;
  }

  if (IsLong) {
    // UMull and SMull consume the low 32 bits of each input and return all 64
    // product bits. SMull must sign-extend those 32-bit operands explicitly.
    for (const IR::OrderedNodeWrapper Operand : {Src1, Src2}) {
      EmitValue(Function, IR, Operand, GuestEntry);
      if (IsSigned) {
        Function.I32WrapI64();
        Function.I64ExtendI32S();
      } else {
        Function.I32WrapI64();
        Function.I64ExtendI32U();
      }
    }
    Function.I64Mul();
    Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
    return;
  }

  if (Width == 32) {
    EmitValue(Function, IR, Src1, GuestEntry);
    if (IsSigned) {
      Function.I32WrapI64();
      Function.I64ExtendI32S();
    } else {
      NormalizeIntegerTop(Function, IR::OpSize::i32Bit);
    }
    EmitValue(Function, IR, Src2, GuestEntry);
    if (IsSigned) {
      Function.I32WrapI64();
      Function.I64ExtendI32S();
    } else {
      NormalizeIntegerTop(Function, IR::OpSize::i32Bit);
    }
    Function.I64Mul();
    if (IsSigned) {
      Function.I64Const(32);
      Function.I64ShrS();
      NormalizeIntegerTop(Function, IR::OpSize::i32Bit);
    } else {
      Function.I64Const(32);
      Function.I64ShrU();
    }
    Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
    return;
  }

  auto ResolveLocal = [&](IR::OrderedNodeWrapper Value, uint32_t Scratch) -> uint32_t {
    if (!Value.IsInvalid() && !Value.IsImmediate()) {
      const auto* H = IR.GetOp<IR::IROp_Header>(Value);
      if (H->Op != IR::IROps::OP_INLINECONSTANT && H->Op != IR::IROps::OP_CONSTANT) {
        const IR::PhysicalRegister Reg(IR.GetNode(Value));
        if (Reg.AsRegClass() == IR::RegClass::GPR || Reg.AsRegClass() == IR::RegClass::GPRFixed) {
          return LocalForRegister(Reg);
        }
      }
    }
    EmitValue(Function, IR, Value, GuestEntry);
    Function.LocalSet(Scratch);
    return Scratch;
  };
  const uint32_t Src1Local = ResolveLocal(Src1, WasmScratchLocal0);
  const uint32_t Src2Local = ResolveLocal(Src2, WasmScratchLocal1);
  EmitMultiplyHigh64(Function, Src1Local, Src2Local, IsSigned);
  Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
  return;
}

void LoweringContext::EmitDeferredReturnFlagsReplay() {
  if (!ActiveDeferredReturnFlags.has_value()) {
    return;
  }
  const auto& S = *ActiveDeferredReturnFlags;
  if (S.Width < 64) {
    const int64_t Mask = static_cast<int64_t>(LowBitsMask(S.Width));
    Function.LocalGet(WasmDeferredRetSrc1Local);
    Function.I64Const(Mask);
    Function.I64And();
    Function.LocalSet(WasmDeferredRetSrc1Local);

    Function.LocalGet(WasmDeferredRetSrc2Local);
    Function.I64Const(Mask);
    Function.I64And();
    Function.LocalSet(WasmDeferredRetSrc2Local);
  }
  EmitAddSubNZCVI32(Function, S.Width, S.IsSub, WasmDeferredRetSrc1Local, WasmDeferredRetSrc2Local,
                    WasmArithmeticResultLocal);
  if (S.ReplayCarryInvert) {
    Function.I32Const(1 << 29);
    Function.I32Xor();
  }
  Function.LocalSet(WasmNZCVLocal);
  if (S.ReplayPF) {
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.LocalSet(WasmFixedRegisterLocalBase + GuestPFRegister);
  }
  if (S.ReplayAF) {
    Function.LocalGet(WasmDeferredRetSrc1Local);
    Function.LocalGet(WasmDeferredRetSrc2Local);
    Function.I64Xor();
    NormalizeIntegerTop(Function, S.AfHelperSize);
    Function.LocalSet(WasmFixedRegisterLocalBase + GuestAFRegister);
  }
}

void LoweringContext::EmitColdLoadFlagReplay() {
  if (!ActiveColdLoadFlagReplay.has_value()) {
    return;
  }
  const auto& S = *ActiveColdLoadFlagReplay;
  if (S.ReplayKind == ColdLoadFlagReplayState::Kind::ShrImm ||
      S.ReplayKind == ColdLoadFlagReplayState::Kind::ShlImm ||
      S.ReplayKind == ColdLoadFlagReplayState::Kind::SarImm) {
    // H2-w340 / H2-w364: Exact cold #PF flag replay for shr/shl/sar reg, imm
    // (1 <= ShiftAmt < Width). Src1Local holds the surviving pre-shift operand.
    const bool IsShl = (S.ReplayKind == ColdLoadFlagReplayState::Kind::ShlImm);
    const bool IsSar = (S.ReplayKind == ColdLoadFlagReplayState::Kind::SarImm);
    Function.LocalGet(S.Src1Local);
    if (S.Width < 64) {
      Function.I64Const(static_cast<int64_t>(LowBitsMask(S.Width)));
      Function.I64And();
    }
    Function.LocalTee(WasmScratchLocal0);
    if (IsShl) {
      Function.I64Const(static_cast<int64_t>(S.ShiftAmt));
      Function.I64Shl();
      if (S.Width < 64) {
        Function.I64Const(static_cast<int64_t>(LowBitsMask(S.Width)));
        Function.I64And();
      }
    } else if (IsSar) {
      if (S.Width == 32) {
        Function.I32WrapI64();
        Function.I32Const(static_cast<int32_t>(S.ShiftAmt));
        Function.I32ShrS();
        Function.I64ExtendI32U();
      } else {
        Function.I64Const(static_cast<int64_t>(S.ShiftAmt));
        Function.I64ShrS();
      }
    } else {
      Function.I64Const(static_cast<int64_t>(S.ShiftAmt));
      Function.I64ShrU();
    }
    Function.LocalTee(WasmArithmeticResultLocal);
    Function.LocalSet(WasmFixedRegisterLocalBase + GuestPFRegister);
    Function.I64Const(0);
    Function.LocalSet(WasmFixedRegisterLocalBase + GuestAFRegister);
    // Z = (res == 0) << 30
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.I64Eqz();
    Function.I32Const(30);
    Function.I32Shl();
    // N = (res >> (Width - 1)) & 1 << 31 (always 0 for logical right shift).
    if (IsShl || IsSar) {
      Function.LocalGet(WasmArithmeticResultLocal);
      Function.I64Const(static_cast<int64_t>(S.Width - 1));
      Function.I64ShrU();
      Function.I32WrapI64();
      Function.I32Const(1);
      Function.I32And();
      Function.I32Const(31);
      Function.I32Shl();
      Function.I32Or();
    }
    // C (x86 CF stored directly in bit 29):
    //   SHL: (pre >> (Width - ShiftAmt)) & 1
    //   SHR/SAR: (pre >> (ShiftAmt - 1)) & 1
    Function.LocalGet(WasmScratchLocal0);
    if (IsShl) {
      Function.I64Const(static_cast<int64_t>(S.Width - S.ShiftAmt));
      Function.I64ShrU();
    } else if (S.ShiftAmt > 1) {
      Function.I64Const(static_cast<int64_t>(S.ShiftAmt - 1));
      Function.I64ShrU();
    }
    Function.I32WrapI64();
    Function.I32Const(1);
    Function.I32And();
    Function.I32Const(29);
    Function.I32Shl();
    Function.I32Or();
    // V (OF, bit 28): defined only for ShiftAmt == 1 (0 otherwise).
    //   SHL: ((res ^ pre) >> (Width - 1)) & 1  (== MSB(res) ^ CF)
    //   SHR: (pre >> (Width - 1)) & 1
    //   SAR: 0
    if (S.ShiftAmt == 1 && !IsSar) {
      if (IsShl) {
        Function.LocalGet(WasmArithmeticResultLocal);
        Function.LocalGet(WasmScratchLocal0);
        Function.I64Xor();
      } else {
        Function.LocalGet(WasmScratchLocal0);
      }
      Function.I64Const(static_cast<int64_t>(S.Width - 1));
      Function.I64ShrU();
      Function.I32WrapI64();
      Function.I32Const(1);
      Function.I32And();
      Function.I32Const(28);
      Function.I32Shl();
      Function.I32Or();
    }
    Function.LocalSet(WasmNZCVLocal);
    return;
  }
  if (S.Src2IsImm) {
    Function.I64Const(std::bit_cast<int64_t>(S.Width < 64 ? (S.Src2Imm & LowBitsMask(S.Width)) : S.Src2Imm));
    Function.LocalSet(WasmScratchLocal1);
  } else {
    Function.LocalGet(S.Src2Local);
    if (S.Width < 64) {
      Function.I64Const(static_cast<int64_t>(LowBitsMask(S.Width)));
      Function.I64And();
    }
    Function.LocalSet(WasmScratchLocal1);
  }
  if (S.Src1IsDest) {
    Function.LocalGet(S.DestLocal);
    Function.LocalGet(WasmScratchLocal1);
    if (S.IsSub) {
      Function.I64Add();
    } else {
      Function.I64Sub();
    }
  } else {
    Function.LocalGet(S.Src1Local);
  }
  if (S.Width < 64) {
    Function.I64Const(static_cast<int64_t>(LowBitsMask(S.Width)));
    Function.I64And();
  }
  Function.LocalSet(WasmScratchLocal0);
  EmitAddSubNZCVI32(Function, S.Width, S.IsSub, WasmScratchLocal0, WasmScratchLocal1, WasmArithmeticResultLocal);
  if (S.InvertCarry) {
    Function.I32Const(1 << 29);
    Function.I32Xor();
  }
  Function.LocalSet(WasmNZCVLocal);
  Function.LocalGet(WasmArithmeticResultLocal);
  Function.LocalSet(WasmFixedRegisterLocalBase + GuestPFRegister);
  Function.LocalGet(WasmScratchLocal0);
  Function.LocalGet(WasmScratchLocal1);
  Function.I64Xor();
  if (S.Width < 64) {
    NormalizeIntegerTop(Function, IR::OpSize::i32Bit);
  }
  Function.LocalSet(WasmFixedRegisterLocalBase + GuestAFRegister);
}

void EmitRegionDeferredExtRetFlagsReplay(CodeEmitter::FunctionEmitter& Function, uint8_t Kinds) {
  if (Kinds == 0) {
    return;
  }
  auto EmitKind = [&](uint32_t Width, bool IsSub) {
    if (Width < 64) {
      const int64_t Mask = static_cast<int64_t>(LowBitsMask(Width));
      Function.LocalGet(WasmDeferredRetSrc1Local);
      Function.I64Const(Mask);
      Function.I64And();
      Function.LocalSet(WasmDeferredRetSrc1Local);

      Function.LocalGet(WasmDeferredRetSrc2Local);
      Function.I64Const(Mask);
      Function.I64And();
      Function.LocalSet(WasmDeferredRetSrc2Local);
    }
    EmitAddSubNZCVI32(Function, Width, IsSub, WasmDeferredRetSrc1Local, WasmDeferredRetSrc2Local,
                      WasmArithmeticResultLocal);
    Function.LocalSet(WasmNZCVLocal);
  };

  Function.LocalGet(WasmDeferredRetKindLocal);
  Function.I64Const(0);
  Function.I64Ne();
  Function.If();
  auto WidthForKind = [](uint8_t K) -> uint32_t {
    switch (K) {
    case 1: return 32u;
    case 2: return 64u;
    case 3: return 8u;
    case 4: return 16u;
    default: return 64u;
    }
  };
  if ((Kinds & (Kinds - 1u)) == 0) {
    uint8_t SingleKind = 2u;
    for (uint8_t K = 1; K <= 4; ++K) {
      if ((Kinds & (1u << K)) != 0) {
        SingleKind = K;
        break;
      }
    }
    EmitKind(WidthForKind(SingleKind), true);
  } else {
    uint8_t Remaining = Kinds;
    uint32_t OpenIfs = 0;
    for (uint8_t K = 1; K <= 4; ++K) {
      const uint8_t Bit = static_cast<uint8_t>(1u << K);
      if ((Remaining & Bit) == 0) {
        continue;
      }
      Remaining = static_cast<uint8_t>(Remaining & ~Bit);
      if (Remaining != 0) {
        Function.LocalGet(WasmDeferredRetKindLocal);
        Function.I64Const(static_cast<int64_t>(K));
        Function.I64Eq();
        Function.If();
        EmitKind(WidthForKind(K), true);
        Function.Else();
        ++OpenIfs;
      } else {
        EmitKind(WidthForKind(K), true);
      }
    }
    for (uint32_t I = 0; I < OpenIfs; ++I) {
      Function.End();
    }
  }
  Function.I64Const(0);
  Function.LocalSet(WasmDeferredRetKindLocal);
  Function.End();
}

void LoweringContext::EmitRegionDeferredExtRetFlagsReplay() {
  Wasm64::EmitRegionDeferredExtRetFlagsReplay(Function, RegionDeferredExtRetFlagKinds);
}

void LoweringContext::Op_AddSubFlags(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const bool IsAdd = IROp->Op == IR::IROps::OP_ADDWITHFLAGS || IROp->Op == IR::IROps::OP_ADDNZCV;
  const bool HasResult = IROp->Op == IR::IROps::OP_ADDWITHFLAGS || IROp->Op == IR::IROps::OP_SUBWITHFLAGS;
  uint32_t Width;
  switch (IROp->Size) {
  case IR::OpSize::i8Bit: Width = 8; break;
  case IR::OpSize::i16Bit: Width = 16; break;
  case IR::OpSize::i32Bit: Width = 32; break;
  case IR::OpSize::i64Bit: Width = 64; break;
  default: Require(false, "Wasm64 add/sub flags require an 8, 16, 32, or 64-bit size"); return;
  }
  IR::OrderedNodeWrapper Src1;
  IR::OrderedNodeWrapper Src2;
  switch (IROp->Op) {
  case IR::IROps::OP_ADDWITHFLAGS: {
    const auto* Op = IR.GetOp<IR::IROp_AddWithFlags>(CodeNode);
    Src1 = Op->Src1;
    Src2 = Op->Src2;
    break;
  }
  case IR::IROps::OP_SUBWITHFLAGS: {
    const auto* Op = IR.GetOp<IR::IROp_SubWithFlags>(CodeNode);
    Src1 = Op->Src1;
    Src2 = Op->Src2;
    break;
  }
  case IR::IROps::OP_ADDNZCV: {
    const auto* Op = IR.GetOp<IR::IROp_AddNZCV>(CodeNode);
    Src1 = Op->Src1;
    Src2 = Op->Src2;
    break;
  }
  case IR::IROps::OP_SUBNZCV: {
    const auto* Op = IR.GetOp<IR::IROp_SubNZCV>(CodeNode);
    Src1 = Op->Src1;
    Src2 = Op->Src2;
    break;
  }
  default: ERROR_AND_DIE_FMT("unreachable Wasm add/sub flags dispatch");
  }

  EmitAddSubFlags(Src1, Src2, Width, !IsAdd,
                  HasResult ? std::optional {LocalForRegister(IR::PhysicalRegister(CodeNode))} : std::nullopt);
}

void LoweringContext::Op_AddSubNoFlags(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const bool IsAdd = IROp->Op == IR::IROps::OP_ADDWITHFLAGS;
  IR::OrderedNodeWrapper Src1;
  IR::OrderedNodeWrapper Src2;
  if (IsAdd) {
    const auto* Op = IR.GetOp<IR::IROp_AddWithFlags>(CodeNode);
    Src1 = Op->Src1;
    Src2 = Op->Src2;
  } else {
    const auto* Op = IR.GetOp<IR::IROp_SubWithFlags>(CodeNode);
    Src1 = Op->Src1;
    Src2 = Op->Src2;
  }
  if (IROp->Size == IR::OpSize::i32Bit) {
    EmitI32Value(Function, IR, Src1, GuestEntry);
    EmitI32Value(Function, IR, Src2, GuestEntry);
    if (IsAdd) {
      Function.I32Add();
    } else {
      Function.I32Sub();
    }
    Function.I64ExtendI32U();
    Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
    return;
  }
  EmitValue(Function, IR, Src1, GuestEntry);
  EmitValue(Function, IR, Src2, GuestEntry);
  if (IsAdd) {
    Function.I64Add();
  } else {
    Function.I64Sub();
  }
  NormalizeIntegerTop(Function, IROp->Size);
  Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
}

void LoweringContext::EmitAddSubFlags(IR::OrderedNodeWrapper Left, IR::OrderedNodeWrapper Right, uint32_t Width, bool Subtract,
                                      std::optional<uint32_t> Destination) {
  uint64_t RightConst = 0;
  if (Subtract && (Width == 32 || Width == 64) && TryGetIntegerConstant(IR, Right, RightConst) &&
      (RightConst & LowBitsMask(Width)) == 0) {
    EmitValue(Function, IR, Left, GuestEntry);
    if (Width == 32) {
      Function.I32WrapI64();
      Function.LocalTee(WasmNZCVLocal);
      if (Destination) {
        Function.I64ExtendI32U();
        Function.LocalSet(*Destination);
        Function.LocalGet(WasmNZCVLocal);
      }
      Function.I32Const(INT32_MIN);
      Function.I32And();
      Function.LocalGet(WasmNZCVLocal);
      Function.I32Eqz();
      Function.I32Const(30);
      Function.I32Shl();
      Function.I32Or();
      Function.I32Const(1 << 29);
      Function.I32Or();
      Function.LocalSet(WasmNZCVLocal);
    } else {
      Function.LocalTee(WasmArithmeticResultLocal);
      if (Destination) {
        Function.LocalSet(*Destination);
        Function.LocalGet(WasmArithmeticResultLocal);
      }
      // H2-w368: Match C3-w184 (bit 63 -> bit 31 via (x <s 0) << 31:
      // -1 i64.shr_u, -1 i32.wrap_i64, -5 B vs shr 32; wrap; and INT32_MIN).
      Function.I64Const(0);
      Function.I64LtS();
      Function.I32Const(31);
      Function.I32Shl();
      Function.LocalGet(WasmArithmeticResultLocal);
      Function.I64Eqz();
      Function.I32Const(30);
      Function.I32Shl();
      Function.I32Or();
      Function.I32Const(1 << 29);
      Function.I32Or();
      Function.LocalSet(WasmNZCVLocal);
    }
    return;
  }
  if (Width == 32 && TryGetIntegerConstant(IR, Right, RightConst)) {
    const uint32_t C32 = static_cast<uint32_t>(RightConst);
    const bool IsDec1 = (!Subtract && C32 == 0xFFFFFFFFu) || (Subtract && C32 == 1u);
    const bool IsInc1 = (!Subtract && C32 == 1u) || (Subtract && C32 == 0xFFFFFFFFu);
    if (IsDec1 || IsInc1) {
      EmitI32Value(Function, IR, Left, GuestEntry);
      Function.I32Const(IsDec1 ? -1 : 1);
      Function.I32Add();
      Function.LocalTee(WasmNZCVLocal);
      if (Destination) {
        Function.I64ExtendI32U();
        Function.LocalSet(*Destination);
        Function.LocalGet(WasmNZCVLocal);
      }
      Function.I32Const(INT32_MIN);
      Function.I32And();
      if (IsDec1) {
        Function.LocalGet(WasmNZCVLocal);
        Function.I32Eqz();
        Function.I32Const(30);
        Function.I32Shl();
        Function.I32Or();
        Function.LocalGet(WasmNZCVLocal);
        Function.I32Const(-1);
        Function.I32Ne();
        Function.I32Const(29);
        Function.I32Shl();
        Function.I32Or();
        Function.LocalGet(WasmNZCVLocal);
        Function.I32Const(INT32_MAX);
        Function.I32Eq();
      } else {
        Function.I32Const((1 << 30) | (1 << 29));
        Function.I32Const(0);
        Function.LocalGet(WasmNZCVLocal);
        Function.I32Eqz();
        Function.Select();
        Function.I32Or();
        Function.LocalGet(WasmNZCVLocal);
        Function.I32Const(INT32_MIN);
        Function.I32Eq();
      }
      Function.I32Const(28);
      Function.I32Shl();
      Function.I32Or();
      Function.LocalSet(WasmNZCVLocal);
      return;
    }
  }
  if (Width == 32) {
    // EmitValue reads only register locals and constants. Keep the i32
    // result in the dead incoming flags slot while forming the new flags.
    // Delay the destination write until all source reads, even for x += x.
    const auto Read = [&](IR::OrderedNodeWrapper Operand) {
      EmitI32Value(Function, IR, Operand, GuestEntry);
    };
    uint64_t TmpConst = 0;
    const bool LeftIsConst = TryGetIntegerConstant(IR, Left, TmpConst);
    const bool RightIsConst = TryGetIntegerConstant(IR, Right, TmpConst);
    uint32_t* LeftSlot = LeftIsConst ? nullptr : &FlagI32ScratchLeft;
    uint32_t* RightSlot = RightIsConst ? nullptr : (IsSameOperand(Left, Right) ? LeftSlot : &FlagI32ScratchRight);
    EmitI32AddSubFlags(Function, Subtract, WasmNZCVLocal, [&] { Read(Left); }, [&] { Read(Right); }, LeftSlot, RightSlot);
    if (Destination) {
      Function.LocalGet(WasmNZCVLocal);
      Function.I64ExtendI32U();
      Function.LocalSet(*Destination);
    }
    Function.LocalSet(WasmNZCVLocal);
    return;
  }

  const auto Save = [&](IR::OrderedNodeWrapper Operand, uint32_t Local) {
    EmitValue(Function, IR, Operand, GuestEntry);
    if (Width == 32) {
      Function.I32WrapI64();
      Function.I64ExtendI32U();
    } else if (Width < 64) {
      Function.I64Const(static_cast<int64_t>(LowBitsMask(Width)));
      Function.I64And();
    }
    Function.LocalSet(Local);
  };
  uint32_t RightLocal = WasmScratchLocal0;
  Save(Left, WasmScratchLocal0);
  if (!IsSameOperand(Left, Right)) {
    RightLocal = WasmScratchLocal1;
    Save(Right, RightLocal);
  }

  EmitAddSubNZCVI32(Function, Width, Subtract, WasmScratchLocal0, RightLocal, WasmArithmeticResultLocal);
  Function.LocalSet(WasmNZCVLocal);
  if (Destination) {
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.LocalSet(*Destination);
  }
}

void LoweringContext::Op_Not(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  uint32_t BitWidth;
  switch (IROp->Size) {
  case IR::OpSize::i8Bit: BitWidth = 8; break;
  case IR::OpSize::i16Bit: BitWidth = 16; break;
  case IR::OpSize::i32Bit: BitWidth = 32; break;
  case IR::OpSize::i64Bit: BitWidth = 64; break;
  default: Require(false, "Wasm64 NOT supports only 8/16/32/64-bit IR"); return;
  }

  const auto* Not = IR.GetOp<IR::IROp_Not>(CodeNode);
  if (BitWidth <= 32) {
    EmitI32Value(Function, IR, Not->Src, GuestEntry);
    Function.I32Const(-1);
    Function.I32Xor();
    if (BitWidth < 32) {
      Function.I32Const(static_cast<int32_t>(LowBitsMask(BitWidth)));
      Function.I32And();
    }
    Function.I64ExtendI32U();
    Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
    return;
  }
  EmitValue(Function, IR, Not->Src, GuestEntry);
  Function.I64Const(-1);
  Function.I64Xor();
  if (BitWidth < 32) {
    Function.I64Const(static_cast<int64_t>(LowBitsMask(BitWidth)));
    Function.I64And();
  } else {
    NormalizeIntegerTop(Function, IROp->Size);
  }
  Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
  return;
}

void LoweringContext::Op_Bitwise(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  uint32_t BitWidth;
  switch (IROp->Size) {
  case IR::OpSize::i8Bit: BitWidth = 8; break;
  case IR::OpSize::i16Bit: BitWidth = 16; break;
  case IR::OpSize::i32Bit: BitWidth = 32; break;
  case IR::OpSize::i64Bit: BitWidth = 64; break;
  default: Require(false, "Wasm64 AND/OR/XOR supports only 8/16/32/64-bit IR"); return;
  }

  IR::OrderedNodeWrapper Src1;
  IR::OrderedNodeWrapper Src2;
  if (IROp->Op == IR::IROps::OP_AND) {
    const auto* Binary = IR.GetOp<IR::IROp_And>(CodeNode);
    Src1 = Binary->Src1;
    Src2 = Binary->Src2;
  } else if (IROp->Op == IR::IROps::OP_OR) {
    const auto* Binary = IR.GetOp<IR::IROp_Or>(CodeNode);
    Src1 = Binary->Src1;
    Src2 = Binary->Src2;
  } else {
    const auto* Binary = IR.GetOp<IR::IROp_Xor>(CodeNode);
    Src1 = Binary->Src1;
    Src2 = Binary->Src2;
  }
  const auto NormalizeResult = [&]() {
    if (BitWidth < 32) {
      Function.I64Const(static_cast<int64_t>(LowBitsMask(BitWidth)));
      Function.I64And();
    } else {
      NormalizeIntegerTop(Function, IROp->Size);
    }
  };
  const uint32_t DestLocal = LocalForRegister(IR::PhysicalRegister(CodeNode));
  const uint64_t WidthMask = LowBitsMask(BitWidth);
  uint64_t C1 = 0;
  uint64_t C2 = 0;
  const bool HasC1 = TryGetIntegerConstant(IR, Src1, C1);
  const bool HasC2 = TryGetIntegerConstant(IR, Src2, C2);
  if (HasC1 && HasC2) {
    const uint64_t M1 = C1 & WidthMask;
    const uint64_t M2 = C2 & WidthMask;
    const uint64_t Folded = IROp->Op == IR::IROps::OP_AND ? (M1 & M2) : (IROp->Op == IR::IROps::OP_OR ? (M1 | M2) : (M1 ^ M2));
    Function.I64Const(std::bit_cast<int64_t>(Folded));
    Function.LocalSet(DestLocal);
    return;
  }
  std::optional<IR::OrderedNodeWrapper> IdentityOperand;
  std::optional<uint64_t> ConstResult;
  if (HasC2 || HasC1) {
    const uint64_t Masked = (HasC2 ? C2 : C1) & WidthMask;
    const IR::OrderedNodeWrapper Other = HasC2 ? Src1 : Src2;
    if (IROp->Op == IR::IROps::OP_AND) {
      if (Masked == WidthMask) IdentityOperand = Other;
      else if (Masked == 0) ConstResult = 0;
    } else if (IROp->Op == IR::IROps::OP_OR) {
      if (Masked == 0) IdentityOperand = Other;
      else if (Masked == WidthMask) ConstResult = WidthMask;
    } else if (Masked == 0) {
      IdentityOperand = Other;
    }
  }
  if (ConstResult.has_value()) {
    Function.I64Const(std::bit_cast<int64_t>(*ConstResult));
    Function.LocalSet(DestLocal);
    return;
  }
  if (IdentityOperand.has_value()) {
    EmitValue(Function, IR, *IdentityOperand, GuestEntry);
    NormalizeResult();
    Function.LocalSet(DestLocal);
    return;
  }
  if (IsSameOperand(Src1, Src2)) {
    if (IROp->Op == IR::IROps::OP_XOR) {
      Function.I64Const(0);
    } else {
      EmitValue(Function, IR, Src1, GuestEntry);
      NormalizeResult();
    }
    Function.LocalSet(DestLocal);
    return;
  }

  if (BitWidth == 32) {
    EmitI32Value(Function, IR, Src1, GuestEntry);
    EmitI32Value(Function, IR, Src2, GuestEntry);
    if (IROp->Op == IR::IROps::OP_AND) {
      Function.I32And();
    } else if (IROp->Op == IR::IROps::OP_OR) {
      Function.I32Or();
    } else {
      Function.I32Xor();
    }
    Function.I64ExtendI32U();
    Function.LocalSet(DestLocal);
    return;
  }

  EmitValue(Function, IR, Src1, GuestEntry);
  EmitValue(Function, IR, Src2, GuestEntry);
  if (IROp->Op == IR::IROps::OP_AND) {
    Function.I64And();
  } else if (IROp->Op == IR::IROps::OP_OR) {
    Function.I64Or();
  } else {
    Function.I64Xor();
  }
  NormalizeResult();
  Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
  return;
}

void LoweringContext::Op_OrShift(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const uint32_t BitWidth = RequireIntegerBitWidth(IROp->Size);
  IR::OrderedNodeWrapper Src1;
  IR::OrderedNodeWrapper Src2;
  uint8_t BitShift;
  if (IROp->Op == IR::IROps::OP_ORLSHL) {
    const auto* Fused = IR.GetOp<IR::IROp_Orlshl>(CodeNode);
    Src1 = Fused->Src1;
    Src2 = Fused->Src2;
    BitShift = Fused->BitShift;
  } else if (IROp->Op == IR::IROps::OP_ORLSHR) {
    const auto* Fused = IR.GetOp<IR::IROp_Orlshr>(CodeNode);
    Src1 = Fused->Src1;
    Src2 = Fused->Src2;
    BitShift = Fused->BitShift;
  } else {
    const auto* Fused = IR.GetOp<IR::IROp_Ornror>(CodeNode);
    Src1 = Fused->Src1;
    Src2 = Fused->Src2;
    BitShift = Fused->BitShift;
  }
  Require(BitShift < BitWidth, "Wasm64 fused OR shift is outside the selected bit width");

  if (BitWidth <= 32) {
    EmitI32Value(Function, IR, Src1, GuestEntry);
    EmitI32Value(Function, IR, Src2, GuestEntry);
    if (IROp->Op == IR::IROps::OP_ORLSHL) {
      if (BitShift != 0) {
        Function.I32Const(BitShift);
        Function.I32Shl();
      }
    } else if (IROp->Op == IR::IROps::OP_ORLSHR) {
      if (BitShift != 0) {
        if (BitWidth < 32) {
          Function.I32Const(static_cast<int32_t>(LowBitsMask(BitWidth)));
          Function.I32And();
        }
        Function.I32Const(BitShift);
        Function.I32ShrU();
      }
    } else {
      if (BitShift != 0) {
        Function.I32Const(BitShift);
        Function.I32Rotr();
      }
      Function.I32Const(-1);
      Function.I32Xor();
    }
    Function.I32Or();
    if (BitWidth < 32) {
      Function.I32Const(static_cast<int32_t>(LowBitsMask(BitWidth)));
      Function.I32And();
    }
    Function.I64ExtendI32U();
    Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
    return;
  }

  // Z2 W627: Keep Src1 on the Wasm operand stack (RA-aliasing safe; drops WasmScratchLocal0 spill).
  EmitValue(Function, IR, Src1, GuestEntry);
  EmitValue(Function, IR, Src2, GuestEntry);
  if (IROp->Op == IR::IROps::OP_ORLSHL) {
    if (BitShift != 0) {
      Function.I64Const(BitShift);
      Function.I64Shl();
    }
  } else if (IROp->Op == IR::IROps::OP_ORLSHR) {
    if (BitShift != 0) {
      Function.I64Const(BitShift);
      Function.I64ShrU();
    }
  } else {
    if (BitShift != 0) {
      Function.I64Const(BitShift);
      Function.I64Rotr();
    }
    Function.I64Const(-1);
    Function.I64Xor();
  }
  Function.I64Or();
  Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
  return;
}

void LoweringContext::Op_Shift(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const uint32_t BitWidth = RequireIntegerBitWidth(IROp->Size);
  IR::OrderedNodeWrapper Src1;
  IR::OrderedNodeWrapper Src2;
  if (IROp->Op == IR::IROps::OP_LSHL) {
    const auto* Shift = IR.GetOp<IR::IROp_Lshl>(CodeNode);
    Src1 = Shift->Src1;
    Src2 = Shift->Src2;
  } else if (IROp->Op == IR::IROps::OP_LSHR) {
    const auto* Shift = IR.GetOp<IR::IROp_Lshr>(CodeNode);
    Src1 = Shift->Src1;
    Src2 = Shift->Src2;
  } else {
    const auto* Shift = IR.GetOp<IR::IROp_Ashr>(CodeNode);
    Src1 = Shift->Src1;
    Src2 = Shift->Src2;
  }
  uint64_t ConstShift = 0;
  if (TryGetIntegerConstant(IR, Src2, ConstShift) && (ConstShift & (BitWidth - 1)) == 0) {
    EmitValue(Function, IR, Src1, GuestEntry);
    NormalizeIntegerTop(Function, IROp->Size);
    Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
    return;
  }
  if (BitWidth == 32) {
    EmitI32Value(Function, IR, Src1, GuestEntry);
    if (TryGetIntegerConstant(IR, Src2, ConstShift)) {
      Function.I32Const(static_cast<int32_t>(ConstShift & 31));
    } else {
      EmitValue(Function, IR, Src2, GuestEntry);
      Function.I32WrapI64();
    }
    if (IROp->Op == IR::IROps::OP_LSHL) {
      Function.I32Shl();
    } else if (IROp->Op == IR::IROps::OP_LSHR) {
      Function.I32ShrU();
    } else {
      Function.I32ShrS();
    }
    Function.I64ExtendI32U();
    Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
    return;
  }
  EmitValue(Function, IR, Src1, GuestEntry);
  EmitShiftCount(Function, IR, Src2, BitWidth, GuestEntry);
  if (IROp->Op == IR::IROps::OP_LSHL) {
    Function.I64Shl();
  } else if (IROp->Op == IR::IROps::OP_LSHR) {
    Function.I64ShrU();
  } else {
    Function.I64ShrS();
  }
  Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
  return;
}

void LoweringContext::Op_Rotate(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const uint32_t BitWidth = RequireIntegerBitWidth(IROp->Size);
  const auto* Rotate = IR.GetOp<IR::IROp_Ror>(CodeNode);
  uint64_t ConstRot = 0;
  if (TryGetIntegerConstant(IR, Rotate->Src2, ConstRot) && (ConstRot & (BitWidth - 1)) == 0) {
    EmitValue(Function, IR, Rotate->Src1, GuestEntry);
    NormalizeIntegerTop(Function, IROp->Size);
    Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
    return;
  }
  if (BitWidth == 64) {
    EmitValue(Function, IR, Rotate->Src1, GuestEntry);
    EmitValue(Function, IR, Rotate->Src2, GuestEntry);
    Function.I64Rotr();
  } else {
    EmitI32Value(Function, IR, Rotate->Src1, GuestEntry);
    if (TryGetIntegerConstant(IR, Rotate->Src2, ConstRot)) {
      Function.I32Const(static_cast<int32_t>(ConstRot & 31));
    } else {
      EmitValue(Function, IR, Rotate->Src2, GuestEntry);
      Function.I32WrapI64();
    }
    Function.I32Rotr();
    Function.I64ExtendI32U();
  }
  Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
  return;
}

void LoweringContext::Op_InsertBits(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const uint32_t BitWidth = RequireIntegerBitWidth(IROp->Size);
  IR::OrderedNodeWrapper Dest;
  IR::OrderedNodeWrapper Src;
  uint8_t Width;
  uint8_t LSB;
  if (IROp->Op == IR::IROps::OP_BFI) {
    const auto* Bfi = IR.GetOp<IR::IROp_Bfi>(CodeNode);
    Dest = Bfi->Dest;
    Src = Bfi->Src;
    Width = Bfi->Width;
    LSB = Bfi->lsb;
  } else {
    Require(IROp->Op == IR::IROps::OP_BFXIL, "Wasm64 bitfield insertion received unsupported IR op {}", IR::GetName(IROp->Op));
    const auto* Bfxil = IR.GetOp<IR::IROp_Bfxil>(CodeNode);
    Dest = Bfxil->Dest;
    Src = Bfxil->Src;
    Width = Bfxil->Width;
    LSB = Bfxil->lsb;
  }
  Require(static_cast<uint16_t>(Width) + LSB <= BitWidth, "Wasm64 bitfield insertion is outside the selected bit width");

  // BFXIL extracts from Src at LSB and writes the result at bit zero; BFI
  // reads Src from bit zero and writes at LSB.
  const uint32_t SourceLSB = IROp->Op == IR::IROps::OP_BFXIL ? LSB : 0;
  const uint32_t DestinationLSB = IROp->Op == IR::IROps::OP_BFXIL ? 0 : LSB;
  if (Width == 0) {
    EmitValue(Function, IR, Dest, GuestEntry);
    NormalizeIntegerTop(Function, IROp->Size);
  } else if (Width == BitWidth && LSB == 0) {
    EmitValue(Function, IR, Src, GuestEntry);
    NormalizeIntegerTop(Function, IROp->Size);
  } else {
    const uint64_t WidthMask = LowBitsMask(BitWidth);
    const uint64_t FieldMask = LowBitsMask(Width);
    const uint64_t InsertMask = FieldMask << DestinationLSB;
    const uint64_t KeepMask = (~InsertMask) & WidthMask;
    uint64_t DestConst = 0;
    const bool HasDestConst = TryResolveConstantValue(Dest, DestConst);
    const uint64_t PreservedDest = DestConst & KeepMask;
    const bool NeedDest = !HasDestConst || PreservedDest != 0;
    if (BitWidth == 32) {
      // Z2 W627: Lower 32-bit BFI/BFXIL directly in i32.
      if (HasDestConst) {
        if (PreservedDest != 0) {
          Function.I32Const(std::bit_cast<int32_t>(static_cast<uint32_t>(PreservedDest)));
        }
      } else {
        EmitI32Value(Function, IR, Dest, GuestEntry);
        Function.I32Const(std::bit_cast<int32_t>(static_cast<uint32_t>(KeepMask)));
        Function.I32And();
      }
      uint64_t SrcConst = 0;
      if (TryResolveConstantValue(Src, SrcConst)) {
        const uint32_t ShiftedSrc = static_cast<uint32_t>(((SrcConst >> SourceLSB) & FieldMask) << DestinationLSB);
        Function.I32Const(std::bit_cast<int32_t>(ShiftedSrc));
      } else {
        EmitI32Value(Function, IR, Src, GuestEntry);
        if (SourceLSB != 0) {
          Function.I32Const(static_cast<int32_t>(SourceLSB));
          Function.I32ShrU();
        }
        if (!(SourceLSB != 0 && SourceLSB + Width == 32)) {
          Function.I32Const(std::bit_cast<int32_t>(static_cast<uint32_t>(FieldMask)));
          Function.I32And();
        }
        if (DestinationLSB != 0) {
          Function.I32Const(static_cast<int32_t>(DestinationLSB));
          Function.I32Shl();
        }
      }
      if (NeedDest) {
        Function.I32Or();
      }
      Function.I64ExtendI32U();
      Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
      return;
    }
    if (HasDestConst) {
      if (PreservedDest != 0) {
        Function.I64Const(std::bit_cast<int64_t>(PreservedDest));
      }
    } else {
      EmitValue(Function, IR, Dest, GuestEntry);
      Function.I64Const(std::bit_cast<int64_t>(KeepMask));
      Function.I64And();
    }
    uint64_t SrcConst = 0;
    if (TryResolveConstantValue(Src, SrcConst)) {
      const uint64_t ShiftedSrc = ((SrcConst >> SourceLSB) & FieldMask) << DestinationLSB;
      Function.I64Const(std::bit_cast<int64_t>(ShiftedSrc));
    } else {
      EmitValue(Function, IR, Src, GuestEntry);
      if (SourceLSB != 0) {
        Function.I64Const(SourceLSB);
        Function.I64ShrU();
      }
      // H2-w372: Skip redundant FieldMask AND when SourceLSB + Width == 64 (shift already cleared upper bits).
      if (!(BitWidth == 64 && SourceLSB != 0 && SourceLSB + Width == 64)) {
        Function.I64Const(std::bit_cast<int64_t>(FieldMask));
        Function.I64And();
      }
      if (DestinationLSB != 0) {
        Function.I64Const(DestinationLSB);
        Function.I64Shl();
      }
    }
    if (NeedDest) {
      Function.I64Or();
    }
    // H2-w372: KeepMask already zero-extends BitWidth == 32 (and 64 is full width), so NormalizeIntegerTop is redundant.
    if (BitWidth != 32 && BitWidth != 64) {
      NormalizeIntegerTop(Function, IROp->Size);
    }
  }
  Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
  return;
}

void LoweringContext::Op_ExtractBits(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const uint32_t BitWidth = RequireIntegerBitWidth(IROp->Size);
  uint8_t Width;
  uint8_t LSB;
  IR::OrderedNodeWrapper Src;
  if (IROp->Op == IR::IROps::OP_BFE) {
    const auto* Bfe = IR.GetOp<IR::IROp_Bfe>(CodeNode);
    Width = Bfe->Width;
    LSB = Bfe->lsb;
    Src = Bfe->Src;
  } else {
    const auto* Bfe = IR.GetOp<IR::IROp_Sbfe>(CodeNode);
    Width = Bfe->Width;
    LSB = Bfe->lsb;
    Src = Bfe->Src;
  }
  Require(static_cast<uint16_t>(Width) + LSB <= BitWidth, "Wasm64 bitfield extraction is outside the selected bit width");

  if (Width == 0) {
    Function.I64Const(0);
    Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
    return;
  }
  if (Width == BitWidth && LSB == 0) {
    EmitValue(Function, IR, Src, GuestEntry);
    NormalizeIntegerTop(Function, IROp->Size);
    Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
    return;
  }
  if (static_cast<uint32_t>(Width) + LSB == BitWidth && LSB != 0) {
    if (BitWidth == 64) {
      EmitValue(Function, IR, Src, GuestEntry);
      Function.I64Const(LSB);
      if (IROp->Op == IR::IROps::OP_SBFE) {
        Function.I64ShrS();
      } else {
        Function.I64ShrU();
      }
      Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
      return;
    }
    if (BitWidth == 32) {
      EmitI32Value(Function, IR, Src, GuestEntry);
      Function.I32Const(LSB);
      if (IROp->Op == IR::IROps::OP_SBFE) {
        Function.I32ShrS();
      } else {
        Function.I32ShrU();
      }
      Function.I64ExtendI32U();
      Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
      return;
    }
  }

  if (IROp->Op == IR::IROps::OP_SBFE && Width == 1 && LSB == 0 && Width != BitWidth) {
    if (IROp->Size == IR::OpSize::i32Bit) {
      EmitI32Value(Function, IR, Src, GuestEntry);
      Function.I32Const(31);
      Function.I32Shl();
      Function.I32Const(31);
      Function.I32ShrS();
      Function.I64ExtendI32U();
    } else {
      Function.I64Const(-1);
      Function.I64Const(0);
      EmitI32Value(Function, IR, Src, GuestEntry);
      Function.I32Const(1);
      Function.I32And();
      Function.Select();
    }
    Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
    return;
  }

  if (BitWidth == 32 && Width != BitWidth) {
    // Z2 W627: Lower 32-bit BFE/SBFE directly in i32 (combines shift + sign-extend
    // for SBFE and eliminates i64 mask/shift/NormalizeIntegerTop round-trips).
    EmitI32Value(Function, IR, Src, GuestEntry);
    if (IROp->Op == IR::IROps::OP_SBFE) {
      const uint32_t LeftShift = 32u - Width - LSB;
      if (LeftShift != 0) {
        Function.I32Const(static_cast<int32_t>(LeftShift));
        Function.I32Shl();
      }
      Function.I32Const(static_cast<int32_t>(32u - Width));
      Function.I32ShrS();
    } else {
      if (LSB != 0) {
        Function.I32Const(static_cast<int32_t>(LSB));
        Function.I32ShrU();
      }
      if (!(LSB != 0 && LSB + Width == 32)) {
        Function.I32Const(std::bit_cast<int32_t>(static_cast<uint32_t>(LowBitsMask(Width))));
        Function.I32And();
      }
    }
    Function.I64ExtendI32U();
    Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
    return;
  }

  EmitValue(Function, IR, Src, GuestEntry);
  if (LSB != 0) {
    Function.I64Const(LSB);
    Function.I64ShrU();
  }
  if (IROp->Op == IR::IROps::OP_SBFE && Width != BitWidth) {
    if (Width == 32 && BitWidth == 64) {
      Function.I32WrapI64();
      Function.I64ExtendI32S();
    } else {
      // Values live in i64 locals even for i32 IR. Move the extracted sign
      // bit to bit 63 before the arithmetic shift, then normalize the result.
      const uint32_t Shift = 64 - Width;
      Function.I64Const(Shift);
      Function.I64Shl();
      Function.I64Const(Shift);
      Function.I64ShrS();
      NormalizeIntegerTop(Function, IROp->Size);
    }
  } else if (Width != BitWidth) {
    // H2-w371: For 64-bit unsigned OP_BFE with LSB in [1, 63] and LSB + Width >= 64,
    // the preceding I64ShrU(LSB) already cleared all bits above Width - 1.
    if (BitWidth == 64 && LSB != 0 && LSB < 64 && LSB + Width >= 64) {
      // Exact no-op: keep the shift result directly (and preserve ZExt32 tracking).
    } else if (Width == 32 && BitWidth == 64) {
      Function.I32WrapI64();
      Function.I64ExtendI32U();
    } else {
      Function.I64Const(std::bit_cast<int64_t>(LowBitsMask(Width)));
      Function.I64And();
    }
  } else {
    NormalizeIntegerTop(Function, IROp->Size);
  }
  Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
  return;
}

void LoweringContext::Op_Parity(IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp->Size == IR::OpSize::i32Bit, "Wasm64 Parity must produce an i32 value");
  const auto* Parity = IR.GetOp<IR::IROp_Parity>(CodeNode);
  if (Parity->Mask) {
    // Low-byte parity bit matches (popcnt(raw & 0xff) ^ Invert) & 1 without scratch locals.
    EmitI32Value(Function, IR, Parity->Raw, GuestEntry);
    Function.I32Const(0xFF);
    Function.I32And();
    Function.I32Popcnt();
    if (Parity->Invert) {
      Function.I32Const(1);
      Function.I32Xor();
    }
    Function.I32Const(1);
    Function.I32And();
    Function.I64ExtendI32U();
    Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
    return;
  }
  // Z2 W627: Lower unmasked 32-bit parity xor-fold directly in i32 (smaller
  // Invert constant -1 vs 0xffffffff, drops two NormalizeIntegerTop pairs).
  uint32_t TempSlot = UINT32_MAX;
  const uint32_t TempI32 = Function.AllocI32Scratch(TempSlot);
  EmitI32Value(Function, IR, Parity->Raw, GuestEntry);
  Function.LocalSet(TempI32);

  for (const uint32_t Shift : {4u, 2u}) {
    Function.LocalGet(TempI32);
    Function.LocalGet(TempI32);
    Function.I32Const(static_cast<int32_t>(Shift));
    Function.I32ShrU();
    Function.I32Xor();
    Function.LocalSet(TempI32);
  }
  Function.LocalGet(TempI32);
  Function.LocalGet(TempI32);
  Function.I32Const(1);
  Function.I32ShrU();
  Function.I32Xor();
  if (Parity->Invert) {
    Function.I32Const(-1);
    Function.I32Xor();
  }
  Function.I64ExtendI32U();
  Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
  return;
}

} // namespace FEXCore::CPU::Wasm64
