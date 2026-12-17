// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <array>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr std::array<uint8_t, 16> ZeroVector {};

  uint32_t DestinationLocal(IR::Ref CodeNode, const char* Operation) {
    const IR::PhysicalRegister Destination {CodeNode};
    if (Destination.AsRegClass() == IR::RegClass::FPR) {
      Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 {} result FPR {} is out of range", Operation, Destination.Reg);
    } else if (Destination.AsRegClass() == IR::RegClass::FPRFixed) {
      Require(Destination.Reg < Wasm64FixedFPRCount, "Wasm64 {} fixed result FPR {} is out of range", Operation, Destination.Reg);
    } else {
      Require(false, "Wasm64 {} result must use an allocated or fixed FPR local", Operation);
    }
    return LocalForRegister(Destination);
  }

  void Validate128BitOperand(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, const char* Operation, const char* Operand) {
    Require(!Value.IsInvalid(), "Wasm64 {} received an invalid {} operand", Operation, Operand);
    if (Value.IsImmediate()) {
      return;
    }

    const auto OperandSize = IR.GetOp<IR::IROp_Header>(Value)->Size;
    Require(OperandSize == IR::OpSize::i128Bit, "Wasm64 {} {} operand must be 128 bits (got {} bits)", Operation, Operand,
            IR::OpSizeAsBits(OperandSize));
  }

  void EmitI8LaneAsI64(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Vector, uint8_t Lane,
                       bool Signed, const char* Operation, const char* Operand) {
    EmitFPRValue(Function, IR, Vector);
    Require(Function.I8x16ExtractLaneU(Lane), "Wasm64 {} could not extract {} byte lane {}", Operation, Operand, Lane);

    if (Signed) {
      // The Wasm lane extract is zero-extended i32. Restore the signed i8 value
      // before widening it for exact scalar multiplication.
      Function.I32Const(24);
      Function.I32Shl();
      Function.I32Const(24);
      Function.I32ShrS();
      Function.I64ExtendI32S();
    } else {
      Function.I64ExtendI32U();
    }
  }

  void EmitAccumulatorLane(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Acc, uint8_t Lane,
                           const char* Operation) {
    EmitFPRValue(Function, IR, Acc);
    Require(Function.I32x4ExtractLane(Lane), "Wasm64 {} could not extract accumulator dword lane {}", Operation, Lane);
    // Preserve the raw 32-bit accumulator modulo value. The final i32.wrap
    // supplies the operation's required 32-bit wrapping addition.
    Function.I64ExtendI32U();
  }

  template<typename OpType>
  void EmitVectorDot(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, bool UnsignedVector1, const char* Operation) {
    Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 {} supports only the 128-bit form; AVX split forms use paired 128-bit IR", Operation);
    Require(IROp->ElementSize == IR::OpSize::i32Bit, "Wasm64 {} requires 32-bit accumulation lanes", Operation);

    const auto* Op = Context.IR.GetOp<OpType>(CodeNode);
    Validate128BitOperand(Context.IR, Op->Acc, Operation, "accumulator");
    Validate128BitOperand(Context.IR, Op->Vector1, Operation, "Vector1");
    Validate128BitOperand(Context.IR, Op->Vector2, Operation, "Vector2");

    auto& Function = Context.Function;
    const uint32_t DestLocal = DestinationLocal(CodeNode, Operation);
    Function.V128Const(ZeroVector);

    // ARM USDOT/SDOT group each consecutive four-byte set into one i32 lane.
    // Products and sums fit i64; i32.wrap at the end implements exactly the
    // architectural modulo-2^32 accumulation without host signed overflow.
    for (uint8_t ResultLane = 0; ResultLane < 4; ++ResultLane) {
      EmitAccumulatorLane(Function, Context.IR, Op->Acc, ResultLane, Operation);
      for (uint8_t Byte = 0; Byte < 4; ++Byte) {
        const uint8_t InputLane = static_cast<uint8_t>(ResultLane * 4 + Byte);
        EmitI8LaneAsI64(Function, Context.IR, Op->Vector1, InputLane, !UnsignedVector1, Operation, "Vector1");
        EmitI8LaneAsI64(Function, Context.IR, Op->Vector2, InputLane, true, Operation, "Vector2");
        Function.I64Mul();
        Function.I64Add();
      }
      Function.I32WrapI64();
      Require(Function.I32x4ReplaceLane(ResultLane), "Wasm64 {} could not replace accumulator dword lane {}", Operation, ResultLane);
    }

    Function.LocalSet(DestLocal);
  }
} // namespace

void EmitVectorDot(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VUSDOT4: EmitVectorDot<IR::IROp_VUSDot4>(Context, CodeNode, IROp, true, "VUSDot4"); return;
  case IR::IROps::OP_VSDOT4: EmitVectorDot<IR::IROp_VSDot4>(Context, CodeNode, IROp, false, "VSDot4"); return;
  default: EmitUnsupported(IROp); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
