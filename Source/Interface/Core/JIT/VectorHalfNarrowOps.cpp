// SPDX-License-Identifier: MIT
#include "IRCompiler.h"
#include "SSEExceptionOps.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace FEXCore::CPU::Wasm64 {
namespace {
  constexpr uint32_t MXCSROffset = offsetof(FEXCore::Core::CpuStateFrame, State.mxcsr);
  constexpr uint32_t SingleToHalfDirection = 1;

  uint32_t VectorHalfNarrowDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    if (Destination.AsRegClass() == IR::RegClass::FPR) {
      Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 F32-to-F16 destination FPR {} is out of range", Destination.Reg);
    } else if (Destination.AsRegClass() == IR::RegClass::FPRFixed) {
      Require(Destination.Reg < Wasm64FixedFPRCount, "Wasm64 F32-to-F16 fixed destination FPR {} is out of range", Destination.Reg);
    } else {
      Require(false, "Wasm64 F32-to-F16 result must use an allocated or fixed FPR local");
    }
    return LocalForRegister(Destination);
  }

  uint32_t RequireHalfConvertImport(LoweringContext& Context) {
    Require(Context.SystemImports != nullptr, "Wasm64 F32-to-F16 conversion has no system import table");
    Require(Context.SystemImports->SSEHalfConvert.has_value(), "Wasm64 F32-to-F16 conversion has no SSE half-conversion import");
    return *Context.SystemImports->SSEHalfConvert;
  }

  void ValidateF32Vector(const IR::IRListView& IR, IR::OrderedNodeWrapper Source, const char* Operation) {
    Require(!Source.IsInvalid(), "Wasm64 {} source vector is invalid", Operation);
    const uint32_t SourceBytes = Source.IsImmediate() ? 16 : static_cast<uint8_t>(IR.GetOp<IR::IROp_Header>(Source)->Size);
    Require(SourceBytes == 16, "Wasm64 {} source must be a 128-bit vector (got {} bytes)", Operation, SourceBytes);
  }

  void EmitFilterHalfNarrowFlags(CodeEmitter::FunctionEmitter& Function) {
    // Select the highest-priority newly raised, unmasked exception once for
    // the whole packed instruction. The helper returns raw per-lane flags, so
    // do this after OR-aggregating every lane's result.
    // Cross-lane priority suppression applies to operand exceptions (IE, DE, ZE).
    // Result exceptions (OE, UE) are already priority-filtered per lane inside
    // WafexSSEHalfConvert, so other lanes' sticky PE flags remain visible.
    for (uint32_t Priority = 0; Priority < 3; ++Priority) {
      const uint64_t HigherOrEqualFlags = (uint64_t {1} << (Priority + 1)) - 1;
      Function.LocalGet(WasmArithmeticResultLocal);
      Function.LocalGet(WasmScratchLocal2);
      Function.I64Const(0x3fU << 7);
      Function.I64And();
      Function.I64Const(7);
      Function.I64ShrU();
      Function.I64Const(0x3f);
      Function.I64Xor();
      Function.I64And();
      Function.I64Const(static_cast<int64_t>(HigherOrEqualFlags));
      Function.I64And();
      Function.I64Eqz();
      Function.I32Eqz();
      Function.If();
      Function.LocalGet(WasmArithmeticResultLocal);
      Function.I64Const(static_cast<int64_t>(HigherOrEqualFlags));
      Function.I64And();
      Function.LocalSet(WasmArithmeticResultLocal);
      Function.End();
    }
  }

  void EmitConvertF32Lane(LoweringContext& Context, uint32_t Import, const IR::IROp_WasmFToHalf* Op, uint32_t Lane) {
    auto& Function = Context.Function;
    const bool IsHighSource = Lane >= 4;
    const IR::OrderedNodeWrapper Source = IsHighSource ? Op->VectorHigh : Op->VectorLow;

    Function.LocalGet(WasmStateParameter);
    Function.I32Const(SingleToHalfDirection);
    Function.LocalGet(WasmScratchLocal1);
    Function.I32WrapI64();
    EmitFPRValue(Function, Context.IR, Source);
    Require(Function.I32x4ExtractLane(static_cast<uint8_t>(Lane & 3)), "Wasm64 could not extract F32-to-F16 source lane {}", Lane);
    Function.I64ExtendI32U();
    Context.CallImport(Import);
    Function.LocalSet(WasmMemoryVectorLocal);

    // The leaf helper ORs this lane's flags into MXCSR. Restore the original
    // snapshot before the next lane so all lanes observe identical controls
    // and exception flags remain instruction-local until aggregation.
    Function.LocalGet(WasmStateParameter);
    Function.LocalGet(WasmScratchLocal2);
    Require(Function.I64Store32(MXCSROffset, 2), "Wasm64 could not restore MXCSR between F32-to-F16 lanes");

    Function.LocalGet(WasmMemoryVectorLocal);
    Require(Function.I64x2ExtractLane(0), "Wasm64 could not extract F32-to-F16 result bits");
    Function.LocalSet(WasmScratchLocal0);
    Function.LocalGet(WasmMemoryVectorLocal);
    Require(Function.I64x2ExtractLane(1), "Wasm64 could not extract F32-to-F16 flags");
    Function.LocalSet(WasmForeignGenerationLocal);
    Function.LocalGet(WasmArithmeticResultLocal);
    Function.LocalGet(WasmForeignGenerationLocal);
    Function.I64Or();
    Function.LocalSet(WasmArithmeticResultLocal);

    Function.LocalGet(WasmSystemVectorLocal);
    Function.LocalGet(WasmScratchLocal0);
    Function.I32WrapI64();
    Require(Function.I16x8ReplaceLane(static_cast<uint8_t>(Lane)), "Wasm64 could not insert F32-to-F16 result lane {}", Lane);
    Function.LocalSet(WasmSystemVectorLocal);
  }
} // namespace

