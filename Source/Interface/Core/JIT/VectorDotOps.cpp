// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <array>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr std::array<uint8_t, 16> FirstProductsInGroup {
    0, 1, 2, 3, 8, 9, 10, 11,
    16, 17, 18, 19, 24, 25, 26, 27,
  };
  constexpr std::array<uint8_t, 16> SecondProductsInGroup {
    4, 5, 6, 7, 12, 13, 14, 15,
    20, 21, 22, 23, 28, 29, 30, 31,
  };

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

  void EmitExtendedBytes(LoweringContext& Context, IR::OrderedNodeWrapper Vector, bool HighHalf, bool Signed) {
    EmitVectorValue(Context.Function, Context.IR, Vector, Context.GuestEntry);
    if (HighHalf) {
      if (Signed) {
        Context.Function.I16x8ExtendHighI8x16S();
      } else {
        Context.Function.I16x8ExtendHighI8x16U();
      }
    } else if (Signed) {
      Context.Function.I16x8ExtendLowI8x16S();
    } else {
      Context.Function.I16x8ExtendLowI8x16U();
    }
  }

  void EmitPairwiseDot(LoweringContext& Context, IR::OrderedNodeWrapper Vector1, IR::OrderedNodeWrapper Vector2,
                       bool UnsignedVector1, const std::array<uint8_t, 16>& ProductOrder, const char* Operation) {
    auto& Function = Context.Function;
    // Every signed/signed or unsigned/signed byte product fits in i16.
    EmitExtendedBytes(Context, Vector1, false, !UnsignedVector1);
    EmitExtendedBytes(Context, Vector2, false, true);
    Function.I16x8Mul();

    EmitExtendedBytes(Context, Vector1, true, !UnsignedVector1);
    EmitExtendedBytes(Context, Vector2, true, true);
    Function.I16x8Mul();

    // The shuffle puts one of each output dword's two byte-pair products in
    // each adjacent i16 lane. Pairwise widening add then returns four i32 sums.
    Require(Function.I8x16Shuffle(ProductOrder), "Wasm64 {} could not encode dot-product grouping shuffle", Operation);
    Function.I32x4ExtaddPairwiseI16x8S();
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

    // Make two vectors of pair sums: products 0+1 / 4+5 / 8+9 / 12+13,
    // then 2+3 / 6+7 / 10+11 / 14+15. Their i32 add completes each group of
    // four. Re-reading the unchanged source locals avoids scratch locals and
    // keeps the final write safe when any input aliases the destination.
    EmitPairwiseDot(Context, Op->Vector1, Op->Vector2, UnsignedVector1, FirstProductsInGroup, Operation);
    EmitPairwiseDot(Context, Op->Vector1, Op->Vector2, UnsignedVector1, SecondProductsInGroup, Operation);
    Function.I32x4Add();
    EmitVectorValue(Function, Context.IR, Op->Acc, Context.GuestEntry);
    Function.I32x4Add(); // i32.add wraps the accumulator exactly modulo 2^32.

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
