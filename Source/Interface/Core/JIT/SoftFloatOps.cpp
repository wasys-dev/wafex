// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "FEXWasm/SoftFloat.h"

#include <FEXCore/Core/CoreState.h>

#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  void RequireSystemImport(const WasmSystemImports* SystemImports, const char* Name) {
    Require(SystemImports != nullptr, "Wasm64 {} lowering has no system imports", Name);
  }

  uint32_t FPRDestinationLocal(IR::Ref CodeNode, const char* Operation) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed,
            "Wasm64 {} result must use an allocated or fixed FPR local", Operation);
    return LocalForRegister(Destination);
  }

  void RequireSoftFloatBinaryImport(const WasmSystemImports* SystemImports) {
    RequireSystemImport(SystemImports, "x87 binary");
    Require(SystemImports->SoftFloatBinary.has_value(), "Wasm64 x87 binary lowering has no soft-float import");
  }

  void RequireSoftFloatConvertImport(const WasmSystemImports* SystemImports) {
    RequireSystemImport(SystemImports, "x87 conversion");
    Require(SystemImports->SoftFloatConvert.has_value(), "Wasm64 x87 conversion lowering has no soft-float import");
  }

  template<typename OpType>
  void EmitSoftFloatBinary(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, WasmSoftFloatBinary Operation, const char* Name) {
    Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 {} requires 128-bit x87 operands", Name);
    RequireSoftFloatBinaryImport(Context.SystemImports);
    const auto* Op = Context.IR.GetOp<OpType>(CodeNode);

    // The helper consumes and updates the materialized CPUStateFrame, including
    // x87 exception state. Save its result before restoring guest register locals.
    EmitMaterializeGuestRegisters(Context.Function, Context.UsedRegisters);
    EmitPublishGuestRIP(Context.Function);
    EmitBeginForeignCall(Context.Function);
    Context.Function.LocalGet(WasmStateParameter);
    Context.Function.I32Const(static_cast<int32_t>(Operation));
    EmitVectorValue(Context.Function, Context.IR, Op->X80Src1, Context.GuestEntry);
    EmitVectorValue(Context.Function, Context.IR, Op->X80Src2, Context.GuestEntry);
    Context.Function.Call(*Context.SystemImports->SoftFloatBinary);
    Context.Function.LocalSet(WasmSystemVectorLocal);
    EmitFinishForeignCall(Context.Function, Context.UsedRegisters);
    Context.Function.LocalGet(WasmSystemVectorLocal);
    Context.Function.LocalSet(FPRDestinationLocal(CodeNode, Name));
  }

  void EmitSoftFloatConvertTo(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, bool IsFLD = false) {
    const char* Operation = IsFLD ? "WasmX87LoadNarrow" : "F80CVTTo";
    Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 {} must produce a 128-bit x87 value", Operation);
    RequireSoftFloatConvertImport(Context.SystemImports);
    const auto SourceSize = IsFLD ? Context.IR.GetOp<IR::IROp_WasmX87LoadNarrow>(CodeNode)->SrcSize
                                 : Context.IR.GetOp<IR::IROp_F80CVTTo>(CodeNode)->SrcSize;
    const auto Source = IsFLD ? Context.IR.GetOp<IR::IROp_WasmX87LoadNarrow>(CodeNode)->X80Src
                             : Context.IR.GetOp<IR::IROp_F80CVTTo>(CodeNode)->X80Src;

    WasmSoftFloatConversion Conversion;
    switch (SourceSize) {
    case IR::OpSize::i32Bit: Conversion = IsFLD ? WasmSoftFloatConversion::FLDFromFloat32 : WasmSoftFloatConversion::FromFloat32; break;
    case IR::OpSize::i64Bit: Conversion = IsFLD ? WasmSoftFloatConversion::FLDFromFloat64 : WasmSoftFloatConversion::FromFloat64; break;
    default:
      Require(false, "Wasm64 {} supports only f32/f64 sources (got {} bits)", Operation, static_cast<uint8_t>(SourceSize) * 8);
      return;
    }

    EmitMaterializeGuestRegisters(Context.Function, Context.UsedRegisters);
    EmitPublishGuestRIP(Context.Function);
    EmitBeginForeignCall(Context.Function);
    Context.Function.LocalGet(WasmStateParameter);
    Context.Function.I32Const(static_cast<int32_t>(Conversion));
    EmitFPRValue(Context.Function, Context.IR, Source);
    Context.Function.Call(*Context.SystemImports->SoftFloatConvert);
    Context.Function.LocalSet(WasmSystemVectorLocal);
    EmitFinishForeignCall(Context.Function, Context.UsedRegisters);
    Context.Function.LocalGet(WasmSystemVectorLocal);
    Context.Function.LocalSet(FPRDestinationLocal(CodeNode, Operation));
  }

  void EmitSoftFloatConvertFrom(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
    constexpr const char* Operation = "F80CVT";
    RequireSoftFloatConvertImport(Context.SystemImports);
    const auto* Op = Context.IR.GetOp<IR::IROp_F80CVT>(CodeNode);

    WasmSoftFloatConversion Conversion;
    switch (IROp->Size) {
    case IR::OpSize::i32Bit: Conversion = WasmSoftFloatConversion::ToFloat32; break;
    case IR::OpSize::i64Bit: Conversion = WasmSoftFloatConversion::ToFloat64; break;
    default:
      Require(false, "Wasm64 {} supports only f32/f64 destinations (got {} bits)", Operation, static_cast<uint8_t>(IROp->Size) * 8);
      return;
    }

    EmitMaterializeGuestRegisters(Context.Function, Context.UsedRegisters);
    EmitPublishGuestRIP(Context.Function);
    EmitBeginForeignCall(Context.Function);
    Context.Function.LocalGet(WasmStateParameter);
    Context.Function.I32Const(static_cast<int32_t>(Conversion));
    EmitFPRValue(Context.Function, Context.IR, Op->X80Src);
    Context.Function.Call(*Context.SystemImports->SoftFloatConvert);
    Context.Function.LocalSet(WasmSystemVectorLocal);
    EmitFinishForeignCall(Context.Function, Context.UsedRegisters);
    Context.Function.LocalGet(WasmSystemVectorLocal);
    Context.Function.LocalSet(FPRDestinationLocal(CodeNode, Operation));
  }
} // namespace

