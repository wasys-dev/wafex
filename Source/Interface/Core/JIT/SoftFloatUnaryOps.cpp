// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "Interface/Core/Helpers/SoftFloatUnary.h"

#include <FEXCore/Core/CoreState.h>

#include <array>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  void RequireSoftFloatUnaryImport(const WasmSystemImports* SystemImports) {
    Require(SystemImports != nullptr, "Wasm64 x87 unary lowering has no system imports");
    Require(SystemImports->SoftFloatUnary.has_value(), "Wasm64 x87 unary lowering has no soft-float import");
  }

  uint32_t FPRDestinationLocal(IR::PhysicalRegister Destination, const char* Operation) {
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

    Context.Function.LocalGet(WasmStateParameter);
    Context.Function.I32Const(static_cast<int32_t>(Operation));
    EmitVectorValue(Context.Function, Context.IR, Op->X80Src, Context.GuestEntry);
    Context.CallImport(*Context.SystemImports->SoftFloatUnary);
    Context.Function.LocalSet(FPRDestinationLocal(IR::PhysicalRegister {CodeNode}, Name));
  }

  void EmitSoftFloatSinCos(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
    Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 F80SINCOS requires a 128-bit x87 value");
    RequireSoftFloatUnaryImport(Context.SystemImports);
    const auto* Op = Context.IR.GetOp<IR::IROp_F80SINCOS>(CodeNode);
    Require(Op->OutSin.IsImmediate() && Op->OutCos.IsImmediate(), "Wasm64 F80SINCOS results require allocated FPRs");
    const uint32_t SinLocal = FPRDestinationLocal(IR::PhysicalRegister {Op->OutSin}, "F80SINCOS sine");
    const uint32_t CosLocal = FPRDestinationLocal(IR::PhysicalRegister {Op->OutCos}, "F80SINCOS cosine");
    Require(SinLocal != CosLocal, "Wasm64 F80SINCOS results require distinct FPRs");

    auto& Function = Context.Function;
    EmitVectorValue(Function, Context.IR, Op->X80Src, Context.GuestEntry);
    Function.LocalSet(WasmMemoryVectorLocal);

    const auto Call = [&](WasmSoftFloatUnaryOperation Operation, uint32_t ResultLocal) {
      Function.LocalGet(WasmStateParameter);
      Function.I32Const(static_cast<int32_t>(Operation));
      Function.LocalGet(WasmMemoryVectorLocal);
      Context.CallImport(*Context.SystemImports->SoftFloatUnary);
      Function.LocalSet(ResultLocal);
    };
    Call(WasmSoftFloatUnaryOperation::Sin, WasmSystemVectorLocal);
    Call(WasmSoftFloatUnaryOperation::Cos, WasmSecondaryVectorLocal);

    Function.LocalGet(WasmSystemVectorLocal);
    Function.LocalSet(SinLocal);
    Function.LocalGet(WasmSecondaryVectorLocal);
    Function.LocalSet(CosLocal);
  }
} // namespace

