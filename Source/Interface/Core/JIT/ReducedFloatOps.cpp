// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include "FEXWasm/SoftFloat.h"
#include "FEXWasm/SoftFloatUnary.h"

#include <array>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr std::array<uint8_t, 16> Low64Mask {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
  constexpr std::array<uint8_t, 16> ZeroVector {};

  uint32_t RequireFPRDestination(IR::PhysicalRegister Destination, const char* Operation) {
    Require(Destination.AsRegClass() == IR::RegClass::FPR || Destination.AsRegClass() == IR::RegClass::FPRFixed,
            "Wasm64 {} result must use an allocated or fixed FPR local", Operation);
    return LocalForRegister(Destination);
  }

  void RequireUnaryImport(const LoweringContext& Context, const char* Operation) {
    Require(Context.SystemImports != nullptr, "Wasm64 {} has no system import table", Operation);
    Require(Context.SystemImports->SoftFloatUnary.has_value(), "Wasm64 {} has no reduced x87 unary import", Operation);
  }

  void RequireBinaryImport(const LoweringContext& Context, const char* Operation) {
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
    EmitMaterializeGuestRegisters(Function, Context.UsedRegisters);
    EmitPublishGuestRIP(Function);
    EmitBeginForeignCall(Function);
    Function.LocalGet(WasmStateParameter);
    Function.I32Const(static_cast<int32_t>(Operation));
    Function.LocalGet(InputLocal);
    Function.Call(*Context.SystemImports->SoftFloatUnary);
    Function.LocalSet(ResultLocal);
    EmitFinishForeignCall(Function, Context.UsedRegisters);
  }

  void EmitBinaryCall(LoweringContext& Context, WasmSoftFloatBinary Operation) {
    auto& Function = Context.Function;
    EmitMaterializeGuestRegisters(Function, Context.UsedRegisters);
    EmitPublishGuestRIP(Function);
    EmitBeginForeignCall(Function);
    Function.LocalGet(WasmStateParameter);
    Function.I32Const(static_cast<int32_t>(Operation));
    Function.LocalGet(WasmSystemVectorLocal);
    Function.LocalGet(WasmSecondaryVectorLocal);
    Function.Call(*Context.SystemImports->SoftFloatBinary);
    Function.LocalSet(WasmSystemVectorLocal);
    EmitFinishForeignCall(Function, Context.UsedRegisters);
  }

  void EmitStoreReducedResult(LoweringContext& Context, uint32_t DestinationLocal, uint32_t ResultLocal) {
    auto& Function = Context.Function;
    Function.LocalGet(ResultLocal);
    Function.V128Const(Low64Mask);
    Function.V128And();
    Function.LocalSet(DestinationLocal);
  }

  void EmitStoreScalarF64Result(LoweringContext& Context, uint32_t DestinationLocal, uint32_t BitsLocal) {
    auto& Function = Context.Function;
    Function.V128Const(ZeroVector);
    Function.LocalGet(BitsLocal);
    Require(Function.I64x2ReplaceLane(0), "Wasm64 reduced x87 could not restore an f64 result lane");
    Function.LocalSet(DestinationLocal);
  }

  void EmitUnary(LoweringContext& Context, IR::Ref CodeNode, IR::OrderedNodeWrapper Source, const IR::IROp_Header* IROp,
                 WasmSoftFloatUnaryOperation Operation, const char* Name) {
    Require(IROp->Size == IR::OpSize::i64Bit, "Wasm64 {} requires a 64-bit result", Name);
    RequireUnaryImport(Context, Name);
    const uint32_t DestinationLocal = RequireFPRDestination(IR::PhysicalRegister(CodeNode), Name);

    // Preserve the scalar before the helper materializes guest state; the
    // helper consumes only the low f64 lane and returns zero in the high lane.
    EmitLow64FPRValue(Context, Source);
    Context.Function.LocalSet(WasmSystemVectorLocal);
    EmitUnaryCall(Context, Operation, WasmSystemVectorLocal, WasmSystemVectorLocal);
    EmitStoreReducedResult(Context, DestinationLocal, WasmSystemVectorLocal);
  }

  void EmitBinary(LoweringContext& Context, IR::Ref CodeNode, IR::OrderedNodeWrapper Src1, IR::OrderedNodeWrapper Src2,
                  const IR::IROp_Header* IROp, WasmSoftFloatBinary Operation, const char* Name) {
    Require(IROp->Size == IR::OpSize::i64Bit, "Wasm64 {} requires a 64-bit result", Name);
    RequireBinaryImport(Context, Name);
    const uint32_t DestinationLocal = RequireFPRDestination(IR::PhysicalRegister(CodeNode), Name);

    // Snapshot both operands before materializing guest state or writing the
    // destination, which may alias either source after register allocation.
    EmitLow64FPRValue(Context, Src1);
    Context.Function.LocalSet(WasmSystemVectorLocal);
    EmitLow64FPRValue(Context, Src2);
    Context.Function.LocalSet(WasmSecondaryVectorLocal);
    EmitBinaryCall(Context, Operation);
    EmitStoreReducedResult(Context, DestinationLocal, WasmSystemVectorLocal);
  }

  void EmitSinCos(LoweringContext& Context, IR::Ref CodeNode) {
    constexpr const char* OperationName = "F64SINCOS";
    Require(Context.IR.GetOp<IR::IROp_Header>(CodeNode)->Size == IR::OpSize::i64Bit, "Wasm64 F64SINCOS requires a 64-bit result");
    RequireUnaryImport(Context, OperationName);
    const auto* Op = Context.IR.GetOp<IR::IROp_F64SINCOS>(CodeNode);
    const uint32_t SinDestination = RequireFPRDestination(IR::PhysicalRegister(Op->OutSin), OperationName);
    const uint32_t CosDestination = RequireFPRDestination(IR::PhysicalRegister(Op->OutCos), OperationName);

    // The helper returns {sin, cos} in the two f64 lanes. Preserve both scalar
    // outputs before writing either post-RA destination, which may alias Src.
    auto& Function = Context.Function;
    EmitLow64FPRValue(Context, Op->Src);
    Function.LocalSet(WasmSystemVectorLocal);

    EmitUnaryCall(Context, WasmSoftFloatUnaryOperation::ReducedSinCos, WasmSystemVectorLocal, WasmSystemVectorLocal);
    Function.LocalGet(WasmSystemVectorLocal);
    Require(Function.I64x2ExtractLane(0), "Wasm64 F64SINCOS could not extract the sine result");
    Function.LocalSet(WasmScratchLocal0);
    Function.LocalGet(WasmSystemVectorLocal);
    Require(Function.I64x2ExtractLane(1), "Wasm64 F64SINCOS could not extract the cosine result");
    Function.LocalSet(WasmScratchLocal1);

    EmitStoreScalarF64Result(Context, SinDestination, WasmScratchLocal0);
    EmitStoreScalarF64Result(Context, CosDestination, WasmScratchLocal1);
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
