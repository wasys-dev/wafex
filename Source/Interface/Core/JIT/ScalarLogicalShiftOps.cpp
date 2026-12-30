// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

namespace FEXCore::CPU::Wasm64 {
namespace {
  enum class LogicalShiftOperation {
    And,
    Xor,
    XorNot,
  };

  uint32_t LogicalShiftDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination(CodeNode);
    Require(Destination.AsRegClass() == IR::RegClass::GPR || Destination.AsRegClass() == IR::RegClass::GPRFixed, "Wasm64 shifted logical "
                                                                                                                 "result must use an "
                                                                                                                 "allocated or fixed GPR "
                                                                                                                 "local");
    return LocalForRegister(Destination);
  }

  void EmitShiftedOperand(CodeEmitter::FunctionEmitter& Function, IR::OpSize Size, IR::ShiftType Shift, uint8_t ShiftAmount, uint32_t Width) {
    Require(Shift == IR::ShiftType::LSL || Shift == IR::ShiftType::LSR || Shift == IR::ShiftType::ASR || Shift == IR::ShiftType::ROR,
            "Wasm64 shifted logical operation has unsupported shift type {}", static_cast<uint32_t>(Shift));
    if (ShiftAmount == 0) {
      return;
    }

    switch (Shift) {
    case IR::ShiftType::LSL:
      Function.I64Const(ShiftAmount);
      Function.I64Shl();
      return;
    case IR::ShiftType::LSR:
      Function.I64Const(ShiftAmount);
      Function.I64ShrU();
      return;
    case IR::ShiftType::ASR:
      if (Size == IR::OpSize::i32Bit) {
        // The value lives in an i64 local, so extend its sign from bit 31
        // before the arithmetic shift.
        Function.I32WrapI64();
        Function.I64ExtendI32S();
      }
      Function.I64Const(ShiftAmount);
      Function.I64ShrS();
      return;
    case IR::ShiftType::ROR:
      if (Size == IR::OpSize::i64Bit) {
        Function.I64Const(ShiftAmount);
        Function.I64Rotr();
        return;
      }
      // Explicitly implement rotate at narrow IR widths; i64 shifts mask their
      // count modulo 64, which would be wrong below 64 bits.
      Function.I64Const(ShiftAmount);
      Function.I64ShrU();
      Function.LocalGet(WasmScratchLocal1);
      Function.I64Const(Width - ShiftAmount);
      Function.I64Shl();
      Function.I64Or();
      return;
    }

    Require(false, "Wasm64 shifted logical operation has unsupported shift type {}", static_cast<uint32_t>(Shift));
  }

