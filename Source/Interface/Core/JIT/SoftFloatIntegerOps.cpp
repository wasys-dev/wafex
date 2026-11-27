// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "FEXWasm/SoftFloatInteger.h"

#include <FEXCore/Core/CoreState.h>

#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  void RequireSoftFloatImport(const WasmSystemImports* SystemImports, std::optional<uint32_t> WasmSystemImports::*Import, const char* Name) {
    Require(SystemImports != nullptr, "Wasm64 {} lowering has no system imports", Name);
    Require((SystemImports->*Import).has_value(), "Wasm64 {} lowering has no helper import", Name);
  }

  uint32_t IntegerWidthBits(IR::OpSize Size, const char* Operation) {
    switch (Size) {
    case IR::OpSize::i16Bit: return 16;
    case IR::OpSize::i32Bit: return 32;
    case IR::OpSize::i64Bit: return 64;
    default: Require(false, "Wasm64 {} supports only 16/32/64-bit integers", Operation); return 0;
    }
  }

  uint32_t FPRDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed, "Wasm64 F80CVTToInt "
                                                                                                                 "result must use an "
                                                                                                                 "allocated or fixed FPR "
                                                                                                                 "local");
    return LocalForRegister(Destination);
  }

  uint32_t GPRDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    Require(Destination.AsRegClass() == IR::RegClass::GPR || Destination.AsRegClass() == IR::RegClass::GPRFixed, "Wasm64 F80CVTInt result "
                                                                                                                 "must use an allocated or "
                                                                                                                 "fixed GPR local");
    return LocalForRegister(Destination);
  }

  void EmitFromInteger(LoweringContext& Context, IR::Ref CodeNode) {
    constexpr const char* Operation = "F80CVTToInt";
    RequireSoftFloatImport(Context.SystemImports, &WasmSystemImports::SoftFloatFromInteger, Operation);
    const auto* Op = Context.IR.GetOp<IR::IROp_F80CVTToInt>(CodeNode);
    const uint32_t Width = IntegerWidthBits(Op->SrcSize, Operation);

    EmitMaterializeGuestRegisters(Context.Function, Context.UsedRegisters);
    EmitPublishGuestRIP(Context.Function);
    EmitBeginForeignCall(Context.Function);
    Context.Function.LocalGet(WasmStateParameter);
    Context.Function.I32Const(static_cast<int32_t>(Width));
    EmitValue(Context.Function, Context.IR, Op->Src, Context.GuestEntry);
    Context.Function.Call(*Context.SystemImports->SoftFloatFromInteger);
    Context.Function.LocalSet(WasmSystemVectorLocal);
    EmitFinishForeignCall(Context.Function, Context.UsedRegisters);
    Context.Function.LocalGet(WasmSystemVectorLocal);
    Context.Function.LocalSet(FPRDestinationLocal(CodeNode));
  }

  uint64_t IntegerResultMask(uint32_t Width) {
    switch (Width) {
    case 16: return 0xffff;
    case 32: return 0xffff'ffff;
    default: Require(false, "Wasm64 x87 integer result has unsupported width {}", Width); return 0;
    }
  }

  void EmitToInteger(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
    constexpr const char* Operation = "F80CVTInt";
    RequireSoftFloatImport(Context.SystemImports, &WasmSystemImports::SoftFloatToInteger, Operation);
    const auto* Op = Context.IR.GetOp<IR::IROp_F80CVTInt>(CodeNode);
    const uint32_t Width = IntegerWidthBits(IROp->Size, Operation);

    EmitMaterializeGuestRegisters(Context.Function, Context.UsedRegisters);
    EmitPublishGuestRIP(Context.Function);
    EmitBeginForeignCall(Context.Function);
    Context.Function.LocalGet(WasmStateParameter);
    Context.Function.I32Const(static_cast<int32_t>(Width));
    Context.Function.I32Const(Op->Truncate ? 1 : 0);
    EmitVectorValue(Context.Function, Context.IR, Op->X80Src, Context.GuestEntry);
    Context.Function.Call(*Context.SystemImports->SoftFloatToInteger);
    Context.Function.LocalSet(WasmArithmeticResultLocal);
    EmitFinishForeignCall(Context.Function, Context.UsedRegisters);

    // The helper returns the signed integer as i64. This IR value defines only
    // its declared low bits; extension is left to the consuming IR operation.
    Context.Function.LocalGet(WasmArithmeticResultLocal);
    if (Width != 64) {
      Context.Function.I64Const(static_cast<int64_t>(IntegerResultMask(Width)));
      Context.Function.I64And();
    }
    Context.Function.LocalSet(GPRDestinationLocal(CodeNode));
  }
} // namespace

void EmitSoftFloatInteger(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_F80CVTTOINT: EmitFromInteger(Context, CodeNode); return;
  case IR::IROps::OP_F80CVTINT: EmitToInteger(Context, CodeNode, IROp); return;
  default: EmitUnsupported(IROp); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
