// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "FEXWasm/SSEFloat.h"
#include "SSEExceptionOps.h"

namespace FEXCore::CPU::Wasm64 {
namespace {
  uint32_t ScalarFloatDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination(CodeNode);
    if (Destination.AsRegClass() == IR::RegClass::FPR) {
      Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 scalar float result FPR {} is out of range", Destination.Reg);
    } else if (Destination.AsRegClass() == IR::RegClass::FPRFixed) {
      Require(Destination.Reg < Wasm64FixedFPRCount, "Wasm64 scalar float fixed FPR {} is out of range", Destination.Reg);
    } else {
      Require(false, "Wasm64 scalar float result must use an allocated or fixed FPR local");
    }
    return LocalForRegister(Destination);
  }

  void EmitScalarF32Bits(LoweringContext& Context, IR::OrderedNodeWrapper Vector) {
    EmitFPRValue(Context.Function, Context.IR, Vector);
    Require(Context.Function.I64x2ExtractLane(0), "Wasm64 could not extract scalar f32 arithmetic bits");
    Context.Function.I32WrapI64();
    Context.Function.I64ExtendI32U();
  }

  void EmitScalarF64Bits(LoweringContext& Context, IR::OrderedNodeWrapper Vector) {
    EmitFPRValue(Context.Function, Context.IR, Vector);
    Require(Context.Function.I64x2ExtractLane(0), "Wasm64 could not extract scalar f64 arithmetic bits");
  }

  WasmSSEOperation ScalarFloatOperation(IR::IROps Opcode) {
    switch (Opcode) {
    case IR::IROps::OP_VFADDSCALARINSERT: return WasmSSEOperation::Add;
    case IR::IROps::OP_VFSUBSCALARINSERT: return WasmSSEOperation::Subtract;
    case IR::IROps::OP_VFMULSCALARINSERT: return WasmSSEOperation::Multiply;
    case IR::IROps::OP_VFDIVSCALARINSERT: return WasmSSEOperation::Divide;
    default:
      Require(false, "Wasm64 scalar float arithmetic has unexpected opcode {}", static_cast<uint32_t>(Opcode));
      return WasmSSEOperation::Add;
    }
  }

  uint32_t RequireSSEFloatImport(LoweringContext& Context, bool IsF32) {
    Require(Context.SystemImports != nullptr, "Wasm64 scalar float arithmetic has no system import table");
    const auto& Import = IsF32 ? Context.SystemImports->SSEFloat32 : Context.SystemImports->SSEFloat64;
    Require(Import.has_value(), "Wasm64 scalar {} arithmetic has no SSE runtime import", IsF32 ? "f32" : "f64");
    return *Import;
  }

  void EmitScalarFloatRuntimeCall(LoweringContext& Context, uint32_t Import, WasmSSEOperation Operation) {
    auto& Function = Context.Function;
    EmitMaterializeGuestRegisters(Function, Context.UsedRegisters);
    EmitPublishGuestRIP(Function);
    EmitBeginForeignCall(Function);
    Function.LocalGet(WasmStateParameter);
    Function.I32Const(static_cast<int32_t>(Operation));
    Function.LocalGet(WasmScratchLocal0);
    Function.LocalGet(WasmScratchLocal1);
    Function.Call(Import);
    Function.LocalSet(WasmSecondaryVectorLocal);
    EmitFinishForeignCall(Function, Context.UsedRegisters);

    Function.LocalGet(WasmSecondaryVectorLocal);
    Require(Function.I64x2ExtractLane(0), "Wasm64 could not extract scalar SSE arithmetic result bits");
    Function.LocalSet(WasmArithmeticResultLocal);
    Function.LocalGet(WasmSecondaryVectorLocal);
    Require(Function.I64x2ExtractLane(1), "Wasm64 could not extract scalar SSE arithmetic flags");
    Function.LocalSet(WasmForeignGenerationLocal);
    EmitSSEArithmeticExceptionIf(Context, WasmForeignGenerationLocal);
  }

  void EmitScalarFloatBinary(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, IR::OrderedNodeWrapper Vector1,
                             IR::OrderedNodeWrapper Vector2, bool ZeroUpperBits, IR::IROps Opcode) {
    Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 scalar float operations currently support only 128-bit vectors (got {} bits)",
            static_cast<uint8_t>(IROp->Size) * 8);
    (void)ZeroUpperBits; // A 128-bit Wasm value has no upper XMM/YMM half to clear.

    const bool IsF32 = IROp->ElementSize == IR::OpSize::i32Bit;
    const bool IsF64 = IROp->ElementSize == IR::OpSize::i64Bit;
    Require(IsF32 || IsF64, "Wasm64 scalar float operations support only f32/f64 elements (got {} bits)",
            static_cast<uint8_t>(IROp->ElementSize) * 8);

    const uint32_t Import = RequireSSEFloatImport(Context, IsF32);
    const WasmSSEOperation Operation = ScalarFloatOperation(Opcode);
    auto& Function = Context.Function;

    // Hold the original Vector1 until exception delivery is checked. In VEX
    // forms it may differ from the destination and must remain untouched on #XM.
    EmitVectorValue(Function, Context.IR, Vector1, Context.GuestEntry);
    Function.LocalSet(WasmSystemVectorLocal);

