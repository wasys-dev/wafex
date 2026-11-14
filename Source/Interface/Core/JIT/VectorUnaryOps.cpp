// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <array>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr uint32_t VectorBytes = 16;
  constexpr std::array<uint8_t, VectorBytes> ZeroVector {};
  constexpr std::array<uint8_t, VectorBytes> Low64Mask {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};

  enum class VectorUnaryKind {
    Negate,
    Absolute,
  };

  void RequireSupportedVectorWidth(IR::OpSize Size, const char* Operation) {
    Require(Size == IR::OpSize::i64Bit || Size == IR::OpSize::i128Bit, "Wasm64 {} supports only 64/128-bit vectors", Operation);
  }

  void EmitVectorOperand(LoweringContext& Context, IR::OrderedNodeWrapper Value, IR::OpSize ConsumerSize, const char* Operation) {
    if (ConsumerSize == IR::OpSize::i128Bit) {
      EmitVectorValue(Context.Function, Context.IR, Value, Context.GuestEntry);
      return;
    }

    Require(!Value.IsInvalid(), "Wasm64 {} received an invalid vector SSA operand", Operation);
    if (!Value.IsImmediate()) {
      const auto SourceSize = Context.IR.GetOp<IR::IROp_Header>(Value)->Size;
      Require(SourceSize == IR::OpSize::i64Bit || SourceSize == IR::OpSize::i128Bit,
              "Wasm64 {} 64-bit vector source must be 64/128 bits (got {})", Operation, static_cast<uint8_t>(SourceSize));
    }

    // FPR locals use v128 storage even for MMX values; only the low qword is defined.
    EmitFPRValue(Context.Function, Context.IR, Value);
    Context.Function.V128Const(Low64Mask);
    Context.Function.V128And();
  }

  void EmitClearVectorUpper64(CodeEmitter::FunctionEmitter& Function, IR::OpSize Size) {
    if (Size == IR::OpSize::i64Bit) {
      Function.V128Const(Low64Mask);
      Function.V128And();
    }
  }

  uint32_t VectorIntegerElementBytes(IR::OpSize ElementSize, const char* Operation) {
    const uint32_t Bytes = static_cast<uint8_t>(ElementSize);
    Require(Bytes == 1 || Bytes == 2 || Bytes == 4 || Bytes == 8, "Wasm64 {} supports only 8/16/32/64-bit integer lanes (got {} bytes)",
            Operation, Bytes);
    return Bytes;
  }

  uint32_t VectorDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination(CodeNode);
    if (Destination.AsRegClass() == IR::RegClass::FPR) {
      Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 allocated vector unary result {} is out of range", Destination.Reg);
    } else if (Destination.AsRegClass() == IR::RegClass::FPRFixed) {
      Require(Destination.Reg < Wasm64FixedFPRCount, "Wasm64 fixed vector unary result {} is out of range", Destination.Reg);
    } else {
      Require(false, "Wasm64 vector unary result must use an allocated or fixed FPR local");
    }
    return LocalForRegister(Destination);
  }

  void EmitLaneSubtract(CodeEmitter::FunctionEmitter& Function, uint32_t LaneBytes, const char* Operation) {
    switch (LaneBytes) {
    case 1: Function.I8x16Sub(); return;
    case 2: Function.I16x8Sub(); return;
    case 4: Function.I32x4Sub(); return;
    case 8: Function.I64x2Sub(); return;
    default: Require(false, "Wasm64 {} has unsupported lane size {}", Operation, LaneBytes); return;
    }
  }

  template<typename OpType>
  void EmitSignedVectorUnary(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, VectorUnaryKind Kind, const char* Operation) {
    RequireSupportedVectorWidth(IROp->Size, Operation);
    const uint32_t LaneBytes = VectorIntegerElementBytes(IROp->ElementSize, Operation);
    const auto* Op = Context.IR.GetOp<OpType>(CodeNode);
    auto& Function = Context.Function;

    if (Kind == VectorUnaryKind::Negate) {
      Function.V128Const(ZeroVector);
      EmitVectorOperand(Context, Op->Vector, IROp->Size, Operation);
      EmitLaneSubtract(Function, LaneBytes, Operation);
    } else {
      // For each signed lane, mask is all ones when the lane is negative and
      // zero otherwise. This two's-complement identity computes abs(x) while
      // naturally wrapping INT_MIN back to itself:
      //   (x XOR mask) - mask
      EmitVectorOperand(Context, Op->Vector, IROp->Size, Operation);
      Function.V128Const(ZeroVector);
      EmitVectorOperand(Context, Op->Vector, IROp->Size, Operation);
      switch (LaneBytes) {
      case 1: Function.I8x16GtS(); break;
      case 2: Function.I16x8GtS(); break;
      case 4: Function.I32x4GtS(); break;
      case 8: Function.I64x2GtS(); break;
      default: Require(false, "Wasm64 {} has unsupported lane size {}", Operation, LaneBytes); return;
      }
      Function.V128Xor();

      Function.V128Const(ZeroVector);
      EmitVectorOperand(Context, Op->Vector, IROp->Size, Operation);
      switch (LaneBytes) {
      case 1: Function.I8x16GtS(); break;
      case 2: Function.I16x8GtS(); break;
      case 4: Function.I32x4GtS(); break;
      case 8: Function.I64x2GtS(); break;
      default: Require(false, "Wasm64 {} has unsupported lane size {}", Operation, LaneBytes); return;
      }
      EmitLaneSubtract(Function, LaneBytes, Operation);
    }

    EmitClearVectorUpper64(Function, IROp->Size);

    // Write only after the entire source has been consumed, allowing the
    // destination to alias the input vector.
    Function.LocalSet(VectorDestinationLocal(CodeNode));
  }
} // namespace

void EmitVectorUnary(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VNEG:
    EmitSignedVectorUnary<IR::IROp_VNeg>(Context, CodeNode, IROp, VectorUnaryKind::Negate, "VNeg");
    return;
  case IR::IROps::OP_VABS:
    EmitSignedVectorUnary<IR::IROp_VAbs>(Context, CodeNode, IROp, VectorUnaryKind::Absolute, "VAbs");
    return;
  default: EmitUnsupported(IROp); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