  template<typename OpType>
  void EmitShiftedLogicalOperation(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, LogicalShiftOperation Operation) {
    const uint32_t Width = RequireIntegerBitWidth(IROp->Size);
    const auto* Op = Context.IR.GetOp<OpType>(CodeNode);
    Require(Op->ShiftAmount < Width, "Wasm64 shifted logical operation shift amount {} must be below width {}", Op->ShiftAmount, Width);

    const uint32_t DestinationLocal = LogicalShiftDestinationLocal(CodeNode);
    auto& Function = Context.Function;

    if (Op->ShiftAmount == 0 && IsSameOperand(Op->Src1, Op->Src2)) {
      if (Operation == LogicalShiftOperation::And) {
        EmitValue(Function, Context.IR, Op->Src1, Context.GuestEntry);
        NormalizeIntegerTop(Function, IROp->Size);
      } else {
        const int64_t Constant = Operation == LogicalShiftOperation::Xor ? 0 : (IROp->Size == IR::OpSize::i32Bit ? 0xFFFF'FFFFLL : -1LL);
        Function.I64Const(Constant);
      }
      Function.LocalSet(DestinationLocal);
      return;
    }

    if (IROp->Size == IR::OpSize::i32Bit) {
      Require(Op->Shift == IR::ShiftType::LSL || Op->Shift == IR::ShiftType::LSR || Op->Shift == IR::ShiftType::ASR ||
                Op->Shift == IR::ShiftType::ROR,
              "Wasm64 shifted logical operation has unsupported shift type {}", static_cast<uint32_t>(Op->Shift));
      EmitI32Value(Function, Context.IR, Op->Src1, Context.GuestEntry);
      EmitI32Value(Function, Context.IR, Op->Src2, Context.GuestEntry);
      if (Op->ShiftAmount != 0) {
        Function.I32Const(Op->ShiftAmount);
        switch (Op->Shift) {
        case IR::ShiftType::LSL: Function.I32Shl(); break;
        case IR::ShiftType::LSR: Function.I32ShrU(); break;
        case IR::ShiftType::ASR: Function.I32ShrS(); break;
        case IR::ShiftType::ROR: Function.I32Rotr(); break;
        }
      }
      if (Operation == LogicalShiftOperation::XorNot) {
        Function.I32Const(-1);
        Function.I32Xor();
      }
      switch (Operation) {
      case LogicalShiftOperation::And: Function.I32And(); break;
      case LogicalShiftOperation::Xor:
      case LogicalShiftOperation::XorNot: Function.I32Xor(); break;
      }
      Function.I64ExtendI32U();
      Function.LocalSet(DestinationLocal);
      return;
    }

    // When no ROR scratch is needed (including 64-bit native i64.rotr), keep Src1
    // on the Wasm operand stack to avoid an extra WasmScratchLocal0 set/get round-trip.
    if (Op->Shift != IR::ShiftType::ROR || Op->ShiftAmount == 0 || IROp->Size == IR::OpSize::i64Bit) {
      EmitValue(Function, Context.IR, Op->Src1, Context.GuestEntry);
      NormalizeIntegerTop(Function, IROp->Size);
      EmitValue(Function, Context.IR, Op->Src2, Context.GuestEntry);
      if (Op->ShiftAmount == 0 || Op->Shift == IR::ShiftType::LSR) {
        NormalizeIntegerTop(Function, IROp->Size);
      }
      EmitShiftedOperand(Function, IROp->Size, Op->Shift, Op->ShiftAmount, Width);
      if (Operation == LogicalShiftOperation::XorNot) {
        Function.I64Const(-1);
        Function.I64Xor();
      }
      switch (Operation) {
      case LogicalShiftOperation::And: Function.I64And(); break;
      case LogicalShiftOperation::Xor:
      case LogicalShiftOperation::XorNot: Function.I64Xor(); break;
      }
      NormalizeIntegerTop(Function, IROp->Size);
      Function.LocalSet(DestinationLocal);
      return;
    }

    // Save Src1 before writing the destination because allocation can
    // alias the result with either input.
    EmitValue(Function, Context.IR, Op->Src1, Context.GuestEntry);
    NormalizeIntegerTop(Function, IROp->Size);
    Function.LocalSet(WasmScratchLocal0);

    if (IsSameOperand(Op->Src1, Op->Src2)) {
      Function.LocalGet(WasmScratchLocal0);
    } else {
      EmitValue(Function, Context.IR, Op->Src2, Context.GuestEntry);
      if (Op->ShiftAmount == 0 || Op->Shift == IR::ShiftType::LSR || Op->Shift == IR::ShiftType::ROR) {
        NormalizeIntegerTop(Function, IROp->Size);
      }
    }
    if (Op->Shift == IR::ShiftType::ROR && Op->ShiftAmount != 0) {
      Function.LocalTee(WasmScratchLocal1);
    }
    EmitShiftedOperand(Function, IROp->Size, Op->Shift, Op->ShiftAmount, Width);

    if (Operation == LogicalShiftOperation::XorNot) {
      Function.I64Const(-1);
      Function.I64Xor();
    }

    Function.LocalGet(WasmScratchLocal0);
    switch (Operation) {
    case LogicalShiftOperation::And: Function.I64And(); break;
    case LogicalShiftOperation::Xor:
    case LogicalShiftOperation::XorNot: Function.I64Xor(); break;
    }
    NormalizeIntegerTop(Function, IROp->Size);
    Function.LocalSet(DestinationLocal);
  }
} // namespace

void EmitScalarLogicalShift(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_ANDSHIFT: EmitShiftedLogicalOperation<IR::IROp_AndShift>(Context, CodeNode, IROp, LogicalShiftOperation::And); return;
  case IR::IROps::OP_XORSHIFT: EmitShiftedLogicalOperation<IR::IROp_XorShift>(Context, CodeNode, IROp, LogicalShiftOperation::Xor); return;
  case IR::IROps::OP_XORNSHIFT:
    EmitShiftedLogicalOperation<IR::IROp_XornShift>(Context, CodeNode, IROp, LogicalShiftOperation::XorNot);
    return;
  default: EmitUnsupported(IROp); return;
  }
}

} // namespace FEXCore::CPU::Wasm64