    if (IsF32) {
      EmitScalarF32Bits(Context, Vector1);
      Function.LocalSet(WasmScratchLocal0);
      EmitScalarF32Bits(Context, Vector2);
      Function.LocalSet(WasmScratchLocal1);
    } else {
      EmitScalarF64Bits(Context, Vector1);
      Function.LocalSet(WasmScratchLocal0);
      EmitScalarF64Bits(Context, Vector2);
      Function.LocalSet(WasmScratchLocal1);
    }

    EmitScalarFloatRuntimeCall(Context, Import, Operation);

    Function.LocalGet(WasmSystemVectorLocal);
    Function.LocalGet(WasmArithmeticResultLocal);
    if (IsF32) {
      Function.I32WrapI64();
      Require(Function.I32x4ReplaceLane(0), "Wasm64 could not insert scalar f32 arithmetic result");
    } else {
      Require(Function.I64x2ReplaceLane(0), "Wasm64 could not insert scalar f64 arithmetic result");
    }
    Function.LocalSet(ScalarFloatDestinationLocal(CodeNode));
  }

  void EmitScalarFloatSqrt(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, IR::OrderedNodeWrapper Vector1,
                           IR::OrderedNodeWrapper Vector2, bool ZeroUpperBits) {
    Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 scalar sqrt currently supports only 128-bit vectors (got {} bits)",
            static_cast<uint8_t>(IROp->Size) * 8);
    (void)ZeroUpperBits; // This flag clears the upper YMM half for 256-bit operations only.

    const bool IsF32 = IROp->ElementSize == IR::OpSize::i32Bit;
    const bool IsF64 = IROp->ElementSize == IR::OpSize::i64Bit;
    Require(IsF32 || IsF64, "Wasm64 scalar sqrt supports only f32/f64 elements (got {} bits)",
            static_cast<uint8_t>(IROp->ElementSize) * 8);
    const uint32_t Import = RequireSSEFloatImport(Context, IsF32);
    auto& Function = Context.Function;

    // Vector1 supplies the untouched scalar-result lanes. Vector2 supplies the
    // sqrt operand; the runtime helper applies MXCSR rounding and status rules.
    EmitVectorValue(Function, Context.IR, Vector1, Context.GuestEntry);
    Function.LocalSet(WasmSystemVectorLocal);
    if (IsF32) {
      EmitScalarF32Bits(Context, Vector2);
    } else {
      EmitScalarF64Bits(Context, Vector2);
    }
    Function.LocalSet(WasmScratchLocal0);
    Function.I64Const(0);
    Function.LocalSet(WasmScratchLocal1);
    EmitScalarFloatRuntimeCall(Context, Import, WasmSSEOperation::SquareRoot);

    Function.LocalGet(WasmSystemVectorLocal);
    Function.LocalGet(WasmArithmeticResultLocal);
    if (IsF32) {
      Function.I32WrapI64();
      Require(Function.I32x4ReplaceLane(0), "Wasm64 could not insert scalar f32 sqrt result lane");
    } else {
      Require(Function.I64x2ReplaceLane(0), "Wasm64 could not insert scalar f64 sqrt result lane");
    }
    Function.LocalSet(ScalarFloatDestinationLocal(CodeNode));
  }

  void EmitScalarFloatConvert(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp,
                              const IR::IROp_VFToFScalarInsert* Op) {
    EmitScalarFloatWidthConversion(Context, CodeNode, IROp, Op);
  }
} // namespace

void EmitScalarFloat(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_VFADDSCALARINSERT: {
    const auto* Op = Context.IR.GetOp<IR::IROp_VFAddScalarInsert>(CodeNode);
    EmitScalarFloatBinary(Context, CodeNode, IROp, Op->Vector1, Op->Vector2, Op->ZeroUpperBits, IROp->Op);
    return;
  }
  case IR::IROps::OP_VFSUBSCALARINSERT: {
    const auto* Op = Context.IR.GetOp<IR::IROp_VFSubScalarInsert>(CodeNode);
    EmitScalarFloatBinary(Context, CodeNode, IROp, Op->Vector1, Op->Vector2, Op->ZeroUpperBits, IROp->Op);
    return;
  }
  case IR::IROps::OP_VFMULSCALARINSERT: {
    const auto* Op = Context.IR.GetOp<IR::IROp_VFMulScalarInsert>(CodeNode);
    EmitScalarFloatBinary(Context, CodeNode, IROp, Op->Vector1, Op->Vector2, Op->ZeroUpperBits, IROp->Op);
    return;
  }
  case IR::IROps::OP_VFDIVSCALARINSERT: {
    const auto* Op = Context.IR.GetOp<IR::IROp_VFDivScalarInsert>(CodeNode);
    EmitScalarFloatBinary(Context, CodeNode, IROp, Op->Vector1, Op->Vector2, Op->ZeroUpperBits, IROp->Op);
    return;
  }
  case IR::IROps::OP_VFSQRTSCALARINSERT: {
    const auto* Op = Context.IR.GetOp<IR::IROp_VFSqrtScalarInsert>(CodeNode);
    EmitScalarFloatSqrt(Context, CodeNode, IROp, Op->Vector1, Op->Vector2, Op->ZeroUpperBits);
    return;
  }
  case IR::IROps::OP_VFTOFSCALARINSERT: {
    const auto* Op = Context.IR.GetOp<IR::IROp_VFToFScalarInsert>(CodeNode);
    EmitScalarFloatConvert(Context, CodeNode, IROp, Op);
    return;
  }
  default: Require(false, "Wasm64 scalar float lowering received unsupported opcode {}", static_cast<uint32_t>(IROp->Op)); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
