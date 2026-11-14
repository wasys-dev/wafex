// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <array>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr std::array<uint8_t, 16> Low64Mask {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};

  uint32_t VectorWidthBytes(IR::OpSize Size, const char* Operation) {
    switch (Size) {
    case IR::OpSize::i64Bit: return 8;
    case IR::OpSize::i128Bit: return 16;
    default: Require(false, "Wasm64 {} supports only 64/128-bit vectors", Operation); return 0;
    }
  }

  uint32_t VectorAverageDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed, "Wasm64 vector average "
                                                                                                                 "result must use an "
                                                                                                                 "allocated or fixed FPR "
                                                                                                                 "local");
    return LocalForRegister(Destination);
  }

  template<typename OpType>
  void EmitVectorAverage(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
    constexpr const char* Operation = "VURAvg";
    const uint32_t VectorWidth = VectorWidthBytes(IROp->Size, Operation);
    const auto* Op = Context.IR.GetOp<OpType>(CodeNode);

    auto EmitOperand = [&](IR::OrderedNodeWrapper Value) {
      Require(!Value.IsInvalid(), "Wasm64 {} received an invalid vector SSA operand", Operation);
      if (!Value.IsImmediate()) {
        const auto SourceSize = Context.IR.GetOp<IR::IROp_Header>(Value)->Size;
        Require(SourceSize == IR::OpSize::i64Bit || SourceSize == IR::OpSize::i128Bit,
                "Wasm64 {} supports 64/128-bit vector sources (got {})", Operation, static_cast<uint8_t>(SourceSize));
        const uint32_t SourceBytes = SourceSize == IR::OpSize::i64Bit ? 8 : 16;
        Require(SourceBytes >= VectorWidth, "Wasm64 {} vector source is narrower than its {}-byte consumer", Operation, VectorWidth);
      }

      if (VectorWidth == 16) {
        EmitVectorValue(Context.Function, Context.IR, Value, Context.GuestEntry);
      } else {
        // MMX values occupy the low qword of a v128 FPR local. Mask the input
        // so undefined high bits cannot participate in the 128-bit Wasm op.
        EmitFPRValue(Context.Function, Context.IR, Value);
        Context.Function.V128Const(Low64Mask);
        Context.Function.V128And();
      }
    };

    // Read both inputs before writing the destination so either source may
    // share the destination's physical FPR local.
    EmitOperand(Op->Vector1);
    EmitOperand(Op->Vector2);

    switch (IROp->ElementSize) {
    case IR::OpSize::i8Bit: Context.Function.I8x16AvgrU(); break;
    case IR::OpSize::i16Bit: Context.Function.I16x8AvgrU(); break;
    default: Require(false, "Wasm64 VURAvg supports only unsigned 8/16-bit lanes (got {} bits)", IR::OpSizeAsBits(IROp->ElementSize));
    }

    if (VectorWidth == 8) {
      // VURAvg itself operates on v128; an MMX result defines only its low
      // qword, so make the upper qword explicitly zero.
      Context.Function.V128Const(Low64Mask);
      Context.Function.V128And();
    }

    Context.Function.LocalSet(VectorAverageDestinationLocal(CodeNode));
  }
} // namespace

void EmitVectorAverage(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VURAVG: EmitVectorAverage<IR::IROp_VURAvg>(Context, CodeNode, IROp); return;
  default: EmitUnsupported(IROp); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
