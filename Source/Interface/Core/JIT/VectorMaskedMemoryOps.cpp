// SPDX-License-Identifier: MIT
#include "IRCompiler.h"

#include <cstdint>
#include <optional>

namespace FEXCore::CPU::Wasm64 {
namespace {
  uint32_t VectorSourceBitWidth(const IR::IRListView& IR, IR::OrderedNodeWrapper Value, const char* Operation, const char* OperandName) {
    Require(!Value.IsInvalid(), "Wasm64 {} received an invalid {} operand", Operation, OperandName);
    if (Value.IsImmediate()) {
      // Physical FPR references have no IR header size and use the full local.
      return 128;
    }

    const uint32_t Width = IR::OpSizeAsBits(IR.GetOp<IR::IROp_Header>(Value)->Size);
    Require(Width == 128, "Wasm64 {} {} operand must be a 128-bit vector (got {} bits)", Operation, OperandName, Width);
    return Width;
  }

  std::optional<uint32_t> VectorDestinationLocal(IR::Ref CodeNode) {
    const IR::PhysicalRegister Destination {CodeNode};
    if (Destination.IsInvalid()) {
      Require(CodeNode->GetUses() == 0, "Wasm64 masked load has an unallocated result with {} live uses", CodeNode->GetUses());
      return std::nullopt;
    }
    if (Destination.AsRegClass() == IR::RegClass::FPR) {
      Require(Destination.Reg < WasmFPRLocalCount, "Wasm64 masked load result FPR {} is out of range", Destination.Reg);
    } else if (Destination.AsRegClass() == IR::RegClass::FPRFixed) {
      Require(Destination.Reg < Wasm64FixedFPRCount, "Wasm64 masked load fixed FPR {} is out of range", Destination.Reg);
    } else {
      Require(false, "Wasm64 masked load result must use an allocated or fixed FPR local");
    }
    return LocalForRegister(Destination);
  }

  void EmitMaskActiveCondition(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Mask,
                               uint32_t ElementWidth, uint8_t Lane) {
    EmitFPRValue(Function, IR, Mask);
    if (ElementWidth == 32) {
      Require(Function.I32x4ExtractLane(Lane), "Wasm64 masked vector access could not extract i32 mask lane {}", Lane);
      Function.I32Const(31);
      Function.I32ShrU();
      return;
    }

    Require(Function.I64x2ExtractLane(Lane), "Wasm64 masked vector access could not extract i64 mask lane {}", Lane);
    Function.I64Const(63);
    Function.I64ShrU();
    Function.I64Eqz();
    Function.I32Eqz();
  }

  void EmitAddress(CodeEmitter::FunctionEmitter& Function, const IR::IRListView& IR, IR::OrderedNodeWrapper Addr, IR::OrderedNodeWrapper Offset,
                   IR::MemOffsetType OffsetType, uint8_t OffsetScale, uint32_t Lane, uint32_t ElementBytes, uint64_t GuestEntry) {
    EmitMemoryAddress(Function, IR, Addr, Offset, OffsetType, OffsetScale, GuestEntry);
    const uint32_t ByteOffset = Lane * ElementBytes;
    if (ByteOffset != 0) {
      Function.I64Const(ByteOffset);
      Function.I64Add();
    }
  }

  void EmitExtractDataLane(CodeEmitter::FunctionEmitter& Function, uint32_t ElementWidth, uint8_t Lane) {
    if (ElementWidth == 32) {
      Require(Function.I32x4ExtractLane(Lane), "Wasm64 masked vector store could not extract i32 data lane {}", Lane);
      Function.I64ExtendI32U();
    } else {
      Require(Function.I64x2ExtractLane(Lane), "Wasm64 masked vector store could not extract i64 data lane {}", Lane);
    }
  }

  void EmitReplaceDataLane(CodeEmitter::FunctionEmitter& Function, uint32_t ElementWidth, uint8_t Lane) {
    if (ElementWidth == 32) {
      Function.I32WrapI64();
      Require(Function.I32x4ReplaceLane(Lane), "Wasm64 masked vector load could not replace i32 data lane {}", Lane);
    } else {
      Require(Function.I64x2ReplaceLane(Lane), "Wasm64 masked vector load could not replace i64 data lane {}", Lane);
    }
  }

