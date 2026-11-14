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
        Function.I64Const(32);
        Function.I64Shl();
        Function.I64Const(32);
        Function.I64ShrS();
      }
      Function.I64Const(ShiftAmount);
      Function.I64ShrS();
      return;
    case IR::ShiftType::ROR:
      // Explicitly implement rotate at the IR width; i64 shifts mask their
      // count modulo 64, which would be wrong for a 32-bit operand.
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

    // Save both sources before writing the destination because allocation can
    // alias the result with either input.
    EmitValue(Function, Context.IR, Op->Src1, Context.GuestEntry);
    NormalizeIntegerTop(Function, IROp->Size);
    Function.LocalSet(WasmScratchLocal0);

    EmitValue(Function, Context.IR, Op->Src2, Context.GuestEntry);
    NormalizeIntegerTop(Function, IROp->Size);
    Function.LocalSet(WasmScratchLocal1);

    Function.LocalGet(WasmScratchLocal1);
    EmitShiftedOperand(Function, IROp->Size, Op->Shift, Op->ShiftAmount, Width);
    NormalizeIntegerTop(Function, IROp->Size);
    Function.LocalSet(WasmScratchLocal1);

    if (Operation == LogicalShiftOperation::XorNot) {
      Function.LocalGet(WasmScratchLocal1);
      Function.I64Const(-1);
      Function.I64Xor();
      NormalizeIntegerTop(Function, IROp->Size);
      Function.LocalSet(WasmScratchLocal1);
    }

    Function.LocalGet(WasmScratchLocal0);
    Function.LocalGet(WasmScratchLocal1);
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
