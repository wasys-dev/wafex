// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <array>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr uint32_t VectorBytes = 16;

  uint32_t MultiplyHighDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    if (Destination.AsRegClass() == IR::RegClass::FPR) {
      Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 multiply-high result {} is out of range", Destination.Reg);
    } else if (Destination.AsRegClass() == IR::RegClass::FPRFixed) {
      Require(Destination.Reg < Wasm64FixedFPRCount, "Wasm64 fixed multiply-high result {} is out of range", Destination.Reg);
    } else {
      Require(false, "Wasm64 multiply-high result must use an allocated or fixed FPR local");
    }
    return LocalForRegister(Destination);
  }

  uint32_t MultiplyHighLaneBytes(IR::OpSize ElementSize, const char* Operation) {
    const uint32_t Bytes = static_cast<uint8_t>(ElementSize);
    Require(Bytes == 1 || Bytes == 2 || Bytes == 4, "Wasm64 {} supports 8/16/32-bit source lanes (got {} bytes)", Operation, Bytes);
    return Bytes;
  }

  void RequireLow64SourceSize(const IR::IRListView& IR, IR::OrderedNodeWrapper Vector, const char* Operation, const char* Operand) {
    if (!Vector.IsImmediate()) {
      const IR::OpSize SourceSize = IR.GetOp<IR::IROp_Header>(Vector)->Size;
      Require(SourceSize == IR::OpSize::i64Bit || SourceSize == IR::OpSize::i128Bit,
              "Wasm64 {} low-64-bit {} source must be typed i64 or i128", Operation, Operand);
    }
  }

  void EmitSourceLane(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Vector, uint64_t GuestEntry,
                      uint32_t LaneBytes, uint8_t Lane, bool Signed, bool Low64Only) {
    if (Low64Only) {
      // An MMX-sized result consumes only source bits 0..63. The FPR local is
      // still v128, so lane extraction intentionally never observes its high
      // 64 bits, even when the SSA source was widened to i128.
      EmitFPRValue(Function, IR, Vector);
    } else {
      EmitVectorValue(Function, IR, Vector, GuestEntry);
    }
    switch (LaneBytes) {
    case 1: Require(Function.I8x16ExtractLaneU(Lane), "Wasm64 could not extract 8-bit multiply-high lane {}", Lane); break;
    case 2: Require(Function.I16x8ExtractLaneU(Lane), "Wasm64 could not extract 16-bit multiply-high lane {}", Lane); break;
    case 4: Require(Function.I32x4ExtractLane(Lane), "Wasm64 could not extract 32-bit multiply-high lane {}", Lane); break;
    default: Require(false, "Wasm64 multiply-high has unsupported lane width {} bytes", LaneBytes); return;
    }

    // Lane extraction gives the low source bits as an i32. Widen to i64,
    // then sign-extend the source lane when implementing VSMulH.
    Function.I64ExtendI32U();
    if (Signed) {
      const int64_t Shift = static_cast<int64_t>(64 - LaneBytes * 8);
      Function.I64Const(Shift);
      Function.I64Shl();
      Function.I64Const(Shift);
      Function.I64ShrS();
    }
  }

  void EmitMultiplyHighResultLane(CodeEmitter::FunctionEmitter& Function, uint32_t LaneBytes, uint8_t Lane, bool Signed) {
    const int64_t Shift = static_cast<int64_t>(LaneBytes * 8);
    Function.I64Const(Shift);
    if (Signed) {
      Function.I64ShrS();
    } else {
      Function.I64ShrU();
    }

    // i64 multiplication computes the full product for 8/16/32-bit lanes.
    // Wrapping to i32 leaves exactly the high lane bits for replacement.
    Function.I32WrapI64();
    switch (LaneBytes) {
    case 1: Require(Function.I8x16ReplaceLane(Lane), "Wasm64 could not replace 8-bit multiply-high lane {}", Lane); return;
    case 2: Require(Function.I16x8ReplaceLane(Lane), "Wasm64 could not replace 16-bit multiply-high lane {}", Lane); return;
    case 4: Require(Function.I32x4ReplaceLane(Lane), "Wasm64 could not replace 32-bit multiply-high lane {}", Lane); return;
    default: Require(false, "Wasm64 multiply-high has unsupported result lane width {} bytes", LaneBytes); return;
    }
  }

  template<typename OpType>
  void EmitI16MultiplyHigh(LoweringContext& Context, IR::Ref CodeNode, const OpType* Op, bool Signed) {
    // The low and high widening multiplies produce four i32 products each.
    // Their high words occupy bytes 2..3 of each product in little-endian
    // order, so one shuffle directly packs all eight result lanes.
    constexpr std::array<uint8_t, VectorBytes> HighWordBytes {
      2, 3, 6, 7, 10, 11, 14, 15,
      18, 19, 22, 23, 26, 27, 30, 31,
    };

    EmitVectorValue(Context.Function, Context.IR, Op->Vector1, Context.GuestEntry);
    EmitVectorValue(Context.Function, Context.IR, Op->Vector2, Context.GuestEntry);
    if (Signed) {
      Context.Function.I32x4ExtmulLowI16x8S();
    } else {
      Context.Function.I32x4ExtmulLowI16x8U();
    }
    EmitVectorValue(Context.Function, Context.IR, Op->Vector1, Context.GuestEntry);
    EmitVectorValue(Context.Function, Context.IR, Op->Vector2, Context.GuestEntry);
    if (Signed) {
      Context.Function.I32x4ExtmulHighI16x8S();
    } else {
      Context.Function.I32x4ExtmulHighI16x8U();
    }
    Require(Context.Function.I8x16Shuffle(HighWordBytes), "Wasm64 could not select i16 multiply-high result bytes");
    Context.Function.LocalSet(MultiplyHighDestinationLocal(CodeNode));
  }

  template<typename OpType>
  void EmitMultiplyHigh(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, bool Signed, const char* Operation) {
    Require(IROp->Size == IR::OpSize::i64Bit || IROp->Size == IR::OpSize::i128Bit,
            "Wasm64 {} supports only 64-bit MMX or 128-bit vectors", Operation);
    const uint32_t LaneBytes = MultiplyHighLaneBytes(IROp->ElementSize, Operation);
    const auto* Op = Context.IR.GetOp<OpType>(CodeNode);
    // Wasm's AVX split frontend lowers a YMM VPMULH as two i128 operations.
    // Keep this vector path on the actual emitted i128 halves instead of
    // adding an unreachable i256 case.
    if (IROp->Size == IR::OpSize::i128Bit && LaneBytes == 2) {
      EmitI16MultiplyHigh(Context, CodeNode, Op, Signed);
      return;
    }

    const bool Low64Only = IROp->Size == IR::OpSize::i64Bit;
    const uint32_t RegisterBytes = Low64Only ? VectorBytes / 2 : VectorBytes;
    const uint32_t LaneCount = RegisterBytes / LaneBytes;

    if (Low64Only) {
      RequireLow64SourceSize(Context.IR, Op->Vector1, Operation, "first");
      RequireLow64SourceSize(Context.IR, Op->Vector2, Operation, "second");
    }

    // Build a fresh result vector and store it after consuming all inputs, so
    // either source may alias the destination FPR. In the i64 case only the
    // lanes in the low qword are replaced, leaving the high qword zero.
    Context.Function.V128Const(std::array<uint8_t, VectorBytes> {});
    for (uint8_t Lane = 0; Lane < LaneCount; ++Lane) {
      EmitSourceLane(Context.Function, Context.IR, Op->Vector1, Context.GuestEntry, LaneBytes, Lane, Signed, Low64Only);
      EmitSourceLane(Context.Function, Context.IR, Op->Vector2, Context.GuestEntry, LaneBytes, Lane, Signed, Low64Only);
      Context.Function.I64Mul();
      EmitMultiplyHighResultLane(Context.Function, LaneBytes, Lane, Signed);
    }

    Context.Function.LocalSet(MultiplyHighDestinationLocal(CodeNode));
  }
} // namespace

void EmitVectorMultiplyHigh(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VSMULH: EmitMultiplyHigh<IR::IROp_VSMulH>(Context, CodeNode, IROp, true, "VSMulH"); return;
  case IR::IROps::OP_VUMULH: EmitMultiplyHigh<IR::IROp_VUMulH>(Context, CodeNode, IROp, false, "VUMulH"); return;
  default: EmitUnsupported(IROp); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
