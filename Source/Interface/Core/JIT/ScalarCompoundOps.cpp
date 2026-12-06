// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

namespace FEXCore::CPU::Wasm64 {
namespace {

void EmitScalarSource(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Source,
                      IR::OpSize Size, uint64_t GuestEntry) {
  EmitValue(Function, IR, Source, GuestEntry);
  NormalizeIntegerTop(Function, Size);
}

void EmitShiftedScalarSource(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Source,
                             IR::OpSize Size, IR::ShiftType Shift, uint8_t ShiftAmount, uint64_t GuestEntry) {
  const uint32_t Width = RequireIntegerBitWidth(Size);
  Require(ShiftAmount < Width, "Wasm64 shifted arithmetic requires shift amount < {}", Width);
  Require(Shift == IR::ShiftType::LSL || Shift == IR::ShiftType::LSR || Shift == IR::ShiftType::ASR,
          "Wasm64 shifted arithmetic does not support shift type {}", static_cast<uint32_t>(Shift));

  EmitScalarSource(Function, IR, Source, Size, GuestEntry);
  if (ShiftAmount == 0) {
    return;
  }
  if (Width < 64 && Shift == IR::ShiftType::ASR) {
    // Sub-64 IR values are zero-extended in the Wasm i64 local. Sign extend
    // from bit (Width - 1) before arithmetic right shift so it controls the fill bits.
    const uint32_t SignExtendShift = 64 - Width;
    Function.I64Const(SignExtendShift);
    Function.I64Shl();
    Function.I64Const(SignExtendShift);
    Function.I64ShrS();
  }

  Function.I64Const(ShiftAmount);
  switch (Shift) {
  case IR::ShiftType::LSL: Function.I64Shl(); break;
  case IR::ShiftType::LSR: Function.I64ShrU(); break;
  case IR::ShiftType::ASR: Function.I64ShrS(); break;
  case IR::ShiftType::ROR: Require(false, "Wasm64 shifted arithmetic does not support ROR"); break;
  }
}

} // namespace

void EmitScalarCompound(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  (void)RequireIntegerBitWidth(IROp->Size);

  switch (IROp->Op) {
  case IR::IROps::OP_ANDN: {
    const auto* Op = Context.IR.GetOp<IR::IROp_Andn>(CodeNode);
    // IR Andn is Src1 & ~Src2 (the x86 ANDN frontend swaps its operands).
    EmitScalarSource(Context.Function, Context.IR, Op->Src1, IROp->Size, Context.GuestEntry);
    EmitScalarSource(Context.Function, Context.IR, Op->Src2, IROp->Size, Context.GuestEntry);
    Context.Function.I64Const(-1);
    Context.Function.I64Xor();
    Context.Function.I64And();
    break;
  }
  case IR::IROps::OP_ADDSHIFT: {
    const auto* Op = Context.IR.GetOp<IR::IROp_AddShift>(CodeNode);
    EmitScalarSource(Context.Function, Context.IR, Op->Src1, IROp->Size, Context.GuestEntry);
    EmitShiftedScalarSource(Context.Function, Context.IR, Op->Src2, IROp->Size, Op->Shift, Op->ShiftAmount, Context.GuestEntry);
    Context.Function.I64Add();
    break;
  }
  case IR::IROps::OP_SUBSHIFT: {
    const auto* Op = Context.IR.GetOp<IR::IROp_SubShift>(CodeNode);
    EmitScalarSource(Context.Function, Context.IR, Op->Src1, IROp->Size, Context.GuestEntry);
    EmitShiftedScalarSource(Context.Function, Context.IR, Op->Src2, IROp->Size, Op->Shift, Op->ShiftAmount, Context.GuestEntry);
    Context.Function.I64Sub();
    break;
  }
  default:
    Require(false, "Wasm64 scalar compound lowering received unsupported IR opcode {}", IR::GetName(IROp->Op));
    return;
  }

  NormalizeIntegerTop(Context.Function, IROp->Size);
  Context.Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
}

} // namespace FEXCore::CPU::Wasm64
