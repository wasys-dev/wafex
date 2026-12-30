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
  const uint32_t Width = RequireIntegerBitWidth(IROp->Size);

  // Z2 W628: Lower 8/16/32-bit scalar compound ops directly in i32 (drops double
  // NormalizeIntegerTop and 64-bit sign-extend shifts for narrow widths).
  if (Width <= 32) {
    switch (IROp->Op) {
    case IR::IROps::OP_ANDN: {
      const auto* Op = Context.IR.GetOp<IR::IROp_Andn>(CodeNode);
      EmitI32Value(Context.Function, Context.IR, Op->Src1, Context.GuestEntry);
      EmitI32Value(Context.Function, Context.IR, Op->Src2, Context.GuestEntry);
      Context.Function.I32Const(-1);
      Context.Function.I32Xor();
      Context.Function.I32And();
      break;
    }
    case IR::IROps::OP_ADDSHIFT:
    case IR::IROps::OP_SUBSHIFT: {
      const bool IsAdd = IROp->Op == IR::IROps::OP_ADDSHIFT;
      IR::OrderedNodeWrapper Src1 {};
      IR::OrderedNodeWrapper Src2 {};
      IR::ShiftType Shift {};
      uint8_t ShiftAmount = 0;
      if (IsAdd) {
        const auto* Op = Context.IR.GetOp<IR::IROp_AddShift>(CodeNode);
        Src1 = Op->Src1;
        Src2 = Op->Src2;
        Shift = Op->Shift;
        ShiftAmount = Op->ShiftAmount;
      } else {
        const auto* Op = Context.IR.GetOp<IR::IROp_SubShift>(CodeNode);
        Src1 = Op->Src1;
        Src2 = Op->Src2;
        Shift = Op->Shift;
        ShiftAmount = Op->ShiftAmount;
      }
      Require(ShiftAmount < Width, "Wasm64 shifted arithmetic requires shift amount < {}", Width);
      Require(Shift == IR::ShiftType::LSL || Shift == IR::ShiftType::LSR || Shift == IR::ShiftType::ASR,
              "Wasm64 shifted arithmetic does not support shift type {}", static_cast<uint32_t>(Shift));
      EmitI32Value(Context.Function, Context.IR, Src1, Context.GuestEntry);
      EmitI32Value(Context.Function, Context.IR, Src2, Context.GuestEntry);
      if (ShiftAmount != 0) {
        if (Width < 32 && Shift == IR::ShiftType::LSR) {
          Context.Function.I32Const(static_cast<int32_t>(LowBitsMask(Width)));
          Context.Function.I32And();
        } else if (Width < 32 && Shift == IR::ShiftType::ASR) {
          const int32_t SignExtendShift = static_cast<int32_t>(32 - Width);
          Context.Function.I32Const(SignExtendShift);
          Context.Function.I32Shl();
          Context.Function.I32Const(SignExtendShift);
          Context.Function.I32ShrS();
        }
        Context.Function.I32Const(ShiftAmount);
        switch (Shift) {
        case IR::ShiftType::LSL: Context.Function.I32Shl(); break;
        case IR::ShiftType::LSR: Context.Function.I32ShrU(); break;
        case IR::ShiftType::ASR: Context.Function.I32ShrS(); break;
        case IR::ShiftType::ROR: break;
        }
      }
      if (IsAdd) {
        Context.Function.I32Add();
      } else {
        Context.Function.I32Sub();
      }
      break;
    }
    default:
      Require(false, "Wasm64 scalar compound lowering received unsupported IR opcode {}", IR::GetName(IROp->Op));
      return;
    }
    if (Width < 32) {
      Context.Function.I32Const(static_cast<int32_t>(LowBitsMask(Width)));
      Context.Function.I32And();
    }
    Context.Function.I64ExtendI32U();
    Context.Function.LocalSet(LocalForRegister(IR::PhysicalRegister(CodeNode)));
    return;
  }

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