  void EmitMaskedVectorLoad(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp, IR::OrderedNodeWrapper Mask,
                            IR::OrderedNodeWrapper Addr, IR::OrderedNodeWrapper Offset, IR::MemOffsetType OffsetType, uint8_t OffsetScale,
                            bool DeferLoadCommit, std::optional<uint32_t>* OutDeferredDst) {
    VectorSourceBitWidth(Context.IR, Mask, "VLoadVectorMasked", "mask");
    const std::optional<uint32_t> DestinationLocal = VectorDestinationLocal(CodeNode);
    const uint32_t ElementWidth = IR::OpSizeAsBits(IROp->ElementSize);
    const uint32_t ElementBytes = ElementWidth / 8;
    const uint32_t LaneCount = 128 / ElementWidth;

    if (Context.FastMem != nullptr && Context.SystemImports && Context.SystemImports->MemoryLoad.has_value()) {
      Context.HasLastSnapshotLocation = false;
      Context.Function.LocalGet(WasmStateParameter);
      EmitMemoryAddress(Context.Function, Context.IR, Addr, Offset, OffsetType, OffsetScale, Context.GuestEntry);
      EmitFPRValue(Context.Function, Context.IR, Mask);
      Context.Function.I32Const(static_cast<int32_t>(ElementWidth));
      Require(Context.EmitFastMemCall(WasmFastMemKind::VectorMaskedLoad, *Context.SystemImports->MemoryLoad),
              "Wasm64 could not emit VectorMaskedLoad helper call");
      Context.Function.LocalSet(WasmSystemVectorLocal);
      EmitGuestMemoryFaultCheck(Context, true);
      Context.HasLastSnapshotLocation = false;
      if (DestinationLocal) {
        Context.Function.LocalGet(WasmSystemVectorLocal);
        if (DeferLoadCommit && OutDeferredDst != nullptr) {
          Context.Function.LocalSet(WasmSecondaryVectorLocal);
          *OutDeferredDst = *DestinationLocal;
        } else {
          Context.Function.LocalSet(*DestinationLocal);
        }
      }
      return;
    }

    // Masked-off load lanes are zero and must not access their address. Keep
    // the partial result in a local because the void Wasm if-block cannot
    // consume a value from below its block entry stack height.
    Context.Function.V128Const({});
    Context.Function.LocalSet(WasmSystemVectorLocal);
    for (uint32_t Index = 0; Index < LaneCount; ++Index) {
      const auto Lane = static_cast<uint8_t>(Index);
      EmitMaskActiveCondition(Context.Function, Context.IR, Mask, ElementWidth, Lane);
      Context.Function.If();
      Context.HasLastSnapshotLocation = false;
      Context.Function.LocalGet(WasmSystemVectorLocal);
      EmitAddress(Context.Function, Context.IR, Addr, Offset, OffsetType, OffsetScale, Index, ElementBytes, Context.GuestEntry);
      EmitGuestMemoryLoad(Context, IROp->ElementSize);
      EmitReplaceDataLane(Context.Function, ElementWidth, Lane);
      Context.Function.LocalSet(WasmSystemVectorLocal);
      Context.Function.End();
      Context.HasLastSnapshotLocation = false;
    }
    if (DestinationLocal) {
      Context.Function.LocalGet(WasmSystemVectorLocal);
      if (DeferLoadCommit && OutDeferredDst != nullptr) {
        // Stage the low 128-bit result of a paired 256-bit masked load so a
        // fault in the high half leaves the destination register untouched.
        Context.Function.LocalSet(WasmSecondaryVectorLocal);
        *OutDeferredDst = *DestinationLocal;
      } else {
        Context.Function.LocalSet(*DestinationLocal);
      }
    }
  }

} // namespace

void EmitVectorMaskedStoreProbeReset(LoweringContext& Context) {
  auto& F = Context.Function;
  F.I64Const(0);
  F.LocalSet(WasmScratchLocal0); // hasActive
  F.I64Const(0);
  F.LocalSet(WasmScratchLocal1); // minAddr
  F.I64Const(0);
  F.LocalSet(WasmScratchLocal2); // maxLast (inclusive end byte)
}

void EmitVectorMaskedStoreProbeAccum(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp) {
  Require(IROp != nullptr && IROp->Op == IR::IROps::OP_VSTOREVECTORMASKED, "Wasm64 masked store probe expects VStoreVectorMasked");
  Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 masked store probe supports only 128-bit vectors");
  Require(IROp->ElementSize == IR::OpSize::i32Bit || IROp->ElementSize == IR::OpSize::i64Bit,
          "Wasm64 masked store probe supports only 32/64-bit lanes");
  const auto* Op = Context.IR.GetOp<IR::IROp_VStoreVectorMasked>(CodeNode);
  Require(Op != nullptr, "Wasm64 VStoreVectorMasked missing payload");
  VectorSourceBitWidth(Context.IR, Op->Mask, "VStoreVectorMasked", "mask");

  const uint32_t ElementWidth = IR::OpSizeAsBits(IROp->ElementSize);
  const uint32_t ElementBytes = ElementWidth / 8;
  const uint32_t LaneCount = 128 / ElementWidth;
  auto& F = Context.Function;

  for (uint32_t Index = 0; Index < LaneCount; ++Index) {
    const auto Lane = static_cast<uint8_t>(Index);
    EmitMaskActiveCondition(F, Context.IR, Op->Mask, ElementWidth, Lane);
    F.If();
    EmitAddress(F, Context.IR, Op->Addr, Op->Offset, Op->OffsetType, Op->OffsetScale, Index, ElementBytes, Context.GuestEntry);
    F.LocalSet(WasmMemoryResultLocal); // laneAddr
    F.LocalGet(WasmScratchLocal0);
    F.I64Eqz();
    F.If();
      F.LocalGet(WasmMemoryResultLocal);
      F.LocalSet(WasmScratchLocal1); // minAddr = laneAddr
      F.LocalGet(WasmMemoryResultLocal);
      F.I64Const(static_cast<int64_t>(ElementBytes - 1u));
      F.I64Add();
      F.LocalSet(WasmScratchLocal2); // maxLast = laneAddr + ElementBytes - 1
      F.I64Const(1);
      F.LocalSet(WasmScratchLocal0); // hasActive = 1
    F.Else();
      F.LocalGet(WasmMemoryResultLocal);
      F.LocalGet(WasmScratchLocal1);
      F.I64LtU();
      F.If();
        F.LocalGet(WasmMemoryResultLocal);
        F.LocalSet(WasmScratchLocal1);
      F.End();
      F.LocalGet(WasmMemoryResultLocal);
      F.I64Const(static_cast<int64_t>(ElementBytes - 1u));
      F.I64Add();
      F.LocalTee(WasmMemoryResultLocal);
      F.LocalGet(WasmScratchLocal2);
      F.I64GtU();
      F.If();
        F.LocalGet(WasmMemoryResultLocal);
        F.LocalSet(WasmScratchLocal2);
      F.End();
    F.End();
    F.End();
  }
}

void EmitVectorMaskedStoreProbeCheck(LoweringContext& Context) {
  auto& F = Context.Function;
  const bool MTrack = Context.SystemImports != nullptr &&
                      Context.SystemImports->ExternalMMMTrackEnabled;
  F.LocalGet(WasmScratchLocal0);
  F.I64Eqz();
  F.I32Eqz();
  F.If();
    if (MTrack) {
      // A masked instruction can commit several lanes. Preflight their full
      // active-lane envelope before the first lane store, including same-page
      // envelopes, so a guarded RETRY/REJECT cannot leave a partial vector.
      F.LocalGet(WasmScratchLocal2);
      F.LocalGet(WasmScratchLocal1);
      F.I64Sub();
      F.I64Const(1);
      F.I64Add();
      F.LocalTee(WasmScratchLocal0);
      F.I64Const(9);
      F.I64LtU();
      F.If();
        F.I64Const(9);
        F.LocalSet(WasmScratchLocal0);
        // StoreSlow's zero-write probe accepts widths above 8. If the actual
        // envelope is same-page, move the 9-byte probe left so it still covers
        // every active byte without spuriously probing the next page.
        F.LocalGet(WasmScratchLocal1);
        F.I64Const(~4095LL);
        F.I64And();
        F.LocalGet(WasmScratchLocal2);
        F.I64Const(~4095LL);
        F.I64And();
        F.I64Eq();
        F.If();
          F.LocalGet(WasmScratchLocal2);
          F.I64Const(4095);
          F.I64And();
          F.I64Const(8);
          F.I64LtU();
          F.If();
            F.LocalGet(WasmScratchLocal2);
            F.I64Const(~4095LL);
            F.I64And();
          F.Else();
            F.LocalGet(WasmScratchLocal2);
            F.I64Const(8);
            F.I64Sub();
          F.End();
          F.LocalSet(WasmScratchLocal1);
        F.End();
      F.End();
      F.LocalGet(WasmScratchLocal1);
      F.LocalGet(WasmScratchLocal0);
      EmitWideStoreSpanPreProbeDynamic(Context);
    } else {
      // Keep the default-off path byte-identical: only pre-probe the active
      // lane envelope when it crosses a 4 KiB page boundary.
      F.LocalGet(WasmScratchLocal1); // minAddr
      F.LocalGet(WasmScratchLocal2); // maxLast
      F.I64Xor();
      F.I64Const(~4095LL);
      F.I64And();
      F.I64Eqz();
      F.I32Eqz();
      F.IfUnlikely();
        F.LocalGet(WasmScratchLocal2);
        F.LocalGet(WasmScratchLocal1);
        F.I64Sub();
        F.I64Const(1);
        F.I64Add();
        F.LocalTee(WasmScratchLocal0);
        F.I64Const(9);
        F.I64LtU();
        F.If();
          F.I64Const(9);
          F.LocalSet(WasmScratchLocal0);
        F.End();
        F.LocalGet(WasmScratchLocal1);
        F.LocalGet(WasmScratchLocal0);
        EmitWideStoreSpanPreProbeDynamic(Context);
      F.End();
    }
  F.End();
}

void EmitVectorMaskedMemory(LoweringContext& Context, IR::Ref CodeNode, const IR::IROp_Header* IROp,
                            bool DeferLoadCommit, std::optional<uint32_t>* OutDeferredDst) {
  Require(IROp != nullptr, "Wasm64 masked vector memory received null IR op");
  Require(IROp->Size == IR::OpSize::i128Bit, "Wasm64 masked vector memory supports only 128-bit vectors");
  Require(IROp->ElementSize == IR::OpSize::i32Bit || IROp->ElementSize == IR::OpSize::i64Bit, "Wasm64 masked vector memory supports only "
                                                                                              "32/64-bit lanes");
  const uint32_t ElementWidth = IR::OpSizeAsBits(IROp->ElementSize);
  const uint32_t ElementBytes = ElementWidth / 8;
  const uint32_t LaneCount = 128 / ElementWidth;

  switch (IROp->Op) {
  case IR::IROps::OP_VLOADVECTORMASKED: {
    const auto* Op = Context.IR.GetOp<IR::IROp_VLoadVectorMasked>(CodeNode);
    Require(Op != nullptr, "Wasm64 VLoadVectorMasked missing payload");
    EmitMaskedVectorLoad(Context, CodeNode, IROp, Op->Mask, Op->Addr, Op->Offset, Op->OffsetType, Op->OffsetScale,
                         DeferLoadCommit, OutDeferredDst);
    return;
  }
  case IR::IROps::OP_WASMLOADVECTORMASKED: {
    const auto* Op = Context.IR.GetOp<IR::IROp_WasmLoadVectorMasked>(CodeNode);
    Require(Op != nullptr, "Wasm64 WasmLoadVectorMasked missing payload");
    EmitMaskedVectorLoad(Context, CodeNode, IROp, Op->Mask, Op->Addr, Op->Offset, Op->OffsetType, Op->OffsetScale,
                         DeferLoadCommit, OutDeferredDst);
    return;
  }
  case IR::IROps::OP_VSTOREVECTORMASKED: {
    const auto* Op = Context.IR.GetOp<IR::IROp_VStoreVectorMasked>(CodeNode);
    Require(Op != nullptr, "Wasm64 VStoreVectorMasked missing payload");
    VectorSourceBitWidth(Context.IR, Op->Mask, "VStoreVectorMasked", "mask");
    VectorSourceBitWidth(Context.IR, Op->Data, "VStoreVectorMasked", "data");

    if (Context.FastMem != nullptr && Context.SystemImports && Context.SystemImports->MemoryStore.has_value()) {
      Context.HasLastSnapshotLocation = false;
      Context.Function.LocalGet(WasmStateParameter);
      EmitMemoryAddress(Context.Function, Context.IR, Op->Addr, Op->Offset, Op->OffsetType, Op->OffsetScale, Context.GuestEntry);
      EmitFPRValue(Context.Function, Context.IR, Op->Mask);
      EmitFPRValue(Context.Function, Context.IR, Op->Data);
      Context.Function.I32Const(static_cast<int32_t>(ElementWidth));
      Require(Context.EmitFastMemCall(WasmFastMemKind::VectorMaskedStore, *Context.SystemImports->MemoryStore),
              "Wasm64 could not emit VectorMaskedStore helper call");
      EmitGuestMemoryFaultCheck(Context, true);
      Context.HasLastSnapshotLocation = false;
      return;
    }

    for (uint32_t Index = 0; Index < LaneCount; ++Index) {
      const auto Lane = static_cast<uint8_t>(Index);
      EmitMaskActiveCondition(Context.Function, Context.IR, Op->Mask, ElementWidth, Lane);
      Context.Function.If();
      Context.HasLastSnapshotLocation = false;
      EmitAddress(Context.Function, Context.IR, Op->Addr, Op->Offset, Op->OffsetType, Op->OffsetScale, Index, ElementBytes, Context.GuestEntry);
      EmitFPRValue(Context.Function, Context.IR, Op->Data);
      EmitExtractDataLane(Context.Function, ElementWidth, Lane);
      EmitGuestMemoryStore(Context, IROp->ElementSize);
      Context.Function.End();
      Context.HasLastSnapshotLocation = false;
    }
    return;
  }
  default: EmitUnsupported(IROp); return;
  }
}

__attribute__((minsize)) WasmCompiledInternalHelper BuildVectorMaskedLoadHelper(uint32_t FallbackLocalImport, bool UseMem32Table32) {
  CodeEmitter::FunctionType Type;
  Type.Params = {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::V128, CodeEmitter::ValType::I32};
  Type.Results = {CodeEmitter::ValType::V128};
  CodeEmitter::FunctionEmitter Fn(
    Type.Params,
    {CodeEmitter::ValType::V128, CodeEmitter::ValType::I64},
    UseMem32Table32 ? CodeEmitter::FunctionEmitter::LocalLayout::FirstUse : CodeEmitter::FunctionEmitter::LocalLayout::Declared);
  if (UseMem32Table32) {
    Fn.SetAddressMode(CodeEmitter::ModuleConfig {CodeEmitter::TableIndexWidth::I32, CodeEmitter::MemoryAddressWidth::I32});
  }
  constexpr uint32_t State = 0, BaseAddr = 1, Mask = 2, ElemWidth = 3, Acc = 4, Val = 5;
  constexpr uint32_t FaultFlagOffset = offsetof(FEXCore::Core::CpuStateFrame, SynchronousFaultData) +
                                       offsetof(FEXCore::Core::CpuStateFrame::SynchronousFaultDataStruct, FaultToTopAndGeneratedException);

  Fn.V128Const({});
  Fn.LocalSet(Acc);

  Fn.LocalGet(ElemWidth);
  Fn.I32Const(32);
  Fn.I32Eq();
  Fn.If();
  for (uint8_t Lane = 0; Lane < 4; ++Lane) {
    Fn.LocalGet(Mask);
    Require(Fn.I32x4ExtractLane(Lane), "Wasm64 masked load helper extract i32 mask");
    Fn.I32Const(31);
    Fn.I32ShrU();
    Fn.If();
    Fn.LocalGet(BaseAddr);
    if (Lane != 0) { Fn.I64Const(Lane * 4); Fn.I64Add(); }
    Fn.LocalGet(State);
    Fn.I32Const(4);
    Fn.Call(FallbackLocalImport);
    Fn.LocalSet(Val);
    Fn.LocalGet(State);
    Require(Fn.I32Load8U(FaultFlagOffset), "Wasm64 masked load helper fault check");
    Fn.If();
    Fn.LocalGet(Acc);
    Fn.Return();
    Fn.End();
    Fn.LocalGet(Acc);
    Fn.LocalGet(Val);
    Fn.I32WrapI64();
    Require(Fn.I32x4ReplaceLane(Lane), "Wasm64 masked load helper replace i32 lane");
    Fn.LocalSet(Acc);
    Fn.End();
  }
  Fn.Else();
  for (uint8_t Lane = 0; Lane < 2; ++Lane) {
    Fn.LocalGet(Mask);
    Require(Fn.I64x2ExtractLane(Lane), "Wasm64 masked load helper extract i64 mask");
    Fn.I64Const(63);
    Fn.I64ShrU();
    Fn.I64Eqz();
    Fn.I32Eqz();
    Fn.If();
    Fn.LocalGet(BaseAddr);
    if (Lane != 0) { Fn.I64Const(Lane * 8); Fn.I64Add(); }
    Fn.LocalGet(State);
    Fn.I32Const(8);
    Fn.Call(FallbackLocalImport);
    Fn.LocalSet(Val);
    Fn.LocalGet(State);
    Require(Fn.I32Load8U(FaultFlagOffset), "Wasm64 masked load helper fault check");
    Fn.If();
    Fn.LocalGet(Acc);
    Fn.Return();
    Fn.End();
    Fn.LocalGet(Acc);
    Fn.LocalGet(Val);
    Require(Fn.I64x2ReplaceLane(Lane), "Wasm64 masked load helper replace i64 lane");
    Fn.LocalSet(Acc);
    Fn.End();
  }
  Fn.End();

  Fn.LocalGet(Acc);
  Fn.Return();
  const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
  return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
}

__attribute__((minsize)) WasmCompiledInternalHelper BuildVectorMaskedStoreHelper(uint32_t FallbackLocalImport, bool UseMem32Table32) {
  CodeEmitter::FunctionType Type;
  Type.Params = {CodeEmitter::ValType::I64, CodeEmitter::ValType::I64, CodeEmitter::ValType::V128,
                 CodeEmitter::ValType::V128, CodeEmitter::ValType::I32};
  Type.Results = {};
  CodeEmitter::FunctionEmitter Fn(
    Type.Params,
    {},
    UseMem32Table32 ? CodeEmitter::FunctionEmitter::LocalLayout::FirstUse : CodeEmitter::FunctionEmitter::LocalLayout::Declared);
  if (UseMem32Table32) {
    Fn.SetAddressMode(CodeEmitter::ModuleConfig {CodeEmitter::TableIndexWidth::I32, CodeEmitter::MemoryAddressWidth::I32});
  }
  constexpr uint32_t State = 0, BaseAddr = 1, Mask = 2, Data = 3, ElemWidth = 4;
  constexpr uint32_t FaultFlagOffset = offsetof(FEXCore::Core::CpuStateFrame, SynchronousFaultData) +
                                       offsetof(FEXCore::Core::CpuStateFrame::SynchronousFaultDataStruct, FaultToTopAndGeneratedException);

  Fn.LocalGet(ElemWidth);
  Fn.I32Const(32);
  Fn.I32Eq();
  Fn.If();
  for (uint8_t Lane = 0; Lane < 4; ++Lane) {
    Fn.LocalGet(Mask);
    Require(Fn.I32x4ExtractLane(Lane), "Wasm64 masked store helper extract i32 mask");
    Fn.I32Const(31);
    Fn.I32ShrU();
    Fn.If();
    Fn.LocalGet(BaseAddr);
    if (Lane != 0) { Fn.I64Const(Lane * 4); Fn.I64Add(); }
    Fn.LocalGet(Data);
    Require(Fn.I32x4ExtractLane(Lane), "Wasm64 masked store helper extract i32 data");
    Fn.I64ExtendI32U();
    Fn.LocalGet(State);
    Fn.I32Const(4);
    Fn.Call(FallbackLocalImport);
    Fn.LocalGet(State);
    Require(Fn.I32Load8U(FaultFlagOffset), "Wasm64 masked store helper fault check");
    Fn.If();
    Fn.Return();
    Fn.End();
    Fn.End();
  }
  Fn.Else();
  for (uint8_t Lane = 0; Lane < 2; ++Lane) {
    Fn.LocalGet(Mask);
    Require(Fn.I64x2ExtractLane(Lane), "Wasm64 masked store helper extract i64 mask");
    Fn.I64Const(63);
    Fn.I64ShrU();
    Fn.I64Eqz();
    Fn.I32Eqz();
    Fn.If();
    Fn.LocalGet(BaseAddr);
    if (Lane != 0) { Fn.I64Const(Lane * 8); Fn.I64Add(); }
    Fn.LocalGet(Data);
    Require(Fn.I64x2ExtractLane(Lane), "Wasm64 masked store helper extract i64 data");
    Fn.LocalGet(State);
    Fn.I32Const(8);
    Fn.Call(FallbackLocalImport);
    Fn.LocalGet(State);
    Require(Fn.I32Load8U(FaultFlagOffset), "Wasm64 masked store helper fault check");
    Fn.If();
    Fn.Return();
    Fn.End();
    Fn.End();
  }
  Fn.End();

  Fn.Return();
  const CodeEmitter::WasmFunctionBody Body = Fn.Finish();
  return WasmCompiledInternalHelper {std::move(Type), fextl::vector<uint8_t>(Body.Data, Body.Data + Body.Size), Fn.TakeBranchHints()};
}

} // namespace FEXCore::CPU::Wasm64