void EmitSoftFloatUnary(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_WASMX87BINARYSTACK: {
    RequireSoftFloatUnaryImport(Context.SystemImports);
    const auto* Bin = Context.IR.GetOp<IR::IROp_WasmX87BinaryStack>(CodeNode);
    const int64_t Packed = int64_t {Bin->Op} | (int64_t {Bin->DstStack} << 8) | (int64_t {Bin->SrcStack1} << 16) |
                           (int64_t {Bin->SrcStack2} << 24) | (int64_t {Bin->Pop} << 32);
    // CommitX87BinaryStack only accesses State.mm[0..7], AbridgedFTW, FCW, and
    // X87FLAG_* (none of which are cached in Wasm GPR/XMM/NZCV locals) and
    // never triggers a synchronous fault or signal delivery.
    Context.Function.LocalGet(WasmStateParameter);
    Context.Function.I64Const(Packed);
    if (!Context.EmitFastMemCall(WasmFastMemKind::X87BinaryStack, *Context.SystemImports->SoftFloatUnary)) {
      Context.Function.Drop();
      Context.Function.I32Const(static_cast<int32_t>(WasmSoftFloatUnaryOperation::BinaryStack));
      Context.Function.V128Const(std::array<uint8_t, 16> {});
      Context.Function.I64Const(Packed);
      Require(Context.Function.I64x2ReplaceLane(0), "Wasm64 could not pack the x87 binary stack descriptor");
      Context.CallImport(*Context.SystemImports->SoftFloatUnary);
      Context.Function.Drop();
    }
    return;
  }
  case IR::IROps::OP_WASMX87EXTRACT:
  case IR::IROps::OP_WASMX87REMAINDER:
  case IR::IROps::OP_WASMX87WAIT:
  case IR::IROps::OP_WASMX87INTEGERSTORE:
  case IR::IROps::OP_WASMX87EXAMINE:
  case IR::IROps::OP_WASMX87SQRT:
  case IR::IROps::OP_WASMX87TRIG: {
    auto Operation = WasmSoftFloatUnaryOperation::XtractStack;
    if (IROp->Op == IR::IROps::OP_WASMX87REMAINDER) {
      Operation = Context.IR.GetOp<IR::IROp_WasmX87Remainder>(CodeNode)->Nearest
                    ? WasmSoftFloatUnaryOperation::RemainderNearestStack
                    : WasmSoftFloatUnaryOperation::RemainderStack;
    }
    if (IROp->Op == IR::IROps::OP_WASMX87EXAMINE) {
      Operation = Context.IR.GetOp<IR::IROp_WasmX87Examine>(CodeNode)->Reduced
                    ? WasmSoftFloatUnaryOperation::ExamineReducedStack
                    : WasmSoftFloatUnaryOperation::ExamineStack;
    }
    if (IROp->Op == IR::IROps::OP_WASMX87SQRT) {
      Operation = WasmSoftFloatUnaryOperation::SqrtStack;
    }
    const auto* Bin = IROp->Op == IR::IROps::OP_WASMX87BINARYSTACK ? Context.IR.GetOp<IR::IROp_WasmX87BinaryStack>(CodeNode) : nullptr;
    if (Bin) {
      Operation = WasmSoftFloatUnaryOperation::BinaryStack;
    }
    const auto* Trig = IROp->Op == IR::IROps::OP_WASMX87TRIG ? Context.IR.GetOp<IR::IROp_WasmX87Trig>(CodeNode) : nullptr;
    if (Trig) {
      Operation = WasmSoftFloatUnaryOperation::TrigStack;
    }
    const bool Wait = IROp->Op == IR::IROps::OP_WASMX87WAIT;
    const auto* Store = IROp->Op == IR::IROps::OP_WASMX87INTEGERSTORE ? Context.IR.GetOp<IR::IROp_WasmX87IntegerStore>(CodeNode) : nullptr;
    if (Store) {
      Operation = WasmSoftFloatUnaryOperation::IntegerStore;
    }
    if (Context.PendingCarryInvert) {
      // Normalize lazy CF before the optional Wasm If() in Wait so both ES==0
      // and ES!=0 paths agree on PendingCarryInvert==false and any fault or
      // signal-restore Continue exit sees exact CF.
      Context.Function.LocalGet(WasmNZCVLocal);
      Context.Function.I32Const(1 << 29);
      Context.Function.I32Xor();
      Context.Function.LocalSet(WasmNZCVLocal);
      Context.PendingCarryInvert = false;
    }
    if (Wait) {
      Operation = WasmSoftFloatUnaryOperation::WaitStack;
      Context.Function.LocalGet(WasmStateParameter);
      constexpr auto Offset = offsetof(FEXCore::Core::CpuStateFrame, State.flags) + FEXCore::X86State::X87FLAG_ES_LOC;
      Require(Context.Function.I64Load8U(Offset), "Wasm64 could not read x87 exception summary");
      Context.Function.I32WrapI64();
      Context.Function.If();
    }
    RequireSoftFloatUnaryImport(Context.SystemImports);
    EmitMaterializeGuestRegisters(Context.Function, Context.UsedRegisters);
    EmitPublishGuestRIP(Context.Function);
    EmitBeginForeignCall(Context.Function);
    Context.Function.LocalGet(WasmStateParameter);
    Context.Function.I32Const(static_cast<int32_t>(Operation));
    Context.Function.V128Const(std::array<uint8_t, 16> {});
    if (Store) {
      EmitValue(Context.Function, Context.IR, Store->Address, Context.GuestEntry);
      Require(Context.Function.I64x2ReplaceLane(0), "Wasm64 could not pack the x87 integer store address");
      Context.Function.I64Const(Store->Width | (int64_t{Store->Truncate} << 8) | (int64_t{Store->Pop} << 9));
      Require(Context.Function.I64x2ReplaceLane(1), "Wasm64 could not pack the x87 integer store mode");
    } else if (Bin) {
      const int64_t Packed = int64_t {Bin->Op} | (int64_t {Bin->DstStack} << 8) | (int64_t {Bin->SrcStack1} << 16) |
                             (int64_t {Bin->SrcStack2} << 24) | (int64_t {Bin->Pop} << 32);
      Context.Function.I64Const(Packed);
      Require(Context.Function.I64x2ReplaceLane(0), "Wasm64 could not pack the x87 binary stack descriptor");
    } else if (Trig) {
      Context.Function.I64Const(static_cast<int64_t>(Trig->Kind));
      Require(Context.Function.I64x2ReplaceLane(0), "Wasm64 could not pack the x87 trig stack kind");
    }
    Context.CallImport(*Context.SystemImports->SoftFloatUnary);
    Context.Function.LocalSet(WasmSystemVectorLocal);
    EmitFinishPureForeignCall(Context.Function);
    Context.Function.LocalGet(WasmSystemVectorLocal);
    Require(Context.Function.I32x4ExtractLane(0), "Wasm64 could not read the x87 fault indicator");
    Context.Function.If();
    Context.Function.I64Const(static_cast<int64_t>(WasmExitReason::GuestFault));
    Context.Function.Return();
    Context.Function.End();
    if (Wait) {
      Context.Function.End();
    }
    return;
  }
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
  case IR::IROps::OP_F80SINCOS:
    EmitSoftFloatSinCos(Context, CodeNode, IROp);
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