void EmitVectorHalfNarrow(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp->Size == IR::OpSize::i128Bit && IROp->ElementSize == IR::OpSize::i16Bit, "Wasm64 WasmFToHalf requires an i128 result with "
                                                                                        "i16 elements");
  const auto* Op = Context.IR.GetOp<IR::IROp_WasmFToHalf>(CodeNode);
  Require(Op->Lanes == 4 || Op->Lanes == 8, "Wasm64 WasmFToHalf supports four or eight lanes (got {})", Op->Lanes);
  Require(Op->RoundMode <= 4, "Wasm64 WasmFToHalf has invalid rounding mode {}", Op->RoundMode);
  ValidateF32Vector(Context.IR, Op->VectorLow, "WasmFToHalf low");
  ValidateF32Vector(Context.IR, Op->VectorHigh, "WasmFToHalf high");

  const uint32_t Import = RequireHalfConvertImport(Context);
  auto& Function = Context.Function;

  if (Context.FastMem != nullptr) {
    const int32_t Packed = static_cast<int32_t>((Op->Lanes & 0xFu) | ((Op->RoundMode & 0x7u) << 4));
    Function.LocalGet(WasmStateParameter);
    EmitFPRValue(Function, Context.IR, Op->VectorLow);
    EmitFPRValue(Function, Context.IR, Op->VectorHigh);
    Function.I32Const(Packed);
    Require(Context.EmitFastMemCall(WasmFastMemKind::VectorHalfNarrow, Import),
            "Wasm64 could not emit VectorHalfNarrow helper call");
    Function.LocalSet(WasmSystemVectorLocal);
    EmitSSEStoredFaultExitIf(Context);
    Function.LocalGet(WasmSystemVectorLocal);
    Function.LocalSet(VectorHalfNarrowDestinationLocal(CodeNode));
    return;
  }

  // Do not write the allocated result until every source lane has been read
  // and exception handling has completed. This keeps source/destination FPR
  // aliases safe. A four-lane conversion leaves the upper 64 result bits zero.
  Function.LocalGet(WasmStateParameter);
  Require(Function.I64Load32U(MXCSROffset, 2), "Wasm64 could not snapshot MXCSR before WasmFToHalf");
  Function.LocalSet(WasmScratchLocal2);

  if (Op->RoundMode == 4) {
    Function.LocalGet(WasmScratchLocal2);
    Function.I64Const(13);
    Function.I64ShrU();
    Function.I64Const(3);
    Function.I64And();
  } else {
    Function.I64Const(Op->RoundMode);
  }
  Function.LocalSet(WasmScratchLocal1);

  Function.I64Const(0);
  Function.LocalSet(WasmArithmeticResultLocal);
  Function.V128Const(std::array<uint8_t, 16> {});
  Function.LocalSet(WasmSystemVectorLocal);

  for (uint32_t Lane = 0; Lane < Op->Lanes; ++Lane) {
    EmitConvertF32Lane(Context, Import, Op, Lane);
  }

  EmitFilterHalfNarrowFlags(Function);
  Function.LocalGet(WasmStateParameter);
  Function.LocalGet(WasmScratchLocal2);
  Function.LocalGet(WasmArithmeticResultLocal);
  Function.I64Or();
  Require(Function.I64Store32(MXCSROffset, 2), "Wasm64 could not commit WasmFToHalf MXCSR flags");
  EmitSSEConversionExceptionIf(Context, WasmArithmeticResultLocal);

  Function.LocalGet(WasmSystemVectorLocal);
  Function.LocalSet(VectorHalfNarrowDestinationLocal(CodeNode));
}

