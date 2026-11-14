// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "FEXWasm/SoftFloatUnary.h"

#include <FEXCore/Core/CoreState.h>

#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  void RequireSoftFloatUnaryImport(const WasmSystemImports* SystemImports) {
    Require(SystemImports != nullptr, "Wasm64 x87 unary lowering has no system imports");
    Require(SystemImports->SoftFloatUnary.has_value(), "Wasm64 x87 unary lowering has no soft-float import");
  }

  uint32_t FPRDestinationLocal(IR::Ref CodeNode, const char* Operation) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed,
            "Wasm64 {} result must use an allocated or fixed FPR local", Operation);
    return LocalForRegister(Destination);
  }

  template<typename OpType>
  void EmitSoftFloatUnary(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, WasmSoftFloatUnaryOperation Operation,
                          const char* Name) {
    Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 {} requires a 128-bit x87 value", Name);
    RequireSoftFloatUnaryImport(Context.SystemImports);
    const auto* Op = Context.IR.GetOp<OpType>(CodeNode);

    // The helper updates x87 exception state in CpuStateFrame. Save live guest
    // registers and the instruction RIP before calling it, then preserve its
    // result while reloading register locals.
    EmitMaterializeGuestRegisters(Context.Function);
    EmitPublishGuestRIP(Context.Function);
    EmitBeginForeignCall(Context.Function);
    Context.Function.LocalGet(WasmStateParameter);
    Context.Function.I32Const(static_cast<int32_t>(Operation));
    EmitVectorValue(Context.Function, Context.IR, Op->X80Src, Context.GuestEntry);
    Context.Function.Call(*Context.SystemImports->SoftFloatUnary);
    Context.Function.LocalSet(WasmSystemVectorLocal);
    EmitFinishForeignCall(Context.Function);
    Context.Function.LocalGet(WasmSystemVectorLocal);
    Context.Function.LocalSet(FPRDestinationLocal(CodeNode, Name));
  }
} // namespace

void EmitSoftFloatUnary(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_F80SQRT:
    EmitSoftFloatUnary<IR::IROp_F80SQRT>(Context, CodeNode, IROp, WasmSoftFloatUnaryOperation::Sqrt, "F80SQRT");
    return;
  case IR::IROps::OP_F80ROUND:
    EmitSoftFloatUnary<IR::IROp_F80Round>(Context, CodeNode, IROp, WasmSoftFloatUnaryOperation::Round, "F80Round");
    return;
  case IR::IROps::OP_F80XTRACT_EXP:
    EmitSoftFloatUnary<IR::IROp_F80XTRACT_EXP>(Context, CodeNode, IROp, WasmSoftFloatUnaryOperation::XtractExponent, "F80XTRACT_EXP");
    return;
  case IR::IROps::OP_F80XTRACT_SIG:
    EmitSoftFloatUnary<IR::IROp_F80XTRACT_SIG>(Context, CodeNode, IROp, WasmSoftFloatUnaryOperation::XtractSignificand, "F80XTRACT_SIG");
    return;
  case IR::IROps::OP_F80F2XM1:
    EmitSoftFloatUnary<IR::IROp_F80F2XM1>(Context, CodeNode, IROp, WasmSoftFloatUnaryOperation::F2XM1, "F80F2XM1");
    return;
  case IR::IROps::OP_F80SIN:
    EmitSoftFloatUnary<IR::IROp_F80SIN>(Context, CodeNode, IROp, WasmSoftFloatUnaryOperation::Sin, "F80SIN");
    return;
  case IR::IROps::OP_F80COS:
    EmitSoftFloatUnary<IR::IROp_F80COS>(Context, CodeNode, IROp, WasmSoftFloatUnaryOperation::Cos, "F80COS");
    return;
  case IR::IROps::OP_F80TAN:
    EmitSoftFloatUnary<IR::IROp_F80TAN>(Context, CodeNode, IROp, WasmSoftFloatUnaryOperation::Tan, "F80TAN");
    return;
  case IR::IROps::OP_F80BCDLOAD:
    EmitSoftFloatUnary<IR::IROp_F80BCDLoad>(Context, CodeNode, IROp, WasmSoftFloatUnaryOperation::BCDLoad, "F80BCDLoad");
    return;
  case IR::IROps::OP_F80BCDSTORE:
    EmitSoftFloatUnary<IR::IROp_F80BCDStore>(Context, CodeNode, IROp, WasmSoftFloatUnaryOperation::BCDStore, "F80BCDStore");
    return;
  default: EmitUnsupported(IROp); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
