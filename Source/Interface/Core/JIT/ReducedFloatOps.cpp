// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include "Interface/Core/Helpers/SoftFloat.h"
#include "Interface/Core/Helpers/SoftFloatUnary.h"

#include <array>
#include <cstdint>
#include <string_view>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr std::array<uint8_t, 16> Low64Mask {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
  constexpr std::array<uint8_t, 16> ZeroVector {};

  bool IsDeadReducedFloatResult(IR::Ref CodeNode, std::string_view Operation) {
    const IR::PhysicalRegister Destination(CodeNode);
    if (!Destination.IsInvalid()) {
      return false;
    }
    Require(CodeNode->GetUses() == 0, "Wasm64 {} has an unallocated live result", Operation);
    return true;
  }

  uint32_t RequireFPRDestination(IR::PhysicalRegister Destination, std::string_view Operation) {
    Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed,
            "Wasm64 {} result must use an allocated or fixed FPR local", Operation);
    return LocalForRegister(Destination);
  }

  void RequireUnaryImport(const LoweringContext& Context, std::string_view Operation) {
    Require(Context.SystemImports != nullptr, "Wasm64 {} has no system import table", Operation);
    Require(Context.SystemImports->SoftFloatUnary.has_value(), "Wasm64 {} has no reduced x87 unary import", Operation);
  }

  void RequireBinaryImport(const LoweringContext& Context, std::string_view Operation) {
    Require(Context.SystemImports != nullptr, "Wasm64 {} has no system import table", Operation);
    Require(Context.SystemImports->SoftFloatBinary.has_value(), "Wasm64 {} has no reduced x87 binary import", Operation);
  }

  void EmitLow64FPRValue(LoweringContext& Context, IR::OrderedNodeWrapper Value) {
    EmitFPRValue(Context.Function, Context.IR, Value);
    Context.Function.V128Const(Low64Mask);
    Context.Function.V128And();
  }

  void EmitUnaryCall(LoweringContext& Context, WasmSoftFloatUnaryOperation Operation, uint32_t InputLocal,
                     uint32_t ResultLocal = WasmSystemVectorLocal) {
    auto& Function = Context.Function;
    if (Context.PendingCarryInvert) {
      Function.LocalGet(WasmNZCVLocal);
      Function.I32Const(1 << 29);
      Function.I32Xor();
      Function.LocalSet(WasmNZCVLocal);
      Context.PendingCarryInvert = false;
    }
    EmitMaterializeGuestRegisters(Function, Context.UsedRegisters);
    EmitPublishGuestRIP(Function);
    EmitBeginForeignCall(Function);
    Function.LocalGet(WasmStateParameter);
    Function.I32Const(static_cast<int32_t>(Operation));
    Function.LocalGet(InputLocal);
    Context.CallImport(*Context.SystemImports->SoftFloatUnary);
    Function.LocalSet(ResultLocal);
    EmitFinishPureForeignCall(Function);
  }

  void EmitBinaryCall(LoweringContext& Context, WasmSoftFloatBinary Operation, bool SameOperand) {
    auto& Function = Context.Function;
    if (Context.PendingCarryInvert) {
      Function.LocalGet(WasmNZCVLocal);
      Function.I32Const(1 << 29);
      Function.I32Xor();
      Function.LocalSet(WasmNZCVLocal);
      Context.PendingCarryInvert = false;
    }
    EmitMaterializeGuestRegisters(Function, Context.UsedRegisters);
    EmitPublishGuestRIP(Function);
    EmitBeginForeignCall(Function);
    Function.LocalGet(WasmStateParameter);
    Function.I32Const(static_cast<int32_t>(Operation));
    Function.LocalGet(WasmSystemVectorLocal);
    Function.LocalGet(SameOperand ? WasmSystemVectorLocal : WasmSecondaryVectorLocal);
    Context.CallImport(*Context.SystemImports->SoftFloatBinary);
    Function.LocalSet(WasmSystemVectorLocal);
    EmitFinishPureForeignCall(Function);
  }

  void EmitStoreReducedResult(LoweringContext& Context, uint32_t DestinationLocal, uint32_t ResultLocal) {
    auto& Function = Context.Function;
    Function.LocalGet(ResultLocal);
    Function.V128Const(Low64Mask);
    Function.V128And();
    Function.LocalSet(DestinationLocal);
  }

  void EmitUnary(LoweringContext& Context, IR::Ref CodeNode, IR::OrderedNodeWrapper Source, const IR::IROp_Header* IROp,
                 WasmSoftFloatUnaryOperation Operation, std::string_view Name) {
    Require(IROp->Size == IR::OpSize::i64Bit, "Wasm64 {} requires a 64-bit result", Name);
    RequireUnaryImport(Context, Name);
    const bool DeadResult = IsDeadReducedFloatResult(CodeNode, Name);
    const uint32_t DestinationLocal = DeadResult ? 0 : RequireFPRDestination(IR::PhysicalRegister(CodeNode), Name);

    // Preserve the scalar before the helper materializes guest state; the
    // helper consumes only the low f64 lane and returns zero in the high lane.
    EmitLow64FPRValue(Context, Source);
    Context.Function.LocalSet(WasmSystemVectorLocal);
    EmitUnaryCall(Context, Operation, WasmSystemVectorLocal, WasmSystemVectorLocal);
    if (!DeadResult) {
      EmitStoreReducedResult(Context, DestinationLocal, WasmSystemVectorLocal);
    }
  }

  void EmitBinary(LoweringContext& Context, IR::Ref CodeNode, IR::OrderedNodeWrapper Src1, IR::OrderedNodeWrapper Src2,
                  const IR::IROp_Header* IROp, WasmSoftFloatBinary Operation, std::string_view Name) {
    Require(IROp->Size == IR::OpSize::i64Bit, "Wasm64 {} requires a 64-bit result", Name);
    RequireBinaryImport(Context, Name);
    const bool DeadResult = IsDeadReducedFloatResult(CodeNode, Name);
    const bool SameOperand = IsSameOperand(Src1, Src2);
    const uint32_t DestinationLocal = DeadResult ? 0 : RequireFPRDestination(IR::PhysicalRegister(CodeNode), Name);

    // Snapshot both operands before materializing guest state or writing the
    // destination, which may alias either source after register allocation.
    EmitLow64FPRValue(Context, Src1);
    Context.Function.LocalSet(WasmSystemVectorLocal);
    if (!SameOperand) {
      EmitLow64FPRValue(Context, Src2);
      Context.Function.LocalSet(WasmSecondaryVectorLocal);
    }
    EmitBinaryCall(Context, Operation, SameOperand);
    if (!DeadResult) {
      EmitStoreReducedResult(Context, DestinationLocal, WasmSystemVectorLocal);
    }
  }

  void EmitSinCos(LoweringContext& Context, IR::Ref CodeNode) {
    constexpr std::string_view OperationName = "F64SINCOS";
    Require(Context.IR.GetOp<IR::IROp_Header>(CodeNode)->Size == IR::OpSize::i64Bit, "Wasm64 F64SINCOS requires a 64-bit result");
    RequireUnaryImport(Context, OperationName);
    const auto* Op = Context.IR.GetOp<IR::IROp_F64SINCOS>(CodeNode);
    const bool SinDead = IsDeadReducedFloatResult(Context.IR.GetNode(Op->OutSin), OperationName);
    const bool CosDead = IsDeadReducedFloatResult(Context.IR.GetNode(Op->OutCos), OperationName);
    const uint32_t SinDestination = SinDead ? 0 : RequireFPRDestination(IR::PhysicalRegister(Op->OutSin), OperationName);
    const uint32_t CosDestination = CosDead ? 0 : RequireFPRDestination(IR::PhysicalRegister(Op->OutCos), OperationName);

    // The helper returns {sin, cos} in the two f64 lanes. Preserve scalar
    // outputs before writing either post-RA destination, which may alias Src.
    auto& Function = Context.Function;
    EmitLow64FPRValue(Context, Op->Src);
    Function.LocalSet(WasmSystemVectorLocal);

    EmitUnaryCall(Context, WasmSoftFloatUnaryOperation::ReducedSinCos, WasmSystemVectorLocal, WasmSystemVectorLocal);
    if (SinDead && CosDead) {
      return;
    }

    if (!SinDead && !CosDead) {
      Function.LocalGet(WasmSystemVectorLocal);
      Require(Function.I64x2ExtractLane(0), "Wasm64 F64SINCOS could not extract the sine result");
      Function.LocalSet(WasmScratchLocal0);

      // Materialize Cos directly on stack before writing SinDestination.
      Function.V128Const(ZeroVector);
      Function.LocalGet(WasmSystemVectorLocal);
      Require(Function.I64x2ExtractLane(1), "Wasm64 F64SINCOS could not extract the cosine result");
      Require(Function.I64x2ReplaceLane(0), "Wasm64 reduced x87 could not restore cosine result lane");
      Function.LocalSet(CosDestination);

      Function.V128Const(ZeroVector);
      Function.LocalGet(WasmScratchLocal0);
      Require(Function.I64x2ReplaceLane(0), "Wasm64 reduced x87 could not restore sine result lane");
      Function.LocalSet(SinDestination);
      return;
    }

    const uint8_t LiveLane = SinDead ? 1 : 0;
    const uint32_t LiveDestination = SinDead ? CosDestination : SinDestination;
    Function.V128Const(ZeroVector);
    Function.LocalGet(WasmSystemVectorLocal);
    Require(Function.I64x2ExtractLane(LiveLane), "Wasm64 F64SINCOS could not extract live result lane");
    Require(Function.I64x2ReplaceLane(0), "Wasm64 reduced x87 could not restore live result lane");
    Function.LocalSet(LiveDestination);
  }
} // namespace