__attribute__((minsize)) WasmCompiledInternalHelper BuildVectorHalfNarrowHelper(uint32_t FallbackLocalImport, bool UseMem32Table32) {
  CodeEmitter::FunctionType Type;
  Type.Params = {CodeEmitter::ValType::I64, CodeEmitter::ValType::V128, CodeEmitter::ValType::V128, CodeEmitter::ValType::I32};
  Type.Results = {CodeEmitter::ValType::V128};
  CodeEmitter::FunctionEmitter Fn(
    Type.Params,
    {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::V128,
     CodeEmitter::ValType::V128, CodeEmitter::ValType::I64, CodeEmitter::ValType::I64,
     CodeEmitter::ValType::I32, CodeEmitter::ValType::I32, CodeEmitter::ValType::I32, CodeEmitter::ValType::I64},
    UseMem32Table32 ? CodeEmitter::FunctionEmitter::LocalLayout::FirstUse : CodeEmitter::FunctionEmitter::LocalLayout::Declared);
  if (UseMem32Table32) {
    Fn.SetAddressMode(CodeEmitter::ModuleConfig {CodeEmitter::TableIndexWidth::I32, CodeEmitter::MemoryAddressWidth::I32});
  }
  constexpr uint32_t State = 0, VecLo = 1, VecHi = 2, Packed = 3;
  constexpr uint32_t OrigMx = 4, Rc = 5, Agg = 6, Res = 7, ImpRet = 8, TmpBits = 9, TmpFlags = 10;
  constexpr uint32_t MxTmp = 11, UnmTmp = 12, PendTmp = 13, FaultTmp = 14;

  Fn.LocalGet(State);
  Require(Fn.I64Load32U(MXCSROffset, 2), "Wasm64 VectorHalfNarrow helper snapshot MXCSR");
  Fn.LocalSet(OrigMx);

  // Extract round mode (bits 4..6); 4 means use MXCSR.RC (bits 13..14).
  Fn.LocalGet(Packed);
  Fn.I32Const(4);
  Fn.I32ShrU();
  Fn.I32Const(7);
  Fn.I32And();
  Fn.I64ExtendI32U();
  Fn.LocalTee(Rc);
  Fn.I64Const(4);
  Fn.I64Eq();
  Fn.If();
  Fn.LocalGet(OrigMx);
  Fn.I64Const(13);
  Fn.I64ShrU();
  Fn.I64Const(3);
  Fn.I64And();
  Fn.LocalSet(Rc);
  Fn.End();

  Fn.I64Const(0);
  Fn.LocalSet(Agg);
  Fn.V128Const(std::array<uint8_t, 16> {});
  Fn.LocalSet(Res);

  auto EmitLane = [&](uint32_t SrcVec, uint32_t Lane) {
    Fn.LocalGet(State);
    Fn.I32Const(SingleToHalfDirection);
    Fn.LocalGet(Rc);
    Fn.I32WrapI64();
    Fn.LocalGet(SrcVec);
    Require(Fn.I32x4ExtractLane(static_cast<uint8_t>(Lane & 3)), "Wasm64 VectorHalfNarrow helper extract lane {}", Lane);
    Fn.I64ExtendI32U();
    Fn.Call(FallbackLocalImport);
    Fn.LocalSet(ImpRet);

    Fn.LocalGet(State);
    Fn.LocalGet(OrigMx);
    Require(Fn.I64Store32(MXCSROffset, 2), "Wasm64 VectorHalfNarrow helper restore MXCSR");

    Fn.LocalGet(ImpRet);
    Require(Fn.I64x2ExtractLane(0), "Wasm64 VectorHalfNarrow helper extract result");
    Fn.LocalSet(TmpBits);
    Fn.LocalGet(ImpRet);
    Require(Fn.I64x2ExtractLane(1), "Wasm64 VectorHalfNarrow helper extract flags");
    Fn.LocalSet(TmpFlags);
    Fn.LocalGet(Agg);
    Fn.LocalGet(TmpFlags);
    Fn.I64Or();
    Fn.LocalSet(Agg);

    Fn.LocalGet(Res);
    Fn.LocalGet(TmpBits);
    Fn.I32WrapI64();
    Require(Fn.I16x8ReplaceLane(static_cast<uint8_t>(Lane)), "Wasm64 VectorHalfNarrow helper insert lane {}", Lane);
    Fn.LocalSet(Res);
  };

  for (uint32_t Lane = 0; Lane < 4; ++Lane) {
    EmitLane(VecLo, Lane);
  }
  Fn.LocalGet(Packed);
  Fn.I32Const(15);
  Fn.I32And();
  Fn.I32Const(4);
  Fn.I32GtU();
  Fn.If();
  for (uint32_t Lane = 4; Lane < 8; ++Lane) {
    EmitLane(VecHi, Lane);
  }
  Fn.End();

  // Cross-lane priority suppression applies to operand exceptions (IE, DE, ZE);
  // per-lane OE/UE priority is already applied by WafexSSEHalfConvert.
  for (uint32_t Priority = 0; Priority < 3; ++Priority) {
    const uint64_t HigherOrEqualFlags = (uint64_t {1} << (Priority + 1)) - 1;
    Fn.LocalGet(Agg);
    Fn.LocalGet(OrigMx);
    Fn.I64Const(0x3fU << 7);
    Fn.I64And();
    Fn.I64Const(7);
    Fn.I64ShrU();
    Fn.I64Const(0x3f);
    Fn.I64Xor();
    Fn.I64And();
    Fn.I64Const(static_cast<int64_t>(HigherOrEqualFlags));
    Fn.I64And();
    Fn.I64Eqz();
    Fn.I32Eqz();
    Fn.If();
    Fn.LocalGet(Agg);
    Fn.I64Const(static_cast<int64_t>(HigherOrEqualFlags));
    Fn.I64And();
    Fn.LocalSet(Agg);
    Fn.End();
  }

  Fn.LocalGet(State);
  Fn.LocalGet(OrigMx);
  Fn.LocalGet(Agg);
  Fn.I64Or();
  Require(Fn.I64Store32(MXCSROffset, 2), "Wasm64 VectorHalfNarrow helper commit MXCSR");
  EmitSSECheckAndStoreFault(Fn, State, Agg, MxTmp, UnmTmp, PendTmp, FaultTmp, true);

  Fn.LocalGet(Res);
  Fn.Return();
  const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
  return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
}
} // namespace FEXCore::CPU::Wasm64