void EmitSoftFloat(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_F80ADD: EmitSoftFloatBinary<IR::IROp_F80Add>(Context, CodeNode, IROp, WasmSoftFloatBinary::Add, "F80Add"); return;
  case IR::IROps::OP_F80SUB: EmitSoftFloatBinary<IR::IROp_F80Sub>(Context, CodeNode, IROp, WasmSoftFloatBinary::Subtract, "F80Sub"); return;
  case IR::IROps::OP_F80MUL: EmitSoftFloatBinary<IR::IROp_F80Mul>(Context, CodeNode, IROp, WasmSoftFloatBinary::Multiply, "F80Mul"); return;
  case IR::IROps::OP_F80DIV: EmitSoftFloatBinary<IR::IROp_F80Div>(Context, CodeNode, IROp, WasmSoftFloatBinary::Divide, "F80Div"); return;
  case IR::IROps::OP_F80SCALE:
    EmitSoftFloatBinary<IR::IROp_F80SCALE>(Context, CodeNode, IROp, WasmSoftFloatBinary::Scale, "F80Scale");
    return;
  case IR::IROps::OP_F80FYL2X:
    EmitSoftFloatBinary<IR::IROp_F80FYL2X>(Context, CodeNode, IROp, WasmSoftFloatBinary::Fyl2x, "F80Fyl2x");
    return;
  case IR::IROps::OP_F80FYL2XP1:
    EmitSoftFloatBinary<IR::IROp_F80FYL2XP1>(Context, CodeNode, IROp, WasmSoftFloatBinary::Fyl2xp1, "F80Fyl2xp1");
    return;
  case IR::IROps::OP_F80ATAN: EmitSoftFloatBinary<IR::IROp_F80ATAN>(Context, CodeNode, IROp, WasmSoftFloatBinary::Atan, "F80Atan"); return;
  case IR::IROps::OP_F80FPREM:
    EmitSoftFloatBinary<IR::IROp_F80FPREM>(Context, CodeNode, IROp, WasmSoftFloatBinary::Fprem, "F80Fprem");
    return;
  case IR::IROps::OP_F80FPREM1:
    EmitSoftFloatBinary<IR::IROp_F80FPREM1>(Context, CodeNode, IROp, WasmSoftFloatBinary::Fprem1, "F80Fprem1");
    return;
  case IR::IROps::OP_F80CVTTO: EmitSoftFloatConvertTo(Context, CodeNode, IROp); return;
  case IR::IROps::OP_WASMX87LOADNARROW: EmitSoftFloatConvertTo(Context, CodeNode, IROp, true); return;
  case IR::IROps::OP_F80CVT: EmitSoftFloatConvertFrom(Context, CodeNode, IROp); return;
  default: EmitUnsupported(IROp); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