void EmitReducedFloat(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  switch (IROp->Op) {
  case IR::IROps::OP_F64SIN: {
    const auto* Op = Context.IR.GetOp<IR::IROp_F64SIN>(CodeNode);
    EmitUnary(Context, CodeNode, Op->Src, IROp, WasmSoftFloatUnaryOperation::ReducedSin, "F64SIN");
    return;
  }
  case IR::IROps::OP_F64COS: {
    const auto* Op = Context.IR.GetOp<IR::IROp_F64COS>(CodeNode);
    EmitUnary(Context, CodeNode, Op->Src, IROp, WasmSoftFloatUnaryOperation::ReducedCos, "F64COS");
    return;
  }
  case IR::IROps::OP_F64TAN: {
    const auto* Op = Context.IR.GetOp<IR::IROp_F64TAN>(CodeNode);
    EmitUnary(Context, CodeNode, Op->Src, IROp, WasmSoftFloatUnaryOperation::ReducedTan, "F64TAN");
    return;
  }
  case IR::IROps::OP_F64F2XM1: {
    const auto* Op = Context.IR.GetOp<IR::IROp_F64F2XM1>(CodeNode);
    EmitUnary(Context, CodeNode, Op->Src, IROp, WasmSoftFloatUnaryOperation::ReducedF2XM1, "F64F2XM1");
    return;
  }
  case IR::IROps::OP_F64ATAN: {
    const auto* Op = Context.IR.GetOp<IR::IROp_F64ATAN>(CodeNode);
    EmitBinary(Context, CodeNode, Op->Src1, Op->Src2, IROp, WasmSoftFloatBinary::ReducedAtan, "F64ATAN");
    return;
  }
  case IR::IROps::OP_F64FPREM: {
    const auto* Op = Context.IR.GetOp<IR::IROp_F64FPREM>(CodeNode);
    EmitBinary(Context, CodeNode, Op->Src1, Op->Src2, IROp, WasmSoftFloatBinary::ReducedFprem, "F64FPREM");
    return;
  }
  case IR::IROps::OP_F64FPREM1: {
    const auto* Op = Context.IR.GetOp<IR::IROp_F64FPREM1>(CodeNode);
    EmitBinary(Context, CodeNode, Op->Src1, Op->Src2, IROp, WasmSoftFloatBinary::ReducedFprem1, "F64FPREM1");
    return;
  }
  case IR::IROps::OP_F64SCALE: {
    const auto* Op = Context.IR.GetOp<IR::IROp_F64SCALE>(CodeNode);
    EmitBinary(Context, CodeNode, Op->Src1, Op->Src2, IROp, WasmSoftFloatBinary::ReducedScale, "F64SCALE");
    return;
  }
  case IR::IROps::OP_F64FYL2X: {
    const auto* Op = Context.IR.GetOp<IR::IROp_F64FYL2X>(CodeNode);
    EmitBinary(Context, CodeNode, Op->Src, Op->Src2, IROp, WasmSoftFloatBinary::ReducedFyl2x, "F64FYL2X");
    return;
  }
  case IR::IROps::OP_F64FYL2XP1: {
    const auto* Op = Context.IR.GetOp<IR::IROp_F64FYL2XP1>(CodeNode);
    EmitBinary(Context, CodeNode, Op->Src, Op->Src2, IROp, WasmSoftFloatBinary::ReducedFyl2xp1, "F64FYL2XP1");
    return;
  }
  case IR::IROps::OP_F64SINCOS: EmitSinCos(Context, CodeNode); return;
  default: EmitUnsupported(IROp); return;
  }
}
} // namespace FEXCore::CPU::Wasm64
