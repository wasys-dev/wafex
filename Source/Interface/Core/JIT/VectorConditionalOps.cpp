// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <array>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr std::array<uint8_t, 16> Low32Mask {0xff, 0xff, 0xff, 0xff};

  uint32_t VectorConditionalDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed, "Wasm64 NZCVSelectV "
                                                                                                                 "result must use an "
                                                                                                                 "allocated or fixed FPR "
                                                                                                                 "local");
    return LocalForRegister(Destination);
  }

  void ValidateVectorConditionalSource(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, uint32_t ResultBytes, const char* OperandName) {
    Require(!Value.IsInvalid(), "Wasm64 NZCVSelectV received an invalid {} operand", OperandName);
    if (Value.IsImmediate()) {
      const IR::PhysicalRegister Register {Value};
      Require(Register.AsRegClass() == IR::RegClass::FPR || Register.AsRegClass() == IR::RegClass::FPRFixed,
              "Wasm64 NZCVSelectV {} operand must use an FPR local", OperandName);
      return;
    }

    const uint32_t SourceBytes = static_cast<uint8_t>(IR.GetOp<IR::IROp_Header>(Value)->Size);
    Require(SourceBytes == 4 || SourceBytes == 8 || SourceBytes == 16, "Wasm64 NZCVSelectV {} operand must be 32/64/128 bits (got {} bits)",
            OperandName, SourceBytes * 8);
    Require(SourceBytes >= ResultBytes, "Wasm64 NZCVSelectV {} operand is narrower than its {}-bit result", OperandName, ResultBytes * 8);
  }

  void EmitClearConditionalResultHighBits(CodeEmitter::FunctionEmitter& Function, IR::OpSize ResultSize) {
    if (ResultSize == IR::OpSize::i32Bit) {
      Function.V128Const(Low32Mask);
      Function.V128And();
    } else if (ResultSize == IR::OpSize::i64Bit) {
      Function.I64Const(0);
      Require(Function.I64x2ReplaceLane(1), "Wasm64 NZCVSelectV could not clear the upper half of a 64-bit result");
    }
  }
} // namespace

void EmitVectorConditionalSelect(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  const uint32_t ResultBytes = static_cast<uint8_t>(IROp->Size);
  Require(ResultBytes == 4 || ResultBytes == 8 || ResultBytes == 16,
          "Wasm64 NZCVSelectV supports only 32/64/128-bit FPR values (got {} bits)", ResultBytes * 8);

  const auto* Op = Context.IR.GetOp<IR::IROp_NZCVSelectV>(CodeNode);
  ValidateVectorConditionalSource(Context.IR, Op->TrueVal, ResultBytes, "true");
  ValidateVectorConditionalSource(Context.IR, Op->FalseVal, ResultBytes, "false");

  // Leave both candidate values on the Wasm stack before writing the result,
  // so a post-RA destination aliasing either source remains safe.
  EmitFPRValue(Context.Function, Context.IR, Op->TrueVal);
  EmitFPRValue(Context.Function, Context.IR, Op->FalseVal);
  EmitNZCVCondition(Context.Function, Op->Cond);
  Context.Function.Select();
  EmitClearConditionalResultHighBits(Context.Function, IROp->Size);
  Context.Function.LocalSet(VectorConditionalDestinationLocal(CodeNode));
}
} // namespace FEXCore::CPU::Wasm64
